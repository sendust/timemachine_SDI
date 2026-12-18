// seek_check <root> [segments]: for closed segments of the newest session
//  1. decode from a random frame (seek) vs from the start: every picture, audio sample and abase equal
//  2. time: old open (find_stream_info, 2 MB probe) full decode / new full decode / new time to the seek frame
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <unistd.h>

#include "../src/decoder.h"
#include "../src/segindex.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

using namespace tmp;

namespace tmp {
void logf(const char*, ...) {}
}  // namespace tmp

namespace legacy {   // decode_segment as it was before the seek change (HEAD 84e8bed)
struct Ctx {
  AVFormatContext* fc = nullptr;
  AVCodecContext* vc = nullptr;
  AVCodecContext* ac = nullptr;
  AVPacket* pkt = av_packet_alloc();
  AVFrame* fr = av_frame_alloc();
  ~Ctx() { av_frame_free(&fr); av_packet_free(&pkt); avcodec_free_context(&vc); avcodec_free_context(&ac); avformat_close_input(&fc); }
};
AVCodecContext* open_dec(AVStream* st, int threads) { return open_decoder(st, threads, false); }
int64_t wrap_diff(int64_t a, int64_t b) { return pts_diff(a, b); }
#include LEGACY
}  // namespace legacy

static double ms_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
static std::shared_ptr<Decoded> fresh(const Seg& s, int off) {
  auto d = std::make_shared<Decoded>();
  d->first = s.first; d->total = s.n; d->lo = off; d->n = off;
  d->video.resize(size_t(s.n) * FRAME_BYTES);
  d->audio.resize(size_t(s.n + 6) * 1602 * CH);
  return d;
}

int main(int argc, char** argv) {
  if (argc < 2) { fprintf(stderr, "usage: seek_check <root> [segments]\n"); return 2; }
  int want = argc > 2 ? atoi(argv[2]) : 20;
  av_log_set_level(AV_LOG_ERROR);
  SegIndex idx(argv[1]);
  idx.start();
  for (int i = 0, same = 0, prev = -1; i < 600 && same < 20; i++) {   // until the index stops growing
    usleep(100000);
    int n = int(idx.stats().segments);
    same = n && n == prev ? same + 1 : 0;
    prev = n;
  }
  Seg last;
  if (!idx.last_closed(last)) { fprintf(stderr, "no closed segment\n"); return 2; }
  std::mt19937 rng(7);
  std::vector<double> t_old, t_full, t_first;
  int bad = 0, done = 0;
  for (int i = 0; i < want; i++) {
    Seg s;
    int64_t k = last.first - 30 * (3 + i * 7);
    if (!idx.find(k, s) || s.growing) continue;
    int off = 1 + int(rng() % (s.n - 1));
    std::string err;
    double fm;
    auto t = std::chrono::steady_clock::now();
    auto o = legacy::decode_segment(s, err);
    t_old.push_back(ms_since(t));
    auto a = fresh(s, 0);
    t = std::chrono::steady_clock::now();
    bool ok_a = decode_segment(s, 0, *a, err, fm);
    t_full.push_back(ms_since(t));
    auto b = fresh(s, off);
    bool ok_b = decode_segment(s, off, *b, err, fm);
    t_first.push_back(fm);
    bool same_v = ok_a && ok_b && a->n == s.n && b->n == s.n && b->lo == 0 &&
                  memcmp(a->video.data(), b->video.data(), size_t(s.n) * FRAME_BYTES) == 0;
    bool same_old = o && o->n == s.n && memcmp(o->video.data(), a->video.data(), size_t(s.n) * FRAME_BYTES) == 0;
    int64_t na = a->asamples();
    bool same_a = na > 0 && na == b->asamples() && a->abase == b->abase && o && o->abase == a->abase &&
                  o->asamples() == na && memcmp(a->audio.data(), b->audio.data(), size_t(na) * CH * 4) == 0 &&
                  memcmp(o->audio.data(), a->audio.data(), size_t(na) * CH * 4) == 0;
    if (!same_v || !same_a || !same_old) bad++;
    printf("%s off %2d  video seek=start %s  new=old %s  audio %s (%lld samples)  old %.0f  new %.0f  first %.0f ms\n",
           s.path.substr(s.path.rfind('/') + 1).c_str(), off, same_v ? "SAME" : "DIFF", same_old ? "SAME" : "DIFF",
           same_a ? "SAME" : "DIFF", (long long)na, t_old.back(), t_full.back(), fm);
    done++;
  }
  auto med = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v.empty() ? 0 : v[v.size() / 2]; };
  auto mx = [](std::vector<double> v) { return v.empty() ? 0 : *std::max_element(v.begin(), v.end()); };
  printf("\n%d segments, %d mismatch\nold full decode   median %.0f ms  max %.0f\nnew full decode   median %.0f ms  max %.0f\nnew seek frame    median %.0f ms  max %.0f\n",
         done, bad, med(t_old), mx(t_old), med(t_full), mx(t_full), med(t_first), mx(t_first));
  idx.stop();
  return bad ? 1 : 0;
}
