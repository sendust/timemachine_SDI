"""tm-api: web UI backend. Talks to tm-playout and tm-recorder over their unix sockets; never on the
air path (if this process dies, recording and output go on).

Also runs the PGM return preview (monitor input -> MediaMTX) and the scene analysis.
"""
import asyncio
import collections
import contextlib
import json
import os
import shutil
import time
import urllib.request
from contextlib import asynccontextmanager

import av
import psutil
import uvicorn
from fastapi import FastAPI, HTTPException, Request
from fastapi.responses import FileResponse, Response, StreamingResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel

from . import config, frames, logs, osc, pgmtap, scenes, schedule, sysinfo
from .common import FPS, RING, setup_logging, sock_call

log = setup_logging("api")
CFG = config.load()
PLAYOUT = config.path(CFG["playout"]["socket"])
RECORDER = config.path(CFG["recorder"]["socket"])
WWW = config.ROOT / "www"


class State:
    playout: dict = {"ok": False, "down": True}
    recorder: dict = {"ok": False, "down": True}
    sys: dict = {}
    monitor: dict = {"running": False, "restarts": 0, "last_error": ""}
    clients = 0


S = State()

# ---- operating mode + mark list (data/ui.json, shared by every UI client) ----------------------------
# mode "onair": every control is refused here, on the server (not only greyed out in the page), except
# the mode switch itself. "search": the operator may scrub, seek, edit marks.
UI_PATH = config.data("ui.json")


def _load_ui() -> dict:
    d = {"mode": "search", "marks": [], "next_id": 1, "cue": None}
    try:
        d |= json.loads(UI_PATH.read_text())
    except (OSError, ValueError):
        pass
    if d["mode"] not in ("onair", "search"):
        d["mode"] = "search"
    return d


UI = _load_ui()
UI_REV = [1]


def _save_ui():
    UI_PATH.parent.mkdir(parents=True, exist_ok=True)
    tmp = UI_PATH.with_suffix(".tmp")
    tmp.write_text(json.dumps(UI, ensure_ascii=False, indent=1))
    tmp.replace(UI_PATH)
    UI_REV[0] += 1


def guard():
    if UI["mode"] == "onair":
        raise HTTPException(423, "ON AIR 모드: 조작이 잠겨 있습니다 (SEARCH 모드로 전환하세요)")


def cue_armed() -> bool:
    return bool(UI.get("cue")) or bool(S.playout.get("ok") and S.playout.get("armed_at"))


def guard_cue():
    """scheduled start armed: the paused position is the cue, nothing may move it (tm-playout would also
    drop the arm on any transport command)"""
    if cue_armed():
        raise HTTPException(423, "예약 송출 대기 중: 조작이 잠겨 있습니다 (CANCEL 또는 TAKE NOW)")


# ---- PGM preview -> MediaMTX ---------------------------------------------------------------------------
# source "playout": the frames tm-playout hands to the card (shared memory, backend/pgmtap.py);
# source "decklink": SDI loopback into channels.monitor_input. Either way the air path never waits on it.
# 960x540 (the top field at half width) at 4 Mb/s: 640x360 at 1 Mb/s was too soft to judge the picture
PREVIEW_ENC = ["-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-g", "30",
               "-b:v", "4M", "-maxrate", "5M", "-bufsize", "4M",
               "-c:a", "libopus", "-b:a", "96k"]


async def monitor_loop():
    pv = CFG["preview"]
    src = pv.get("pgm_source", "decklink")
    dev = CFG["channels"]["monitor_input"]
    if not pv["enabled"] or (src == "decklink" and not dev):
        return
    S.monitor["source"] = src
    out = ["-f", "rtsp", "-rtsp_transport", "tcp", f"{pv['rtsp_base']}/{pv['pgm_path']}"]
    tail = collections.deque(maxlen=20)
    while True:
        feeder, fds = None, []
        if src == "playout":
            pw, ph = pgmtap.ring_geometry(CFG["playout"]["preview_shm"])
            vr, vw = os.pipe()
            ar, aw = os.pipe()
            fds = [vr, ar]
            args = ["ffmpeg", "-hide_banner", "-nostdin", "-loglevel", "warning",
                    "-f", "rawvideo", "-pix_fmt", "uyvy422", "-s", f"{pw}x{ph}", "-framerate", "30000/1001",
                    "-probesize", "32", "-analyzeduration", "0", "-thread_queue_size", "64", "-i", f"pipe:{vr}",
                    "-f", "s32le", "-ar", "48000", "-ch_layout", "7.1", "-probesize", "32", "-analyzeduration", "0", "-thread_queue_size", "64", "-i", f"pipe:{ar}",
                    "-filter_complex", "[0:v]format=yuv420p,setfield=prog[v];[1:a]pan=stereo|c0=c0|c1=c1[a]",
                    "-map", "[v]", "-map", "[a]", *PREVIEW_ENC, *out]
            what = f"playout {CFG['playout']['preview_shm']} {pw}x{ph}"
        else:
            args = ["ffmpeg", "-hide_banner", "-nostdin", "-loglevel", "warning",
                    "-f", "decklink", "-format_code", "Hi59", "-channels", "8", "-i", dev,
                    "-filter_complex", "[0:v]field=type=top,scale=960:540,format=yuv420p[v];[0:a]pan=stereo|c0=c0|c1=c1[a]",
                    "-map", "[v]", "-map", "[a]", *PREVIEW_ENC, *out]
            what = dev
        t = time.time()
        p = await asyncio.create_subprocess_exec(*args, stdin=asyncio.subprocess.DEVNULL, pass_fds=fds,
                                                 stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.PIPE)
        if src == "playout":
            os.close(vr)
            os.close(ar)
            feeder = pgmtap.Feeder(CFG["playout"]["preview_shm"], vw, aw, pw, ph)
            feeder.start()
        S.monitor["running"] = True
        log.info("PGM preview: %s -> %s", what, pv["pgm_path"])
        try:
            while line := await p.stderr.readline():
                tail.append(line.decode("utf-8", "replace").rstrip())
            await p.wait()
        except asyncio.CancelledError:
            p.terminate()
            with contextlib.suppress(Exception):
                await asyncio.wait_for(p.wait(), 3)
            raise
        finally:
            if feeder:
                feeder.stop()
        err = feeder.error if feeder and feeder.error else ""
        S.monitor.update(running=False, restarts=S.monitor["restarts"] + 1,
                         last_error=f"rc={p.returncode}: {' | '.join(list(tail)[-2:])} {err}"[:300])
        log.warning("PGM preview exited (%s), restarting", S.monitor["last_error"])
        await asyncio.sleep(3 if time.time() - t > 30 else 8)


# ---- status pollers ---------------------------------------------------------------------------------
async def poll_playout():
    while True:
        S.playout = await sock_call(PLAYOUT, "status", 1.0)
        cue_watch()
        await asyncio.sleep(0.2)


def cue_watch():
    """the armed start fired in tm-playout (it does not need this process): log it and go ON AIR.
    Also when tm-api was down at that moment (checked on the first poll after it starts)."""
    cue, p = UI.get("cue"), S.playout
    if not cue or not p.get("ok") or p.get("armed_at") or time.time() - cue.get("since", 0) < 1.0:
        return
    f = p.get("fired") or {}
    UI["cue"] = None
    if abs(f.get("target", 0) - cue["at"]) < 0.01:
        err = (f["air"] - f["target"]) * 1000
        log.info("CUE fired: %s on air at %s (%+.1f ms), src %s",
                 cue.get("label") or "playhead", _clock_str(f["air"]), err, f.get("src"))
        if UI["mode"] != "onair":
            UI["mode"] = "onair"
            log.info("MODE -> ONAIR (scheduled start)")
    else:
        log.warning("CUE %s lost: tm-playout is no longer armed (cancelled there, or restarted after the time)",
                    _clock_str(cue["at"]))
    _save_ui()


SYS = sysinfo.SysInfo(hist_file=config.data("sys_hist.json"))
FRAMES = frames.Frames()


def _block_dev(path: str) -> str | None:
    """Kernel name (sdb, md0, nvme0n1...) of the block device holding path, for its I/O counters."""
    try:
        st = os.stat(path)
        name = os.path.basename(os.path.realpath(f"/sys/dev/block/{os.major(st.st_dev)}:{os.minor(st.st_dev)}"))
        if not os.path.exists(f"/sys/block/{name}"):   # a partition: count the whole disk
            parent = os.path.basename(os.path.dirname(os.path.realpath(f"/sys/class/block/{name}")))
            name = parent if os.path.exists(f"/sys/block/{parent}") else name
        return name
    except OSError:
        return None


def _rec_rate_gbh(session: str | None) -> float | None:
    """Recording rate in GB/hour from the newest closed segments of the session (VBR: measured, not
    assumed). The last file is still being written and is left out."""
    if not session:
        return None
    d = os.path.join(CFG["storage"]["root"], session)
    try:
        names = sorted(n for n in os.listdir(d) if n.startswith("seg_") and n.endswith(".ts"))[-61:-1]
        sizes = [os.path.getsize(os.path.join(d, n)) for n in names]
    except OSError:
        return None
    if len(sizes) < 5:
        return None
    return sum(sizes) / (len(sizes) * 1.001) * 3600 / 1e9


# fallback before a session has 5 segments: typical rate of the configured codec
_CODEC_GBH = {"intra": 45.0, "xdcam50": 26.0}


async def poll_slow():
    proc = psutil.Process()
    rate = {"gbh": None, "at": 0.0}
    dev, ios = _block_dev(CFG["storage"]["root"]), collections.deque()
    while True:
        S.recorder = await sock_call(RECORDER, "status", 1.0)
        try:
            du = shutil.disk_usage(CFG["storage"]["root"])
            disk = {"free_gb": round(du.free / 1e9, 1), "total_gb": round(du.total / 1e9, 1), "dev": dev}
        except OSError:
            disk = {}
        io = psutil.disk_io_counters(perdisk=True).get(dev) if dev else None
        now = time.monotonic()
        # averaged over 10 s: writes reach the array in page-cache flush bursts, a 1 s sample is mostly 0
        if io:
            ios.append((now, io))
            while now - ios[0][0] > 10.5:
                ios.popleft()
        if io and len(ios) > 1:
            t0, p0 = ios[0]
            dt = now - t0
            disk["read_mbs"] = round((io.read_bytes - p0.read_bytes) / dt / 1e6, 1)
            disk["write_mbs"] = round((io.write_bytes - p0.write_bytes) / dt / 1e6, 1)
            disk["busy"] = round(min(100, (io.busy_time - p0.busy_time) / (dt * 10)), 1) if hasattr(io, "busy_time") else None
        if time.monotonic() - rate["at"] > 30:   # every 30 s (lists the session folder)
            rate["at"] = time.monotonic()
            g = await asyncio.to_thread(_rec_rate_gbh, S.recorder.get("session"))
            rate["gbh"] = g if g else rate["gbh"]
        gbh = rate["gbh"] or _CODEC_GBH.get(CFG["recorder"].get("codec", "intra"), 45.0)
        if disk.get("free_gb") is not None:
            disk["rec_gbh"] = round(gbh, 1)
            disk["rec_gbh_measured"] = rate["gbh"] is not None
            disk["hours_left"] = round(disk["free_gb"] / gbh, 1)   # until full if nothing were deleted
            keep = float(CFG["storage"].get("keep_free_gb", 900))
            disk["keep_free_gb"] = keep
            disk["hours_to_purge"] = round(max(0.0, disk["free_gb"] - keep) / gbh, 1)   # until auto delete starts
        snap = SYS.snapshot
        vm = psutil.virtual_memory()
        S.sys = snap | {"cpu": snap.get("cpu_percent", 0), "mem": vm.percent, "mem_used": vm.total - vm.available,
                        "disk": disk, "load": os.getloadavg(), "api_rss_mb": round(proc.memory_info().rss / 1e6),
                        "hist_last": SYS.hist[-1] if SYS.hist else None}
        await asyncio.sleep(1.0)


# ---- OSC (Stream Deck / Companion): same paths as the web page (lock, mirror, log) --------------------
class _OscReq:
    """stands in for the HTTP request: who() logs 'osc:<ip>', mirror() forwards to the Backup"""
    def __init__(self, ip):
        self.headers = {}
        self.client = type("C", (), {"host": f"osc:{ip}"})()


def _num(args, i=0, default=None):
    a = args[i] if len(args) > i else None
    return float(a) if isinstance(a, (int, float)) and not isinstance(a, bool) else default


async def osc_handle(verb: str, args: list, ip: str) -> str | None:
    req = _OscReq(ip)
    try:
        if verb in ("/play", "/pause", "/toggle", "/live"):
            await playout_cmd(verb[1:], Cmd(), req)
        elif verb == "/delay":
            d = _num(args)
            if d is None:
                return "delay: seconds"
            await playout_cmd("delay", Cmd(arg=f"{d:.3f}"), req)
        elif verb == "/jump":
            d = _num(args)
            if d is None:
                return "jump: seconds"
            await playout_cmd("rel", Cmd(arg=f"{d:.3f}"), req)
        elif verb == "/step":
            await playout_cmd("step", Cmd(arg=int(_num(args, 0, 1))), req)
        elif verb == "/seek":
            t = _clock_today(str(args[0]) if args else "")
            if t is None:
                return "seek: HH:MM:SS[.ff]"
            await playout_cmd("seek", Cmd(arg=f"{t:.3f}"), req)
        elif verb == "/mark":
            if not S.playout.get("ok"):
                return "playout down"
            await add_mark(MarkReq(idx=int(S.playout["src"]), text=str(args[0]) if args else ""), req)
        elif verb == "/mark/go":
            n = int(_num(args, 0, 0))
            if not 1 <= n <= len(UI["marks"]):
                return f"mark {n}: {len(UI['marks'])} marks"
            await playout_cmd("seek_idx", Cmd(arg=UI["marks"][n - 1]["idx"]), req)
        elif verb == "/mode":
            m = str(args[0]).lower() if args else ""
            if m not in ("onair", "search"):
                return "mode: onair | search"
            await set_mode(ModeReq(mode=m), req)
        elif verb == "/cue/arm":   # s "HH:MM:SS[;ff]" [i mark number]: the paused PLAYHEAD, or that mark
            c = str(args[0]) if args else ""
            n = int(_num(args, 1, 0))
            mid = None
            if n:
                if not 1 <= n <= len(UI["marks"]):
                    return f"mark {n}: {len(UI['marks'])} marks"
                mid = UI["marks"][n - 1]["id"]
            await arm_cue(CueReq(clock=c, mark_id=mid), req)
        elif verb == "/cue/cancel":
            await cancel_cue(req)
        elif verb == "/cue/take":
            await take_cue(req)
        elif verb == "/mode/toggle":
            await set_mode(ModeReq(mode="search" if UI["mode"] == "onair" else "onair"), req)
        elif verb == "/rec/start":
            if args and str(args[0]).lower() == "open":
                await recorder_cmd("start", req, RecReq(open_end=True))
            else:
                await recorder_cmd("start", req, RecReq(minutes=_num(args)))
        elif verb in ("/rec/stop", "/rec/openend"):
            await recorder_cmd(verb[5:], req, RecReq())
        elif verb == "/rec/extend":
            await recorder_cmd("extend", req, RecReq(minutes=_num(args)))
        else:
            return f"unknown address {osc.PREFIX}{verb}"
    except HTTPException as e:
        return str(e.detail)
    return None


def _clock_today(txt: str) -> float | None:
    """'HH:MM:SS[.ff]' (ff = frame) -> unix time today, or yesterday when that is still ahead of now"""
    import re
    m = re.fullmatch(r"(\d{1,2}):(\d{2}):(\d{2})(?:[.:](\d{1,2}))?", txt.strip())
    if not m:
        return None
    h, mi, se, ff = int(m[1]), int(m[2]), int(m[3]), int(m[4] or 0)
    lt = time.localtime()
    t = time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, h, mi, se, 0, 0, -1)) + ff / FPS
    return t - 86400 if t > time.time() else t


_OUT_HIST: collections.deque = collections.deque(maxlen=40)   # (t, holds, underruns) for /output


def _clock_str(t: float) -> str:
    return time.strftime("%H:%M:%S", time.localtime(t)) + f".{min(29, int((t % 1) * FPS)):02d}"


def osc_state() -> dict:
    p, r = S.playout, S.recorder
    st = {"/name": CFG["system"]["name"], "/mode": "ONAIR" if UI["mode"] == "onair" else "SEARCH",
          "/onair": int(UI["mode"] == "onair"), "/marks": len(UI["marks"])}
    cue = UI.get("cue")
    st["/cue/state"] = "ARMED" if cue else "IDLE"
    st["/cue/at"] = _clock_str(cue["at"])[:8] if cue else ""
    st["/cue/remain"] = time.strftime("%H:%M:%S", time.gmtime(max(0, cue["at"] - time.time()))) if cue else ""
    if p.get("ok"):
        prep = bool(p.get("pending"))
        nxt = p.get("pending_rate", -1)
        nxt = p["rate"] if nxt is None or nxt < 0 else nxt
        st["/state"] = ("PREP_PLAY" if nxt else "PREP_PAUSE") if prep else ("PLAY" if p["rate"] else "PAUSE")
        st["/rate"], st["/pending"] = int(p["rate"]), int(prep)
        d = max(0.0, p["delay"])
        st["/delay"] = f"{int(d // 3600):02d}:{int(d // 60) % 60:02d}:{int(d) % 60:02d}.{min(29, int((d % 1) * FPS)):02d}"
        st["/delay_sec"] = round(float(d), 1)
        st["/src"] = _clock_str(p["src_time"])
        now = time.time()
        _OUT_HIST.append((now, p["holds"], p["underruns"]))
        old = next((h for h in _OUT_HIST if h[0] >= now - 5), _OUT_HIST[0])
        st["/output"] = "UNDERRUN" if p["underruns"] > old[2] else "HOLD" if p["holds"] > old[1] else "OK"
        st["/ref"] = int(bool(p.get("ref_locked")))
    else:
        st.update({"/state": "DOWN", "/rate": 0, "/pending": 0, "/output": "DOWN"})
    if r.get("ok"):
        on = bool(r.get("wanted"))
        st["/rec/state"] = ("REC" if r.get("recording") else "ERR") if on else "STOP"
        st["/rec"] = int(on)
        rem = r.get("remaining")
        st["/rec/remain"] = "" if not on else "OPEN" if rem is None else time.strftime("%H:%M:%S", time.gmtime(max(0, rem)))
        st["/rec/end"] = time.strftime("%H:%M", time.localtime(r["until"])) if on and r.get("until") else ""
    else:
        st.update({"/rec/state": "ERR", "/rec": 0})
    return st


OSC = osc.OscServer(CFG["osc"], osc_handle, osc_state) if CFG["osc"]["enabled"] else None


@asynccontextmanager
async def lifespan(app):
    SYS.start()
    if OSC:
        await OSC.start()
    tasks = [asyncio.create_task(f()) for f in (poll_playout, poll_slow, monitor_loop)]
    log.info("tm-api on :%d (%s)", CFG["http"]["port"], CFG["system"]["name"])
    yield
    for t in tasks:
        t.cancel()
    await asyncio.gather(*tasks, return_exceptions=True)
    if OSC:
        OSC.stop()
    SYS.stop()


api = FastAPI(title="timemachine", lifespan=lifespan)


@api.middleware("http")
async def revalidate_static(request: Request, call_next):
    """JS / CSS: the browser asks every time (ETag -> 304), so a new build is never run as a stale copy."""
    r = await call_next(request)
    if request.url.path.endswith((".js", ".css")):
        r.headers["Cache-Control"] = "no-cache"
    return r


# ---- REST ---------------------------------------------------------------------------------------------
def ui_config() -> dict:
    pv = CFG["preview"]
    return {"system": CFG["system"], "channels": CFG["channels"], "ui": CFG["ui"],
            "playout": {k: CFG["playout"][k] for k in ("min_delay", "max_delay")},
            "retention_hours": CFG["storage"]["retention_hours"],
            "preview": {"enabled": pv["enabled"], "port": pv["webrtc_port"],
                        "input": pv["input_path"], "pgm": pv["pgm_path"], "pgm_source": pv.get("pgm_source", "decklink")},
            "peer": {"url": CFG["peer"]["url"], "mirror": CFG["peer"]["mirror"]}, "fps": [30000, 1001]}


@api.get("/api/v1/config")
async def get_config():
    return ui_config()


@api.get("/api/v1/state")
async def get_state():
    return {"playout": S.playout, "recorder": S.recorder, "sys": S.sys, "monitor": S.monitor, "t": time.time()}


@api.get("/api/v1/events")
async def events(request: Request):
    async def gen():
        S.clients += 1
        try:
            n = 0
            yield f"event: config\ndata: {json.dumps(ui_config())}\n\n"
            while not await request.is_disconnected():
                ev = S.playout | {"t": time.time(), "mode": UI["mode"], "ui_rev": UI_REV[0], "cue": UI.get("cue")}
                yield f"event: playout\ndata: {json.dumps(ev)}\n\n"
                if n % 5 == 0:
                    rec = {k: v for k, v in S.recorder.items() if k != "stderr"}
                    yield f"event: slow\ndata: {json.dumps({'recorder': rec, 'sys': S.sys, 'monitor': S.monitor})}\n\n"
                n += 1
                await asyncio.sleep(0.2)
        finally:
            S.clients -= 1
    return StreamingResponse(gen(), media_type="text/event-stream", headers={"Cache-Control": "no-cache"})


class Cmd(BaseModel):
    arg: str | float | int | None = None
    then: str | None = None   # seek / seek_idx / rel: "play" | "pause" after the jump


PLAYOUT_VERBS = {"delay", "live", "pause", "play", "toggle", "seek", "seek_idx", "step", "rel"}


def _mirror(path: str, body: dict, method: str = "POST"):
    url = CFG["peer"]["url"].rstrip("/")
    req = urllib.request.Request(f"{url}/api/v1/{path}", data=json.dumps(body).encode(),
                                 headers={"content-type": "application/json", "x-tm-mirror": "1"}, method=method)
    try:
        urllib.request.urlopen(req, timeout=1.5).read()
    except Exception as e:   # noqa: BLE001
        log.warning("peer mirror %s failed: %s", path, e)


def mirror(request: Request, path: str, body: dict, method: str = "POST"):
    if CFG["peer"]["mirror"] and CFG["peer"]["url"] and not request.headers.get("x-tm-mirror"):
        asyncio.get_running_loop().run_in_executor(None, _mirror, path, body, method)


def who(request: Request) -> str:
    return "peer" if request.headers.get("x-tm-mirror") else (request.client.host if request.client else "?")


class ModeReq(BaseModel):
    mode: str


@api.post("/api/v1/mode")
async def set_mode(b: ModeReq, request: Request):
    if b.mode not in ("onair", "search"):
        raise HTTPException(400, "mode: onair | search")
    if b.mode == "onair" and cue_armed():
        raise HTTPException(423, "예약 송출 대기 중: 지금 시작하려면 TAKE NOW, 예약을 풀려면 CANCEL")
    r = await _go_mode(b.mode, request)
    mirror(request, "mode", {"mode": b.mode})
    return r


async def _go_mode(mode: str, request) -> dict:
    b = ModeReq(mode=mode)
    if UI["mode"] != b.mode:
        UI["mode"] = b.mode
        _save_ui()
        log.info("MODE -> %s (from %s)", b.mode.upper(), who(request))
    # going ON AIR = the PGM plays on from where the playhead stands (it may be paused after searching).
    # Done here, not in the page: also on the Backup (mode is mirrored) and whichever client switched.
    played = None
    if b.mode == "onair":
        st = await sock_call(PLAYOUT, "status", 1.0)
        if st.get("ok") and st.get("rate") == 1 and not st.get("pending"):
            # already playing: no command (every commit re-syncs audio with a fade-in)
            return {"ok": True, "mode": UI["mode"], "played": False}
        r = await sock_call(PLAYOUT, "play", 1.0)
        played = bool(r.get("ok"))
        log.info("ON AIR: playout play -> %s", "ok" if played else r.get("error"))
    return {"ok": True, "mode": UI["mode"], "played": played}


class MarkReq(BaseModel):
    idx: int | None = None
    text: str | None = None


@api.get("/api/v1/marks")
async def get_marks():
    return {"marks": UI["marks"], "rev": UI_REV[0], "mode": UI["mode"]}


@api.post("/api/v1/marks")
async def add_mark(b: MarkReq, request: Request):
    guard()
    if b.idx is None:
        raise HTTPException(400, "idx required")
    m = {"id": UI["next_id"], "idx": int(b.idx), "text": (b.text or "")[:200], "created": time.time()}
    UI["next_id"] += 1
    UI["marks"].append(m)
    UI["marks"].sort(key=lambda x: x["idx"])
    _save_ui()
    log.info("mark %d added at %d (from %s)", m["id"], m["idx"], who(request))
    return m


@api.patch("/api/v1/marks/{mid}")
async def edit_mark(mid: int, b: MarkReq, request: Request):
    guard()
    m = next((x for x in UI["marks"] if x["id"] == mid), None)
    if not m:
        raise HTTPException(404, "no such mark")
    if b.text is not None:
        m["text"] = b.text[:200]
    if b.idx is not None:
        m["idx"] = int(b.idx)
        UI["marks"].sort(key=lambda x: x["idx"])
    _save_ui()
    log.info("mark %d edited (from %s): idx %d text %r", mid, who(request), m["idx"], m["text"])
    return m


@api.delete("/api/v1/marks")
async def clear_marks(request: Request):
    guard()
    n = len(UI["marks"])
    UI["marks"] = []
    _save_ui()
    log.info("all marks cleared: %d (from %s)", n, who(request))
    return {"ok": True, "deleted": n}


@api.delete("/api/v1/marks/{mid}")
async def del_mark(mid: int, request: Request):
    guard()
    n = len(UI["marks"])
    UI["marks"] = [x for x in UI["marks"] if x["id"] != mid]
    if len(UI["marks"]) == n:
        raise HTTPException(404, "no such mark")
    _save_ui()
    log.info("mark %d deleted (from %s)", mid, who(request))
    return {"ok": True}


@api.post("/api/v1/playout/{verb}")
async def playout_cmd(verb: str, b: Cmd, request: Request):
    if verb not in PLAYOUT_VERBS:
        raise HTTPException(404, "unknown command")
    guard()
    guard_cue()
    if b.then not in (None, "play", "pause"):
        raise HTTPException(400, "then: play | pause")
    line = " ".join(str(x) for x in (verb, b.arg, b.then) if x is not None)
    r = await sock_call(PLAYOUT, line)
    log.info("playout %s (from %s) -> %s", line, who(request), "ok" if r.get("ok") else r.get("error"))
    if not r.get("ok"):
        raise HTTPException(503 if r.get("down") else 400, r.get("error", "failed"))
    mirror(request, f"playout/{verb}", {"arg": b.arg, "then": b.then})
    return r


# ---- scheduled start (cue): the paused PLAYHEAD starts playing at a set time ----------------------------
# tm-playout holds the time (play_at) and fires on the out frame that airs then: frame accurate and
# independent of this process. Here: validation, the lock, log, mirror, and ON AIR once it fired.
class CueReq(BaseModel):
    at: float | None = None       # unix time
    clock: str | None = None      # or "HH:MM:SS[;ff]": the next such time (today, else tomorrow)
    idx: int | None = None        # cue this frame first (seek_idx .. pause); none = the paused PLAYHEAD
    mark_id: int | None = None    # or this mark's frame (its memo is the label)
    label: str | None = None


def _clock_next(txt: str) -> float | None:
    t = _clock_today(txt)
    if t is None:
        return None
    while t < time.time() + 1:
        t += 86400
    return t


def _cue_limit() -> float:
    """longest delay the cue may have when it starts: the playout's max delay and the age retention"""
    lim = float(CFG["playout"]["max_delay"])
    ret = float(CFG["storage"].get("retention_hours") or 0) * 3600
    return min(lim, ret) if ret > 0 else lim


@api.post("/api/v1/cue")
async def arm_cue(b: CueReq, request: Request):
    guard()
    if cue_armed():
        raise HTTPException(409, "이미 예약되어 있습니다 (CANCEL 후 다시)")
    at = b.at if b.at is not None else _clock_next(b.clock or "")
    if at is None:
        raise HTTPException(400, "예약 시각: HH:MM:SS[;ff]")
    if not time.time() + 3 <= at <= time.time() + 86400:
        raise HTTPException(400, "예약 시각은 3초 뒤 ~ 24시간 안")
    idx, label = b.idx, (b.label or "")[:200]
    if b.mark_id is not None:
        n, m = next(((i + 1, x) for i, x in enumerate(UI["marks"]) if x["id"] == b.mark_id), (0, None))
        if not m:
            raise HTTPException(404, "no such mark")
        idx, label = m["idx"], label or f"MARK {n}" + (f" {m['text']}" if m["text"] else "")
    if idx is not None:
        r = await sock_call(PLAYOUT, f"seek_idx {int(idx)} pause", 1.0)
        if not r.get("ok"):
            raise HTTPException(503 if r.get("down") else 400, r.get("error", "seek failed"))
        log.info("CUE: playout seek_idx %d pause (from %s)", idx, who(request))
    st = {}
    for _ in range(40):   # the seek commits once its segment is decoded (<= 1.5 s)
        st = await sock_call(PLAYOUT, "status", 1.0)
        if not st.get("ok") or (not st.get("pending") and (idx is None or abs(st["src"] - int(idx)) <= 1)):
            break
        await asyncio.sleep(0.1)
    if not st.get("ok"):
        raise HTTPException(503, "playout 연결 없음")
    if st.get("pending") or st.get("rate") != 0:
        raise HTTPException(409, "PAUSE 상태에서만 예약할 수 있습니다 (시작 프레임에 정지하세요)")
    then = at - st["src_time"]
    if then > _cue_limit() - 60:
        raise HTTPException(409, f"예약 시각에는 지연이 {then / 3600:.2f}시간: 한도 {_cue_limit() / 3600:.2f}시간"
                                 " (기록이 지워지거나 최대 지연을 넘습니다) - 1분 여유 필요")
    r = await sock_call(PLAYOUT, f"play_at {at:.3f}", 1.0)
    if not r.get("ok"):
        raise HTTPException(409, f"playout: {r.get('error', 'failed')}")
    UI["cue"] = {"at": at, "idx": st["src"], "label": label, "by": who(request), "since": time.time()}
    _save_ui()
    log.info("CUE armed: %s (%s) plays at %s, delay then %.1f s (from %s)", label or "PLAYHEAD",
             _clock_str(st["src_time"]), _clock_str(at), then, who(request))
    mirror(request, "cue", {"at": at, "idx": st["src"], "label": label})
    return UI["cue"]


@api.delete("/api/v1/cue")
async def cancel_cue(request: Request):
    cue = UI.get("cue")
    r = await sock_call(PLAYOUT, "cancel_at", 1.0)
    UI["cue"] = None
    _save_ui()
    if not cue and not r.get("ok"):
        raise HTTPException(409, "예약 없음")
    log.info("CUE %s cancelled (from %s), playout -> %s", _clock_str(cue["at"]) if cue else "?", who(request),
             "ok" if r.get("ok") else r.get("error"))
    mirror(request, "cue", {}, "DELETE")
    return {"ok": True}


@api.post("/api/v1/cue/take")
async def take_cue(request: Request):
    """start now instead of at the set time: cancel the arm, then ON AIR (= play from the cue frame)"""
    cue = UI.get("cue")
    if not cue_armed():
        raise HTTPException(409, "예약 없음")
    await sock_call(PLAYOUT, "cancel_at", 1.0)
    UI["cue"] = None
    _save_ui()
    log.info("CUE TAKE NOW (set for %s, from %s)", _clock_str(cue["at"]) if cue else "?", who(request))
    r = await _go_mode("onair", request)
    mirror(request, "cue/take", {})
    return r


@api.get("/api/v1/gaps")
async def gaps(a: int, b: int):
    r = await sock_call(PLAYOUT, f"gaps {a} {b}")
    if not r.get("ok"):
        raise HTTPException(503, r.get("error", "playout down"))
    return r


class RecReq(BaseModel):
    minutes: float | None = None   # start: None = default length; extend: None = default step
    open_end: bool = False         # start: no end


@api.post("/api/v1/recorder/{cmd}")
async def recorder_cmd(cmd: str, request: Request, b: RecReq | None = None):
    """start / extend / openend are allowed in ON AIR (they only keep the recording going);
    stop is not."""
    if cmd not in ("start", "stop", "extend", "openend"):
        raise HTTPException(404, "unknown command")
    if cmd == "stop":
        guard()
    b = b or RecReq()
    line = cmd
    if cmd == "start":
        line += " open" if b.open_end else (f" {b.minutes:g}" if b.minutes else "")
    elif cmd == "extend" and b.minutes:
        line += f" {b.minutes:g}"
    r = await sock_call(RECORDER, line)
    log.info("recorder %s (from %s) -> %s", line, who(request), r)
    if not r.get("ok"):
        raise HTTPException(503 if r.get("down") else 400, r.get("error", "recorder down"))
    S.recorder = await sock_call(RECORDER, "status", 1.0)
    mirror(request, f"recorder/{cmd}", b.model_dump())
    return r


# ---- scheduled recordings (data/schedules.json; tm-recorder watches the file) -----------------------
def _sched_view():
    items = schedule.load()
    handled = set(S.recorder.get("handled") or [])
    up = [o | {"handled": o["key"] in handled} for o in schedule.upcoming(items)[:12]]
    return {"items": items, "upcoming": up}


@api.get("/api/v1/schedules")
async def get_schedules():
    return _sched_view()


class SchedPut(BaseModel):
    items: list[dict]


@api.put("/api/v1/schedules")
async def put_schedules(b: SchedPut, request: Request):
    guard()
    now = time.time()
    try:
        items = [schedule.normalize(x | {"id": x.get("id") or f"s{int(now * 1000) % 10**9}{i}"})
                 for i, x in enumerate(b.items)]
    except (ValueError, KeyError, TypeError) as e:
        raise HTTPException(400, f"일정 형식: {e}")
    for x in items:   # skips of past occurrences are no longer needed
        x["skip"] = [k for k in x["skip"] if k > now - 86400 * 2]
    schedule.save(items)
    log.info("schedules saved (from %s): %s", who(request),
             "; ".join(f"{x['name'] or x['id']} {schedule.describe(x)}" + ("" if x["enabled"] else " off")
                       for x in items) or "none")
    mirror(request, "schedules", {"items": items}, method="PUT")
    return _sched_view()


class SkipReq(BaseModel):
    id: str
    start: int
    skip: bool = True


@api.post("/api/v1/schedules/skip")
async def skip_occurrence(b: SkipReq, request: Request):
    """Skip (or un-skip) one coming occurrence of a schedule; the schedule itself stays."""
    guard()
    items = schedule.load()
    for x in items:
        if x["id"] == b.id:
            x["skip"] = sorted((set(x["skip"]) | {b.start}) if b.skip else (set(x["skip"]) - {b.start}))
            break
    else:
        raise HTTPException(404, "no such schedule")
    schedule.save(items)
    log.info("schedule %s: occurrence %s %s (from %s)", b.id, time.strftime("%m-%d %H:%M", time.localtime(b.start)),
             "skipped" if b.skip else "restored", who(request))
    mirror(request, "schedules/skip", b.model_dump())
    return _sched_view()


@api.get("/api/v1/recorder/stderr")
async def recorder_stderr():
    r = await sock_call(RECORDER, "status")
    return {"lines": r.get("stderr", [])}


class ScenesReq(BaseModel):
    frame: int
    before: float = 5
    after: float = 5


_scene_lock = asyncio.Semaphore(2)   # analysis is ffmpeg on the same disks: at most two at a time


@api.get("/api/v1/sys/history")
async def sys_history():
    return {"hist": SYS.history()}


@api.get("/api/v1/frame")
async def frame(idx: int, exact: int = 0):
    """JPEG still of timeline frame idx (exact=0: its GOP's I-frame, for fast scrubbing). Read-only, so
    allowed in ON AIR too; x-idx = the frame actually shown."""
    r = await sock_call(PLAYOUT, f"seg {idx}", 1.0)
    if not r.get("ok"):
        raise HTTPException(503 if r.get("down") else 404, r.get("error", "not recorded"))
    try:
        jpg, k = await asyncio.wrap_future(FRAMES.get(r["path"], idx - r["first"], bool(exact)))
    except (LookupError, OSError, av.error.FFmpegError) as e:
        raise HTTPException(404, str(e))
    return Response(jpg, media_type="image/jpeg",
                    headers={"x-idx": str(r["first"] + k), "cache-control": "max-age=3600"})


@api.post("/api/v1/scenes")
async def scenes_api(b: ScenesReq):
    guard()
    edge = S.playout.get("edge") or 0
    async with _scene_lock:
        try:
            r = await scenes.analyse(PLAYOUT, b.frame, b.before, b.after, edge)
        except scenes.SceneError as e:
            raise HTTPException(400, str(e))
    cuts = sum(1 for _, s in r["frames"] if s >= 0.3)
    log.info("scenes around %d: %d frames, %d cuts>=0.3 in %.2fs", b.frame, len(r["frames"]), cuts, r["elapsed"])
    return r


@api.get("/api/v1/logs")
async def get_logs(src: str = "api,playout,recorder", n: int = 300, level: str = "", q: str = "",
                   status: bool = False):
    """Newest lines of the service logs (logs/<src>.log), merged by time and filtered: level = minimum
    level (INFO, WARNING, ERROR), q = text ('a|b' = either), status = include playout status JSON."""
    n = min(max(n, 1), 5000)
    srcs = [s for s in src.split(",") if s in logs.SOURCES]
    lines = await asyncio.to_thread(logs.tail, srcs, n, level, q, status)
    if not lines and "api" in srcs and not logs.log_path("api").exists():   # no log file: this process's ring
        lines = list(RING.ring)[-n:]
    return {"lines": lines}


@api.get("/api/v1/logs/summary")
async def get_log_summary(hours: float = 1.0):
    """What tm-playout did in the last `hours` (0.1 .. 24): counters, delay/drift range, events."""
    return await asyncio.to_thread(logs.summary, hours)


@api.get("/")
async def index():
    return FileResponse(WWW / "index.html", headers={"Cache-Control": "no-cache"})


api.mount("/", StaticFiles(directory=WWW), name="www")


def main():
    uvicorn.run(api, host=CFG["http"]["host"], port=CFG["http"]["port"], log_config=None,
                timeout_graceful_shutdown=2)


if __name__ == "__main__":
    main()
