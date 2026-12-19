"""timemachine.json loader. Missing keys fall back to DEFAULTS (deep merge).

All three services (tm-recorder, tm-playout via run_playout, tm-api) read the same file.
Relative paths are relative to the project folder.
"""
import copy
import json
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CONFIG_PATH = Path(os.environ.get("TM_CONFIG", ROOT / "timemachine.json"))

DEFAULTS = {
    # shown in the UI header; role is informative (main / backup)
    "system": {"name": "MAIN", "role": "main"},
    "http": {"host": "0.0.0.0", "port": 8400},
    # OSC over UDP (Stream Deck / Companion): commands in on listen_port, feedback to <sender>:send_port
    "osc": {"enabled": True, "host": "0.0.0.0", "listen_port": 8401, "send_port": 8402},
    "data_dir": "data",             # ui.json (mode, marks), schedules.json, sys_hist.json
    "storage": {
        "root": "/mnt/raid0_old/timeshift",   # recording path (one folder per session)
        "retention_hours": 3.0,     # recordings older than this are deleted; 0 = no age limit
        # free space to keep on the recording disk: below it the oldest recordings are deleted until it is
        # free again (never what the playout still has to play, never the last 10 min)
        "keep_free_gb": 900,
    },
    # channel plan: DeckLink device names as `ffmpeg -sources decklink` lists them
    "channels": {
        "record_input": "DeckLink Duo (1)",
        "playout_output": "DeckLink Duo (2)",
        "monitor_input": "DeckLink Duo (3)",   # loopback of the playout output ("" = no PGM return)
    },
    "recorder": {
        "socket": "run/recorder.sock",
        "state": "data/recorder.state",
        # "intra": MPEG-2 4:2:2 I-frame only (every frame decodable alone: the playout follows the
        #          file being written frame by frame -> ~1 s minimum delay, exact seeks / stills)
        # "xdcam50": MPEG-2 4:2:2 long GOP 15, 50 Mb/s (half the disk, ~3.5 s minimum delay)
        "codec": "intra",
        "video_bitrate": "100M",       # intra only; xdcam50 is always 50M
        "threads": 8,
        "default_minutes": 120,      # START button: recording length (open end is a separate button)
        "extend_minutes": 10,        # +10 button
        "stall_sec": 8,              # no new segment for this long -> restart
        "retry_sec": [2, 3, 5, 8, 10],
    },
    "playout": {
        "binary": "playout/build/tm-playout",
        "socket": "run/playout.sock",
        "state": "data/playout.state",
        "min_delay": 2.0,
        "max_delay": 10800.0,
        "start_delay": 10.0,
        "filler": "hold",            # gap / underrun: hold (last picture) | black
        "freeze": "field",           # paused picture: field (no flicker) | frame
        "preroll": 5,
        "lead": 6,
        "decoders": 2,
        "preview_shm": "/dev/shm/tm_pgm",   # PGM preview tap (preview.pgm_source "playout")
    },
    # previews go through MediaMTX (RTSP in, WebRTC/WHEP out); they never touch the air path
    "preview": {
        "enabled": True,
        "rtsp_base": "rtsp://127.0.0.1:8554",
        "webrtc_port": 8889,
        "input_path": "tm_in",
        "pgm_path": "tm_pgm",
        # PLAYHEAD preview: "playout" = the frames tm-playout hands to the card (shared memory, no SDI
        # needed); "decklink" = SDI loopback into channels.monitor_input
        "pgm_source": "playout",
    },
    # main/backup: forward operator commands to the other system (not frame-accurate)
    "peer": {"url": "", "mirror": False},
    "ui": {"direct_seek": False, "scene_seconds": 5},
}


def _merge(base: dict, over: dict) -> dict:
    out = copy.deepcopy(base)
    for k, v in (over or {}).items():
        out[k] = _merge(out[k], v) if isinstance(v, dict) and isinstance(out.get(k), dict) else v
    return out


def load() -> dict:
    try:
        user = json.loads(CONFIG_PATH.read_text())
    except FileNotFoundError:
        user = {}
    st = user.get("storage") or {}
    if "min_free_gb" in st and "keep_free_gb" not in st:   # old name
        st["keep_free_gb"] = st["min_free_gb"]
    return _merge(DEFAULTS, user)


def data(name: str) -> Path:
    return path(load()["data_dir"]) / name


def path(p: str) -> Path:
    q = Path(p)
    return q if q.is_absolute() else ROOT / q
