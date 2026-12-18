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
#include <thread>
#include <vector>

#include "common.h"
#include "segindex.h"

struct AVCodecContext;
struct AVStream;
struct AVFrame;

namespace tmp {

// A decoded segment. The tail reader fills one WHILE the producer reads it: the buffers are allocated
// up front and never move; n / na are published (release) after the data they count is written.
struct Decoded {
  int64_t first = 0;
  std::atomic<int> n{0};           // frames decoded (display order)
  std::vector<uint8_t> video;      // capacity * FRAME_BYTES, UYVY
  std::atomic<int64_t> abase{0};   // absolute sample number of audio[0]
  std::vector<int32_t> audio;      // interleaved CH channels
  std::atomic<int64_t> na{0};      // valid samples in audio
  int64_t asamples() const { return na.load(std::memory_order_acquire); }
  const uint8_t* frame(int i) const { return video.data() + size_t(i) * FRAME_BYTES; }
};

class SegCache {
 public:
  SegCache(const SegIndex& idx, int workers);
  ~SegCache();
  // decoded segment containing frame k, or nullptr (then a decode is requested)
  std::shared_ptr<const Decoded> get(int64_t k, bool request = true);
  void request(int64_t k);
  void put(std::shared_ptr<const Decoded> d);   // tail reader: a growing segment
  void drop(int64_t first);
  // drop everything outside [lo, hi)
  void trim(int64_t lo, int64_t hi);
  size_t size() const;
  double last_decode_ms() const { return last_ms_; }

 private:
  void worker();
  const SegIndex& index_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::map<int64_t, std::shared_ptr<const Decoded>> done_;   // by first idx
  std::deque<Seg> queue_;
  std::set<int64_t> pending_;
  std::map<int64_t, double> failed_;   // first idx -> time of the failed decode
  std::vector<std::thread> th_;
  bool run_ = true;
  double last_ms_ = 0;
};

std::shared_ptr<Decoded> decode_segment(const Seg& s, std::string& err);

// shared with the tail reader
::AVCodecContext* open_decoder(::AVStream* st, int threads, bool slice_threads);
void append_audio(Decoded& d, const ::AVFrame* f, int64_t& written, bool grow);
int64_t pts_diff(int64_t a, int64_t b);   // a - b for 33-bit pts

}  // namespace tmp
