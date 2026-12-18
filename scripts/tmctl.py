#!/usr/bin/env python3
"""tmctl.py [-s SOCKET] <command...>  -- send one line to tm-playout, print the JSON reply."""
import socket, sys
args = sys.argv[1:]
path = "/run/timemachine/playout.sock"
if args[:1] == ["-s"]:
    path, args = args[1], args[2:]
s = socket.socket(socket.AF_UNIX)
s.settimeout(3)
s.connect(path)
s.sendall((" ".join(args or ["status"]) + "\n").encode())
print(s.makefile().readline().strip())
