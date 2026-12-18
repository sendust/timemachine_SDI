"""Scene-change score + audio peak of every frame around a position (skill: playhead-scene-audio-strip).

Frame k here = timeline idx (the playout's absolute frame number). The segments covering
[k - before - 1, k + after] are fed to ffmpeg with the concat protocol and the frames are COUNTED from
the first segment's first idx (no pts arithmetic for video). Source is 1080i TFF: scored on the top
field, so a cut between the two fields of a frame lands where the new shot fully starts.
Audio: pts with -copyts, zero = the first video frame's pts of the same concat.
"""
import asyncio
import contextlib
import math
import time

from .common import FPS, sock_call

MAX_SIDE_SEC = 30.0


class SceneError(Exception):
    pass


async def _run(args: list[str], timeout: float = 60) -> tuple[int, str, str]:
    p = await asyncio.create_subprocess_exec(*args, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
                                             stdin=asyncio.subprocess.DEVNULL)
    try:
        out, err = await asyncio.wait_for(p.communicate(), timeout)
    except asyncio.TimeoutError:
        p.kill()
        await p.wait()
        raise SceneError("analysis timed out")
    return p.returncode, out.decode("utf-8", "replace"), err.decode("utf-8", "replace")


async def _segments(sock, f0: int, f1: int) -> tuple[list[str], int]:
    """Contiguous segment files covering f0..f1 (stops at a gap). Returns (paths, idx of first frame)."""
    r = await sock_call(sock, f"seg {f0}")
    if not r.get("ok"):
        raise SceneError(f"frame {f0} is not recorded")
    paths, first, nxt = [r["path"]], r["first"], r["first"] + r["n"]
    while nxt <= f1 and len(paths) < 80:
        r = await sock_call(sock, f"seg {nxt}")
        if not r.get("ok") or r["first"] != nxt:
            break
        paths.append(r["path"])
        nxt = r["first"] + r["n"]
    return paths, first


async def analyse(sock, frame: int, before: float, after: float, edge: int) -> dict:
    t_start = time.monotonic()
    before = max(0.5, min(MAX_SIDE_SEC, float(before)))
    after = max(0.5, min(MAX_SIDE_SEC, float(after)))
    f0 = round(frame - before * FPS)
    f1 = min(round(frame + after * FPS), edge - 1)
    if f1 <= f0:
        raise SceneError("empty range")
    paths, first = await _segments(sock, f0 - 1, f1)
    if first > f0 - 1:   # range starts in a gap: begin at the first recorded frame (+1: it has no score)
        f0 = first + 1
    inp = ["-i", "concat:" + "|".join(paths)]
    vargs = ["ffmpeg", "-hide_banner", "-nostdin", "-v", "error", "-threads", "4", *inp, "-copyts",
             "-map", "0:v:0", "-vf", "field=type=top,scale=320:-2,select='gte(scene,0)',metadata=print:file=-",
             "-an", "-f", "null", "-"]
    aargs = ["ffmpeg", "-hide_banner", "-nostdin", "-v", "error", *inp, "-copyts", "-map", "0:a:0", "-af",
             "pan=stereo|c0=c0|c1=c1,asetnsamples=n=160:p=0,astats=metadata=1:reset=1:measure_perchannel=none:"
             "measure_overall=Peak_level,ametadata=print:key=lavfi.astats.Overall.Peak_level:file=-",
             "-vn", "-f", "null", "-"]
    (rc, vout, err), (arc, aout, _) = await asyncio.gather(_run(vargs), _run(aargs))
    if rc != 0:
        raise SceneError(f"scene analysis failed: {err.strip()[-200:]}")
    frames, k, v0 = [], None, None
    for line in vout.splitlines():
        if line.startswith("frame:"):
            n = int(line.split()[0].split(":")[1])
            k = first + n
            if v0 is None:
                v0 = float(line.rsplit("pts_time:", 1)[1])
        elif line.startswith("lavfi.scene_score=") and k is not None and f0 <= k <= f1:
            frames.append([k, round(float(line.split("=", 1)[1]), 4)])
    peaks: list = [None] * (f1 - f0 + 1)
    if arc == 0 and v0 is not None:
        k = None
        for line in aout.splitlines():
            if line.startswith("frame:"):
                k = first + math.floor((float(line.rsplit("pts_time:", 1)[1]) - v0) * FPS + 1e-6) - f0
            elif line.startswith("lavfi.astats.Overall.Peak_level=") and k is not None and 0 <= k < len(peaks):
                with contextlib.suppress(ValueError):
                    db = max(-90.0, float(line.split("=", 1)[1]))
                    peaks[k] = round(db if peaks[k] is None else max(peaks[k], db), 1)
    return {"from": f0, "to": f1, "frame": frame, "frames": frames, "peaks": peaks,
            "elapsed": round(time.monotonic() - t_start, 2)}
