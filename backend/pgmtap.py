"""PGM preview from the playout itself: reads the shared-memory ring tm-playout writes
(playout/src/pgmshm.h, --preview-shm) and feeds raw video + audio to the preview encoder.

The playout puts in every frame it hands to the card (960x540 UYVY = the top field at half width, plus its 8ch audio), so the
preview shows exactly what airs: holds, pauses, steps. It replaces the SDI loopback (Duo (3)).

Runs in a thread (blocking pipe writes). Never touches the playout: a missing or restarted playout only
makes this repeat the last picture with silence until frames come again.
"""
import fcntl
import mmap
import os
import queue
import struct
import threading
import time

FPS = 30000 / 1001
HDR = 64
SLOT_HDR = 32
F_SETPIPE_SZ = 1031


def _setpipe(fd: int, size: int = 1 << 20):
    try:
        fcntl.fcntl(fd, F_SETPIPE_SZ, size)
    except OSError:
        pass


class Ring:
    """Reader side of the ring. read_new() returns the frames written since the last call."""

    def __init__(self, path: str):
        self.path = path
        self.m = None
        self.boot = None
        self.last = 0

    def _open(self) -> bool:
        try:
            fd = os.open(self.path, os.O_RDONLY)
        except OSError:
            return False
        try:
            size = os.fstat(fd).st_size
            if size < HDR:
                return False
            self.m = mmap.mmap(fd, size, mmap.MAP_SHARED, mmap.PROT_READ)
        finally:
            os.close(fd)
        return True

    def _header(self):
        magic = self.m[0:8]
        if magic != b"TMPGM1\0\0":
            return None
        w, h, slots, slot_bytes, ch, maxs = struct.unpack_from("<6I", self.m, 8)
        wseq, boot = struct.unpack_from("<QQ", self.m, 32)
        return w, h, slots, slot_bytes, ch, maxs, wseq, boot

    def read_new(self, limit: int = 8):
        """-> (geometry, [(video bytes, audio bytes, samples, flags, src), ...]); geometry None = no ring yet."""
        if self.m is None and not self._open():
            return None, []
        hd = self._header()
        if hd is None:
            return None, []
        w, h, slots, slot_bytes, ch, maxs, wseq, boot = hd
        if HDR + slots * slot_bytes > len(self.m):   # playout restarted with a bigger ring
            self.m.close()
            self.m = None
            return None, []
        if boot != self.boot or wseq < self.last:   # playout (re)started
            self.boot, self.last = boot, max(0, wseq - 1)
        out = []
        first = max(self.last + 1, wseq - slots + 2, wseq - limit + 1)
        vbytes = w * h * 2
        for k in range(first, wseq + 1):
            base = HDR + (k % slots) * slot_bytes
            if struct.unpack_from("<Q", self.m, base)[0] != k:
                continue
            _out, src, flags, ns = struct.unpack_from("<qqII", self.m, base + 8)
            ns = min(ns, maxs)
            v = self.m[base + SLOT_HDR: base + SLOT_HDR + vbytes]
            a0 = base + SLOT_HDR + vbytes
            a = self.m[a0: a0 + ns * ch * 4]
            if struct.unpack_from("<Q", self.m, base)[0] != k:   # overwritten while copying
                continue
            out.append((v, a, ns, flags, src))
        self.last = wseq
        return (w, h, ch), out


def ring_geometry(path: str, default=(960, 540)) -> tuple[int, int]:
    """Picture size the playout writes into the ring (its header), so the encoder input matches it
    whichever of the two was restarted first; the default while no ring exists yet."""
    r = Ring(path)
    try:
        if r._open():
            hd = r._header()
            if hd and hd[0] > 0 and hd[1] > 0:
                return hd[0], hd[1]
    finally:
        if r.m is not None:
            r.m.close()
    return default


class Feeder(threading.Thread):
    """Copies ring frames into two pipes (raw video, raw audio) for ffmpeg, at the playout's pace.
    No frames for 0.5 s (playout down / restarting): repeats the last picture with silence at 29.97, so
    the encoder and the WebRTC viewers keep going."""

    def __init__(self, path: str, vfd: int, afd: int, w=960, h=540, ch=8):
        super().__init__(daemon=True, name="pgmtap")
        self.ring = Ring(path)
        self.vfd, self.afd = vfd, afd
        self.w, self.h, self.ch = w, h, ch
        self.stop_ev = threading.Event()
        self.frames = 0
        self.fill = 0          # frames made up while the playout sent nothing
        self.dropped = 0       # frames dropped because the encoder fell > 3 s behind
        self.error = ""
        _setpipe(vfd)
        _setpipe(afd)
        # one writer per pipe: ffmpeg opens / reads its two inputs on its own schedule, and a single
        # writer blocked on one full pipe while ffmpeg waits on the other deadlocked (seen 2026-12-19)
        self.vq, self.aq = queue.Queue(90), queue.Queue(90)

    def stop(self):
        self.stop_ev.set()

    def _writer(self, fd: int, q: queue.Queue):
        try:
            while not self.stop_ev.is_set():
                try:
                    b = q.get(timeout=0.2)
                except queue.Empty:
                    continue
                os.write(fd, b)
        except OSError as e:   # encoder gone: the caller restarts both
            self.error = self.error or str(e)
            self.stop_ev.set()

    def _put(self, v: bytes, a: bytes):
        if self.vq.full() or self.aq.full():   # never block on the encoder; keep the two in step
            self.dropped += 1
            return
        self.vq.put(v)
        self.aq.put(a)

    def run(self):
        ws = [threading.Thread(target=self._writer, args=(fd, q), daemon=True)
              for fd, q in ((self.vfd, self.vq), (self.afd, self.aq))]
        for w in ws:
            w.start()
        last_v = bytes([0x80, 0x10]) * (self.w * self.h)   # black UYVY
        last_t = time.monotonic()
        n_fill = 0
        try:
            while not self.stop_ev.is_set():
                geo, frames = self.ring.read_new()
                if geo and geo != (self.w, self.h, self.ch):
                    self.error = f"ring geometry {geo} != {(self.w, self.h, self.ch)}"
                    return
                now = time.monotonic()
                if frames:
                    for v, a, ns, _flags, _src in frames:
                        self._put(v, a)
                        last_v = v
                        self.frames += 1
                    last_t, n_fill = now, 0
                    continue
                if now - last_t > 0.5:   # playout silent: keep the stream alive at frame rate
                    due = int((now - last_t - 0.5) * FPS)
                    while n_fill < due:
                        ns = int((n_fill + 1) * 8008 / 5) - int(n_fill * 8008 / 5)   # 1601.6 samples/frame
                        self._put(last_v, bytes(ns * self.ch * 4))
                        n_fill += 1
                        self.fill += 1
                time.sleep(0.004)
        finally:
            self.stop_ev.set()
            for w in ws:
                w.join(1)
            for fd in (self.vfd, self.afd):
                try:
                    os.close(fd)
                except OSError:
                    pass
