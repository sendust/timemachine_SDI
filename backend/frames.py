"""Still frames of the recording as JPEG, for scrubbing (shown in the PLAYHEAD pane while the operator drags;
the SDI output only moves when the mouse is released).

  key mode   (dragging): the I-frame of the GOP holding idx (GOP = 15 frames, closed, so every segment of
             30 frames has I-frames at its frame 0 and 15). One packet to decode: ~20 ms + scale/JPEG.
  exact mode (release / click): the frame idx itself, decoded from its GOP's I-frame: ~40-120 ms.

Frame k of a segment = k-th displayed frame counted from the segment's first frame (same rule as the
playout and the scene analysis). 1080i: the top field is shown, line-doubled by the scaler (no combing).
Opened as mpegts with a tiny probe: libavformat's default probe of a 6 MB segment costs ~70 ms.
"""
import collections
import json
import logging
import os
import threading
from concurrent.futures import ThreadPoolExecutor
from fractions import Fraction

import av

log = logging.getLogger("frames")

GOP = 15
W, H = 640, 360
_OPEN = {"probesize": "200000", "analyzeduration": "0", "fpsprobesize": "0"}
_tls = threading.local()


def _pipeline(fmt: str):
    """Per-thread filter graph (top field -> 640x360 4:2:0) + MJPEG encoder, reused across frames."""
    p = getattr(_tls, "p", None)
    if p and p[0] == fmt:
        return p
    g = av.filter.Graph()
    src = g.add_buffer(width=1920, height=1080, format=fmt, time_base=Fraction(1001, 30000))
    chain = [g.add("field", "type=top"), g.add("scale", f"{W}:{H}:flags=bilinear"), g.add("format", "yuvj420p"),
             g.add("buffersink")]
    src.link_to(chain[0])
    for a, b in zip(chain, chain[1:]):
        a.link_to(b)
    g.configure()
    enc = av.CodecContext.create("mjpeg", "w")
    enc.width, enc.height, enc.pix_fmt, enc.time_base = W, H, "yuvj420p", Fraction(1001, 30000)
    enc.qscale = 5
    _tls.p = p = (fmt, g, src, enc, [0])
    return p


def _jpeg(frame) -> bytes:
    _, g, src, enc, n = _pipeline(frame.format.name)
    frame.pts = n[0]
    n[0] += 1
    g.push(frame)
    img = g.pull()
    img.pts = n[0]
    return b"".join(bytes(p) for p in enc.encode(img))


def _intra(path: str) -> bool:
    """Session recorded I-frame only (session.json codec): every frame is a key frame."""
    d = os.path.dirname(path)
    v = _INTRA.get(d)
    if v is None:
        try:
            v = "intra" in json.loads(open(os.path.join(d, "session.json")).read()).get("codec", "")
        except (OSError, ValueError):
            v = False
        _INTRA[d] = v
    return v


_INTRA: dict[str, bool] = {}


def grab(path: str, k: int, exact: bool) -> tuple[bytes, int]:
    """JPEG of displayed frame k (0-based) of a segment; key mode returns its GOP's I-frame instead.
    I-frame-only sessions: always frame k itself (just as cheap). Returns (jpeg, k actually shown)."""
    if _intra(path):
        return _grab_intra(path, k)
    gop = k // GOP
    with av.open(path, format="mpegts", options=_OPEN) as c:
        s = c.streams.video[0]
        dec = s.codec_context
        seen = -1
        got, shown = None, gop * GOP
        for pkt in c.demux(s):
            if pkt.is_keyframe and pkt.size:
                seen += 1
            if seen < gop:
                continue
            if seen > gop and not exact:
                break
            for f in dec.decode(pkt):
                if shown == k or not exact:
                    got = f
                    break
                shown += 1
            if got is not None or (not exact and seen == gop and pkt.is_keyframe):
                if got is None:   # the I-frame is held back by the decoder's reorder delay
                    for f in dec.decode(None):
                        got = f
                        break
                break
        if got is None and exact:   # tail of the segment: drain
            for f in dec.decode(None):
                if shown == k:
                    got = f
                    break
                shown += 1
        if got is None:
            raise LookupError(f"frame {k} not in {path}")
        return _jpeg(got), (shown if exact else gop * GOP)


def _grab_intra(path: str, k: int) -> tuple[bytes, int]:
    with av.open(path, format="mpegts", options=_OPEN) as c:
        s = c.streams.video[0]
        i = -1
        for pkt in c.demux(s):
            if not pkt.size:
                continue
            i += 1
            if i < k:
                continue
            for f in list(s.codec_context.decode(pkt)) + list(s.codec_context.decode(None)):
                return _jpeg(f), k
        raise LookupError(f"frame {k} not in {path}")


class Frames:
    """Thread pool + small LRU. Keyed by (path, k, exact); a key-mode request is keyed by its GOP."""

    def __init__(self, workers: int = 2, cache: int = 400):
        self.pool = ThreadPoolExecutor(workers, thread_name_prefix="frames")
        self.cache: collections.OrderedDict = collections.OrderedDict()
        self.size = cache
        self.lock = threading.Lock()

    def _get(self, path: str, k: int, exact: bool):
        key = (path, k if exact or _intra(path) else k // GOP * GOP, exact)
        with self.lock:
            if key in self.cache:
                self.cache.move_to_end(key)
                return self.cache[key]
        r = grab(path, k, exact)
        with self.lock:
            self.cache[key] = r
            while len(self.cache) > self.size:
                self.cache.popitem(last=False)
        return r

    def get(self, path: str, k: int, exact: bool):
        return self.pool.submit(self._get, path, k, exact)
