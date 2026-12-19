# timemachine SDI

HD-SDI time-shift system: records the input SDI and outputs it again with a delay (1.5 s to 2 h).
Operators can pause, seek and step at any time. Built for live broadcast; the output never stops.

The design and test results are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
External control (Stream Deck / Companion) over OSC: [docs/OSC_PROTOCOL.md](docs/OSC_PROTOCOL.md).

## Layout

| Path | What |
|---|---|
| `timemachine.json` | Settings: channel plan (DeckLink devices), storage, delay limits, previews, peer |
| `backend/recorder.py` | **tm-recorder**: input → 1 s TS segments, watchdog, retention |
| `backend/schedule.py` | scheduled recordings (`data/schedules.json`): daily / weekday, skip, used by recorder and api |
| `playout/` | **tm-playout** (C++): segments → output SDI, live-edge reader for the file being recorded. `make -C playout`; checks: `make -C playout test` (`build/tail_check`, `build/tail_lag`, `build/index_check`, `build/seek_check`) |
| `backend/run_playout.py` | Starts tm-playout with the arguments from `timemachine.json` |
| `backend/main.py`, `www/` | **tm-api** + web UI on port 8400 |
| `backend/osc.py` | OSC over UDP inside tm-api: commands on 8401, feedback to <sender>:8402 (see [docs/OSC_PROTOCOL.md](docs/OSC_PROTOCOL.md)) |
| `backend/frames.py` | Stills for scrubbing / jumps (`/api/v1/frame`) |
| `backend/sysinfo.py` | System info bar (CPU, RAM, GPU, disk, NICs) |
| `backend/scenes.py`, `www/js/scenes.js` | SCENE strip (scene change + audio peak around the cue) |
| `scripts/tmctl.py` | Send a command to the playout: `scripts/tmctl.py -s run/playout.sock delay 60` |
| `scripts/uicheck.py` | Headless browser check of the UI (console errors + screenshot) |
| `deploy/install_services.sh` | Installs the three systemd services |
| `deploy/hold_kernel_update.sh`, `hold_driver_update.sh`, `hold_security_update.sh`, `prevent_all_updates.sh` | Freeze the OS for on-air use (`apply` / `status` / `undo`) |

## Run

```
make -C playout                 # build tm-playout (static ffmpeg in /usr/local, DeckLink SDK 12.4)
python3 -m venv .venv && .venv/bin/pip install fastapi 'uvicorn[standard]' psutil av
./run.sh start                  # development: start recorder, playout and api (logs/ *.log)
./run.sh status | stop | restart [recorder|playout|api]
sudo ./deploy/install_services.sh   # production: systemd services, start at boot
```

Web UI: `http://<host>:8400/`. Previews need MediaMTX (RTSP :8554, WebRTC :8889).

| Port | Who | What |
|---|---|---|
| TCP 8400 | tm-api | web UI + REST |
| UDP 8401 (in) / 8402 (out) | tm-api | OSC (`osc` in `timemachine.json`) |
| `run/playout.sock`, `run/recorder.sock` | tm-playout, tm-recorder | unix sockets, local only (no network port) |

## Operating

- **Modes**: ON AIR locks every control except the mode switch (and recording START / +10 min / OPEN END);
  SEARCH allows scrubbing, jumps, marks, SCENE.
- **Keys (SEARCH)**: ↑/↓ ±1 min, ←/→ ±10 s, J/L ±0.5 s, `,`/`.` ±1 frame, K or Space play/pause, Home LIVE,
  M mark, `/` SCENE, 1–9 cut, Ctrl+←/→ previous/next cut.
- **Previews**: drag the bottom-right corner of INPUT / PGM to make it taller or wider (the other pane
  shares the rest of the row); the size is kept per browser, double-click the pane title for the default.
- **SCENE**: ✕ folds the strip away, SCENE (or `/`) opens it again. Cut jumps (1–9, Ctrl+←/→, click) pause on the frame.
- **DISK** (system bar): free space also as recording hours, from the measured rate of the last minute
  of segments (no recording yet: 45 GB/h for `intra`, 26 GB/h for `xdcam50`), and the time until automatic
  deletion starts.
- **Recording path and deletion** (`storage` in `timemachine.json`, tm-recorder restart to apply):
  `root` = recording path; `keep_free_gb` (default 900) = free space to keep: below it the oldest recordings
  are deleted first until it is free again; `retention_hours` (3) = age limit, 0 = none. Neither rule deletes
  what the playout still has to play; the space rule also keeps the last 10 minutes.
- **Delay range** (`playout` in `timemachine.json`, tm-playout + tm-api restart to apply): `min_delay` 1.5 s ..
  `max_delay` 10800 s (3 h, kept equal to `retention_hours`); scrubbing stops at the oldest recording still there.
- **Clock drift**: the output never skips frames. Without genlock (REF FREE) the delay follows the output card's
  clock (now ~1 frame / 41 min longer); LIVE or any command re-locks it. Bottom stats show `drift` (frames) and
  `repeat` (frames repeated only if the delay would fall below `min_delay`). Genlock the output to stop the drift.
- **"준비 중"** (blue): a command waits for its frames (up to 1.5 s); it shows the state that follows (PLAY / PAUSE).
- **Recording**: START records for `recorder.default_minutes` (120), +10 min extends, OPEN END removes the end;
  the remaining time blinks red in the last 5 minutes. **⏰ 예약**: daily / weekday schedules; STOP during a
  scheduled run cancels that run only, single runs can be skipped.
- **Recording format** (`recorder.codec`): `intra` (default, MPEG-2 4:2:2 I-frame only, ≤100 Mb/s, ~45 GB/h,
  needed for the 1.5 s minimum delay) or `xdcam50` (long GOP 50 Mb/s, ~26 GB/h, minimum delay ~3.5 s).

## Channel plan

Set it in `timemachine.json`, `channels`. Names are as `ffmpeg -sources decklink` prints them.
Restart the service that uses the device after a change.

```json
"channels": {
  "record_input":   "DeckLink Duo (1)",
  "playout_output": "DeckLink Duo (2)",
  "monitor_input":  "DeckLink Duo (3)"
}
```

**PLAYHEAD preview source** (`preview.pgm_source`, tm-playout + tm-api restart to apply):
`"playout"` (default) = the frames tm-playout hands to the card, through shared memory
(`playout.preview_shm`, `/dev/shm/tm_pgm`); no SDI loopback needed, `monitor_input` is unused and Duo (3) is free.
`"decklink"` = SDI loopback into `monitor_input` (shows the signal after the card). The playout never waits for
the preview: a slow or stopped preview only loses preview frames.

## Freezing updates (on-air machines)

Each script takes `apply` (default, needs sudo), `status` (read-only) or `undo`. Undo releases only the
holds that script made (recorded in `/var/lib/timemachine-hold/`); holds made earlier by hand stay.

| Script | What it does |
|---|---|
| `hold_kernel_update.sh` | `apt-mark hold` kernel meta + image/modules/headers/firmware; linux-* blacklisted in unattended-upgrades |
| `hold_driver_update.sh` | Hold Desktop Video (DeckLink), NVIDIA driver/CUDA, dkms |
| `hold_security_update.sh` | Unattended (security) upgrades off; lists still refreshed, so `status` shows what is pending |
| `prevent_all_updates.sh` | All of the above + every automatic updater off (apt timers, snap refresh, fwupd, PackageKit, update-notifier, motd-news, release-upgrade prompt) + every installed package held |

Planned update: `sudo deploy/prevent_all_updates.sh undo && sudo apt update && sudo apt upgrade`, test
DeckLink / NVENC / record + playout, then `sudo deploy/prevent_all_updates.sh` again. Update the Backup
first, while the Main is on air.

## Main / Backup

Both systems are identical and fully independent; the downstream router switches between them.
On Main, set `"peer": {"url": "http://<backup>:8400", "mirror": true}` to repeat every operator command
on Backup. The two outputs follow each other closely but are not frame-accurate.
