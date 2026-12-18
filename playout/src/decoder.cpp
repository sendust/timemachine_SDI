#include "decoder.h"

#include <algorithm>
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

namespace {
// Opens a closed segment without the format probe: avformat_find_stream_info / the default 5 MB
// probesize read ~a dozen intra frames before the first packet came out. The PMT gives the codecs.
AVFormatContext* open_ts(const std::string& path) {
  AVFormatContext* fc = avformat_alloc_context();
  fc->probesize = 32768;
  fc->max_analyze_duration = 0;
  if (avformat_open_input(&fc, path.c_str(), av_find_input_format("mpegts"), nullptr) < 0) return nullptr;
  return fc;
}
}  // namespace

bool decode_segment(const Seg& s, int off, Decoded& d, std::string& err, double& first_ms) {
  thread_local SwsContext* sws = nullptr;
  auto t0 = std::chrono::steady_clock::now();
  first_ms = -1;
  Ctx x;
  x.fc = open_ts(s.path);
  if (!x.fc) { err = "open failed"; return false; }
  int vi = -1, ai = -1;
  int64_t v0 = AV_NOPTS_VALUE, a0 = AV_NOPTS_VALUE, aw = 0;
  bool have_abase = false;
  int wi = off;          // next video slot to fill (pass 1: off.., pass 2: 0..off)
  int stop = s.n;        // pass 1 fills up to the end, pass 2 up to off
  auto publish_audio = [&]() {
    if (!have_abase && vi >= 0 && ai >= 0 && v0 != AV_NOPTS_VALUE && a0 != AV_NOPTS_VALUE) {
      AVRational vtb = x.fc->streams[vi]->time_base, atb = x.fc->streams[ai]->time_base;
      double dt = double(wrap_diff(av_rescale_q(a0, atb, vtb), v0)) * av_q2d(vtb);
      d.abase.store(sample_of_idx(s.first) + llround(dt * 48000.0));
      have_abase = true;
    }
    if (have_abase) d.na.store(aw, std::memory_order_release);
  };
  bool pass1 = true;
  auto drain_video = [&]() {
    while (avcodec_receive_frame(x.vc, x.fr) == 0) {
      if (wi < stop && x.fr->width == W && x.fr->height == H) {
        sws = sws_getCachedContext(sws, x.fr->width, x.fr->height, AVPixelFormat(x.fr->format), W, H,
                                   AV_PIX_FMT_UYVY422, SWS_POINT, nullptr, nullptr, nullptr);
        uint8_t* dst[1] = {d.video.data() + size_t(wi) * FRAME_BYTES};
        int ls[1] = {ROW};
        sws_scale(sws, x.fr->data, x.fr->linesize, 0, H, dst, ls);
        wi++;
        if (pass1) {
          d.n.store(wi, std::memory_order_release);
          if (first_ms < 0)
            first_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }
      }
      av_frame_unref(x.fr);
    }
  };
  auto drain_audio = [&]() {
    while (x.ac && avcodec_receive_frame(x.ac, x.fr) == 0) {
      if (a0 == AV_NOPTS_VALUE) a0 = x.fr->best_effort_timestamp;
      append_audio(d, x.fr, aw, false);
      av_frame_unref(x.fr);
      publish_audio();
    }
  };
  // pass 1: every audio packet; video packets from frame `off` on (intra only: each packet is a whole
  // picture in display order, the ones before `off` are skipped undecoded)
  int vp = 0;   // video packet number = frame number in the segment
  while (av_read_frame(x.fc, x.pkt) >= 0) {
    AVStream* st = x.fc->streams[x.pkt->stream_index];
    auto type = st->codecpar->codec_type;
    if (type == AVMEDIA_TYPE_VIDEO && (vi < 0 || vi == x.pkt->stream_index)) {
      if (vi < 0) {
        vi = x.pkt->stream_index;
        x.vc = open_decoder(st, 4, true);   // slice threads: a picture comes out as soon as it is sent
        if (!x.vc) { err = "video decoder"; return false; }
      }
      if (v0 == AV_NOPTS_VALUE) { v0 = x.pkt->pts != AV_NOPTS_VALUE ? x.pkt->pts : x.pkt->dts; publish_audio(); }
      if (vp++ >= off && avcodec_send_packet(x.vc, x.pkt) == 0) drain_video();
    } else if (type == AVMEDIA_TYPE_AUDIO && (ai < 0 || ai == x.pkt->stream_index)) {
      if (ai < 0) { ai = x.pkt->stream_index; x.ac = open_decoder(st, 1, false); }
      if (x.ac && avcodec_send_packet(x.ac, x.pkt) == 0) drain_audio();
    }
    av_packet_unref(x.pkt);
  }
  if (!x.vc) { err = "no video"; return false; }
  avcodec_send_packet(x.vc, nullptr);
  drain_video();
  if (x.ac) { avcodec_send_packet(x.ac, nullptr); drain_audio(); }
  publish_audio();
  int got = wi - off;
  if (got <= 0 && off == 0) { err = "no frames decoded"; return false; }
  if (wi < s.n) {   // keep the frame grid: repeat the last good picture
    const uint8_t* last = d.frame(got > 0 ? wi - 1 : off);   // (nothing at all from off: see pass 2)
    for (int i = wi; i < s.n; i++)
      if (got > 0) memcpy(d.video.data() + size_t(i) * FRAME_BYTES, last, FRAME_BYTES);
    if (got > 0) {
      err = "short segment " + std::to_string(wi) + "/" + std::to_string(s.n);
      d.n.store(s.n, std::memory_order_release);
    }
  }

  // pass 2: the frames before `off` (a seek into the middle of the segment)
  if (off > 0) {
    pass1 = false;
    avcodec_flush_buffers(x.vc);
    avformat_close_input(&x.fc);
    x.fc = open_ts(s.path);
    if (!x.fc) { err = "reopen failed"; return got > 0; }
    wi = 0;
    stop = off;
    vp = 0;
    while (vp < off && av_read_frame(x.fc, x.pkt) >= 0) {
      if (x.pkt->stream_index == vi) {
        vp++;
        if (avcodec_send_packet(x.vc, x.pkt) == 0) drain_video();
      }
      av_packet_unref(x.pkt);
    }
    avcodec_send_packet(x.vc, nullptr);
    drain_video();
    if (got <= 0 && wi == 0) { err = "no frames decoded"; return false; }
    if (wi < off) {   // fill the gap from the nearest decoded picture
      for (int i = wi; i < off; i++)
        memcpy(d.video.data() + size_t(i) * FRAME_BYTES, d.frame(wi > 0 ? wi - 1 : off), FRAME_BYTES);
    }
    if (got <= 0) {   // nothing from off on: the head is all there is
      for (int i = off; i < s.n; i++)
        memcpy(d.video.data() + size_t(i) * FRAME_BYTES, d.frame(off - 1), FRAME_BYTES);
      d.n.store(s.n, std::memory_order_release);
    }
    d.lo.store(0, std::memory_order_release);
  }
  return true;
}

SegCache::SegCache(const SegIndex& idx, int workers) : index_(idx) {
  for (int i = 0; i < workers; i++) th_.emplace_back([this] { worker(false); });
  th_.emplace_back([this] { worker(true); });
}

SegCache::~SegCache() {
  { std::lock_guard<std::mutex> lk(mu_); run_ = false; }
  cv_.notify_all();
  for (auto& t : th_) t.join();
  std::lock_guard<std::mutex> lk(pool_->mu);
  for (auto* d : pool_->free) delete d;
  pool_->free.clear();
}

std::shared_ptr<Decoded> SegCache::make(int64_t first, int frames) {
  Decoded* d = nullptr;
  {
    std::lock_guard<std::mutex> lk(pool_->mu);
    if (!pool_->free.empty()) { d = pool_->free.back(); pool_->free.pop_back(); }
  }
  if (!d) d = new Decoded();
  d->first = first;
  d->total = 0;
  d->lo.store(0);
  d->n.store(0);
  d->abase.store(0);
  d->na.store(0);
  size_t vb = size_t(std::max(frames, 36)) * FRAME_BYTES, as = size_t(std::max(frames, 36)) * 1602 * CH;
  if (d->video.size() < vb) { decltype(d->video)().swap(d->video); d->video.resize(vb); }   // no copy of old data
  if (d->audio.size() < as) { decltype(d->audio)().swap(d->audio); d->audio.resize(as); }
  auto pool = pool_;
  return std::shared_ptr<Decoded>(d, [pool](Decoded* p) {
    std::lock_guard<std::mutex> lk(pool->mu);
    pool->free.push_back(p);
  });
}

void SegCache::shrink_pool() {
  for (;;) {
    Decoded* d = nullptr;
    {
      std::lock_guard<std::mutex> lk(pool_->mu);
      if (pool_->free.size() <= 12) return;
      d = pool_->free.back();
      pool_->free.pop_back();
    }
    delete d;   // here, on a decode worker: slow, but nothing waits for it
  }
}

void SegCache::put(std::shared_ptr<const Decoded> d) {
  std::lock_guard<std::mutex> lk(mu_);
  done_[d->first] = std::move(d);
}

void SegCache::drop(int64_t first) {
  std::lock_guard<std::mutex> lk(mu_);
  done_.erase(first);
}

void SegCache::request(int64_t k, Prio p) {
  Seg s;
  if (!index_.find(k, s) || s.growing) return;   // a growing file is the tail reader's
  std::lock_guard<std::mutex> lk(mu_);
  if (done_.count(s.first) || pending_.count(s.first)) return;
  auto f = failed_.find(s.first);   // broken file: retry at most every 3 s, never in a tight loop
  if (f != failed_.end() && now_s() - f->second < 3.0) return;
  pending_.insert(s.first);
  // scrubbing asks for many segments quickly: only the latest few are worth decoding
  auto& q = p == AHEAD ? ahead_ : urgent_;
  while (q.size() >= 3) { pending_.erase(q.front().s.first); q.pop_front(); }
  int off = p == SEEK ? int(std::clamp<int64_t>(k - s.first, 0, std::max(0, s.n - 1))) : 0;
  q.push_back({s, off});
  cv_.notify_all();
}

std::shared_ptr<const Decoded> SegCache::get(int64_t k, bool req) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = done_.upper_bound(k);
    if (it != done_.begin()) {
      --it;
      if (it->second->has(k)) return it->second;
      if (k < it->first + std::max(it->second->total, it->second->n.load())) return nullptr;   // decoding
    }
  }
  if (req) request(k, SEEK);
  return nullptr;
}

void SegCache::trim(int64_t lo, int64_t hi) {
  std::lock_guard<std::mutex> lk(mu_);
  for (auto it = done_.begin(); it != done_.end();)
    if (it->first < keep_from_.load() && (it->first + it->second->n <= lo || it->first >= hi)) it = done_.erase(it);
    else ++it;
}

std::string SegCache::describe(int64_t k) const {
  std::lock_guard<std::mutex> lk(mu_);
  char b[160];
  auto it = done_.upper_bound(k);
  if (it == done_.begin()) return "not cached";
  --it;
  const auto& d = *it->second;
  snprintf(b, sizeof b, "cached seg %lld: frame %lld, valid [%d,%d) of %d%s", (long long)it->first,
           (long long)(k - it->first), d.lo.load(), d.n.load(), d.total,
           pending_.count(it->first) ? ", decoding" : "");
  return b;
}

size_t SegCache::size() const {
  std::lock_guard<std::mutex> lk(mu_);
  return done_.size();
}

void SegCache::worker(bool urgent_only) {
  for (;;) {
    shrink_pool();
    Seg s;
    int off = 0;
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait(lk, [&] { return !run_ || !urgent_.empty() || (!urgent_only && !ahead_.empty()); });
      if (!run_) return;
      auto& q = !urgent_.empty() ? urgent_ : ahead_;
      s = q.front().s;
      off = q.front().off;
      q.pop_front();
    }
    // visible in the cache from the start: the producer takes each frame as it comes out
    auto ta = std::chrono::steady_clock::now();
    auto d = make(s.first, s.n + 6);   // fixed size: never reallocated under a reader
    d->total = s.n;
    d->lo.store(off);
    d->n.store(off);
    { std::lock_guard<std::mutex> lk(mu_); done_[s.first] = d; }
    auto t = std::chrono::steady_clock::now();
    std::string err;
    double first_ms = -1;
    bool ok = decode_segment(s, off, *d, err, first_ms);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    if (!err.empty()) logf("decode %s: %s", s.path.c_str(), err.c_str());
    std::lock_guard<std::mutex> lk(mu_);
    pending_.erase(s.first);
    last_ms_ = ms;
    if (first_ms >= 0 && off > 0) {
      last_first_ms_ = first_ms + std::chrono::duration<double, std::milli>(t - ta).count();   // + buffer setup
    }
    if (ok) failed_.erase(s.first);
    else {
      auto it = done_.find(s.first);
      if (it != done_.end() && it->second == d) done_.erase(it);
      failed_[s.first] = now_s();
    }
    if (failed_.size() > 256) failed_.clear();
  }
}

}  // namespace tmp
