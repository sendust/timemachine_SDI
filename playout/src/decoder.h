// Segment decoder + cache. One closed TS segment is decoded at a time into UYVY frames and
// one interleaved 8ch s32 audio buffer. Decoding runs on worker threads; the producer only
// asks "is it ready" (never blocks the output).
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "common.h"
#include "segindex.h"

struct AVCodecContext;
struct AVStream;
struct AVFrame;

namespace tmp {

// vector that does not zero its elements on resize: a segment buffer is 124 MB and zero-filling it
// cost ~100 ms before the first frame could be decoded (every frame slot is written before it is read)
template <class T>
struct NoInit : std::allocator<T> {
  template <class U> struct rebind { using other = NoInit<U>; };
  NoInit() = default;
  template <class U> NoInit(const NoInit<U>&) {}
  template <class U> void construct(U* p) { ::new (static_cast<void*>(p)) U; }
  template <class U, class... A> void construct(U* p, A&&... a) { ::new (static_cast<void*>(p)) U(std::forward<A>(a)...); }
};

// A decoded segment. The tail reader fills one WHILE the producer reads it: the buffers are allocated
// up front and never move; n / na are published (release) after the data they count is written.
struct Decoded {
  int64_t first = 0;
  int total = 0;                   // frames the segment will have (0 = unknown, growing file)
  std::atomic<int> lo{0};          // valid frames are [lo, n): a seek decodes from its own frame first,
  std::atomic<int> n{0};           // the frames before it afterwards (then lo drops to 0)
  std::vector<uint8_t, NoInit<uint8_t>> video;   // capacity * FRAME_BYTES, UYVY
  std::atomic<int64_t> abase{0};   // absolute sample number of audio[0]
  std::vector<int32_t, NoInit<int32_t>> audio;   // interleaved CH channels
  std::atomic<int64_t> na{0};      // valid samples in audio
  int64_t asamples() const { return na.load(std::memory_order_acquire); }
  const uint8_t* frame(int i) const { return video.data() + size_t(i) * FRAME_BYTES; }
  bool has(int64_t k) const {
    int64_t i = k - first;
    return i >= lo.load(std::memory_order_acquire) && i < n.load(std::memory_order_acquire);
  }
};

class SegCache {
 public:
  SegCache(const SegIndex& idx, int workers);
  ~SegCache();
  // segment holding frame k once frame k itself is decoded, else nullptr (then a decode is requested)
  std::shared_ptr<const Decoded> get(int64_t k, bool request = true);
  // SEEK: frame k first, urgent. NEXT: from the segment start, urgent (the one after a seek target).
  // AHEAD: from the start, read-ahead while playing. Urgent jobs go first, and one worker takes only
  // urgent jobs, so a seek never waits behind read-ahead of the old position.
  enum Prio { SEEK, NEXT, AHEAD };
  void request(int64_t k, Prio p = SEEK);
  void put(std::shared_ptr<const Decoded> d);   // tail reader: a growing segment
  void drop(int64_t first);
  // drop everything outside [lo, hi), except the live edge (see keep_from)
  void trim(int64_t lo, int64_t hi);
  // tail reader: segments from this idx on are the live edge and survive trim(). Their files are still
  // being written, so request() refuses them (the tail reader owns them): trimmed while the playout ran
  // far behind live, a LIVE command found nothing at the edge and waited for the file to close and be
  // decoded again (0.4 s .. > 1.5 s = fillers, 2026-12-19).
  void keep_from(int64_t first) { keep_from_.store(first); }
  size_t size() const;
  std::string describe(int64_t k) const;   // cache state of the segment holding k (diagnostics)
  // A segment buffer (frames + 6 spare, ~150 MB) from the pool. Buffers are reused, never freed on the
  // thread that drops the last reference: freeing one took 20-120 ms (seen in the producer's trim).
  std::shared_ptr<Decoded> make(int64_t first, int frames);
  double last_decode_ms() const { return last_ms_; }
  double last_first_ms() const { return last_first_ms_; }   // seek: time to the asked frame

 private:
  void worker(bool urgent_only);
  const SegIndex& index_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::map<int64_t, std::shared_ptr<const Decoded>> done_;   // by first idx
  struct Pool {
    std::mutex mu;
    std::vector<Decoded*> free;
  };
  std::shared_ptr<Pool> pool_ = std::make_shared<Pool>();
  void shrink_pool();   // a worker frees buffers beyond what the cache keeps reusing
  struct Job { Seg s; int off; };
  std::deque<Job> urgent_, ahead_;
  std::set<int64_t> pending_;
  std::map<int64_t, double> failed_;   // first idx -> time of the failed decode
  std::vector<std::thread> th_;
  bool run_ = true;
  double last_ms_ = 0;
  double last_first_ms_ = 0;
  std::atomic<int64_t> keep_from_{INT64_MAX};
};

// Decodes segment s into d (already visible in the cache): frames [off, n) first, published one by one,
// then [0, off). Audio is published as it is decoded. Returns false (err set) if nothing came out.
bool decode_segment(const Seg& s, int off, Decoded& d, std::string& err, double& first_ms);

// shared with the tail reader
::AVCodecContext* open_decoder(::AVStream* st, int threads, bool slice_threads);
void append_audio(Decoded& d, const ::AVFrame* f, int64_t& written, bool grow);
int64_t pts_diff(int64_t a, int64_t b);   // a - b for 33-bit pts

}  // namespace tmp
