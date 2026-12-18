"""Shared helpers: frame math, logging with an in-memory ring (log viewer), unix-socket JSON client."""
import asyncio
import collections
import json
import logging
import sys
import time

FPS = 30000 / 1001


def idx_of_time(t: float) -> int:
    return round(t * FPS)


class RingHandler(logging.Handler):
    def __init__(self, n=2000):
        super().__init__()
        self.ring = collections.deque(maxlen=n)

    def emit(self, rec):
        self.ring.append({"t": rec.created, "lvl": rec.levelname, "src": rec.name, "msg": rec.getMessage()})


RING = RingHandler()


def setup_logging(name: str):
    fmt = logging.Formatter("%(asctime)s %(levelname)s %(name)s: %(message)s")
    h = logging.StreamHandler(sys.stderr)
    h.setFormatter(fmt)
    root = logging.getLogger()
    root.handlers[:] = [h, RING]
    root.setLevel(logging.INFO)
    logging.getLogger("uvicorn.access").setLevel(logging.WARNING)
    return logging.getLogger(name)


async def sock_call(path: str, line: str, timeout: float = 2.0) -> dict:
    """One request/response over a unix socket speaking 'command line' -> 'JSON line'."""
    try:
        r, w = await asyncio.wait_for(asyncio.open_unix_connection(str(path)), timeout)
    except (OSError, asyncio.TimeoutError) as e:
        return {"ok": False, "error": f"unreachable: {e.__class__.__name__}", "down": True}
    try:
        w.write((line.strip() + "\n").encode())
        await w.drain()
        data = await asyncio.wait_for(r.readline(), timeout)
        return json.loads(data or b"{}") if data else {"ok": False, "error": "no reply", "down": True}
    except (OSError, asyncio.TimeoutError, ValueError) as e:
        return {"ok": False, "error": f"{e.__class__.__name__}", "down": True}
    finally:
        w.close()


def now() -> float:
    return time.time()
