// Output engine: DeckLink scheduled playback driven by the card's clock.
//
//   producer thread  : out frame o -> src(o) via the current Anchor -> UYVY + audio -> queue
//   DeckLink callback: every completed frame schedules exactly one new frame. If the queue has
//                      nothing for that o, it repeats the last picture (or black) with silence.
//                      Playback is never stopped while the process runs.
//   commands         : prepared first (target segment decoded), then committed at the next
//                      frame that is not yet handed to the card (~preroll frames of latency).
//   play_at <unix>   : while paused, arms a scheduled start: the paused frame is committed to PLAY
//                      on the out frame whose air time (card clock map) is nearest that time. Any
//                      other transport command cancels it. Kept in the state file across restarts.
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "DeckLinkAPI.h"
#include "common.h"
#include "decoder.h"
#include "pgmshm.h"
#include "segindex.h"
#include "tail.h"

namespace tmp {

struct Config {
  std::string root = "/mnt/raid0_old/timeshift";
  std::string device = "DeckLink Duo (2)";
  std::string socket = "/run/timemachine/playout.sock";
  std::string state = "/var/lib/timemachine/playout.state";
  double min_delay = 2.0, max_delay = 7200.0, start_delay = 10.0;
  bool filler_black = false;   // underrun / gap: false = hold last picture, true = black
  bool freeze_field = true;    // paused picture built from one field (no interlace flicker)
  int preroll = 5;             // frames handed to the card ahead of air
  int lead = 6;                // frames prepared ahead in the queue
  int decoders = 2;
  std::string preview_shm;     // PGM preview tap (shared memory file), empty = off
};

struct Anchor {
  int64_t o = 0;        // first out frame this anchor applies to
  int64_t src = 0;      // idx shown at out frame o
  int rate = 1;         // 0 = paused, 1 = play
  double lock_delay = 0;// rate 1: delay (frames) to hold against clock drift
  int64_t src_at(int64_t x) const { return src + rate * (x - o); }
};

struct Status {
  int64_t o_play = 0, src = 0, edge = 0, oldest = 0;
  double live = 0, delay = 0, src_time = 0, live_offset = 0;
  int rate = 1;
  uint64_t underruns = 0, late = 0, dropped = 0, holds = 0, slips = 0;   // slips: min-delay repeats
  double drift = 0;    // frames the delay has walked from the locked delay (clock drift, not corrected)
  uint32_t buffered = 0;
  size_t queue = 0, cached = 0, segments = 0;
  bool pending = false, ref_locked = false;
  int pending_rate = -1;            // rate after the pending command (-1 = none pending)
  std::string pending_verb;
  double armed_at = 0;         // play_at: unix time the paused picture starts playing (0 = not armed)
  double fired_target = 0, fired_air = 0;   // last play_at: target time / air time of its first frame
  int64_t fired_src = 0;
  double decode_ms = 0;
  double seek_first_ms = 0;    // last seek into a segment: open -> its frame decoded
  TailStats tail;
  std::string last_error;
};

class Engine : public IDeckLinkVideoOutputCallback {
 public:
  explicit Engine(Config c);
  ~Engine();
  bool open();       // find card, enable output, preroll, start
  void close();
  // command: returns "" on success or an error text. Thread-safe.
  // arg2 for seek/seek_idx/rel: "play" | "pause" = rate after the jump (one atomic command)
  std::string command(const std::string& verb, const std::string& arg, const std::string& arg2 = "");
  Status status();
  const SegIndex& index() const { return index_; }

  // IDeckLinkVideoOutputCallback
  HRESULT ScheduledFrameCompleted(IDeckLinkVideoFrame* f, BMDOutputFrameCompletionResult r) override;
  HRESULT ScheduledPlaybackHasStopped() override;
  HRESULT QueryInterface(REFIID, LPVOID* ppv) override { *ppv = nullptr; return E_NOINTERFACE; }
  ULONG AddRef() override { return 1; }
  ULONG Release() override { return 1; }

 private:
  struct PFrame {
    IDeckLinkMutableVideoFrame* f = nullptr;
    uint8_t* bytes = nullptr;
    int refs = 0;   // guarded by qmu_
  };
  struct Item {
    int64_t o = 0;
    PFrame* pf = nullptr;              // nullptr = hold last picture
    std::vector<int32_t> audio;        // samples_in_frame(o) * CH, empty = silence
    int64_t src = 0;
    bool paused = false;
  };
  // PGM preview tap: schedule_one() hands each aired frame (one more ref) to pv_th_, which writes the
  // small copy to shared memory outside every lock. At most PV_Q waiting: older ones are dropped.
  struct PvJob {
    PFrame* pf = nullptr;
    int64_t o = 0, src = 0;
    uint32_t flags = 0;
    std::vector<int32_t> audio;
  };
  static constexpr size_t PV_Q = 3;
  void preview_loop();
  struct Pending {                     // command waiting for its segment to be decoded
    bool active = false;
    std::string verb;
    double value = 0;
    int64_t target = 0;                // src for absolute targets
    double since = 0;
    int rate_after = -1;               // seek/seek_idx/rel: forced rate, -1 = keep
  };

  void producer();
  void schedule_one();                 // called with qmu_ held
  void schedule_frame(PFrame* pf, int64_t o, const int32_t* audio);
  PFrame* take_free();
  void unref(PFrame* pf);              // qmu_ held
  bool fill_audio(int64_t src, int64_t o, std::vector<int32_t>& out, bool& resync);
  int64_t target_of(const Pending& p, int64_t o_eff, const Anchor& cur, int& rate, double& lock);
  // o_at >= 0: the new anchor starts at out frame o_at (later than the next free one), not as soon as possible
  int64_t commit(int64_t src, int rate, double lock, const char* why, int64_t o_at = -1);   // -> first out frame
  void arm_tick();                     // producer: fire play_at on the out frame that airs at its time
  double t_of_out(int64_t o);          // system time when out frame o is on air
  double delay_frames_at(int64_t o, int64_t src);
  void save_state();
  void restore_state();
  Anchor anchor_for(int64_t o);        // amu_ held

  Config cfg_;
  SegIndex index_;
  SegCache cache_;
  Tail tail_{index_, cache_};   // live edge: the segment still being written, frame by frame

  IDeckLink* card_ = nullptr;
  IDeckLinkOutput* out_ = nullptr;
  std::vector<PFrame> pool_;
  PFrame black_;
  std::vector<int32_t> silence_;

  std::mutex qmu_;                     // queue, pool refs, next_sched_, last_
  std::condition_variable qcv_;
  std::deque<Item> queue_;
  std::vector<PFrame*> free_;
  int64_t next_sched_ = 0;
  PFrame* last_ = nullptr;
  std::deque<PvJob> pv_q_;             // guarded by qmu_
  std::condition_variable pv_cv_;
  std::thread pv_th_;
  PgmShm pgm_;

  std::mutex amu_;                     // anchors, pending
  std::vector<Anchor> anchors_;
  Pending pending_;
  double arm_at_ = 0;                  // play_at time, 0 = not armed (amu_)
  double fired_target_ = 0, fired_air_ = 0;   // amu_
  int64_t fired_src_ = 0;              // amu_
  double arm_prefetch_ = 0;            // producer only

  std::thread prod_;
  std::atomic<bool> run_{false};
  int64_t next_prep_ = 0;              // producer only
  int64_t aud_cursor_ = 0;             // producer only: next source sample when continuous
  bool aud_valid_ = false;
  int64_t last_src_ = -1;              // producer only

  std::mutex cmu_;                     // clock map
  double clk_now_ = 0, clk_o_ = 0;     // system time / fractional out frame at that time
  std::atomic<uint64_t> underruns_{0}, late_{0}, dropped_{0}, holds_{0}, slips_{0};
  int64_t last_hold_o_ = -10;   // producer only: first filler of a run is logged
  double drift_ema_ = 0;               // producer only
  long drift_logged_ = 0;              // producer only
  bool drift_warned_ = false;
  std::atomic<double> drift_frames_{0};  // delay minus locked delay (frames), for status
  std::atomic<bool> ref_locked_{false};
  std::string last_error_;
};

}  // namespace tmp
