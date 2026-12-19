"""Start tm-playout with the arguments from timemachine.json (systemd ExecStart / run.sh).

exec()s the binary: the service's main process IS the playout, no Python stays in between.
"""
import os
import sys

from . import config


def main():
    cfg = config.load()
    p = cfg["playout"]
    sock, state = config.path(p["socket"]), config.path(p["state"])
    sock.parent.mkdir(parents=True, exist_ok=True)
    state.parent.mkdir(parents=True, exist_ok=True)
    binary = str(config.path(p["binary"]))
    args = [binary,
            "--root", cfg["storage"]["root"],
            "--device", cfg["channels"]["playout_output"],
            "--socket", str(sock), "--state", str(state),
            "--min-delay", str(p["min_delay"]), "--max-delay", str(p["max_delay"]),
            "--delay", str(p["start_delay"]),
            "--filler", p["filler"], "--freeze", p["freeze"],
            "--preroll", str(p["preroll"]), "--lead", str(p["lead"]), "--decoders", str(p["decoders"])]
    pv = cfg["preview"]
    if pv["enabled"] and pv["pgm_source"] == "playout" and p.get("preview_shm"):
        args += ["--preview-shm", p["preview_shm"]]
    print("exec", " ".join(args), file=sys.stderr, flush=True)
    os.execv(binary, args)


if __name__ == "__main__":
    main()
