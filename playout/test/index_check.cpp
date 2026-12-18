// Index placement check: every segment of each session against its file time and the session's clock
// calibration (end - FPS * mtime should be off0 within ~1 frame). index_check <root>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <fstream>

#include "../src/segindex.h"

namespace tmp {
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fputs("  log: ", stdout);
  vprintf(fmt, ap);
  putchar('\n');
  va_end(ap);
}
}  // namespace tmp
using namespace tmp;

int main(int argc, char** argv) {
  SegIndex idx(argv[1]);
  idx.start();
  int64_t last = -1;
  for (int i = 0; i < 300; i++) {   // until the index stops growing
    usleep(100000);
    auto st = idx.stats();
    static int same = 0;
    same = st.segments && st.segments == last ? same + 1 : 0;
    if (same >= 20) break;
    last = st.segments;
  }
  auto st = idx.stats();
  printf("segments %zu oldest %lld edge %lld\n", st.segments, (long long)st.oldest, (long long)st.edge);
  int64_t k = st.oldest;
  int n = 0, bad = 0;
  double worst = 0;
  Seg s;
  while (idx.find(k, s)) {
    struct stat fs {};
    if (stat(s.path.c_str(), &fs) == 0) {
      double mt = fs.st_mtim.tv_sec + fs.st_mtim.tv_nsec * 1e-9;
      std::string dir = s.path.substr(0, s.path.rfind('/'));
      double off0 = 0;
      std::ifstream(dir + "/playout_calib") >> off0;
      double e = double(s.end()) - FPS * mt - off0;
      if (std::fabs(e) > std::fabs(worst)) worst = e;
      if (std::fabs(e) > 3) bad++;
      if (n % 2000 == 0) printf("%s first %lld n %d  off-off0 %.2f\n", s.path.c_str(), (long long)s.first, s.n, e);
      n++;
    }
    k = s.end();
  }
  printf("checked %d, |off-off0| > 3 frames: %d, worst %.2f\n", n, bad, worst);
  idx.stop();
  return bad != 0;
}
