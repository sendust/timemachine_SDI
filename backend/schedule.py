"""Scheduled recordings: data/schedules.json, edited by tm-api, read by tm-recorder (mtime watch).

A schedule = {"id", "name", "enabled", "days": [0..6] (Mon=0, all 7 = every day), "start": "HH:MM",
"minutes": length, "skip": [occurrence start (unix)]}. Times are the server's local time.
An occurrence = one run of a schedule: (schedule, start unix, end unix), key "<id>@<start>".
"""
import json
import time
from datetime import datetime, timedelta
from pathlib import Path

from . import config

PATH = config.data("schedules.json")
DAYS = "월화수목금토일"


def load(path: Path = PATH) -> list[dict]:
    try:
        return [normalize(s) for s in json.loads(path.read_text())]
    except (OSError, ValueError, TypeError, KeyError):
        return []


def save(items: list[dict], path: Path = PATH):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(items, ensure_ascii=False, indent=1))
    tmp.replace(path)


def normalize(s: dict) -> dict:
    hh, mm = (int(x) for x in str(s["start"]).split(":")[:2])
    if not (0 <= hh < 24 and 0 <= mm < 60):
        raise ValueError("start: HH:MM")
    days = sorted({int(d) for d in s.get("days", range(7))})
    if not days or any(d < 0 or d > 6 for d in days):
        raise ValueError("days: 0 (월) .. 6 (일), 하나 이상")
    minutes = int(s.get("minutes", 120))
    if not 1 <= minutes <= 24 * 60:
        raise ValueError("minutes: 1 .. 1440")
    return {"id": str(s["id"]), "name": str(s.get("name", ""))[:60], "enabled": bool(s.get("enabled", True)),
            "days": days, "start": f"{hh:02d}:{mm:02d}", "minutes": minutes,
            "skip": sorted({int(x) for x in s.get("skip", [])})}


def occurrences(s: dict, t_from: float, t_to: float):
    """Occurrences of s whose [start, end) overlaps [t_from, t_to), in order (disabled ones too)."""
    hh, mm = (int(x) for x in s["start"].split(":"))
    day = datetime.fromtimestamp(t_from - s["minutes"] * 60).replace(hour=0, minute=0, second=0, microsecond=0)
    end_day = datetime.fromtimestamp(t_to)
    while day <= end_day:
        st = day.replace(hour=hh, minute=mm)
        if st.weekday() in s["days"]:
            a = st.timestamp()   # local wall time (DST-safe through datetime)
            b = a + s["minutes"] * 60
            if b > t_from and a < t_to:
                yield {"id": s["id"], "name": s["name"], "start": a, "end": b, "key": f"{s['id']}@{int(a)}",
                       "skipped": int(a) in s["skip"]}
        day += timedelta(days=1)


def active(items: list[dict], now: float | None = None) -> list[dict]:
    now = time.time() if now is None else now
    return [o for s in items if s["enabled"] for o in occurrences(s, now, now + 0.001)]


def upcoming(items: list[dict], now: float | None = None, horizon_days: int = 8) -> list[dict]:
    """Enabled occurrences not yet ended, soonest first (active ones included)."""
    now = time.time() if now is None else now
    out = [o for s in items if s["enabled"] for o in occurrences(s, now, now + horizon_days * 86400)]
    return sorted(out, key=lambda o: o["start"])


def describe(s: dict) -> str:
    d = "매일" if len(s["days"]) == 7 else "".join(DAYS[i] for i in s["days"])
    return f"{d} {s['start']} {s['minutes']}분"
