// Checks the live-edge reader against the normal decoder: for segments the tail decoded while they
// were growing, decode the closed file again and compare frame count, every video byte, the audio
// start (abase) and every audio sample.   tail_check <root> [segments]
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "../src/decoder.h"
#include "../src/tail.h"

#include <cstdarg>

using namespace tmp;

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

int main(int argc, char** argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s <root> [segments]\n", argv[0]); return 2; }
  int want = argc > 2 ? atoi(argv[2]) : 5;
  SegIndex idx(argv[1]);
  SegCache cache(idx, 1);
  Tail tail(idx, cache);
  idx.start();
  sleep(2);
  tail.start();
  int checked = 0, bad = 0;
  int64_t last = -1;
  for (int it = 0; it < 600 && checked < want; it++) {
    usleep(100000);
    auto ts = tail.stats();
    if (ts.segments < 3) continue;
    // newest CLOSED segment that the tail followed (index says not growing)
    Seg s;
    if (!idx.last_closed(s) || s.first == last) continue;
    auto t = cache.get(s.first, false);
    if (!t) continue;   // not one the tail produced (the first, before it synced)
    last = s.first;
    std::string err;
    auto r = std::make_shared<Decoded>();
    r->first = s.first;
    r->video.resize(size_t(s.n) * FRAME_BYTES);
    r->audio.resize(size_t(s.n + 6) * 1602 * CH);
    double fm;
    if (!decode_segment(s, 0, *r, err, fm)) r.reset();
    if (!r) { printf("%s: normal decode failed: %s\n", s.path.c_str(), err.c_str()); bad++; continue; }
    int n = t->n;
    bool vid = n == r->n && memcmp(t->video.data(), r->video.data(), size_t(n) * FRAME_BYTES) == 0;
    int64_t na = std::min(t->asamples(), r->asamples());
    bool aud = t->abase == r->abase && t->asamples() == r->asamples() &&
               memcmp(t->audio.data(), r->audio.data(), size_t(na) * CH * 4) == 0;
    printf("%s frames tail %d / file %d  video %s  abase %lld / %lld  samples %lld / %lld  audio %s\n",
           s.path.substr(s.path.rfind('/') + 1).c_str(), n, int(r->n), vid ? "SAME" : "DIFF",
           (long long)t->abase.load(), (long long)r->abase.load(), (long long)t->asamples(), (long long)r->asamples(),
           aud ? "SAME" : "DIFF");
    checked++;
    if (!vid || !aud) bad++;
  }
  printf("checked %d, bad %d, tail: segments %lld frames %lld mismatches %lld\n", checked, bad,
         (long long)tail.stats().segments, (long long)tail.stats().frames, (long long)tail.stats().mismatches);
  tail.stop();
  idx.stop();
  return bad || !checked;
}
