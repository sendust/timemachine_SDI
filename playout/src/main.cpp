// tm-playout: time-shift SDI playout daemon.
// Control: unix stream socket, one command per line, one JSON line back.
//   status | delay <sec> | live | pause | play | toggle | seek <unix_time> [play|pause] | seek_idx <idx> [play|pause]
//   play_at <unix_time> (paused only: scheduled start) | cancel_at
//   step <frames> | rel <sec> | gaps <from_idx> <to_idx> | seg <idx>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>

#include "engine.h"

namespace tmp {
static std::mutex g_log_mu;
void logf(const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  struct tm tm;
  localtime_r(&ts.tv_sec, &tm);
  std::lock_guard<std::mutex> lk(g_log_mu);
  fprintf(stderr, "%04d-%02d-%02d %02d:%02d:%02d.%03ld %s\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
          tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000, buf);
}
}  // namespace tmp

using namespace tmp;

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int) { g_stop = 1; }

static std::string json_escape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\';
    if (static_cast<unsigned char>(c) >= 0x20) o += c;
  }
  return o;
}

static std::string status_json(Engine& e) {
  Status s = e.status();
  char b[1800];
  snprintf(b, sizeof b,
           "{\"ok\":true,\"out\":%lld,\"src\":%lld,\"rate\":%d,\"live\":%.2f,\"delay\":%.3f,\"src_time\":%.3f,"
           "\"edge\":%lld,\"oldest\":%lld,\"segments\":%zu,\"live_offset\":%.2f,\"pending\":%s,"
           "\"pending_rate\":%d,\"pending_verb\":\"%s\",\"armed_at\":%.3f,"
           "\"fired\":{\"target\":%.3f,\"air\":%.3f,\"src\":%lld},"
           "\"underruns\":%llu,\"holds\":%llu,\"late\":%llu,\"dropped\":%llu,\"slips\":%llu,\"drift\":%.2f,\"buffered\":%u,"
           "\"queue\":%zu,\"cached\":%zu,\"decode_ms\":%.1f,\"seek_first_ms\":%.1f,\"ref_locked\":%s,"
           "\"tail\":{\"active\":%s,\"segments\":%lld,\"frames\":%lld,\"mismatches\":%lld,\"frame_ms\":%.2f},"
           "\"error\":\"%s\"}",
           (long long)s.o_play, (long long)s.src, s.rate, s.live, s.delay, s.src_time, (long long)s.edge,
           (long long)s.oldest, s.segments, s.live_offset, s.pending ? "true" : "false", s.pending_rate,
           json_escape(s.pending_verb).c_str(), s.armed_at, s.fired_target, s.fired_air, (long long)s.fired_src,
           (unsigned long long)s.underruns, (unsigned long long)s.holds, (unsigned long long)s.late,
           (unsigned long long)s.dropped, (unsigned long long)s.slips, s.drift, s.buffered, s.queue, s.cached, s.decode_ms, s.seek_first_ms,
           s.ref_locked ? "true" : "false", s.tail.active ? "true" : "false", (long long)s.tail.segments,
           (long long)s.tail.frames, (long long)s.tail.mismatches, s.tail.frame_ms, json_escape(s.last_error).c_str());
  return b;
}

static std::string handle(Engine& e, const std::string& line) {
  std::istringstream is(line);
  std::string verb, a, b;
  is >> verb >> a >> b;
  if (verb.empty() || verb == "status") return status_json(e);
  if (verb == "gaps") {
    try {
      auto g = e.index().gaps(std::stoll(a), std::stoll(b));
      std::string o = "{\"ok\":true,\"gaps\":[";
      for (size_t i = 0; i < g.size(); i++)
        o += (i ? "," : "") + std::string("[") + std::to_string(g[i].first) + "," + std::to_string(g[i].second) + "]";
      return o + "]}";
    } catch (...) {
      return "{\"ok\":false,\"error\":\"usage: gaps <from_idx> <to_idx>\"}";
    }
  }
  if (verb == "seg") {   // segment holding frame <idx>: used by the scene analysis
    try {
      Seg s;
      if (!e.index().find(std::stoll(a), s)) return "{\"ok\":false,\"error\":\"not recorded\"}";
      return "{\"ok\":true,\"path\":\"" + json_escape(s.path) + "\",\"first\":" + std::to_string(s.first) +
             ",\"n\":" + std::to_string(s.n) + "}";
    } catch (...) {
      return "{\"ok\":false,\"error\":\"usage: seg <idx>\"}";
    }
  }
  std::string err = e.command(verb, a, b);
  if (!err.empty()) return "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}";
  logf("cmd: %s", line.c_str());
  return "{\"ok\":true}";
}

static void serve(Engine& e, const std::string& path) {
  std::filesystem::create_directories(std::filesystem::path(path).parent_path());
  unlink(path.c_str());
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, path.c_str(), sizeof addr.sun_path - 1);
  if (bind(fd, (sockaddr*)&addr, sizeof addr) != 0 || listen(fd, 8) != 0) {
    logf("control socket %s: %s", path.c_str(), strerror(errno));
    return;
  }
  chmod(path.c_str(), 0660);
  logf("control socket %s", path.c_str());
  while (!g_stop) {
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(fd, &rs);
    timeval tv{0, 200000};
    if (select(fd + 1, &rs, nullptr, nullptr, &tv) <= 0) continue;
    int c = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) continue;
    std::thread([&e, c] {
      timeval to{30, 0};
      setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
      std::string buf;
      char tmp[512];
      ssize_t n;
      while ((n = read(c, tmp, sizeof tmp)) > 0) {
        buf.append(tmp, size_t(n));
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos) {
          std::string line = buf.substr(0, nl);
          buf.erase(0, nl + 1);
          if (!line.empty() && line.back() == '\r') line.pop_back();
          std::string r = handle(e, line) + "\n";
          if (write(c, r.data(), r.size()) < 0) break;
        }
        if (buf.size() > 4096) break;
      }
      ::close(c);
    }).detach();
  }
  ::close(fd);
  unlink(path.c_str());
}

static void usage() {
  fprintf(stderr,
          "tm-playout [--root DIR] [--device NAME] [--socket PATH] [--state PATH]\n"
          "           [--min-delay S] [--max-delay S] [--delay S] [--filler hold|black]\n"
          "           [--freeze field|frame] [--preroll N] [--lead N] [--decoders N]\n"
          "           [--preview-shm PATH]   (PGM preview tap for tm-api, e.g. /dev/shm/tm_pgm)\n");
}

int main(int argc, char** argv) {
  Config c;
  for (int i = 1; i < argc; i++) {
    std::string k = argv[i];
    auto v = [&]() -> std::string {
      if (i + 1 >= argc) { usage(); exit(2); }
      return argv[++i];
    };
    if (k == "--root") c.root = v();
    else if (k == "--device") c.device = v();
    else if (k == "--socket") c.socket = v();
    else if (k == "--state") c.state = v();
    else if (k == "--min-delay") c.min_delay = std::stod(v());
    else if (k == "--max-delay") c.max_delay = std::stod(v());
    else if (k == "--delay") c.start_delay = std::stod(v());
    else if (k == "--filler") c.filler_black = v() == "black";
    else if (k == "--freeze") c.freeze_field = v() == "field";
    else if (k == "--preroll") c.preroll = std::stoi(v());
    else if (k == "--lead") c.lead = std::stoi(v());
    else if (k == "--decoders") c.decoders = std::stoi(v());
    else if (k == "--preview-shm") c.preview_shm = v();
    else { usage(); return 2; }
  }
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGPIPE, SIG_IGN);
  std::filesystem::create_directories(std::filesystem::path(c.state).parent_path());

  Engine e(c);
  if (!e.open()) return 1;
  std::thread srv([&] { serve(e, c.socket); });
  int tick = 0;
  uint64_t late0 = 0, dropped0 = 0;
  while (!g_stop) {
    usleep(200000);
    if (++tick % 25 == 0) logf("%s", status_json(e).c_str());   // every 5 s
    if (tick % 5 == 0) {   // once a second: late / dropped frames as events (the card callback must not log)
      Status s = e.status();
      if (s.late > late0 || s.dropped > dropped0)
        logf("output: %lld late, %lld dropped frame(s) in the last second (total %lld late, %lld dropped)",
             (long long)(s.late - late0), (long long)(s.dropped - dropped0), (long long)s.late, (long long)s.dropped);
      late0 = s.late;
      dropped0 = s.dropped;
    }
  }
  srv.join();
  e.close();
  return 0;
}
