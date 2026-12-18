#include "tail.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace tmp {

namespace {

// "…/seg_000123.ts" -> "…/seg_000124.ts" (empty if the name does not fit)
std::string next_name(const std::string& path, int step = 1) {
  auto slash = path.rfind('/');
  std::string dir = path.substr(0, slash + 1), name = path.substr(slash + 1);
  int num = 0;
  if (sscanf(name.c_str(), "seg_%d.ts", &num) != 1) return "";
  char buf[32];
  snprintf(buf, sizeof buf, "seg_%06d.ts", num + step);
  return dir + buf;
}

struct Src {   // blocking reader of a file that is still being written
  int fd = -1;
  std::string next;            // its successor: exists = this one is closed
  const std::atomic<bool>* run = nullptr;
  double last_growth = 0;
  bool closed = false;
  bool abandoned = false;      // no growth for 3 s and no successor (recorder stopped / died)
};

int src_read(void* o, uint8_t* buf, int size) {
  auto* s = static_cast<Src*>(o);
  for (;;) {
    ssize_t r = ::read(s->fd, buf, size_t(size));
    if (r > 0) { s->last_growth = now_s(); return int(r); }
    if (r < 0 && errno != EINTR && errno != EAGAIN) return AVERROR(EIO);
    if (s->closed || !s->run->load()) return AVERROR_EOF;
    if (access(s->next.c_str(), F_OK) == 0) { s->closed = true; continue; }   // drain once more, then EOF
    if (now_s() - s->last_growth > 3.0) { s->closed = s->abandoned = true; continue; }
    usleep(2000);
  }
}

}  // namespace

void Tail::start() {
  run_ = true;
  th_ = std::thread([this] { loop(); });
}

void Tail::stop() {
  run_ = false;
  if (th_.joinable()) th_.join();
}

TailStats Tail::stats() const {
  std::lock_guard<std::mutex> lk(mu_);
  return st_;
}

void Tail::loop() {
  Seg cur;          // segment to follow next (valid when !cur.path.empty())
  while (run_) {
    verify();
    if (cur.path.empty()) {   // (re)sync from the index: the newest session's last closed segment + 1
      Seg last;
      if (index_.last_closed(last)) {
        std::string nx = next_name(last.path);
        if (!nx.empty() && nx != done_path_ && access(nx.c_str(), F_OK) == 0) {
          cur.path = nx;
          cur.first = last.end();
          cur.n = last.n;
        }
      }
      if (cur.path.empty()) { usleep(10000); continue; }
    }
    std::string nx = next_name(cur.path);
    // only the file still being written: if its successor already exists, it is closed (the index is
    // still loading after a start, or the tail fell behind). Walking closed files one by one put the tail
    // minutes behind the edge after a restart, every copy unconfirmed (2026-12-18). Re-sync instead.
    if (access(nx.c_str(), F_OK) == 0) {
      cur = Seg{};
      usleep(10000);
      continue;
    }
    bool closed_ok = false;
    int n = follow(cur, nx, closed_ok);
    done_path_ = cur.path;
    if (n > 0 && closed_ok && access(nx.c_str(), F_OK) == 0) {   // straight on with the next one
      int expect = cur.n;
      cur = Seg{nx, cur.first + n, expect, true};
    } else {
      cur = Seg{};
    }
  }
  std::lock_guard<std::mutex> lk(mu_);
  st_.active = false;
}

int Tail::follow(const Seg& s, const std::string& next_path, bool& closed_ok) {
  Src src;
  src.fd = ::open(s.path.c_str(), O_RDONLY | O_CLOEXEC);
  if (src.fd < 0) return -1;
  src.next = next_path;
  src.run = &run_;
  src.last_growth = now_s();

  const int cap = s.n + 6;   // frames; the buffers never move while the producer reads them
  auto d = cache_.make(s.first, cap);
  Seg g = s;
  g.growing = true;
  index_.set_tail(g);
  cache_.put(d);
  // keep this segment and the previous one (its csv line may still be on the way) through trim()
  cache_.keep_from(prev_first_ >= 0 && prev_first_ < s.first ? prev_first_ : s.first);
  prev_first_ = s.first;
  { std::lock_guard<std::mutex> lk(mu_); st_.active = true; st_.segments++; }

  const int iosz = 1 << 16;
  auto* iobuf = static_cast<uint8_t*>(av_malloc(iosz));
  AVIOContext* io = avio_alloc_context(iobuf, iosz, 0, &src, src_read, nullptr, nullptr);
  io->seekable = 0;
  AVFormatContext* fc = avformat_alloc_context();
  fc->pb = io;
  fc->flags |= AVFMT_FLAG_CUSTOM_IO;
  // the mpegts header scan reads probesize bytes (default 5 MB = ~12 intra frames) before the first
  // packet comes out: at the live edge that held every segment back ~0.4 s
  fc->probesize = 32768;
  fc->max_analyze_duration = 0;
  AVCodecContext* vc = nullptr;
  AVCodecContext* ac = nullptr;
  AVPacket* pkt = av_packet_alloc();
  AVFrame* fr = av_frame_alloc();
  SwsContext* sws = nullptr;
  int vi = -1, ai = -1;
  int64_t v0 = AV_NOPTS_VALUE, a0 = AV_NOPTS_VALUE, aw = 0;
  bool have_abase = false;
  int n = 0;

  auto publish_audio = [&]() {
    if (!have_abase && v0 != AV_NOPTS_VALUE && a0 != AV_NOPTS_VALUE) {
      AVRational vtb = fc->streams[vi]->time_base, atb = fc->streams[ai]->time_base;
      double dt = double(pts_diff(av_rescale_q(a0, atb, vtb), v0)) * av_q2d(vtb);
      d->abase.store(sample_of_idx(s.first) + llround(dt * 48000.0));
      have_abase = true;
    }
    if (have_abase) d->na.store(aw, std::memory_order_release);
  };
  auto drain_video = [&]() {
    while (avcodec_receive_frame(vc, fr) == 0) {
      auto t = std::chrono::steady_clock::now();
      if (v0 == AV_NOPTS_VALUE) v0 = fr->best_effort_timestamp;
      if (n < cap && fr->width == W && fr->height == H) {
        sws = sws_getCachedContext(sws, fr->width, fr->height, AVPixelFormat(fr->format), W, H,
                                   AV_PIX_FMT_UYVY422, SWS_POINT, nullptr, nullptr, nullptr);
        uint8_t* dst[1] = {d->video.data() + size_t(n) * FRAME_BYTES};
        int ls[1] = {ROW};
        sws_scale(sws, fr->data, fr->linesize, 0, H, dst, ls);
        n++;
        d->n.store(n, std::memory_order_release);
        index_.tail_ready(s.first, n);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        std::lock_guard<std::mutex> lk(mu_);
        st_.frames++;
        st_.frame_ms = st_.frame_ms ? st_.frame_ms * 0.95 + ms * 0.05 : ms;
      }
      av_frame_unref(fr);
      publish_audio();
    }
  };
  auto drain_audio = [&]() {
    while (ac && avcodec_receive_frame(ac, fr) == 0) {
      if (a0 == AV_NOPTS_VALUE) a0 = fr->best_effort_timestamp;
      append_audio(*d, fr, aw, false);
      av_frame_unref(fr);
      publish_audio();
    }
  };

  if (avformat_open_input(&fc, nullptr, av_find_input_format("mpegts"), nullptr) == 0) {
    // no avformat_find_stream_info: it would wait for megabytes. The PMT gives the codecs.
    while (run_ && av_read_frame(fc, pkt) >= 0) {
      AVStream* st = fc->streams[pkt->stream_index];
      auto type = st->codecpar->codec_type;
      if (type == AVMEDIA_TYPE_VIDEO && (vi < 0 || vi == pkt->stream_index)) {
        if (!vc) { vi = pkt->stream_index; vc = open_decoder(st, 4, true); }
        if (vc && avcodec_send_packet(vc, pkt) == 0) drain_video();
      } else if (type == AVMEDIA_TYPE_AUDIO && (ai < 0 || ai == pkt->stream_index)) {
        if (!ac) { ai = pkt->stream_index; ac = open_decoder(st, 1, false); }
        if (ac && avcodec_send_packet(ac, pkt) == 0) drain_audio();
      }
      av_packet_unref(pkt);
    }
    if (vc) { avcodec_send_packet(vc, nullptr); drain_video(); }
    if (ac) { avcodec_send_packet(ac, nullptr); drain_audio(); }
  } else {
    fc = nullptr;   // freed by avformat_open_input on failure
  }
  closed_ok = src.closed && !src.abandoned;

  sws_freeContext(sws);
  av_frame_free(&fr);
  av_packet_free(&pkt);
  avcodec_free_context(&vc);
  avcodec_free_context(&ac);
  if (fc) avformat_close_input(&fc);
  av_freep(&io->buffer);
  avio_context_free(&io);
  ::close(src.fd);

  if (n == 0 || src.abandoned) {   // nothing usable / recorder gone: leave it to the normal path
    cache_.drop(s.first);
    index_.clear_tail(s.first);
    if (src.abandoned) logf("tail: %s stopped growing (recorder stopped?)", s.path.c_str());
    return n;
  }
  std::lock_guard<std::mutex> lk(mu_);
  checks_.push_back({s.first, n, s.path, now_s()});
  return n;
}

// a finished segment against its csv line: same position and frame count, or drop the tail's copy
void Tail::verify() {
  std::vector<Check> todo;
  {
    std::lock_guard<std::mutex> lk(mu_);
    todo.swap(checks_);
  }
  std::vector<Check> keep;
  for (auto& c : todo) {
    Seg s;
    bool found = index_.find(c.first, s);
    if (found && !s.growing && s.path == c.path) {
      if (s.first != c.first || s.n != c.n) {
        cache_.drop(c.first);
        logf("tail: %s decoded %d frames at %lld, index says %d at %lld: dropped (normal decode)", c.path.c_str(),
             c.n, (long long)c.first, s.n, (long long)s.first);
        std::lock_guard<std::mutex> lk(mu_);
        st_.mismatches++;
      }
      continue;
    }
    if (now_s() - c.t > 5.0) {   // its csv line never came at this position
      cache_.drop(c.first);
      index_.clear_tail(c.first);
      logf("tail: %s not confirmed by the index: dropped", c.path.c_str());
      std::lock_guard<std::mutex> lk(mu_);
      st_.mismatches++;
      continue;
    }
    keep.push_back(c);
  }
  std::lock_guard<std::mutex> lk(mu_);
  checks_.insert(checks_.end(), keep.begin(), keep.end());
}

}  // namespace tmp
