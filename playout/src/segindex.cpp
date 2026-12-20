#include "segindex.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

extern "C" {
#include <libavformat/avformat.h>
}

namespace fs = std::filesystem;

namespace tmp {

namespace {

// first video pts (raw 90 kHz) and number of video packets of a closed TS segment
bool probe_ts(const std::string& path, int64_t& first_pts, int& frames, bool count_all) {
  AVFormatContext* fc = nullptr;
  if (avformat_open_input(&fc, path.c_str(), av_find_input_format("mpegts"), nullptr) < 0) return false;
  AVPacket* pkt = av_packet_alloc();
  first_pts = -1;
  frames = 0;
  while (av_read_frame(fc, pkt) >= 0) {
    AVStream* st = fc->streams[pkt->stream_index];
    if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && pkt->pts != AV_NOPTS_VALUE) {
      // display-first frame = smallest pts (closed GOP); within one file no wrap matters for min
      // except right at the 26.5 h wrap: then prefer the value just below the wrap point.
      if (first_pts < 0) first_pts = pkt->pts;
      else {
        int64_t d = pkt->pts - first_pts;
        if (d < -WRAP33 / 2) d += WRAP33;
        if (d > WRAP33 / 2) d -= WRAP33;
        if (d < 0) first_pts = pkt->pts;
      }
      frames++;
    }
    av_packet_unref(pkt);
    if (!count_all && frames > 0) break;   // closed GOP: first video packet (I) = first frame
  }
  av_packet_free(&pkt);
  avformat_close_input(&fc);
  return first_pts >= 0 && frames > 0;
}

bool read_t0(const std::string& dir, double& t0) {
  std::ifstream f(dir + "/session.json");
  if (!f) return false;
  std::stringstream ss;
  ss << f.rdbuf();
  static const std::regex re("\"t0\"\\s*:\\s*([0-9.eE+-]+)");
  std::smatch m;
  std::string s = ss.str();
  if (!std::regex_search(s, m, re)) return false;
  t0 = std::stod(m[1]);
  return t0 > 1e9;
}

double mtime_of(const std::string& p) {
  struct stat st {};
  if (stat(p.c_str(), &st) != 0) return 0;
  return st.st_mtim.tv_sec + st.st_mtim.tv_nsec * 1e-9;
}

}  // namespace

void SegIndex::start() {
  run_ = true;
  th_ = std::thread([this] { loop(); });
}

void SegIndex::stop() {
  run_ = false;
  if (th_.joinable()) th_.join();
}

void SegIndex::loop() {
  auto last_scan = std::chrono::steady_clock::time_point{};
  auto last_prune = last_scan;
  while (run_) {
    auto now = std::chrono::steady_clock::now();
    if (now - last_scan > std::chrono::seconds(2)) { scan_dirs(); last_scan = now; }
    for (auto& [dir, s] : sessions_) poll_session(s);
    if (now - last_prune > std::chrono::seconds(2)) { prune(); last_prune = now; }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

void SegIndex::scan_dirs() {
  std::error_code ec;
  std::vector<std::string> dirs;
  for (auto& e : fs::directory_iterator(root_, ec))
    if (e.is_directory(ec) && fs::exists(e.path() / "session.json", ec)) dirs.push_back(e.path().string());
  std::sort(dirs.begin(), dirs.end());
  for (auto& d : dirs) {
    if (sessions_.count(d)) continue;
    Session s;
    s.dir = d;
    if (!read_t0(d, s.t0)) continue;   // recorder has not written it yet: try again later
    s.base = idx_of_time(s.t0);
    std::ifstream cf(d + "/playout_calib");
    if (cf >> s.off0) s.have_off0 = true;
    std::ifstream pf(d + "/playout_pts0");   // pts of frame 0: placing survives deletion of the first segments
    if (!(pf >> s.first_pts)) s.first_pts = -1;
    logf("index: session %s t0=%.3f base=%lld", d.c_str(), s.t0, (long long)s.base);
    sessions_.emplace(d, std::move(s));
  }
  // sessions whose directory is gone
  for (auto it = sessions_.begin(); it != sessions_.end();)
    if (!fs::exists(it->first, ec)) { logf("index: session %s removed", it->first.c_str()); it = sessions_.erase(it); }
    else ++it;
  if (!sessions_.empty()) newest_session_ = sessions_.rbegin()->first;
}

void SegIndex::poll_session(Session& s) {
  struct stat st {};
  std::string csv = s.dir + "/index.csv";
  if (stat(csv.c_str(), &st) != 0 || size_t(st.st_size) <= s.csv_off) return;
  std::ifstream f(csv, std::ios::binary);
  f.seekg(std::streamoff(s.csv_off));
  std::string chunk((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  size_t pos = 0, nl;
  while ((nl = chunk.find('\n', pos)) != std::string::npos) {   // only complete lines
    std::string line = chunk.substr(pos, nl - pos);
    pos = nl + 1;
    auto comma = line.find(',');
    if (comma == std::string::npos || comma == 0) continue;
    double t1 = 0, t2 = 0;
    if (sscanf(line.c_str() + comma + 1, "%lf,%lf", &t1, &t2) == 2) add_segment(s, line.substr(0, comma), t1, t2);
  }
  s.csv_off += pos;
  if (s.unreadable > s.unreadable_logged) {
    logf("index: %s: %lld segment(s) unreadable so far (missing files, probably deleted by retention)",
         s.dir.c_str(), (long long)s.unreadable);
    s.unreadable_logged = s.unreadable;
  }
}

void SegIndex::add_segment(Session& s, const std::string& name, double t1, double t2) {
  // ffmpeg's segment list times are shifted by a constant (mux delay) and the first line starts
  // at 0, so: line 1 = frame 0 (probe the file for its pts and frame count), line 2 calibrates the
  // constant from its file, later lines are placed from the csv alone (checked every 600 lines).
  std::string path = s.dir + "/" + name;
  Seg seg{path, 0, 0};
  s.lines++;
  bool probe = s.first_pts < 0 || !s.have_c || s.lines % 600 == 0;
  int64_t raw = 0;
  int n = 0;
  if (probe && !probe_ts(path, raw, n, s.first_pts < 0)) {
    if (++s.unreadable <= 3) { logf("index: cannot read %s", path.c_str()); s.unreadable_logged = s.unreadable; }
    return;   // more than 3: poll_session logs one count line per pass
  }
  if (s.first_pts < 0) {
    if (t1 < 0.5) {   // line 1 = frame 0
      s.first_pts = raw;
      seg.first = s.base;
    } else {
      // line 1 is gone (retention deleted the session's first segments before this index saw them) and
      // the session has no playout_pts0: place this segment from its close time and the session's clock
      // calibration (off = end - FPS * mtime; constant within a frame), then everything after it by pts.
      // Taking it as frame 0 instead shifted the whole session by the deleted length (2026-12-18).
      double mt = mtime_of(path);
      int64_t est = llround(FPS * mt + (s.have_off0 ? s.off0 : 0.0)) - n;
      int64_t d = ((est - s.base) * TS_PER_FRAME) % WRAP33;
      s.first_pts = ((raw - d) % WRAP33 + WRAP33) % WRAP33;
      seg.first = est;
      logf("index: %s: first segments deleted, placed %s at frame %lld (from its mtime%s)", s.dir.c_str(),
           name.c_str(), (long long)(est - s.base), s.have_off0 ? " + calibration" : ", NOT calibrated");
    }
    seg.n = n;
    std::ofstream(s.dir + "/playout_pts0") << s.first_pts << "\n";
  } else {
    int64_t rel = (raw - s.first_pts) % WRAP33;
    if (rel < 0) rel += WRAP33;
    // the pts wraps every 2^33 ticks (26.5 h) of a session: take the wrap count from the csv time, which
    // does not wrap (its constant c is under a second). Without this a session older than 26.5 h was
    // "recalibrated" 26.5 h back at the first check after the wrap and the whole index after it moved
    // there with it (2026-12-20 16:28: head TC +26.5 h, every tail segment unconfirmed).
    rel += llround((t1 * 90000.0 - double(rel)) / double(WRAP33)) * WRAP33;
    int64_t probed = s.base + llround(double(rel) / TS_PER_FRAME);
    // calibrate the csv constant from a line after the first (as without playout_pts0): line 1's time
    // is 0 by definition and calibrating on it put later lines 1 frame off the files (tail mismatches)
    if (!s.have_c && probe && t1 >= 0.5) { s.c = t1 - double(rel) / 90000.0; s.have_c = true; }
    seg.first = s.have_c ? s.base + llround((t1 - s.c) * FPS) : probed;
    if (probe && probed != seg.first) {
      if (std::llabs(probed - seg.first) < llround(600 * FPS)) {
        logf("index: %s csv says %lld, file says %lld: recalibrating", path.c_str(), (long long)seg.first, (long long)probed);
        s.c = t1 - double(rel) / 90000.0;
        seg.first = probed;
      } else {   // not a small csv offset: never move the index by that much on one file's word
        logf("index: %s csv says %lld, file says %lld: %.0f s apart, kept the csv", path.c_str(), (long long)seg.first,
             (long long)probed, double(probed - seg.first) / FPS);
      }
    }
    seg.n = int(llround((t2 - t1) * FPS));
  }
  if (seg.n <= 0 || seg.n > 300) { logf("index: %s: odd frame count %d, skipped", path.c_str(), seg.n); return; }

  // clock calibration: how far the recorded idx runs from the system clock at close time
  double mt = mtime_of(path);
  double off = double(seg.end()) - FPS * mt;
  if (!s.have_off0 && seg.first - s.base < 30 * 12) {
    s.off_samples.push_back(off);
    if (s.off_samples.size() >= 5) {
      auto v = s.off_samples;
      std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
      s.off0 = v[v.size() / 2];
      s.have_off0 = true;
      std::ofstream(s.dir + "/playout_calib") << s.off0 << "\n";
      logf("index: session %s calibrated off0=%.2f frames", s.dir.c_str(), s.off0);
    }
  }
  std::lock_guard<std::mutex> lk(mu_);
  for (auto it = segs_.begin(); it != segs_.end();)   // its growing entry (tail) is replaced
    if (it->second.growing && it->second.path == path && it->first != seg.first) it = segs_.erase(it);
    else ++it;
  segs_[seg.first] = seg;
  if (tail_first_ == seg.first || (tail_first_ >= 0 && !segs_.count(tail_first_))) tail_first_ = -1;
  if (s.dir == newest_session_ && s.have_off0) {
    if (ema_dir_ != s.dir) { have_ema_ = false; ema_dir_ = s.dir; }   // new session: its own drift
    off_ema_ = have_ema_ ? off_ema_ + 0.05 * (off - off_ema_) : off;
    off0_ = s.off0;
    have_ema_ = true;
  }
}

void SegIndex::prune() {
  std::vector<std::string> check;
  {
    std::lock_guard<std::mutex> lk(mu_);
    int i = 0;
    for (auto& [k, s] : segs_) { if (i++ >= 64) break; check.push_back(s.path); }
  }
  std::vector<std::string> gone;
  for (auto& p : check) if (access(p.c_str(), F_OK) != 0) gone.push_back(p);
  if (gone.empty()) return;
  std::lock_guard<std::mutex> lk(mu_);
  for (auto it = segs_.begin(); it != segs_.end();)
    if (std::find(gone.begin(), gone.end(), it->second.path) != gone.end()) it = segs_.erase(it);
    else ++it;
}

bool SegIndex::find(int64_t k, Seg& out) const {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = segs_.upper_bound(k);
  if (it == segs_.begin()) return false;
  --it;
  if (k >= it->second.end()) return false;
  out = it->second;
  return true;
}

IndexStats SegIndex::stats() const {
  std::lock_guard<std::mutex> lk(mu_);
  IndexStats st;
  st.segments = segs_.size();
  st.sessions = sessions_.size();
  if (!segs_.empty()) {
    st.oldest = segs_.begin()->first;
    for (auto it = segs_.rbegin(); it != segs_.rend(); ++it)
      if (!it->second.growing) { st.edge = it->second.end(); break; }
    if (tail_first_ >= 0) st.edge = std::max(st.edge, tail_first_ + tail_ready_);
  }
  st.live_offset = have_ema_ ? off_ema_ - off0_ : 0;
  return st;
}

bool SegIndex::last_closed(Seg& out) const {
  std::lock_guard<std::mutex> lk(mu_);
  for (auto it = segs_.rbegin(); it != segs_.rend(); ++it) {
    if (it->second.growing) continue;
    if (newest_session_.empty() || it->second.path.rfind(newest_session_ + "/", 0) != 0) return false;
    out = it->second;
    return true;
  }
  return false;
}

void SegIndex::set_tail(const Seg& s) {
  std::lock_guard<std::mutex> lk(mu_);
  // the previous growing entry stays until ITS csv line replaces it (the tail moves on to the next
  // file before that line is read: removing it here would open a gap of ~50 ms in the index)
  if (segs_.count(s.first) && !segs_[s.first].growing) return;   // already closed and indexed
  segs_[s.first] = s;
  tail_first_ = s.first;
  tail_ready_ = 0;
}

void SegIndex::tail_ready(int64_t first, int n) {
  std::lock_guard<std::mutex> lk(mu_);
  if (tail_first_ == first) tail_ready_ = n;
}

void SegIndex::clear_tail(int64_t first) {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = segs_.find(first);
  if (it != segs_.end() && it->second.growing) segs_.erase(it);
  if (tail_first_ == first) tail_first_ = -1;
}

double SegIndex::live_idx(double t) const {
  std::lock_guard<std::mutex> lk(mu_);
  return FPS * t + (have_ema_ ? off_ema_ - off0_ : 0.0);
}

std::vector<std::pair<int64_t, int64_t>> SegIndex::gaps(int64_t a, int64_t b, size_t max_gaps) const {
  std::lock_guard<std::mutex> lk(mu_);
  std::vector<std::pair<int64_t, int64_t>> out;
  int64_t cur = a;
  auto it = segs_.upper_bound(a);
  if (it != segs_.begin()) --it;
  for (; it != segs_.end() && it->first < b && out.size() < max_gaps; ++it) {
    if (it->second.end() <= cur) continue;
    if (it->first > cur) out.emplace_back(cur, it->first);
    cur = std::max(cur, it->second.end());
  }
  if (cur < b && out.size() < max_gaps) out.emplace_back(cur, b);
  return out;
}

}  // namespace tmp
