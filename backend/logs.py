"""Reading the three service logs (logs/api.log, playout.log, recorder.log) for the web page.

Both run.sh and the systemd units append each service's stderr to logs/<name>.log, so the files are
the one place every line ends up. Python services write
    2026-12-19 10:02:05,268 INFO api: message
tm-playout writes
    2026-12-19 13:46:18.210 message          (builds before 2026-12-19: "13:46:18.210 message", no date)
and every 5 s a status JSON line ("{...}"). Playout lines carry no level: it is derived from the text.

tail()     newest lines of one or more sources, filtered (level, text, status lines), merged by time.
summary()  what the playout did in the last N hours: counters from the status lines + events.
"""
import datetime as dt
import json
import os
import re
from pathlib import Path

from . import config

SOURCES = ("api", "playout", "recorder")
LEVELS = {"DEBUG": 10, "STATUS": 15, "INFO": 20, "WARNING": 30, "ERROR": 40, "CRITICAL": 50}

_PY = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d),(\d{3}) (\w+) ([\w.]+): (.*)$")
_PO_DATE = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d)\.(\d{3}) (.*)$")
_PO_TIME = re.compile(r"^(\d\d):(\d\d):(\d\d)\.(\d{3}) (.*)$")

# playout text -> level (first match wins)
_PO_ERR = re.compile(r"underrun|failed|not found|no output interface|^decode |unreachable|dropped frame")
_PO_WARN = re.compile(r"^filler|^drift|cannot read|unreadable|^tail: .*(dropped|stopped growing)|"
                      r"^\[\w+ @|odd frame count|recalibrating|cache trim took|^exec |output stopped|"
                      r"playback stopped")


def log_path(src: str) -> Path:
    return config.path("logs") / f"{src}.log"


def _rev_lines(path: Path, budget: int):
    """Lines of a file from the end backwards, reading at most `budget` bytes."""
    try:
        f = open(path, "rb")
    except OSError:
        return
    with f:
        f.seek(0, os.SEEK_END)
        pos, rest, read = f.tell(), b"", 0
        while pos > 0 and read < budget:
            n = min(65536, pos)
            pos -= n
            f.seek(pos)
            buf = f.read(n) + rest
            read += n
            parts = buf.split(b"\n")
            rest = parts[0]
            for ln in reversed(parts[1:]):
                if ln:
                    yield ln.decode("utf-8", "replace")
        if pos == 0 and rest:
            yield rest.decode("utf-8", "replace")


def _po_level(msg: str) -> str:
    if msg.startswith("{"):
        return "STATUS"
    if _PO_ERR.search(msg):
        return "ERROR"
    if _PO_WARN.search(msg):
        return "WARNING"
    return "INFO"


def _entries(src: str, budget: int):
    """Parsed entries of one source, newest first: {t, lvl, src, msg}. Lines without a timestamp
    belong to the entry above them: a Python traceback is joined to its message; in the playout log
    (ffmpeg's own lines, the 'exec' line of run_playout) each becomes an entry at that time."""
    path = log_path(src)
    try:
        day = dt.date.fromtimestamp(path.stat().st_mtime)   # date of the newest undated playout line
    except OSError:
        return
    later_tod = None   # time of day of the line after this one (undated playout lines)
    extra: list[str] = []
    for ln in _rev_lines(path, budget):
        m = _PY.match(ln)
        if m:
            t = dt.datetime.strptime(m[1], "%Y-%m-%d %H:%M:%S").timestamp() + int(m[2]) / 1000
            msg = m[5] + ("".join("\n" + x for x in reversed(extra)) if extra else "")
            extra = []
            yield {"t": t, "lvl": m[3], "src": src, "msg": msg}
            continue
        m = _PO_DATE.match(ln)
        if m:
            t = dt.datetime.strptime(m[1], "%Y-%m-%d %H:%M:%S").timestamp() + int(m[2]) / 1000
            msg = m[3]
            day, later_tod = dt.date.fromtimestamp(t), None
        else:
            m = _PO_TIME.match(ln)
            if not m:
                extra.append(ln)
                continue
            tod = int(m[1]) * 3600 + int(m[2]) * 60 + int(m[3])
            if later_tod is not None and tod > later_tod + 60:   # walked back over midnight
                day -= dt.timedelta(days=1)
            later_tod = tod
            t = dt.datetime.combine(day, dt.time()).timestamp() + tod + int(m[4]) / 1000
            msg = m[5]
        for x in extra:   # newer than this line, newest first
            yield {"t": t, "lvl": _po_level(x), "src": src, "msg": x}
        extra = []
        yield {"t": t, "lvl": _po_level(msg), "src": src, "msg": msg}


def tail(sources=SOURCES, n=300, level="", q="", status=False, budget=16 << 20) -> list[dict]:
    """Newest `n` entries (oldest first) of the given sources that pass the filters. level: minimum
    level name; q: case-insensitive text (any of the words separated by '|'); status: include playout
    status JSON lines. Each source reads at most `budget` bytes from its end."""
    lv = LEVELS.get(level.upper(), 0) if level else 0
    words = [w.strip().lower() for w in q.split("|") if w.strip()]
    out = []
    for src in sources:
        if src not in SOURCES:
            continue
        k = 0
        for e in _entries(src, budget):
            if e["lvl"] == "STATUS" and not status:
                continue
            if LEVELS.get(e["lvl"], 20) < lv:
                continue
            if words and not any(w in e["msg"].lower() or w in src for w in words):
                continue
            out.append(e)
            k += 1
            if k >= n:
                break
    out.sort(key=lambda e: e["t"])
    return out[-n:]


# ---- playout summary ---------------------------------------------------------------------------------
_COUNTERS = ("underruns", "late", "dropped", "holds", "slips")
_CMD = re.compile(r"^cmd: (\w+)")
_COMMIT = re.compile(r"^commit ([\w-]+):")
_RESTART = re.compile(r"^exec |^output started on")
_SHAPE = re.compile(r"\d+(\.\d+)?|0x[0-9a-f]+")


def _note(notable: list, e: dict):
    """Consecutive lines of the same shape (numbers ignored) become one entry with a count."""
    shape = _SHAPE.sub("#", e["msg"])
    if notable and notable[-1]["shape"] == shape:
        notable[-1].update(count=notable[-1]["count"] + 1, last=e["t"], last_msg=e["msg"])
    else:
        notable.append({"t": e["t"], "lvl": e["lvl"], "msg": e["msg"], "shape": shape, "count": 1,
                        "last": e["t"], "last_msg": e["msg"]})


def summary(hours: float = 1.0) -> dict:
    hours = min(max(hours, 0.1), 24.0)
    now = dt.datetime.now().timestamp()
    since = now - hours * 3600
    status: list[dict] = []
    events: list[dict] = []
    for e in _entries("playout", 512 << 20):
        if e["t"] < since:
            break
        if e["lvl"] == "STATUS":
            try:
                s = json.loads(e["msg"])
            except ValueError:
                continue
            s["_t"] = e["t"]
            status.append(s)
        else:
            events.append(e)
    status.reverse()
    events.reverse()

    # counters are per process: a drop to a smaller value = the playout restarted
    tot = {k: 0 for k in _COUNTERS + ("mismatches",)}
    prev: dict = {}
    gaps = []
    delays, drifts, decode, seek, buffered, queue, errors = [], [], [], [], [], [], {}
    paused = notok = 0
    for i, s in enumerate(status):
        cur = {k: s.get(k, 0) for k in _COUNTERS}
        cur["mismatches"] = (s.get("tail") or {}).get("mismatches", 0)
        for k, v in cur.items():
            if k in prev:
                tot[k] += v - prev[k] if v >= prev[k] else v
        prev = cur
        if i and s["_t"] - status[i - 1]["_t"] > 15:
            gaps.append({"from": status[i - 1]["_t"], "to": s["_t"]})
        if not s.get("ok", True):
            notok += 1
        if s.get("error"):
            errors[s["error"]] = errors.get(s["error"], 0) + 1
        if s.get("rate") == 0:
            paused += 1
        for arr, k in ((delays, "delay"), (drifts, "drift"), (decode, "decode_ms"), (seek, "seek_first_ms"),
                       (buffered, "buffered"), (queue, "queue")):
            if isinstance(s.get(k), (int, float)):
                arr.append(s[k])

    cmds: dict = {}
    commits: dict = {}
    notable = []
    restarts = 0
    kinds = {"filler": 0, "underrun": 0, "late_dropped": 0, "decode_error": 0, "tail_drop": 0,
             "index_unreadable": 0, "ffmpeg_warning": 0, "drift": 0, "failure": 0}
    for e in events:
        m = e["msg"]
        if c := _CMD.match(m):
            cmds[c[1]] = cmds.get(c[1], 0) + 1
            continue
        if c := _COMMIT.match(m):
            commits[c[1]] = commits.get(c[1], 0) + 1
            if c[1] in ("drift-slip", "min-delay-repeat"):
                _note(notable, e)
            continue
        if m.startswith("output started on"):
            restarts += 1
        if m.startswith("filler"):
            kinds["filler"] += 1
        elif m.startswith("underrun"):
            kinds["underrun"] += 1
        elif m.startswith("output:") and ("late" in m or "dropped" in m):
            kinds["late_dropped"] += 1
        elif m.startswith("decode "):
            kinds["decode_error"] += 1
        elif m.startswith("tail:") and "dropped" in m:
            kinds["tail_drop"] += 1
        elif "cannot read" in m or "unreadable" in m:
            kinds["index_unreadable"] += 1
        elif m.startswith("["):
            kinds["ffmpeg_warning"] += 1
        elif m.startswith("drift"):
            kinds["drift"] += 1
        elif "failed" in m or "not found" in m:
            kinds["failure"] += 1
        if e["lvl"] in ("WARNING", "ERROR") or _RESTART.search(m) or m.startswith("restored"):
            _note(notable, e)
    for x in notable:
        del x["shape"]

    def rng(a):
        return {"min": min(a), "max": max(a), "last": a[-1]} if a else None

    covered = (status[-1]["_t"] - status[0]["_t"]) if len(status) > 1 else 0
    problems, warnings = [], []
    if tot["underruns"] or kinds["underrun"]:
        problems.append(f"underrun {max(tot['underruns'], kinds['underrun'])}")
    if tot["dropped"]:
        problems.append(f"dropped {tot['dropped']}")
    if tot["late"]:
        problems.append(f"late {tot['late']}")
    if kinds["failure"] or notok:
        problems.append(f"error {kinds['failure'] + notok}")
    if errors:
        problems.append("status error: " + ", ".join(errors))
    if kinds["decode_error"]:
        problems.append(f"decode error {kinds['decode_error']}")
    if kinds["filler"] or tot["holds"]:
        warnings.append(f"filler {kinds['filler']} (hold frames {tot['holds']})")
    if tot["slips"]:
        warnings.append(f"repeat/slip {tot['slips']}")
    if restarts:
        warnings.append(f"playout (re)start {restarts}")
    if gaps:
        warnings.append(f"status gaps {len(gaps)}")
    if tot["mismatches"] or kinds["tail_drop"]:
        warnings.append(f"tail drop {max(tot['mismatches'], kinds['tail_drop'])}")
    if kinds["index_unreadable"]:
        warnings.append(f"index unreadable {kinds['index_unreadable']}")
    if not status:
        problems.append("no status lines (playout not running?)")
    elif now - status[-1]["_t"] > 15:
        problems.append(f"last status {now - status[-1]['_t']:.0f} s ago (playout stopped?)")

    last = status[-1] if status else {}
    return {
        "hours": hours, "since": since, "now": now,
        "verdict": "bad" if problems else "warn" if warnings else "ok",
        "problems": problems, "warnings": warnings,
        "samples": len(status), "covered_sec": round(covered),
        "counters": tot, "gaps": gaps, "paused_pct": round(100 * paused / len(status), 1) if status else 0,
        "delay": rng(delays), "drift": rng(drifts), "decode_ms": rng(decode), "seek_first_ms": rng(seek),
        "buffered": rng(buffered), "queue": rng(queue),
        "ref_locked": last.get("ref_locked"), "errors": errors,
        "commands": dict(sorted(cmds.items(), key=lambda x: -x[1])),
        "commits": dict(sorted(commits.items(), key=lambda x: -x[1])),
        "events": kinds, "restarts": restarts,
        "notable": notable[-60:], "notable_total": len(notable),
    }
