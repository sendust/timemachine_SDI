// How far the live edge (index edge incl. the tail) trails the clock: tail_lag <root> [seconds]
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>

#include "../src/tail.h"

namespace tmp {
void logf(const char*, ...) {}
}  // namespace tmp
using namespace tmp;

int main(int argc, char** argv) {
  SegIndex idx(argv[1]);
  SegCache cache(idx, 1);
  Tail tail(idx, cache);
  idx.start();
  sleep(3);
  tail.start();
  sleep(3);
  double secs = argc > 2 ? atof(argv[2]) : 10, lo = 1e9, hi = 0, sum = 0;
  int n = 0;
  for (double t = 0; t < secs; t += 0.02, n++) {
    double lag = (idx.live_idx(now_s()) - double(idx.stats().edge)) / FPS;
    lo = std::min(lo, lag); hi = std::max(hi, lag); sum += lag;
    usleep(20000);
  }
  printf("edge lag over %.0f s: min %.2f  mean %.2f  max %.2f s  (tail frames %lld)\n", secs, lo, sum / n, hi,
         (long long)tail.stats().frames);
  tail.stop();
  idx.stop();
}
