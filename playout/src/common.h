// tm-playout: shared constants and helpers.
// Timeline unit = "idx": absolute frame number, idx = round(unix_time * 30000/1001).
// A recording session anchors its frame 0 at a known unix time (session.json "t0"),
// then counts frames with the card's clock, so idx stays continuous inside a session.
#pragma once
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>

namespace tmp {

constexpr int64_t FR_NUM = 30000, FR_DEN = 1001;   // 29.97 frames/s (1080i59.94)
constexpr double FPS = double(FR_NUM) / FR_DEN;
constexpr int W = 1920, H = 1080, CH = 8;
constexpr int ROW = W * 2;                          // UYVY bytes per line
constexpr size_t FRAME_BYTES = size_t(ROW) * H;
constexpr int64_t TS_PER_FRAME = 3003;              // 90 kHz MPEG-TS ticks per frame
constexpr int64_t WRAP33 = int64_t(1) << 33;        // MPEG-TS pts wrap

inline double now_s() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}
inline int64_t idx_of_time(double t) { return llround(t * FPS); }
inline double time_of_idx(double k) { return k / FPS; }
inline int64_t fdiv(int64_t a, int64_t b) {
  int64_t q = a / b;
  return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}
// absolute 48 kHz sample number at the start of frame k (8008 samples per 5 frames)
inline int64_t sample_of_idx(int64_t k) { return fdiv(k * 8008, 5); }
inline int samples_in_frame(int64_t k) { return int(sample_of_idx(k + 1) - sample_of_idx(k)); }

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

}  // namespace tmp
