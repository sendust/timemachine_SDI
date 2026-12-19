"""tm-recorder: records the input SDI into 1.001 s MPEG-TS segments and keeps the storage ring.

One session = one ffmpeg run = one folder <root>/<YYYYmmdd_HHMMSS>/:
  session.json   {"t0": unix time of frame 0, ...}  (written before ffmpeg starts)
  index.csv      one line per closed segment (ffmpeg segment list)
  seg_NNNNNN.ts  30 frames each, XDCAM HD422 50M + SMPTE 302M 8ch 24 bit

Frame 0 is aligned to t0 with ffmpeg's -wait_for_ntp (local patch); frames are then counted with the
card clock, so the playout's frame numbering is continuous inside a session.

Runs as its own service: a crash or restart of the web backend (tm-api) never stops the recording.
Control: unix socket, one line -> one JSON line:
  status | start [minutes|open] | stop | extend <minutes> | openend

Recording length: every start has an end time ("until"; None = open end). At the end the recorder
stops by itself. Scheduled recordings (data/schedules.json, see schedule.py) start the same way with
until = the occurrence's end; a STOP during an occurrence interrupts it for good (the occurrence is
remembered as handled, also across restarts), a schedule that begins while already recording only
moves the end time later.
"""
import asyncio
import collections
import fcntl
import json
import os
import shutil
import signal
import time
from pathlib import Path

from . import config, schedule
from .common import FPS, sock_call, setup_logging

log = setup_logging("recorder")
F_SETPIPE_SZ = 1031
HEALTH_SEC = 300      # recorder health line interval
SEG_FRAMES = 30       # frames per segment (ffmpeg -segment_time)
# ffmpeg stderr lines worth a (rate-limited) warning in the log
FF_WARN = ("rror", "overrun", "dropp", "Dropp", "Past duration", "Non-monotonic", "Invalid", "corrupt")


def ffmpeg_args(cfg: dict, t0: int) -> list[str]:
    rc, pv = cfg["recorder"], cfg["preview"]
    dev = cfg["channels"]["record_input"]
    start = time.strftime("%Y-%m-%d %H:%M:%S.00", time.localtime(t0))
    graph = "[0:a]asetnsamples=n=1600:p=0[ar]"
    preview = []
    if pv["enabled"]:
        # small preview for the web UI: top field only (no combing), stereo ch1/2. tee + onfail=ignore:
        # MediaMTX being down never stops the recording.
        graph = ("[0:v]split=2[vr][vp0];[vp0]field=type=top,scale=640:360,format=yuv420p[vp];"
                 "[0:a]asplit=2[ar0][ap0];[ar0]asetnsamples=n=1600:p=0[ar];[ap0]pan=stereo|c0=c0|c1=c1[ap]")
        preview = ["-map", "[vp]", "-map", "[ap]",
                   "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-g", "30", "-b:v", "1M",
                   "-c:a", "libopus", "-b:a", "96k",
                   "-f", "tee", f"[f=rtsp:rtsp_transport=tcp:onfail=ignore]{pv['rtsp_base']}/{pv['input_path']}"]
    vmap = "[vr]" if pv["enabled"] else "0:v"
    common = ["-c:v", "mpeg2video", "-pix_fmt", "yuv422p", "-field_order", "tt", "-profile:v", "0", "-level:v", "2",
              "-threads", str(rc["threads"])]
    if rc.get("codec", "intra") == "xdcam50":
        video = common + ["-flags", "+ildct+ilme+cgop", "-g", "15", "-bf", "2", "-mpv_flags", "strict_gop",
                          "-sc_threshold", "1000000000",
                          "-b:v", "50M", "-maxrate", "50M", "-minrate", "50M", "-bufsize", "35000k"]
    else:   # I-frame only, VBR capped at video_bitrate (no CBR stuffing)
        br = rc["video_bitrate"]
        video = common + ["-flags", "+ildct+ilme", "-g", "1", "-bf", "0", "-intra_vlc", "1", "-qmin", "1",
                          "-b:v", br, "-maxrate", br, "-bufsize", "10M"]
    return [
        "ffmpeg", "-hide_banner", "-nostdin", "-loglevel", "warning",
        "-f", "decklink", "-format_code", "Hi59", "-channels", "8", "-audio_depth", "32", "-raw_format", "yuv422p10",
        "-wait_for_ntp", start, "-wait_for_ntp_timeout", "10", "-i", dev,
        "-filter_complex", graph,
        "-map", vmap, "-map", "[ar]",
        *video,
        "-c:a", "s302m", "-strict", "-2",
        # flush_packets: every frame reaches the file at once (the playout's tail reader follows it)
        "-f", "segment", "-segment_time", "1.001", "-segment_format", "mpegts",
        "-segment_format_options", "flush_packets=1", "-reset_timestamps", "0",
        "-segment_list", "index.csv", "-segment_list_type", "csv", "-segment_list_flags", "+live",
        "seg_%06d.ts",
        *preview,
    ]


class Recorder:
    def __init__(self, cfg: dict):
        self.cfg = cfg
        self.rc = cfg["recorder"]
        self.root = Path(cfg["storage"]["root"])
        self.state_path = config.path(self.rc["state"])
        self.until: float | None = None     # end of the recording (None = open end)
        self.by = "manual"                  # manual | <schedule id>
        self.by_name = ""
        self.handled: dict[str, float] = {}  # occurrence key -> its end (started or interrupted)
        self.wanted = self._load_wanted()
        self.sched: list[dict] = []
        self.sched_mtime = None
        self.proc: asyncio.subprocess.Process | None = None
        self.session: Path | None = None
        self.started = 0.0
        self.csv_size = 0
        self.segments = 0
        self.last_seg_t = 0.0
        self.no_signal = False
        self.restarts = 0
        self.fails = 0
        self.next_try = 0.0
        self.last_error = ""
        self.stderr = collections.deque(maxlen=200)
        self.disk = {"free_gb": 0.0, "total_gb": 0.0}
        self._space_log = self._short_log = 0.0
        self._ret_n, self._ret_bytes, self._ret_t = 0, 0, time.time()   # age-rule deletions, logged per 10 min
        self._ff_t, self._ff_quiet = 0.0, 0                               # ffmpeg warning rate limit
        self.oldest = 0.0
        self.lock = asyncio.Lock()

    # ---- wanted state survives restarts ---------------------------------------------------------
    # no state file (first start) = record, open end: a restart never ends a recording by itself
    def _load_wanted(self) -> bool:
        try:
            txt = self.state_path.read_text().strip()
        except OSError:
            return True
        if txt in ("on", "off"):   # before recording lengths existed
            return txt == "on"
        try:
            st = json.loads(txt)
        except ValueError:
            return True
        self.until, self.by, self.by_name = st.get("until"), st.get("by", "manual"), st.get("by_name", "")
        self.handled = {k: float(v) for k, v in st.get("handled", {}).items()}
        return bool(st.get("wanted", True))

    def _save_wanted(self):
        self.state_path.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.state_path.with_suffix(".tmp")
        tmp.write_text(json.dumps({"wanted": self.wanted, "until": self.until, "by": self.by,
                                   "by_name": self.by_name, "handled": self.handled}) + "\n")
        tmp.replace(self.state_path)

    # ---- recording length + schedules -------------------------------------------------------------
    def _set(self, wanted: bool, until: float | None, by: str = "manual", by_name: str = ""):
        self.wanted, self.until, self.by, self.by_name = wanted, until, by, by_name
        self.fails, self.next_try = 0, 0
        self._save_wanted()

    def _load_schedules(self):
        try:
            mt = schedule.PATH.stat().st_mtime
        except OSError:
            mt = None
        if mt != self.sched_mtime:
            self.sched_mtime = mt
            self.sched = schedule.load()
            log.info("schedules: %s", "; ".join(f"{s['name'] or s['id']} {schedule.describe(s)}"
                                                + ("" if s["enabled"] else " (off)") for s in self.sched) or "none")

    def _timers(self):
        now = time.time()
        if self.wanted and self.until is not None and now >= self.until:
            log.info("REC END: recording length reached (%s)", self.by_name or self.by)
            self._set(False, None)
        self._load_schedules()
        for o in schedule.active(self.sched, now):
            if o["key"] in self.handled or o["skipped"]:
                continue
            self.handled[o["key"]] = o["end"]
            label = o["name"] or o["id"]
            if not self.wanted:
                log.info("SCHEDULE START: %s until %s", label, time.strftime("%H:%M", time.localtime(o["end"])))
                self._set(True, o["end"], o["id"], label)
            elif self.until is not None and self.until < o["end"]:
                log.info("SCHEDULE: %s extends the running recording to %s", label,
                         time.strftime("%H:%M", time.localtime(o["end"])))
                self._set(True, o["end"], o["id"], label)
            else:
                self._save_wanted()
        old = [k for k, end in self.handled.items() if end < now - 86400]
        if old:
            for k in old:
                del self.handled[k]
            self._save_wanted()

    # ---- process ---------------------------------------------------------------------------------
    async def _start(self):
        t0 = int(time.time()) + 3
        ses = self.root / time.strftime("%Y%m%d_%H%M%S", time.localtime(t0))
        ses.mkdir(parents=True, exist_ok=True)
        (ses / "session.json").write_text(json.dumps({
            "t0": float(t0), "device": self.cfg["channels"]["record_input"], "format": "1080i5994",
            "codec": "xdcam50_ts" if self.rc.get("codec") == "xdcam50" else "mpeg2_intra_ts",
            "segment_frames": 30}) + "\n")
        args = ffmpeg_args(self.cfg, t0)
        self.proc = await asyncio.create_subprocess_exec(
            *args, cwd=ses, stdin=asyncio.subprocess.DEVNULL, stdout=asyncio.subprocess.DEVNULL,
            stderr=asyncio.subprocess.PIPE, start_new_session=True)
        try:   # a burst of ffmpeg warnings must never block ffmpeg on a full pipe
            fcntl.fcntl(self.proc.stderr._transport.get_extra_info("pipe").fileno(), F_SETPIPE_SZ, 1 << 20)
        except Exception as e:   # noqa: BLE001
            log.warning("could not enlarge stderr pipe: %s", e)
        self.session, self.started, self.csv_size, self.segments = ses, time.time(), 0, 0
        self.last_seg_t = self.started
        asyncio.create_task(self._read_stderr(self.proc))
        log.info("recording started: session %s (frame 0 at %s), pid %d", ses.name,
                 time.strftime("%H:%M:%S", time.localtime(t0)), self.proc.pid)

    async def _read_stderr(self, proc):
        while True:
            line = await proc.stderr.readline()
            if not line:
                return
            s = line.decode("utf-8", "replace").rstrip()
            if "private data stream" in s:
                continue
            self.stderr.append(f"{time.strftime('%H:%M:%S')} {s}")
            if "No input signal" in s:
                if not self.no_signal:
                    log.warning("input: no signal")
                self.no_signal = True
            elif "Input returned" in s:
                if self.no_signal:
                    log.info("input: signal returned")
                self.no_signal = False
            elif "wait_for_ntp" in s:
                log.info("ffmpeg: %s", s)
            elif any(k in s for k in FF_WARN):
                # at most one line per 10 s: a burst of the same warning must not flood the log
                now = time.time()
                if now - self._ff_t >= 10:
                    more = f" (+{self._ff_quiet} more in the last {now - self._ff_t:.0f} s)" if self._ff_quiet else ""
                    log.warning("ffmpeg: %s%s", s, more)
                    self._ff_t, self._ff_quiet = now, 0
                else:
                    self._ff_quiet += 1

    async def _stop_proc(self, why: str):
        p = self.proc
        if not p or p.returncode is not None:
            return
        log.info("stopping ffmpeg (%s)", why)
        try:
            p.send_signal(signal.SIGINT)   # closes the current segment properly
            await asyncio.wait_for(p.wait(), 5)
        except asyncio.TimeoutError:
            p.kill()
            await p.wait()
        except ProcessLookupError:
            pass

    def _drop_if_empty(self, ses: Path | None):
        if ses and ses.exists() and not any(ses.glob("seg_*.ts")):
            shutil.rmtree(ses, ignore_errors=True)
            log.info("removed empty session %s", ses.name)

    async def supervise(self):
        while True:
            await asyncio.sleep(0.5)
            async with self.lock:
                await self._tick()

    async def _tick(self):
        self._timers()
        if not self.wanted:
            if self.proc and self.proc.returncode is None:
                await self._stop_proc("stop requested")
            if self.proc and self.proc.returncode is not None:
                self._drop_if_empty(self.session)
                self.proc = None
            return
        if self.proc is None:
            if time.time() >= self.next_try:
                try:
                    await self._start()
                except Exception as e:   # noqa: BLE001
                    self.last_error = f"start failed: {e}"
                    log.error(self.last_error)
                    self._backoff()
            return
        if self.proc.returncode is not None:
            tail = " | ".join(list(self.stderr)[-3:])
            up = time.time() - self.started
            self.last_error = f"ffmpeg exited rc={self.proc.returncode} after {up:.0f}s: {tail}"[:400]
            log.warning("AUTO-RESTART: %s", self.last_error)
            self._drop_if_empty(self.session)
            self.proc = None
            self.restarts += 1
            if self.segments > 0 and up > 60:
                self.fails = 0
            self._backoff()
            return
        # progress = index.csv grows (a line per closed segment)
        try:
            size = (self.session / "index.csv").stat().st_size
        except OSError:
            size = 0
        if size != self.csv_size:
            try:   # one line per closed segment
                with open(self.session / "index.csv", "rb") as f:
                    f.seek(self.csv_size)
                    self.segments += f.read(size - self.csv_size).count(b"\n") if size > self.csv_size else 1
            except OSError:
                self.segments += 1
            self.csv_size = size
            self.last_seg_t = time.time()
        grace = 20 if self.segments == 0 else self.rc["stall_sec"]
        if time.time() - self.last_seg_t > grace:
            log.warning("AUTO-RESTART: no new segment for %.0f s", time.time() - self.last_seg_t)
            await self._stop_proc("stall")

    def _backoff(self):
        r = self.rc["retry_sec"]
        self.next_try = time.time() + r[min(self.fails, len(r) - 1)]
        self.fails += 1

    # ---- retention -------------------------------------------------------------------------------
    async def retention(self):
        while True:
            try:
                await self._retention_once()
            except Exception as e:   # noqa: BLE001
                log.error("retention: %s", e)
            await asyncio.sleep(10)

    async def _retention_once(self):
        st = shutil.disk_usage(self.root)
        s = self.cfg["storage"]
        keep = float(s.get("keep_free_gb", 900)) * 1e9
        self.disk = {"free_gb": round(st.free / 1e9, 1), "total_gb": round(st.total / 1e9, 1),
                     "keep_free_gb": round(keep / 1e9, 1)}
        now = time.time()
        hours = float(s.get("retention_hours") or 0)
        cutoff = now - hours * 3600 if hours > 0 else 0.0           # age rule
        floor = now - 600                                           # space rule never takes the last 10 min
        # never delete what the playout is still going to play
        p = await sock_call(config.path(self.cfg["playout"]["socket"]), "status", 1.0)
        if p.get("ok") and p.get("src_time"):
            cutoff = min(cutoff, p["src_time"] - 60)
            floor = min(floor, p["src_time"] - 60)
        need = keep - st.free                                       # bytes to free for the space rule
        if need > 0 and now - self._space_log > 60:
            self._space_log = now
            log.warning("disk: %.1f GB free < keep %.0f GB: deleting the oldest recordings",
                        st.free / 1e9, keep / 1e9)
        if keep >= st.total * 0.9 and now - self._space_log > 60:
            self._space_log = now
            log.warning("disk: keep_free_gb %.0f GB is %.0f%% of the disk: nearly every recording will be deleted",
                        keep / 1e9, keep / st.total * 100)
        n, freed, oldest, short = await asyncio.to_thread(self._delete_old, cutoff, need, floor, self.session)
        self.oldest = oldest
        if n and need > 0:   # space rule: rare, always worth a line
            log.info("retention: deleted %d segment(s), %.1f GB (free space)", n, freed / 1e9)
        elif n:              # age rule: ~10 segments every pass, summed into one line per 10 min
            self._ret_n += n
            self._ret_bytes += freed
        if self._ret_n and now - self._ret_t >= 600:
            log.info("retention: deleted %d segment(s), %.1f GB in the last %.0f min (older than %s)",
                     self._ret_n, self._ret_bytes / 1e9, (now - self._ret_t) / 60,
                     time.strftime("%H:%M:%S", time.localtime(cutoff)))
            self._ret_n, self._ret_bytes, self._ret_t = 0, 0, now
        elif not self._ret_n:
            self._ret_t = now
        if short and now - self._short_log > 300:
            self._short_log = now
            log.warning("disk: still %.1f GB below keep_free_gb, the rest is protected "
                        "(playhead / last 10 min)", (need - freed) / 1e9)

    def _delete_old(self, cutoff: float, need: float, floor: float,
                    current: Path | None) -> tuple[int, int, float, bool]:
        """Oldest first: a segment goes if it is older than cutoff (age), or while `need` bytes are still to
        be freed and it is older than floor (space). Returns (count, bytes, oldest kept mtime, space short)."""
        n, freed, oldest, short = 0, 0, 0.0, False
        for ses in sorted(p for p in self.root.iterdir() if p.is_dir() and (p / "session.json").exists()):
            for f in sorted(ses.glob("seg_*.ts")):
                try:
                    st = f.stat()
                except OSError:
                    continue
                space = freed < need and st.st_mtime < floor
                if not (st.st_mtime < cutoff or space) or n >= 3000:
                    oldest = st.st_mtime
                    short = freed < need and n < 3000
                    break
                f.unlink(missing_ok=True)
                n += 1
                freed += st.st_size
            if ses != current and not any(ses.glob("seg_*.ts")) and time.time() - ses.stat().st_mtime > 60:
                shutil.rmtree(ses, ignore_errors=True)
            if oldest:
                break
        return n, freed, oldest, short

    # ---- health line every 5 min (read by the log summary) ------------------------------------------
    async def health(self):
        seg0, t0 = self.segments, time.time()
        while True:
            await asyncio.sleep(HEALTH_SEC)
            now = time.time()
            segs, dt = self.segments - seg0, now - t0
            if segs < 0:   # a new session started in between
                segs = self.segments
            seg0, t0 = self.segments, now
            d = self.disk
            disk = f"disk free {d.get('free_gb', 0):.0f} GB, oldest kept " + \
                (time.strftime("%m-%d %H:%M", time.localtime(self.oldest)) if self.oldest else "-")
            running = self.proc is not None and self.proc.returncode is None
            if not self.wanted:
                log.info("health: not recording (stopped), %s", disk)
                continue
            if not running:
                log.warning("health: recording wanted but ffmpeg is not running (%s), %s",
                            self.last_error or "starting", disk)
                continue
            expect = dt * FPS / SEG_FRAMES
            bad = self.no_signal or segs < expect * 0.98 or segs > expect * 1.02
            (log.warning if bad else log.info)(
                "health: session %s, %d segment(s) in %.0f s (expected %.0f), input %s, restarts %d, %s",
                self.session.name if self.session else "-", segs, dt, expect,
                "NO SIGNAL" if self.no_signal else "ok", self.restarts, disk)

    # ---- control ---------------------------------------------------------------------------------
    def status(self) -> dict:
        running = self.proc is not None and self.proc.returncode is None
        age = time.time() - self.last_seg_t if running else None
        return {
            "ok": True, "wanted": self.wanted, "running": running,
            "recording": running and self.segments > 0 and age is not None and age < 3.5,
            "session": self.session.name if self.session else None,
            "uptime": round(time.time() - self.started, 1) if running else 0,
            "segments": self.segments, "last_segment_age": round(age, 2) if age is not None else None,
            "no_signal": self.no_signal, "restarts": self.restarts, "last_error": self.last_error,
            "device": self.cfg["channels"]["record_input"], "disk": self.disk, "oldest": self.oldest,
            "until": self.until, "remaining": round(self.until - time.time(), 1) if self.wanted and self.until else None,
            "by": self.by, "by_name": self.by_name, "next": self._next(), "handled": sorted(self.handled),
            "default_minutes": self.rc["default_minutes"], "extend_minutes": self.rc["extend_minutes"],
            "stderr": list(self.stderr)[-20:],
        }

    def _next(self):
        now = time.time()
        for o in schedule.upcoming(self.sched, now):
            if o["start"] > now and not o["skipped"] and o["key"] not in self.handled:
                return o
        return None

    def command(self, line: str) -> dict:
        cmd, *a = line.split()
        now = time.time()
        if cmd == "start":
            if a and a[0] == "open":
                until = None
            else:
                minutes = float(a[0]) if a else self.rc["default_minutes"]
                if not 0 < minutes <= 24 * 60:
                    return {"ok": False, "error": "minutes: 1 .. 1440"}
                until = now + minutes * 60
            if self.wanted:   # already recording: just the new length
                self.until, self.by, self.by_name = until, "manual", ""
                self._save_wanted()
            else:
                self._set(True, until)
        elif cmd == "stop":
            # interrupting a scheduled run: its occurrence stays handled, so it does not restart
            for o in schedule.active(self.sched, now):
                self.handled.setdefault(o["key"], o["end"])
            self._set(False, None)
        elif cmd == "extend":
            if not self.wanted:
                return {"ok": False, "error": "녹화 중이 아닙니다"}
            if self.until is not None:
                self.until = max(self.until, now) + float(a[0] if a else self.rc["extend_minutes"]) * 60
                self._save_wanted()
        elif cmd == "openend":
            if not self.wanted:
                return {"ok": False, "error": "녹화 중이 아닙니다"}
            self.until = None
            self._save_wanted()
        else:
            return {"ok": False, "error": "unknown command"}
        log.info("command: %s -> %s", line, "off" if not self.wanted else
                 "on, until " + time.strftime("%H:%M:%S", time.localtime(self.until)) if self.until else "on, open end")
        return {"ok": True, "wanted": self.wanted, "until": self.until}

    async def handle(self, reader, writer):
        try:
            while line := await reader.readline():
                cmd = line.decode().strip()
                if cmd in ("", "status"):
                    reply = self.status()
                else:
                    try:
                        async with self.lock:
                            reply = self.command(cmd)
                    except (ValueError, IndexError) as e:
                        reply = {"ok": False, "error": f"bad command: {e}"}
                writer.write((json.dumps(reply) + "\n").encode())
                await writer.drain()
        except (ConnectionError, asyncio.IncompleteReadError):
            pass
        finally:
            writer.close()


async def main():
    cfg = config.load()
    rec = Recorder(cfg)
    rec.root.mkdir(parents=True, exist_ok=True)
    sock = config.path(cfg["recorder"]["socket"])
    sock.parent.mkdir(parents=True, exist_ok=True)
    sock.unlink(missing_ok=True)
    server = await asyncio.start_unix_server(rec.handle, path=str(sock))
    os.chmod(sock, 0o660)
    log.info("tm-recorder: input '%s' -> %s (recording %s)", cfg["channels"]["record_input"], rec.root,
             ("until " + time.strftime("%H:%M:%S", time.localtime(rec.until)) if rec.until else "on, open end")
             if rec.wanted else "off")
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for s in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(s, stop.set)
    tasks = [asyncio.create_task(rec.supervise()), asyncio.create_task(rec.retention()),
             asyncio.create_task(rec.health())]
    await stop.wait()
    for t in tasks:
        t.cancel()
    server.close()
    await rec._stop_proc("service stop")
    sock.unlink(missing_ok=True)
    log.info("tm-recorder stopped")


if __name__ == "__main__":
    asyncio.run(main())
