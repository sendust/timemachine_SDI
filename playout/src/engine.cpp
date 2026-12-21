#include "engine.h"

#include <unistd.h>

#include <cstring>
#include <fstream>
#include <iomanip>
#include <unordered_map>

namespace tmp {

namespace {
std::unordered_map<const void*, void*> g_frame_map;   // IDeckLinkVideoFrame* -> PFrame* (immutable after open)
constexpr int FADE = 240;                              // 5 ms fade-in after an audio discontinuity
}

Engine::Engine(Config c) : cfg_(std::move(c)), index_(cfg_.root), cache_(index_, cfg_.decoders) {}

Engine::~Engine() { close(); }

// ---------------------------------------------------------------------------------------------
// open / close
// ---------------------------------------------------------------------------------------------
bool Engine::open() {
  index_.start();
  for (int i = 0; i < 40 && index_.stats().segments == 0; i++) usleep(100000);   // first scan
  tail_.start();

  IDeckLinkIterator* itr = CreateDeckLinkIteratorInstance();
  if (!itr) { logf("DeckLink driver not found"); return false; }
  IDeckLink* dl = nullptr;
  while (itr->Next(&dl) == S_OK) {
    const char* name = nullptr;
    if (dl->GetDisplayName(&name) == S_OK && name) {
      bool match = cfg_.device == name;
      free(const_cast<char*>(name));
      if (match) { card_ = dl; break; }
    }
    dl->Release();
  }
  itr->Release();
  if (!card_) { logf("DeckLink device '%s' not found", cfg_.device.c_str()); return false; }
  if (card_->QueryInterface(IID_IDeckLinkOutput, (void**)&out_) != S_OK) { logf("no output interface"); return false; }
  if (out_->EnableVideoOutput(bmdModeHD1080i5994, bmdVideoOutputFlagDefault) != S_OK) {
    logf("EnableVideoOutput failed (device busy or wrong direction?)");
    return false;
  }
  if (out_->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType32bitInteger, CH,
                              bmdAudioOutputStreamTimestamped) != S_OK) {
    logf("EnableAudioOutput failed");
    return false;
  }
  // frame pool
  int n = cfg_.preroll + cfg_.lead + 10;
  pool_.resize(n);
  for (auto& p : pool_) {
    if (out_->CreateVideoFrame(W, H, ROW, bmdFormat8BitYUV, bmdFrameFlagDefault, &p.f) != S_OK) {
      logf("CreateVideoFrame failed");
      return false;
    }
    p.f->GetBytes((void**)&p.bytes);
    g_frame_map[static_cast<IDeckLinkVideoFrame*>(p.f)] = &p;
    free_.push_back(&p);
  }
  out_->CreateVideoFrame(W, H, ROW, bmdFormat8BitYUV, bmdFrameFlagDefault, &black_.f);
  black_.f->GetBytes((void**)&black_.bytes);
  for (size_t i = 0; i < FRAME_BYTES; i += 4) {
    black_.bytes[i] = 0x80; black_.bytes[i + 1] = 0x10; black_.bytes[i + 2] = 0x80; black_.bytes[i + 3] = 0x10;
  }
  g_frame_map[static_cast<IDeckLinkVideoFrame*>(black_.f)] = &black_;
  silence_.assign(size_t(1602) * CH, 0);
  out_->SetScheduledFrameCompletionCallback(this);

  // clock map before playback: out frame o airs ~ (o + preroll) frames from now
  {
    std::lock_guard<std::mutex> lk(cmu_);
    clk_now_ = now_s();
    clk_o_ = 0;
  }
  restore_state();

  // preroll black, then start. From here on every completion schedules one new frame.
  {
    std::lock_guard<std::mutex> lk(qmu_);
    last_ = &black_;
    out_->BeginAudioPreroll();
    for (int64_t o = 0; o < cfg_.preroll; o++) schedule_frame(&black_, o, silence_.data());
    next_sched_ = cfg_.preroll;
    out_->EndAudioPreroll();
  }
  next_prep_ = cfg_.preroll;
  run_ = true;
  prod_ = std::thread([this] { producer(); });
  if (!cfg_.preview_shm.empty() && pgm_.open(cfg_.preview_shm)) pv_th_ = std::thread([this] { preview_loop(); });
  if (out_->StartScheduledPlayback(0, FR_NUM, 1.0) != S_OK) { logf("StartScheduledPlayback failed"); return false; }
  logf("output started on '%s' (1080i59.94, 8ch), preroll %d, lead %d", cfg_.device.c_str(), cfg_.preroll, cfg_.lead);
  return true;
}

void Engine::close() {
  if (!run_.exchange(false)) return;
  qcv_.notify_all();
  pv_cv_.notify_all();
  if (prod_.joinable()) prod_.join();
  if (pv_th_.joinable()) pv_th_.join();
  tail_.stop();
  if (out_) {
    BMDTimeValue t;
    out_->StopScheduledPlayback(0, &t, FR_NUM);
    out_->SetScheduledFrameCompletionCallback(nullptr);
    out_->DisableAudioOutput();
    out_->DisableVideoOutput();
  }
  for (auto& p : pool_) if (p.f) p.f->Release();
  if (black_.f) black_.f->Release();
  if (out_) out_->Release();
  if (card_) card_->Release();
  out_ = nullptr;
  card_ = nullptr;
  index_.stop();
  logf("output stopped");
}

// ---------------------------------------------------------------------------------------------
// DeckLink side (callback thread). Keep short: no I/O, no waiting on the producer.
// ---------------------------------------------------------------------------------------------
void Engine::schedule_frame(PFrame* pf, int64_t o, const int32_t* audio) {
  if (out_->ScheduleVideoFrame(pf->f, o * FR_DEN, FR_DEN, FR_NUM) != S_OK) {
    last_error_ = "ScheduleVideoFrame failed";
    if (pf != &black_) unref(pf);
    return;
  }
  uint32_t written = 0;
  out_->ScheduleAudioSamples(const_cast<int32_t*>(audio), samples_in_frame(o), sample_of_idx(o), 48000, &written);
}

void Engine::unref(PFrame* pf) {
  if (!pf || pf == &black_) return;
  if (--pf->refs == 0) free_.push_back(pf);
}

Engine::PFrame* Engine::take_free() {
  std::lock_guard<std::mutex> lk(qmu_);
  if (free_.empty()) return nullptr;
  PFrame* p = free_.back();
  free_.pop_back();
  p->refs = 1;
  return p;
}

void Engine::schedule_one() {
  int64_t o = next_sched_++;
  while (!queue_.empty() && queue_.front().o < o) {   // stale (producer was late)
    unref(queue_.front().pf);
    queue_.pop_front();
  }
  PFrame* pf;
  const int32_t* audio = silence_.data();
  Item item;
  uint32_t pvflags = 0;
  bool have = !queue_.empty() && queue_.front().o == o;
  if (have) {
    item = std::move(queue_.front());
    queue_.pop_front();
    if (item.pf) {
      pf = item.pf;                                   // item's reference goes to the card
      if (pf != &black_) pf->refs++;                  // ... and one more for last_
      unref(last_);
      last_ = pf;
    } else {
      pf = last_;                                     // hold
      if (pf != &black_) pf->refs++;
      pvflags |= 1;
    }
    if (item.paused) pvflags |= 2;
    if (!item.audio.empty()) audio = item.audio.data();
  } else {
    underruns_++;
    logf("underrun at out %lld: queue %zu, front %lld", (long long)o, queue_.size(),
         queue_.empty() ? -1LL : (long long)queue_.front().o);
    pf = last_;
    if (pf != &black_) pf->refs++;
    pvflags |= 1;
  }
  // audio buffer is copied by ScheduleAudioSamples, so item may die after this call
  schedule_frame(pf, o, audio);
  if (pv_th_.joinable()) {   // preview tap: never waits, drops the oldest when the writer is behind
    if (pv_q_.size() >= PV_Q) { unref(pv_q_.front().pf); pv_q_.pop_front(); }
    PvJob j;
    j.pf = pf;
    if (pf != &black_) pf->refs++;
    j.o = o;
    j.src = have ? item.src : -1;
    j.flags = pvflags;
    j.audio = std::move(item.audio);   // empty = silence
    pv_q_.push_back(std::move(j));
    pv_cv_.notify_one();
  }
}

void Engine::preview_loop() {
  for (;;) {
    PvJob j;
    {
      std::unique_lock<std::mutex> lk(qmu_);
      pv_cv_.wait_for(lk, std::chrono::milliseconds(200), [this] { return !pv_q_.empty() || !run_; });
      if (!run_) {
        for (auto& q : pv_q_) unref(q.pf);
        pv_q_.clear();
        return;
      }
      if (pv_q_.empty()) continue;
      j = std::move(pv_q_.front());
      pv_q_.pop_front();
    }
    int n = samples_in_frame(j.o);
    pgm_.write(j.pf ? j.pf->bytes : nullptr, j.audio.empty() ? nullptr : j.audio.data(), n, j.o, j.src, j.flags);
    std::lock_guard<std::mutex> lk(qmu_);
    unref(j.pf);
  }
}

HRESULT Engine::ScheduledFrameCompleted(IDeckLinkVideoFrame* f, BMDOutputFrameCompletionResult r) {
  if (r == bmdOutputFrameDisplayedLate) late_++;
  else if (r == bmdOutputFrameDropped) dropped_++;
  std::lock_guard<std::mutex> lk(qmu_);
  auto it = g_frame_map.find(f);
  if (it != g_frame_map.end()) unref(static_cast<PFrame*>(it->second));
  if (run_) schedule_one();
  qcv_.notify_one();
  return S_OK;
}

HRESULT Engine::ScheduledPlaybackHasStopped() {
  logf("scheduled playback stopped");
  return S_OK;
}

// ---------------------------------------------------------------------------------------------
// clock helpers
// ---------------------------------------------------------------------------------------------
double Engine::t_of_out(int64_t o) {
  std::lock_guard<std::mutex> lk(cmu_);
  return clk_now_ + (double(o) - clk_o_) / FPS;
}

double Engine::delay_frames_at(int64_t o, int64_t src) { return index_.live_idx(t_of_out(o)) - double(src); }

Anchor Engine::anchor_for(int64_t o) {
  for (auto it = anchors_.rbegin(); it != anchors_.rend(); ++it)
    if (it->o <= o) return *it;
  return anchors_.empty() ? Anchor{} : anchors_.front();
}

// ---------------------------------------------------------------------------------------------
// commands
// ---------------------------------------------------------------------------------------------
std::string Engine::command(const std::string& verb, const std::string& arg, const std::string& arg2) {
  if (verb == "play_at") {
    double t = 0;
    try { t = std::stod(arg); } catch (...) { return "bad argument"; }
    double now = now_s();
    if (t < now + 1.0) return "time is past (or less than 1 s ahead)";
    if (t > now + 86400) return "more than 24 h ahead";
    int64_t src;
    {
      std::lock_guard<std::mutex> lk(amu_);
      if (pending_.active) return "a command is still pending";
      const Anchor& a = anchors_.back();
      if (a.rate != 0) return "not paused";
      src = a.src;
      arm_at_ = t;
    }
    arm_prefetch_ = 0;
    logf("armed: play at %.3f (in %.1f s), paused src %lld", t, t - now, (long long)src);
    save_state();
    return "";
  }
  if (verb == "cancel_at") {
    double t;
    {
      std::lock_guard<std::mutex> lk(amu_);
      t = arm_at_;
      arm_at_ = 0;
    }
    if (t == 0) return "not armed";
    logf("armed play at %.3f cancelled", t);
    save_state();
    return "";
  }
  static const char* verbs[] = {"delay", "live", "pause", "play", "toggle", "seek", "seek_idx", "step", "rel"};
  bool ok = false;
  for (auto v : verbs) ok |= verb == v;
  if (!ok) return "unknown command";
  Pending p;
  p.active = true;
  p.verb = verb;
  if (arg2 == "play") p.rate_after = 1;
  else if (arg2 == "pause") p.rate_after = 0;
  else if (!arg2.empty()) return "bad argument";
  p.since = now_s();
  try {
    if (verb == "seek_idx") p.target = std::stoll(arg);
    else if (verb == "delay" || verb == "seek" || verb == "step" || verb == "rel") p.value = std::stod(arg);
  } catch (...) {
    return "bad argument";
  }
  if (verb == "delay" && (p.value < cfg_.min_delay - 1e-6 || p.value > cfg_.max_delay))
    return "delay out of range";
  double armed;
  {
    std::lock_guard<std::mutex> lk(amu_);
    pending_ = p;   // a newer command replaces one still waiting
    armed = arm_at_;
    arm_at_ = 0;    // any transport command takes the playhead out of the scheduled start
  }
  if (armed) logf("armed play at %.3f cancelled by '%s'", armed, verb.c_str());
  return "";
}

int64_t Engine::target_of(const Pending& p, int64_t o, const Anchor& cur, int& rate, double& lock) {
  double live = index_.live_idx(t_of_out(o));
  IndexStats st = index_.stats();
  int64_t cur_src = cur.src_at(o);
  int64_t src = cur_src;
  rate = cur.rate;
  const std::string& v = p.verb;
  if (v == "delay") { src = llround(live - p.value * FPS); rate = 1; }
  else if (v == "live") { src = llround(live - cfg_.min_delay * FPS); rate = 1; }
  else if (v == "pause") rate = 0;
  else if (v == "play") rate = 1;
  else if (v == "toggle") rate = cur.rate ? 0 : 1;
  else if (v == "seek") src = idx_of_time(p.value) + llround(st.live_offset);
  else if (v == "seek_idx") src = p.target;
  else if (v == "step") { src = cur_src + int64_t(p.value); rate = 0; }
  else if (v == "rel") src = cur_src + llround(p.value * FPS);
  if (p.rate_after >= 0 && (v == "seek" || v == "seek_idx" || v == "rel")) rate = p.rate_after;
  int64_t hi = std::min<int64_t>(llround(live - cfg_.min_delay * FPS), st.edge - 1);
  int64_t lo = std::max<int64_t>(st.oldest, llround(live - cfg_.max_delay * FPS));
  if (src > hi) src = hi;
  if (src < lo) src = lo;
  lock = live - double(src);
  return src;
}

// src = the frame wanted at out next_sched_+1 (what callers computed). next_sched_ itself is left alone
// when its frame is already queued (it may be scheduled any moment). When it is NOT queued (a commit
// right after the card took a frame, before the producer refilled: bursts of seeks hit this), the new
// position starts AT next_sched_ instead: skipping it would leave that slot empty forever = underrun.
int64_t Engine::commit(int64_t src, int rate, double lock, const char* why, int64_t o_at) {
  std::lock_guard<std::mutex> lq(qmu_);
  int64_t o_eff = next_sched_ + 1;
  bool later = o_at > o_eff;   // scheduled: frames before o_at keep the old anchor
  if (later) {
    o_eff = o_at;
  } else {
    bool queued = false;
    for (auto& it : queue_)
      if (it.o == next_sched_) { queued = true; break; }
    if (!queued) {
      o_eff = next_sched_;
      src -= rate;
    }
  }
  while (!queue_.empty() && queue_.back().o >= o_eff) {
    unref(queue_.back().pf);
    queue_.pop_back();
  }
  {
    std::lock_guard<std::mutex> la(amu_);
    anchors_.push_back({o_eff, src, rate, lock});
    if (anchors_.size() > 16) anchors_.erase(anchors_.begin());
  }
  if (!later || next_prep_ > o_eff) next_prep_ = o_eff;   // later: the frames up to o_at may not be queued yet
  aud_valid_ = false;
  drift_ema_ = 0;
  drift_frames_ = 0;
  drift_logged_ = 0;
  logf("commit %s: out %lld src %lld rate %d delay %.3f s", why, (long long)o_eff, (long long)src, rate, lock / FPS);
  return o_eff;
}

// play_at: out frame o airs at t_of_out(o). Commit the paused position to PLAY at the frame nearest the
// target, ARM_COMMIT frames before it is handed to the card (the queued paused frames from there on are
// rebuilt as playing ones: all from the cache, the segment has been decoded while paused).
void Engine::arm_tick() {
  constexpr int64_t ARM_COMMIT = 15;   // ~0.5 s ahead
  double at;
  bool busy;
  { std::lock_guard<std::mutex> lk(amu_); at = arm_at_; busy = pending_.active; }
  if (at == 0 || busy) return;
  double now = now_s();
  int64_t o_next;
  { std::lock_guard<std::mutex> lk(qmu_); o_next = next_sched_ + 1; }
  double o_t;
  { std::lock_guard<std::mutex> lk(cmu_); o_t = clk_o_ + (at - clk_now_) * FPS; }
  int64_t o_T = llround(o_t);
  Anchor cur;
  { std::lock_guard<std::mutex> lk(amu_); cur = anchor_for(o_next); }
  int64_t src0 = cur.src_at(o_next);
  if (at - now < 5 && now - arm_prefetch_ > 1.0) {   // the frames after the paused one, and the next segment
    arm_prefetch_ = now;
    for (int64_t k : {src0, src0 + 6, src0 + 30, src0 + 60}) cache_.request(k, SegCache::NEXT);
  }
  if (o_T > o_next + ARM_COMMIT) return;
  int64_t o_at = std::max(o_T, o_next);
  Pending pp;
  pp.verb = "play";
  int rate;
  double lock;
  int64_t src = target_of(pp, o_at, cur, rate, lock);   // clamps to the delay limits
  int ready = 0;
  for (int i = 0; i < 6; i++) ready += cache_.get(src + i, false) != nullptr;
  {
    std::lock_guard<std::mutex> lk(amu_);
    if (arm_at_ != at || pending_.active) return;   // cancelled or replaced meanwhile
    arm_at_ = 0;
  }
  if (cur.rate != 0) logf("play_at: output was not paused (rate %d)", cur.rate);
  if (src != src0) logf("play_at: paused src %lld out of the delay limits, starts at %lld", (long long)src0, (long long)src);
  o_at = commit(src, 1, lock, "play_at", o_at);
  double air = t_of_out(o_at);
  {
    std::lock_guard<std::mutex> lk(amu_);
    fired_target_ = at;
    fired_air_ = air;
    fired_src_ = src;
  }
  logf("play_at fired: out %lld airs at %.3f, target %.3f, error %+.1f ms (%+.2f frames)%s, %d/6 frames ready",
       (long long)o_at, air, at, (air - at) * 1000, (air - at) * FPS, o_T < o_next ? " LATE" : "", ready);
  save_state();
}

// ---------------------------------------------------------------------------------------------
// audio: continuous cursor while playing straight; resync (with fade-in) on any jump
// ---------------------------------------------------------------------------------------------
bool Engine::fill_audio(int64_t src, int64_t o, std::vector<int32_t>& out, bool& resync) {
  int n = samples_in_frame(o);
  int64_t want = sample_of_idx(src);
  resync = !aud_valid_ || std::llabs(aud_cursor_ - want) > 2;
  if (resync) aud_cursor_ = want;
  out.assign(size_t(n) * CH, 0);
  int got = 0;
  for (int pass = 0; pass < 3 && got < n; pass++) {
    // segment holding sample aud_cursor_+got: look it up by frame idx
    int64_t s = aud_cursor_ + got;
    int64_t k = fdiv(s * 5, 8008);
    auto d = cache_.get(k, false);
    if (!d || d->audio.empty()) {
      d = cache_.get(k + 1, false);   // sample may sit just before the next segment's first frame
      if (!d || d->audio.empty()) break;
    }
    int64_t off = s - d->abase;
    // a segment's audio starts up to ~1 packet (33 ms) before its first frame, so the last samples
    // under a segment's final frames sit in the NEXT segment's buffer (and the reverse at the start).
    // Looking only in the frame's own segment muted every segment boundary: 10..65 ms of silence once
    // a second on air (2026-12-21).
    if (off >= d->asamples() && d->asamples() > 0) {
      auto nx = cache_.get(d->first + (d->total > 0 ? d->total : d->n.load(std::memory_order_acquire)), false);
      if (nx && nx != d && !nx->audio.empty()) { d = nx; off = s - d->abase; }
    } else if (off < 0) {
      auto pv = cache_.get(d->first - 1, false);
      if (pv && pv != d && !pv->audio.empty()) { d = pv; off = s - d->abase; }
    }
    if (off < 0 || off >= d->asamples()) break;
    int take = int(std::min<int64_t>(n - got, d->asamples() - off));
    memcpy(out.data() + size_t(got) * CH, d->audio.data() + size_t(off) * CH, size_t(take) * CH * 4);
    got += take;
  }
  aud_cursor_ += n;
  aud_valid_ = true;
  if (resync)
    for (int i = 0; i < FADE && i < n; i++)
      for (int c = 0; c < CH; c++) out[size_t(i) * CH + c] = int32_t(int64_t(out[size_t(i) * CH + c]) * i / FADE);
  return got == n;
}

// ---------------------------------------------------------------------------------------------
// producer
// ---------------------------------------------------------------------------------------------
void Engine::producer() {
  double last_clock = 0, last_drift = now_s(), last_trim = 0;
  while (run_) {
    double now = now_s();
    if (now - last_clock > 0.1) {   // map out frames to system time from the card's own clock
      BMDTimeValue t = 0;
      double speed = 0;
      if (out_->GetScheduledStreamTime(FR_NUM, &t, &speed) == S_OK && speed > 0) {
        std::lock_guard<std::mutex> lk(cmu_);
        clk_now_ = now_s();
        clk_o_ = double(t) / FR_DEN;
      }
      last_clock = now;
    }

    arm_tick();

    // pending command: commit once its first segment is decoded (old position keeps playing)
    Pending p;
    { std::lock_guard<std::mutex> lk(amu_); p = pending_; }
    if (p.active) {
      int64_t o_eff;
      { std::lock_guard<std::mutex> lk(qmu_); o_eff = next_sched_ + 1; }
      Anchor cur;
      { std::lock_guard<std::mutex> lk(amu_); cur = anchor_for(o_eff); }
      int rate;
      double lock;
      int64_t src = target_of(p, o_eff, cur, rate, lock);
      Seg s;
      auto d0 = cache_.get(src);
      bool ready = d0 != nullptr || !index_.find(src, s) || now - p.since > 1.5;
      int len = d0 ? std::max(d0->total, d0->n.load()) : 0;   // frames the segment has (decoded or not)
      // into PLAY while the segment is still being decoded from this frame on: wait for the audio of the
      // first frames too (it comes out a little behind the picture), or they air silent
      if (d0 && rate == 1 && d0->n.load() < len && now - p.since <= 1.5 &&
          (d0->asamples() == 0 || d0->abase + d0->asamples() < sample_of_idx(src + 2)))
        ready = false;
      // into PLAY: the next frames must keep coming. Committing on the first decoded frame alone left the
      // producer short a frame or two later (filler). Wait until 6 frames are there (~+30 ms).
      if (d0 && rate == 1 && ready && now - p.since <= 1.5)
        for (int i = 1; i < 6; i++) {
          Seg si;
          if (!index_.find(src + i, si)) break;          // gap / end of the recording: nothing to wait for
          if (!cache_.get(src + i, false)) { ready = false; break; }
        }
      // jumping INTO PLAY near the end of a segment: also wait for the next one, or the output holds
      // (filler) ~10 frames later while it decodes (~0.3 s). Still bounded by the same 1.5 s.
      if (d0 && rate == 1 && d0->first + len - src < 24 && now - p.since <= 1.5) {
        int64_t nx = d0->first + len;
        Seg s2;
        if (index_.find(nx, s2) && !cache_.get(nx, false)) { cache_.request(nx, SegCache::NEXT); ready = false; }
      }
      if (ready) {
        { std::lock_guard<std::mutex> lk(amu_); if (pending_.since == p.since && pending_.verb == p.verb) pending_.active = false; }
        commit(src, rate, lock, p.verb.c_str());
        save_state();
      }
    }

    // clock drift between input and output: NOT corrected by skipping frames. Without genlock the delay
    // follows the output card's clock (grows or shrinks ~1 frame / 40 min at ~14 ppm); genlock the output
    // to the input's reference to stop it. The one exception: the delay may never shrink below
    // min_delay (the live edge would run out = fillers), so there ONE frame is repeated (never skipped).
    if (now - last_drift > 2.0 && !p.active) {
      last_drift = now;
      Anchor a;
      { std::lock_guard<std::mutex> lk(amu_); a = anchor_for(next_prep_); }
      if (a.rate == 1) {
        double err = delay_frames_at(next_prep_, a.src_at(next_prep_)) - a.lock_delay;
        drift_ema_ = 0.7 * drift_ema_ + 0.3 * err;
        drift_frames_ = drift_ema_;
        if (std::fabs(err) > 30) {   // not clock drift (that is < 1 frame / minute)
          if (!drift_warned_) logf("drift: delay is %.0f frames off the locked delay (input clock jump?)", err);
          drift_warned_ = true;
        } else {
          drift_warned_ = false;
          if (std::fabs(drift_ema_ - drift_logged_) >= 1.0) {   // every whole frame, with hysteresis
            long whole = lround(drift_ema_);
            logf("drift: delay %+ld frames from locked %.3f s (now %.3f s), output follows its own clock%s",
                 whole, a.lock_delay / FPS, (a.lock_delay + drift_ema_) / FPS,
                 ref_locked_ ? "" : ", not genlocked");
            drift_logged_ = whole;
          }
          if (drift_ema_ <= -1.0 && a.lock_delay + drift_ema_ < cfg_.min_delay * FPS - 0.5) {
            int64_t o_eff;
            { std::lock_guard<std::mutex> lk(qmu_); o_eff = next_sched_ + 1; }
            slips_++;
            commit(a.src_at(o_eff) - 1, 1, a.lock_delay, "min-delay-repeat");
          }
        }
      }
    }

    // fill the queue
    int64_t o;
    {
      std::unique_lock<std::mutex> lk(qmu_);
      if (next_prep_ < next_sched_) next_prep_ = next_sched_;
      if (int(queue_.size()) >= cfg_.lead) { qcv_.wait_for(lk, std::chrono::milliseconds(5)); continue; }
      o = next_prep_;
    }
    Anchor a;
    { std::lock_guard<std::mutex> lk(amu_); a = anchor_for(o); }
    int64_t src = a.src_at(o);
    Item it;
    it.o = o;
    it.src = src;
    it.paused = a.rate == 0;
    auto d = cache_.get(src);
    if (a.rate == 1) { cache_.request(src + 30, SegCache::AHEAD); cache_.request(src + 60, SegCache::AHEAD); }
    if (!d) {
      Seg s;
      bool exists = index_.find(src, s);
      int64_t sched;
      { std::lock_guard<std::mutex> lk(qmu_); sched = next_sched_; }
      // decode in flight and still in time: wait. Decide for filler with 3 frames to spare, not 1: a
      // producer stall of one frame period (lock held by a decoder thread inserting a segment) at the
      // last moment left the card with nothing = underrun (seen on seeks while playing).
      if (exists && o > sched + 3) { usleep(2000); continue; }
      it.pf = cfg_.filler_black ? &black_ : nullptr;            // gap / not recorded / too late
      if (o != last_hold_o_ + 1)   // first filler of a run: say why
        logf("filler from out %lld: src %lld %s, %s", (long long)o, (long long)src,
             exists ? "recorded" : "NOT recorded", cache_.describe(src).c_str());
      last_hold_o_ = o;
      holds_++;
      aud_valid_ = false;
    } else {
      PFrame* pf = take_free();
      if (!pf) { usleep(2000); continue; }
      const uint8_t* sp = d->frame(int(src - d->first));
      if (a.rate == 0 && cfg_.freeze_field) {
        for (int y = 0; y < H; y += 2) {   // top field (even lines) doubled
          memcpy(pf->bytes + size_t(y) * ROW, sp + size_t(y) * ROW, ROW);
          memcpy(pf->bytes + size_t(y + 1) * ROW, sp + size_t(y) * ROW, ROW);
        }
      } else {
        memcpy(pf->bytes, sp, FRAME_BYTES);
      }
      it.pf = pf;
      bool resync = false;
      if (a.rate == 1) fill_audio(src, o, it.audio, resync);
      else aud_valid_ = false;
    }
    {
      std::lock_guard<std::mutex> lk(qmu_);
      if (o < next_sched_ || o != next_prep_) {   // too late, or a commit moved next_prep_
        unref(it.pf);
        continue;
      }
      queue_.push_back(std::move(it));
      next_prep_ = o + 1;
    }
    last_src_ = src;
    if (now - last_trim > 0.5) {
      double t0 = now_s();
      cache_.trim(src - 90, src + 150);
      last_trim = now;
      if (now_s() - t0 > 0.005) logf("cache trim took %.1f ms", (now_s() - t0) * 1000);
    }
  }
}

// ---------------------------------------------------------------------------------------------
// state
// ---------------------------------------------------------------------------------------------
void Engine::save_state() {
  Anchor a;
  { std::lock_guard<std::mutex> lk(amu_); a = anchors_.back(); }
  std::string tmp = cfg_.state + ".tmp";
  {
    std::ofstream f(tmp);
    double at;
    { std::lock_guard<std::mutex> lk(amu_); at = arm_at_; }
    f << "rate " << a.rate << "\n" << "delay " << a.lock_delay / FPS << "\n" << "src " << a.src << "\n";
    if (at) f << "arm " << std::fixed << std::setprecision(3) << at << "\n";
  }
  rename(tmp.c_str(), cfg_.state.c_str());
}

void Engine::restore_state() {
  int rate = 1;
  double delay = cfg_.start_delay;
  int64_t src = 0;
  double arm = 0;
  std::ifstream f(cfg_.state);
  std::string k;
  while (f >> k) {
    if (k == "arm") f >> arm;
    else if (k == "rate") f >> rate;
    else if (k == "delay") f >> delay;
    else if (k == "src") f >> src;
  }
  delay = std::max(cfg_.min_delay, std::min(cfg_.max_delay, delay));
  int64_t o0 = cfg_.preroll;
  double live = index_.live_idx(t_of_out(o0));
  Seg s;
  // the index fills on its own thread (sessions first, then thousands of CSV lines): a paused position
  // is only restorable once its segment is listed. Wait for it (output is not started yet).
  if (rate == 0 && src > 0)
    for (int i = 0; i < 100 && !index_.find(src, s); i++) usleep(50000);
  {
    std::lock_guard<std::mutex> lk(cmu_);   // clock map again: the wait above took real time
    clk_now_ = now_s();
    clk_o_ = 0;
  }
  o0 = cfg_.preroll;
  live = index_.live_idx(t_of_out(o0));
  if (rate == 0 && src > 0 && index_.find(src, s)) {
    anchors_.push_back({o0, src, 0, live - double(src)});
    logf("restored: paused at %lld", (long long)src);
    if (arm > now_s() + 1.0) {
      arm_at_ = arm;
      logf("restored: armed play at %.3f (in %.1f s)", arm, arm - now_s());
    } else if (arm > 0) {
      logf("armed play at %.3f passed while the playout was down: stays paused", arm);
    }
  } else {
    int64_t sv = llround(live - delay * FPS);
    anchors_.push_back({o0, sv, 1, live - double(sv)});
    logf("restored: playing at delay %.3f s", delay);
  }
}

Status Engine::status() {
  Status s;
  {
    std::lock_guard<std::mutex> lk(cmu_);
    s.o_play = int64_t(clk_o_ + (now_s() - clk_now_) * FPS);
  }
  Anchor a;
  {
    std::lock_guard<std::mutex> lk(amu_);
    a = anchor_for(s.o_play);
    s.pending = pending_.active;
    if (s.pending) {   // what the output becomes once the command commits (UI: "준비 중 -> PLAY / PAUSE")
      const std::string& v = pending_.verb;
      Anchor now = anchor_for(s.o_play);
      int r = now.rate;
      if (v == "delay" || v == "live" || v == "play") r = 1;
      else if (v == "pause" || v == "step") r = 0;
      else if (v == "toggle") r = now.rate ? 0 : 1;
      if (pending_.rate_after >= 0 && (v == "seek" || v == "seek_idx" || v == "rel")) r = pending_.rate_after;
      s.pending_rate = r;
      s.pending_verb = v;
    }
    s.armed_at = arm_at_;
    s.fired_target = fired_target_;
    s.fired_air = fired_air_;
    s.fired_src = fired_src_;
  }
  s.src = a.src_at(s.o_play);
  s.rate = a.rate;
  IndexStats st = index_.stats();
  s.edge = st.edge;
  s.oldest = st.oldest;
  s.segments = st.segments;
  s.live_offset = st.live_offset;
  s.live = index_.live_idx(now_s());
  s.delay = (s.live - double(s.src)) / FPS;
  s.src_time = (double(s.src) - st.live_offset) / FPS;
  s.underruns = underruns_;
  s.late = late_;
  s.dropped = dropped_;
  s.holds = holds_;
  s.slips = slips_;
  s.drift = drift_frames_;
  if (out_) {
    out_->GetBufferedVideoFrameCount(&s.buffered);
    BMDReferenceStatus rs = 0;
    if (out_->GetReferenceStatus(&rs) == S_OK) s.ref_locked = rs & bmdReferenceLocked;
    ref_locked_ = s.ref_locked;
  }
  { std::lock_guard<std::mutex> lk(qmu_); s.queue = queue_.size(); }
  s.cached = cache_.size();
  s.decode_ms = cache_.last_decode_ms();
  s.seek_first_ms = cache_.last_first_ms();
  s.tail = tail_.stats();
  s.last_error = last_error_;
  return s;
}

}  // namespace tmp
