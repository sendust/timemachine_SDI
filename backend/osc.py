"""OSC 1.0 over UDP (Stream Deck via Bitfocus Companion, TouchOSC, ESP32, ...), part of tm-api.

Listens on osc.listen_port (default 8401); feedback goes to the sender's IP at osc.send_port (default
8402) unless /timemachine/subscribe names another port. Every command goes through the same code as the
web page: ON AIR lock (refused -> /timemachine/error), Backup mirroring, log line "(from osc:<ip>)".

Commands (arguments in [ ] are optional; numbers may be int or float):
  /timemachine/play | /pause | /toggle | /live
  /timemachine/delay      f seconds              play at this delay
  /timemachine/jump       f seconds              relative jump (+ forward), keeps play/pause
  /timemachine/step       [i frames]             default +1, pauses
  /timemachine/seek       s "HH:MM:SS[.ff]"      clock time (today; a time ahead of now = yesterday)
  /timemachine/mark       [s text]               mark at the playhead
  /timemachine/mark/go    i n                    jump to mark n (1-based, list order)
  /timemachine/mode       s onair|search         /timemachine/mode/toggle
  /timemachine/cue/arm    s "HH:MM:SS[;ff]" [i mark n]   scheduled start of the paused playhead (or mark n)
  /timemachine/cue/cancel | /cue/take            drop the schedule / start now (ON AIR)
  /timemachine/rec/start  [i minutes | s "open"] default length = recorder.default_minutes
  /timemachine/rec/stop | /rec/extend [i minutes] | /rec/openend
  /timemachine/status                            full state once to the sender
  /timemachine/subscribe  [i port]               push changes for 10 min (resend to keep it)
  /timemachine/unsubscribe

Feedback (only changed values are sent; /status and a new subscribe send everything):
  /timemachine/state      s PLAY | PAUSE | PREP_PLAY | PREP_PAUSE | DOWN    (PREP = 준비 중)
  /timemachine/rate i 0|1   /timemachine/pending i 0|1
  /timemachine/delay      s "HH:MM:SS.ff"      /timemachine/delay_sec f
  /timemachine/src        s "HH:MM:SS.ff" (clock time on air)
  /timemachine/mode       s ONAIR | SEARCH     /timemachine/onair i 0|1
  /timemachine/output     s OK | HOLD | UNDERRUN (last 5 s)   /timemachine/ref i 0|1
  /timemachine/rec/state  s REC | STOP | ERR   /timemachine/rec i 0|1
  /timemachine/rec/remain s "HH:MM:SS" | "OPEN" | ""          /timemachine/rec/end s "HH:MM" | ""
  /timemachine/marks      i count              /timemachine/name s system name
  /timemachine/cue/state  s ARMED | IDLE       /timemachine/cue/at s "HH:MM:SS"   /cue/remain s "HH:MM:SS"
  /timemachine/error      s message (reply to a refused command, sender only)
"""
from __future__ import annotations

import asyncio
import logging
import struct
import time
from typing import Awaitable, Callable

log = logging.getLogger("osc")
PREFIX = "/timemachine"
SUB_TTL = 600
BURST = 24          # feedback packets per destination per tick (small receivers drop bursts)
TICK = 0.25


# ---------------------------------------------------------------- codec (same as svcr2026 osc.py)
def _pad(b: bytes) -> bytes:
    return b + b"\0" * (4 - len(b) % 4)


def _read_str(data: bytes, i: int) -> tuple[str, int]:
    end = data.index(b"\0", i)
    return data[i:end].decode("utf-8", "replace"), (end + 4) & ~3


def encode(address: str, *args) -> bytes:
    tags, body = ",", b""
    for a in args:
        if isinstance(a, bool):
            tags += "T" if a else "F"
        elif isinstance(a, int):
            tags += "i"
            body += struct.pack(">i", a)
        elif isinstance(a, float):
            tags += "f"
            body += struct.pack(">f", a)
        else:
            tags += "s"
            body += _pad(str(a).encode())
    return _pad(address.encode()) + _pad(tags.encode()) + body


def decode(data: bytes) -> list[tuple[str, list]]:
    """[(address, args)], bundles unpacked recursively."""
    if data.startswith(b"#bundle\0"):
        out, i = [], 16
        while i + 4 <= len(data):
            (n,) = struct.unpack(">i", data[i:i + 4])
            out += decode(data[i + 4:i + 4 + n])
            i += 4 + n
        return out
    addr, i = _read_str(data, 0)
    args: list = []
    if i < len(data) and data[i:i + 1] == b",":
        tags, i = _read_str(data, i)
        for t in tags[1:]:
            if t == "i":
                args.append(struct.unpack(">i", data[i:i + 4])[0]); i += 4
            elif t == "f":
                args.append(struct.unpack(">f", data[i:i + 4])[0]); i += 4
            elif t == "s":
                s, i = _read_str(data, i); args.append(s)
            elif t == "T":
                args.append(True)
            elif t == "F":
                args.append(False)
            elif t == "h":
                args.append(struct.unpack(">q", data[i:i + 8])[0]); i += 8
            elif t == "d":
                args.append(struct.unpack(">d", data[i:i + 8])[0]); i += 8
    return [(addr, args)]


# ---------------------------------------------------------------- server
class OscServer(asyncio.DatagramProtocol):
    """handle(address_without_prefix, args, ip) -> error text or None;  state() -> {address: value}"""

    def __init__(self, cfg: dict, handle: Callable[[str, list, str], Awaitable[str | None]],
                 state: Callable[[], dict]):
        self.host, self.port, self.send_port = cfg.get("host", "0.0.0.0"), int(cfg["listen_port"]), int(cfg["send_port"])
        self.handle, self.state = handle, state
        self.tr: asyncio.DatagramTransport | None = None
        self.subs: dict[tuple[str, int], dict] = {}   # dest -> {"until": t, "last": {addr: value}}
        self.task: asyncio.Task | None = None

    async def start(self):
        loop = asyncio.get_running_loop()
        try:
            self.tr, _ = await loop.create_datagram_endpoint(lambda: self, local_addr=(self.host, self.port))
        except OSError as e:
            log.error("OSC bind udp/%d failed: %s", self.port, e)
            return
        log.info("OSC listening on udp/%d, feedback to <sender>:%d", self.port, self.send_port)
        self.task = asyncio.create_task(self._feedback())

    def stop(self):
        if self.task:
            self.task.cancel()
        if self.tr:
            self.tr.close()

    # -- input
    def datagram_received(self, data, addr):
        try:
            msgs = decode(data)
        except Exception:   # noqa: BLE001
            log.warning("OSC: bad packet from %s", addr[0])
            return
        for a, args in msgs:
            asyncio.create_task(self._one(a, args, addr))

    async def _one(self, a: str, args: list, addr):
        ip = addr[0]
        if not a.startswith(PREFIX + "/"):
            return
        verb = a[len(PREFIX):]
        if verb == "/subscribe":
            port = int(args[0]) if args and isinstance(args[0], (int, float)) and not isinstance(args[0], bool) else self.send_port
            new = (ip, port) not in self.subs
            self.subs[(ip, port)] = {"until": time.time() + SUB_TTL, "last": {} if new else self.subs[(ip, port)]["last"]}
            if new:
                log.info("OSC subscribe %s:%d", ip, port)
            return
        if verb == "/unsubscribe":
            for k in [k for k in self.subs if k[0] == ip]:
                del self.subs[k]
            return
        if verb == "/status":
            self._send_all((ip, self.send_port), self.state(), force=True)
            return
        try:
            err = await self.handle(verb, args, ip)
        except Exception as e:   # noqa: BLE001
            err = f"{verb}: {e}"
        if err:
            log.info("OSC %s %s (from osc:%s) refused: %s", verb, args, ip, err)
            self._send((ip, self.send_port), f"{PREFIX}/error", err)

    # -- output
    def _send(self, dest, addr: str, *args):
        if self.tr:
            try:
                self.tr.sendto(encode(addr, *args), dest)
            except OSError:
                pass

    def _send_all(self, dest, st: dict, force=False, last: dict | None = None) -> int:
        n = 0
        for k, v in st.items():
            if n >= BURST:
                break   # the rest next tick (their 'last' entry is not updated)
            if not force and last is not None and last.get(k) == v:
                continue
            self._send(dest, PREFIX + k, v)
            if last is not None:
                last[k] = v
            n += 1
        return n

    async def _feedback(self):
        while True:
            await asyncio.sleep(TICK)
            now = time.time()
            for k in [k for k, s in self.subs.items() if s["until"] < now]:
                log.info("OSC subscription %s:%d expired", *k)
                del self.subs[k]
            if not self.subs:
                continue
            st = self.state()
            for dest, s in self.subs.items():
                self._send_all(dest, st, last=s["last"])
