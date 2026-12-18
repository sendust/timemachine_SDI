#!/usr/bin/env python3
"""Headless UI check: open a page in chrome-headless-shell over CDP, print console messages and
exceptions, optionally run JS steps, save a screenshot.

  uicheck.py URL OUT.png [--wait S] [--js "code"]...    (each --js runs after the wait, in order)
"""
import argparse
import asyncio
import base64
import json
import os
import subprocess
import tempfile
import urllib.request

import websockets

CHROME = os.path.expanduser(
    "~/.cache/ms-playwright/chromium_headless_shell-1259/chrome-headless-shell-linux64/chrome-headless-shell")


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("url")
    ap.add_argument("out")
    ap.add_argument("--wait", type=float, default=5)
    ap.add_argument("--js", action="append", default=[])
    ap.add_argument("--size", default="1600,1050")
    a = ap.parse_args()
    prof = tempfile.mkdtemp(prefix="uicheck")
    p = subprocess.Popen([CHROME, "--no-sandbox", "--disable-gpu", "--remote-debugging-port=9333",
                          f"--user-data-dir={prof}", f"--window-size={a.size}", "--autoplay-policy=no-user-gesture-required",
                          "about:blank"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(50):
            try:
                tabs = json.loads(urllib.request.urlopen("http://127.0.0.1:9333/json").read())
                ws_url = next(t["webSocketDebuggerUrl"] for t in tabs if t["type"] == "page")
                break
            except Exception:   # noqa: BLE001
                await asyncio.sleep(0.2)
        async with websockets.connect(ws_url, max_size=50_000_000) as ws:
            n = 0

            async def call(method, params=None):
                nonlocal n
                n += 1
                my = n
                await ws.send(json.dumps({"id": my, "method": method, "params": params or {}}))
                while True:
                    m = json.loads(await ws.recv())
                    if m.get("id") == my:
                        return m.get("result", m.get("error"))
                    show(m)

            def show(m):
                meth = m.get("method")
                if meth == "Runtime.consoleAPICalled":
                    args = " ".join(str(x.get("value", x.get("description", ""))) for x in m["params"]["args"])
                    print(f"console.{m['params']['type']}: {args}")
                elif meth == "Runtime.exceptionThrown":
                    d = m["params"]["exceptionDetails"]
                    print("EXCEPTION:", d.get("exception", {}).get("description", d.get("text")), d.get("url", ""), d.get("lineNumber"))
                elif meth == "Log.entryAdded":
                    e = m["params"]["entry"]
                    print(f"log.{e['level']}: {e['text']} {e.get('url', '')}")

            for d in ("Runtime.enable", "Log.enable", "Page.enable"):
                await call(d)
            await call("Page.navigate", {"url": a.url})

            async def drain(sec):
                end = asyncio.get_running_loop().time() + sec
                while (left := end - asyncio.get_running_loop().time()) > 0:
                    try:
                        show(json.loads(await asyncio.wait_for(ws.recv(), left)))
                    except asyncio.TimeoutError:
                        break

            await drain(a.wait)
            for js in a.js:
                r = await call("Runtime.evaluate", {"expression": js, "awaitPromise": True, "returnByValue": True})
                print("js>", js[:80], "=>", json.dumps(r.get("result", r).get("value", r.get("result")), ensure_ascii=False)[:600])
                await drain(1.5)
            shot = await call("Page.captureScreenshot", {"format": "png"})
            open(a.out, "wb").write(base64.b64decode(shot["data"]))
            print("screenshot", a.out)
    finally:
        p.terminate()
        p.wait()


asyncio.run(main())
