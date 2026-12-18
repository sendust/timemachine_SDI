#include "decoder.h"

#include <chrono>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace tmp {

namespace {

struct Ctx {   // RAII for one decode run
  AVFormatContext* fc = nullptr;
  AVCodecContext* vc = nullptr;
  AVCodecContext* ac = nullptr;
  AVPacket* pkt = av_packet_alloc();
  AVFrame* fr = av_frame_alloc();
  ~Ctx() {
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&vc);
    avcodec_free_context(&ac);
    avformat_close_input(&fc);
  }
};

AVCodecContext* open_dec(AVStream* st, int threads) { return open_decoder(st, threads, false); }
int64_t wrap_diff(int64_t a, int64_t b) { return pts_diff(a, b); }

}  // namespace

AVCodecContext* open_decoder(AVStream* st, int threads, bool slice_threads) {
  const AVCodec* c = avcodec_find_decoder(st->codecpar->codec_id);
  if (!c) return nullptr;
  AVCodecContext* cc = avcodec_alloc_context3(c);
  avcodec_parameters_to_context(cc, st->codecpar);
  cc->pkt_timebase = st->time_base;
  cc->thread_count = threads;
  if (slice_threads) cc->thread_type = FF_THREAD_SLICE;   // no frame-thread output delay
  if (avcodec_open2(cc, c, nullptr) < 0) { avcodec_free_context(&cc); return nullptr; }
  return cc;
}

int64_t pts_diff(int64_t a, int64_t b) {   // a - b for 33-bit pts
  int64_t d = (a - b) % WRAP33;
  if (d > WRAP33 / 2) d -= WRAP33;
  if (d < -WRAP33 / 2) d += WRAP33;
  return d;
}

// writes at sample `written` (not published: the caller stores d.na); grow=false: fixed buffer
void append_audio(Decoded& d, const AVFrame* f, int64_t& written, bool grow) {
  int nch = f->ch_layout.nb_channels, ns = f->nb_samples;
  size_t at = size_t(written) * CH;
  if (at + size_t(ns) * CH > d.audio.size()) {
    if (grow) d.audio.resize(at + size_t(ns) * CH, 0);
    else ns = int((d.audio.size() - at) / CH);   // full: drop the rest (never reallocate under a reader)
  }
  if (ns <= 0) return;
  written += ns;
  int32_t* out = d.audio.data() + at;
  auto fmt = AVSampleFormat(f->format);
  bool planar = av_sample_fmt_is_planar(fmt);
  auto packed = av_get_packed_sample_fmt(fmt);
  for (int i = 0; i < ns; i++)
    for (int c = 0; c < CH && c < nch; c++) {
      int32_t v = 0;
      if (packed == AV_SAMPLE_FMT_S32)
        v = planar ? reinterpret_cast<const int32_t*>(f->extended_data[c])[i]
                   : reinterpret_cast<const int32_t*>(f->extended_data[0])[i * nch + c];
      else if (packed == AV_SAMPLE_FMT_S16)
        v = int32_t(planar ? reinterpret_cast<const int16_t*>(f->extended_data[c])[i]
                           : reinterpret_cast<const int16_t*>(f->extended_data[0])[i * nch + c]) << 16;
      out[size_t(i) * CH + c] = v;
    }
}

std::shared_ptr<Decoded> decode_segment(const Seg& s, std::string& err) {
  thread_local SwsContext* sws = nullptr;
  Ctx x;
  if (avformat_open_input(&x.fc, s.path.c_str(), nullptr, nullptr) < 0) { err = "open failed"; return nullptr; }
  x.fc->probesize = 2 << 20;
  if (avformat_find_stream_info(x.fc, nullptr) < 0) { err = "no stream info"; return nullptr; }
  int vi = av_find_best_stream(x.fc, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  int ai = av_find_best_stream(x.fc, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (vi < 0) { err = "no video"; return nullptr; }
  x.vc = open_dec(x.fc->streams[vi], 4);
  if (!x.vc) { err = "video decoder"; return nullptr; }
  if (ai >= 0) x.ac = open_dec(x.fc->streams[ai], 1);

  auto d = std::make_shared<Decoded>();
  int64_t aw = 0;
  d->first = s.first;
  d->video.resize(size_t(s.n) * FRAME_BYTES);
  int64_t v0 = AV_NOPTS_VALUE, a0 = AV_NOPTS_VALUE;
  AVRational vtb = x.fc->streams[vi]->time_base;
  AVRational atb = ai >= 0 ? x.fc->streams[ai]->time_base : AVRational{1, 48000};

  auto drain_video = [&]() {
    while (avcodec_receive_frame(x.vc, x.fr) == 0) {
      if (v0 == AV_NOPTS_VALUE) v0 = x.fr->best_effort_timestamp;
      if (d->n < s.n) {
        sws = sws_getCachedContext(sws, x.fr->width, x.fr->height, AVPixelFormat(x.fr->format), W, H,
                                   AV_PIX_FMT_UYVY422, SWS_POINT, nullptr, nullptr, nullptr);
        uint8_t* dst[1] = {d->video.data() + size_t(d->n) * FRAME_BYTES};
        int ls[1] = {ROW};
        if (x.fr->width == W && x.fr->height == H)
          sws_scale(sws, x.fr->data, x.fr->linesize, 0, H, dst, ls);
        d->n++;
      }
      av_frame_unref(x.fr);
    }
  };
  auto drain_audio = [&]() {
    while (x.ac && avcodec_receive_frame(x.ac, x.fr) == 0) {
      if (a0 == AV_NOPTS_VALUE) a0 = x.fr->best_effort_timestamp;
      append_audio(*d, x.fr, aw, true);
      av_frame_unref(x.fr);
    }
  };

  while (av_read_frame(x.fc, x.pkt) >= 0) {
    if (x.pkt->stream_index == vi) { avcodec_send_packet(x.vc, x.pkt); drain_video(); }
    else if (x.pkt->stream_index == ai && x.ac) { avcodec_send_packet(x.ac, x.pkt); drain_audio(); }
    av_packet_unref(x.pkt);
  }
  avcodec_send_packet(x.vc, nullptr);
  drain_video();
  if (x.ac) { avcodec_send_packet(x.ac, nullptr); drain_audio(); }

  if (d->n == 0) { err = "no frames decoded"; return nullptr; }
  if (d->n < s.n) {   // keep the frame grid: repeat the last good picture
    for (int i = d->n; i < s.n; i++)
      memcpy(d->video.data() + size_t(i) * FRAME_BYTES, d->frame(d->n - 1), FRAME_BYTES);
    err = "short segment " + std::to_string(d->n) + "/" + std::to_string(s.n);
    d->n = s.n;
  }
  // audio position: first sample sits (a0 - v0) after frame `first`
  d->na = aw;
  if (a0 != AV_NOPTS_VALUE && v0 != AV_NOPTS_VALUE) {
    int64_t a_in_v = av_rescale_q(a0, atb, vtb);
    double dt = double(wrap_diff(a_in_v, v0)) * av_q2d(vtb);
    d->abase = sample_of_idx(s.first) + llround(dt * 48000.0);
  } else {
    d->abase = sample_of_idx(s.first);
    d->na = 0;
  }
  return d;
}

SegCache::SegCache(const SegIndex& idx, int workers) : index_(idx) {
  for (int i = 0; i < workers; i++) th_.emplace_back([this] { worker(); });
}

SegCache::~SegCache() {
  { std::lock_guard<std::mutex> lk(mu_); run_ = false; }
  cv_.notify_all();
  for (auto& t : th_) t.join();
}

void SegCache::put(std::shared_ptr<const Decoded> d) {
  std::lock_guard<std::mutex> lk(mu_);
  done_[d->first] = std::move(d);
}

void SegCache::drop(int64_t first) {
  std::lock_guard<std::mutex> lk(mu_);
  done_.erase(first);
}

void SegCache::request(int64_t k) {
  Seg s;
  if (!index_.find(k, s) || s.growing) return;   // a growing file is the tail reader's
  std::lock_guard<std::mutex> lk(mu_);
  if (done_.count(s.first) || pending_.count(s.first)) return;
  auto f = failed_.find(s.first);   // broken file: retry at most every 3 s, never in a tight loop
  if (f != failed_.end() && now_s() - f->second < 3.0) return;
  pending_.insert(s.first);
  // scrubbing asks for many segments quickly: only the latest few are worth decoding
  while (queue_.size() >= 3) { pending_.erase(queue_.front().first); queue_.pop_front(); }
  queue_.push_back(s);
  cv_.notify_one();
}

std::shared_ptr<const Decoded> SegCache::get(int64_t k, bool req) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = done_.upper_bound(k);
    if (it != done_.begin()) {
      --it;
      if (k < it->first + it->second->n) return it->second;
    }
  }
  if (req) request(k);
  return nullptr;
}

void SegCache::trim(int64_t lo, int64_t hi) {
  std::lock_guard<std::mutex> lk(mu_);
  for (auto it = done_.begin(); it != done_.end();)
    if (it->first + it->second->n <= lo || it->first >= hi) it = done_.erase(it);
    else ++it;
}

size_t SegCache::size() const {
  std::lock_guard<std::mutex> lk(mu_);
  return done_.size();
}

void SegCache::worker() {
  for (;;) {
    Seg s;
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait(lk, [this] { return !run_ || !queue_.empty(); });
      if (!run_) return;
      s = queue_.front();
      queue_.pop_front();
    }
    auto t = std::chrono::steady_clock::now();
    std::string err;
    auto d = decode_segment(s, err);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    if (!err.empty()) logf("decode %s: %s", s.path.c_str(), err.c_str());
    std::lock_guard<std::mutex> lk(mu_);
    pending_.erase(s.first);
    last_ms_ = ms;
    if (d) { done_[s.first] = std::move(d); failed_.erase(s.first); }
    else failed_[s.first] = now_s();
    if (failed_.size() > 256) failed_.clear();
  }
}

}  // namespace tmp
