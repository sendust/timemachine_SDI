// Index of closed recording segments on disk.
//
// Layout written by the recorder:
//   <root>/<session>/session.json   {"t0": <unix time of frame 0>, ...}
//   <root>/<session>/index.csv      one line per CLOSED segment (ffmpeg -segment_list csv)
//   <root>/<session>/seg_NNNNNN.ts  1.001 s (30 frame) MPEG-TS segments
//
// A segment is indexed only after its csv line appears (= file closed). Its position is taken
// from the file itself (first video pts, video packet count), never from the csv times.
// Exception: the segment still being written (the "tail", see tail.h) is listed as growing=true
// with its expected frame count, so the live edge advances frame by frame; its csv line replaces it.
#pragma once
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common.h"

namespace tmp {

struct Seg {
  std::string path;
  int64_t first = 0;   // idx of the first frame (display order)
  int n = 0;           // frames (growing: expected)
  bool growing = false;
  int64_t end() const { return first + n; }
};

struct IndexStats {
  int64_t oldest = 0, edge = 0;   // [oldest, edge) roughly covered (may contain gaps)
  size_t segments = 0, sessions = 0;
  double live_offset = 0;         // frames: input clock vs system clock drift since session start
};

class SegIndex {
 public:
  explicit SegIndex(std::string root) : root_(std::move(root)) {}
  ~SegIndex() { stop(); }
  void start();
  void stop();

  bool find(int64_t k, Seg& out) const;      // segment containing frame k
  IndexStats stats() const;
  // idx of the frame entering the SDI input right now (estimated from segment close times)
  double live_idx(double t) const;
  // gaps in [a, b): list of [from, to) with no recording (for the UI)
  std::vector<std::pair<int64_t, int64_t>> gaps(int64_t a, int64_t b, size_t max_gaps = 64) const;

  // live edge (tail reader): the newest session's last CLOSED segment
  bool last_closed(Seg& out) const;
  void set_tail(const Seg& s);              // list the growing segment
  void tail_ready(int64_t first, int n);    // frames of it decoded so far (moves stats().edge)
  void clear_tail(int64_t first);           // aborted: drop it unless its csv line replaced it

 private:
  struct Session {
    std::string dir;
    double t0 = 0;
    int64_t base = 0;            // idx of frame 0
    int64_t first_pts = -1;      // raw pts of frame 0 (90 kHz, as in file)
    double c = 0;                // csv time - real time (constant per session)
    bool have_c = false;
    int64_t lines = 0;
    size_t csv_off = 0;
    std::vector<double> off_samples;   // end - idx_of_time(mtime) for the first segments
    bool have_off0 = false;
    double off0 = 0;
    int64_t unreadable = 0;      // segments in its csv that could not be probed (deleted by retention?)
    int64_t unreadable_logged = 0;
  };
  void loop();
  void scan_dirs();
  void poll_session(Session& s);
  void add_segment(Session& s, const std::string& name, double t1, double t2);
  void prune();

  std::string root_;
  std::thread th_;
  std::atomic<bool> run_{false};
  mutable std::mutex mu_;
  std::map<int64_t, Seg> segs_;                 // by first idx
  std::map<std::string, Session> sessions_;     // by dir (only touched by loop thread)
  std::string newest_session_;
  double off_ema_ = 0, off0_ = 0;               // of the newest session
  bool have_ema_ = false;
  std::string ema_dir_;
  int64_t tail_first_ = -1;
  int tail_ready_ = 0;
};

}  // namespace tmp
