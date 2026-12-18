// Live-edge reader: decodes the segment the recorder is STILL WRITING, frame by frame, as the bytes
// reach the disk (recorder: I-frame-only MPEG-2, flush_packets=1, so a frame is on disk ~1 frame after
// it is encoded). Without it the playout can only use a segment once it is closed and fully decoded:
// that put a ~3 s floor under the delay and made the live edge advance in 1 s jumps.
//
//  - follows seg_N.ts of the newest session: N = last closed + 1, then N+1 as soon as N closes
//    (closed = seg_N+1 exists; recorder gone = no growth for 3 s)
//  - reads through a blocking AVIO (waits for growth), mpegts demux without probing, slice-threaded
//    decode (no frame-thread delay); each frame goes straight into a preallocated Decoded that is
//    already in the cache (SegCache::put) and listed in the index as growing (SegIndex::set_tail)
//  - when the segment's csv line arrives the index entry becomes a normal one; if it disagrees with
//    what the tail decoded (position / frame count), the tail's copy is dropped and the segment is
//    decoded the normal way
//
// Long-GOP input works too (frames come out with the decoder's reorder delay), I-frame-only is what
// makes it frame-exact at the edge.
#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "decoder.h"
#include "segindex.h"

namespace tmp {

struct TailStats {
  int64_t segments = 0;     // segments followed
  int64_t frames = 0;       // frames decoded at the edge
  int64_t mismatches = 0;   // tail copy dropped (csv disagreed)
  double frame_ms = 0;      // decode + convert of one frame (EMA)
  bool active = false;
};

class Tail {
 public:
  Tail(SegIndex& idx, SegCache& cache) : index_(idx), cache_(cache) {}
  ~Tail() { stop(); }
  void start();
  void stop();
  TailStats stats() const;

 private:
  void loop();
  // decode one growing segment to its end; returns frames decoded, -1 when it could not be opened
  int follow(const Seg& s, const std::string& next_path, bool& closed_ok);
  void verify();

  SegIndex& index_;
  SegCache& cache_;
  std::thread th_;
  std::atomic<bool> run_{false};
  mutable std::mutex mu_;
  TailStats st_;
  struct Check { int64_t first; int n; std::string path; double t; };
  std::vector<Check> checks_;   // finished segments waiting for their csv line
  std::string done_path_;       // last segment followed (never twice)
  int64_t prev_first_ = -1;     // first idx of the segment followed before the current one
};

}  // namespace tmp
