// PGM preview tap: what the playout hands to the card, made small, in a shared-memory ring.
//
// The playout writes; tm-api (backend/pgmtap.py) reads it and encodes the web preview (MediaMTX tm_pgm).
// It replaces the SDI loopback (Duo (3)) as the PLAYHEAD preview source. The writer never waits for the
// reader: a slow or missing reader only loses preview frames, never output frames.
//
// Layout (little endian, all offsets fixed; keep backend/pgmtap.py in step):
//   header 64 bytes:  char magic[8] "TMPGM1\0\0" | u32 w | u32 h | u32 slots | u32 slot_bytes
//                     | u32 channels | u32 max_samples | u64 wseq (atomic, last slot written, from 1)
//                     | u64 boot (changes on every playout start) | 16 bytes pad
//   slot k (k = seq % slots), at 64 + k * slot_bytes:
//                     u64 seq (atomic: 0 while being written, then the slot's seq) | i64 out | i64 src
//                     | u32 flags | u32 samples | video w*h*2 (UYVY, top field) | audio max_samples*channels s32
//   flags: 1 = hold/filler/underrun (last picture repeated), 2 = paused
#pragma once
#include <atomic>
#include <cstdint>
#include <string>

namespace tmp {

constexpr int PV_W = 640, PV_H = 360, PV_SLOTS = 16, PV_MAXS = 1602;

class PgmShm {
 public:
  ~PgmShm();
  bool open(const std::string& path);   // creates / resizes the file; false = preview tap off
  bool ok() const { return base_ != nullptr; }
  // src_frame: full-size UYVY 1920x1080 (or nullptr = black); audio: samples * CH s32 (or nullptr = silence)
  void write(const uint8_t* src_frame, const int32_t* audio, int samples, int64_t out, int64_t src, uint32_t flags);

 private:
  uint8_t* base_ = nullptr;
  size_t size_ = 0, slot_bytes_ = 0;
  uint64_t seq_ = 0;
};

}  // namespace tmp
