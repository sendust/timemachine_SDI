# TIMEMACHINE — HD-SDI time-shift playout

**English** | [한국어](README.ko.md)

TIMEMACHINE records an HD-SDI input (1080i59.94, 8 audio channels) and plays it out again on another SDI port
with any delay from **1.5 seconds to 3 hours**. While the program airs, the operator can pause, scrub, step
frame by frame, jump to marks and go back to live. It was built for live broadcast, so stability comes first:
the output never stops and never skips a frame.

![TIMEMACHINE operator page, SEARCH mode](screenshot/%EC%BA%A1%EC%B3%90_20261219_093318.png)

*The operator page in SEARCH mode. Top row: INPUT and PLAYHEAD previews with audio meters, ON AIR panel
(state, delay, clock times). Middle: 3-hour timeline with marks, transport, SCENE strip. Right: recording
panel and marks. Bottom: system bar.*

## Highlights

| | Feature | In one line |
|---|---|---|
| ⏰ | [**Scheduled playout**](#-frame-accurate-scheduled-playout) | Park on a frame, set a time: it starts on air at that exact frame time, then the page locks to ON AIR |
| 📅 | [**Scheduled recording**](#-scheduled-recording) | Daily / weekday recording schedules, with extend, open end and per-run skip |
| ✂ | [**Scene analysis**](#-scene-analysis-pick-the-first-frame) | Scene-change and audio-peak strip around the playhead: jump to the first frame of a shot with one key |
| 🎛 | [**Stream Deck via OSC**](#-stream-deck-and-other-hardware-via-osc) | Every operator action and live feedback over OSC: Companion, TouchOSC, ESP32 |

### ⏰ Frame-accurate scheduled playout

![Scheduled playout armed: countdown bar, cue frame paused, controls locked](docs/img/scheduled_playout.png)

- **How to use**: in SEARCH, pause on the start frame (or press ⏰ on a mark), type the time in **예약**
  (digits only: `140000` → 14:00:00, `14000015` → 14:00:00;15) and press **⏰ 예약 송출**.
- **While waiting**: the yellow bar counts down, turning red in the last 10 s. Every control is locked except
  **TAKE NOW** (start now) and **CANCEL** (stay paused). Recording stays usable.
- **At the time**: tm-playout itself switches the paused frame to PLAY on the output frame that airs at that
  moment, using the DeckLink card's own clock. The web server is not in that path; if it is down, the start still
  happens. The page then switches to ON AIR and shows the first frame's air time and its error.
- **Accuracy**: measured on the card's clock map, 12 test starts landed within ±16 ms (under half a frame) of the
  target, with no underrun or filler. Keep the server's clock NTP-synced.
- **Safety**: refused unless paused, between 3 s and 24 h ahead, and the frame will still be recorded at that
  time (the delay then is under `max_delay` / `retention_hours`, minus 1 minute). It survives a restart of
  tm-playout or tm-api; a time that passed while tm-playout was down is never played late. Mirrored to the Backup.
- Also from Stream Deck: `/timemachine/cue/arm "14:00:00" [mark n]`, `/cue/take`, `/cue/cancel`, with
  `/cue/state` and `/cue/remain` feedback.

### 📅 Scheduled recording

![Recording schedules: weekday chips, start time, length, upcoming runs with skip](docs/img/scheduled_record.png)

- **Manual**: **● START** records for 2 h (`recorder.default_minutes`), **+10분** extends, **OPEN END** removes the
  end time. The remaining time blinks red in the last 5 minutes.
- **⏰ 예약** opens the schedule editor: name, every day or chosen weekdays, start time (server time), length.
- **Upcoming runs** are listed; any single run can be skipped and restored. If a run starts while recording, only
  the end time moves. **■ STOP** during a scheduled run cancels that run only.
- tm-recorder reads `data/schedules.json` on its own, so schedules run even with the web server down.
- **Disk-aware**: the system bar shows free space as recording hours. Below `keep_free_gb` the oldest recordings
  are deleted first, never what the playout still has to play.

### ✂ Scene analysis: pick the first frame

![SCENE strip: per-frame scene-change score with numbered cuts, audio peak band below](docs/img/scene_strip.png)

- Press **`/`** (or ✂ SCENE): the server analyses ±N seconds around the playhead (5 s by default, up to 30 s;
  about a second for ±5 s) and draws one column per frame.
  - **Top band**: scene-change score. Every frame above the yellow threshold is a cut, numbered 1–9.
  - **Bottom band**: audio peak (green / yellow / red).
- **Jump to a cut**: **1–9** goes to that cut's first frame and pauses there. **Shift+1–9** goes to the frame
  just before it (the last frame of the previous shot). **Ctrl+←/→** steps to the previous / next cut. A click on
  the strip snaps to a nearby cut.
- **Frame-exact**: frames are counted the way the playout counts them, and the 1080i source is scored on the
  field that airs first. So the cut frame is exactly where the new shot starts on air: the operator pauses on
  it and arms a scheduled start, or marks it.
- The threshold slider redraws without analysing again.

### 🎛 Stream Deck (and other hardware) via OSC

<img src="docs/img/streamdeck.svg" alt="Example Stream Deck page: play, live, jumps, ON AIR, frame step, marks, cue arm / take / cancel, recording" width="520">

- tm-api speaks OSC over UDP (commands on 8401, feedback to the sender on 8402). With Bitfocus Companion a
  Stream Deck becomes a full control surface. TouchOSC, an ESP32 or any OSC tool works the same way.
- **Same rules as the web page**: the ON AIR lock, the cue lock, Backup mirroring and the audit log
  (`… (from osc:<ip>)`).
- **Live feedback** on the keys: play state (PLAY / PAUSE / 준비 중), delay, mode, output health, cue countdown,
  recording state and remaining time.
- Full address list and a Companion setup: [docs/OSC_PROTOCOL.md](docs/OSC_PROTOCOL.md).

### And also

- **1.5 s minimum delay**: the segment still being written is read frame by frame (live-edge reader), and
  recordings are I-frame only (`intra`).
- **The output never stops**: the card's clock drives it. A missing frame repeats the last picture; it never
  skips. Clock drift is shown, and it is never corrected by dropping frames.
- **ON AIR lock on the server**: in ON AIR every control is refused by the server, not just greyed out in the
  page, so a second browser or a Stream Deck cannot move the air either.
- **Instant scrubbing**: while dragging, the PLAYHEAD pane shows server-side stills (I-frames). The output moves
  once, on release.
- **Main / Backup**: two identical systems; Main can mirror every operator command to Backup.
- **Logs in the page**: filter all three services; the **playout 요약** button summarises the last 1–3 hours
  (underruns, fillers, drift, restarts, notable events).

![playout summary of the last 3 hours](docs/img/log_summary.png)

![ON AIR mode: controls locked, red frame and bar](screenshot/%EC%BA%A1%EC%B3%90_20261219_093329.png)

*ON AIR mode: everything is locked except the mode switch and the recording keep-going buttons.*

## How it works

```
SDI in (Duo 1) ─► tm-recorder (ffmpeg) ─► 1 s MPEG-TS segments + index ─► tm-playout (C++) ─► SDI out (Duo 2)
                       │                    /mnt/raid0_old/timeshift            ▲    │
                       └► INPUT preview (MediaMTX)                               │    └► PLAYHEAD preview (shared memory)
                                                       tm-api (FastAPI :8400, OSC :8401) ─┘ unix sockets
                                                       web page · Stream Deck · Backup mirror
```

- Three independent services. If tm-api stops, recording and output go on; if the web page closes, nothing
  changes on air.
- The design, timing and measurements are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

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
- **Previews**: drag the bar between INPUT and PLAYHEAD to change their width ratio (each keeps 16:9, min
  260 px); kept per browser, double-click the bar for half and half. Below 1100 px wide they stack.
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
- **Scheduled start (예약 송출)**: see [Highlights](#-frame-accurate-scheduled-playout). A time already past
  today means tomorrow. State is kept in `data/playout.state` (`arm`) and `data/ui.json` (`cue`).
- **"준비 중"** (blue): a command waits for its frames (up to 1.5 s); it shows the state that follows (PLAY / PAUSE).
- **Recording**: START records for `recorder.default_minutes` (120), +10 min extends, OPEN END removes the end;
  the remaining time blinks red in the last 5 minutes. **⏰ 예약**: daily / weekday schedules; STOP during a
  scheduled run cancels that run only, single runs can be skipped.
- **Recording format** (`recorder.codec`): `intra` (default, MPEG-2 4:2:2 I-frame only, ≤100 Mb/s, ~45 GB/h,
  needed for the 1.5 s minimum delay) or `xdcam50` (long GOP 50 Mb/s, ~26 GB/h, minimum delay ~3.5 s).

## Logs

Each service appends to `logs/<service>.log` (run.sh and the systemd units alike). The **로그** button under the
stats line opens the log panel:

- **Filters**: sources `api` / `playout` / `recorder` (merged by time), minimum level (전체 / INFO+ / WARN+ / ERROR),
  `status` (playout's 5 s status JSON lines, off by default), text (`a|b` = either), number of lines,
  auto refresh (2 s; scrolling up to read stops the jump to the end). Settings are kept per browser.
- **playout 요약 1h / 2h / 3h**: what tm-playout did in that window, from its status lines and events:
  verdict (정상 / 주의 / 문제), underrun / late / dropped / filler / repeat / tail-drop counts (across playout
  restarts), (re)starts, gaps in the status lines, delay and drift range, minimum buffered / queue, slowest
  decode and seek, commands by kind, and the notable events (repeats of the same line folded into one, `×N`).
- REST: `GET /api/v1/logs?src=api,playout,recorder&n=500&level=WARNING&q=drift|filler&status=0`,
  `GET /api/v1/logs/summary?hours=3` (0.1 .. 24).

What the services log besides commands and errors:

| Service | Line | When |
|---|---|---|
| tm-playout | status JSON | every 5 s |
| tm-playout | `output: N late, M dropped frame(s) …` | in a second where the card reported late / dropped frames |
| tm-playout | `drift: delay +N frames …`, `filler …`, `underrun …`, `commit …` | as they happen |
| tm-playout | `play_at fired: … error ±N ms` | when a scheduled start fires |
| tm-playout | `index: cannot read …` | the first 3 per session, then one count line per index pass |
| tm-recorder | `health: session …, N segment(s) in 300 s (expected 300), input ok, …` | every 5 min (WARNING if the count is off by > 2 % or no signal) |
| tm-recorder | `retention: deleted N segment(s) … in the last 10 min` | every 10 min (space-rule deletions at once) |
| tm-recorder | `ffmpeg: …` (errors, overruns, drops, invalid / corrupt data) | at most one line per 10 s, with the number left out |

tm-playout lines carry the date from this build on (older lines are dated by the summary from the file time).
The files are not rotated: playout.log grows ~10 MB a day.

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

## Configuration (`timemachine.json`)

All three services read the same file (`backend/config.py`). Missing keys take the defaults below (deep
merge), so the file only needs what differs. Relative paths are relative to the project folder; another file
can be used with `TM_CONFIG=/path/file.json`. Nothing is reloaded live: restart the services in the
"restart" column after a change (`./run.sh restart <service>`). Restarting **playout** drops the SDI output
for ~1.5 s; recorder restarts leave a few seconds' gap in the recording; api restarts do not touch the air.

Current file on this system:

```json
{
  "system": { "name": "MAIN", "role": "main" },
  "http": { "host": "0.0.0.0", "port": 8400 },
  "storage": { "root": "/mnt/raid0_old/timeshift", "retention_hours": 3.0, "keep_free_gb": 900 },
  "channels": { "record_input": "DeckLink Duo (1)", "playout_output": "DeckLink Duo (2)", "monitor_input": "DeckLink Duo (3)" },
  "playout": { "min_delay": 1.5, "max_delay": 10800, "start_delay": 10, "filler": "hold", "freeze": "field" },
  "preview": { "enabled": true, "rtsp_base": "rtsp://127.0.0.1:8554", "webrtc_port": 8889, "input_path": "tm_in", "pgm_path": "tm_pgm" },
  "peer": { "url": "", "mirror": false },
  "ui": { "direct_seek": false, "scene_seconds": 5 }
}
```

| Key | Default | Meaning | Restart |
|---|---|---|---|
| `system.name` | `"MAIN"` | Name in the UI header and browser title | api |
| `system.role` | `"main"` | `main` / `backup`, informative | api |
| `http.host`, `http.port` | `"0.0.0.0"`, `8400` | Web UI and REST API | api |
| `osc.enabled` | `true` | OSC control ([docs/OSC_PROTOCOL.md](docs/OSC_PROTOCOL.md)) | api |
| `osc.host`, `osc.listen_port` | `"0.0.0.0"`, `8401` | Commands in (UDP) | api |
| `osc.send_port` | `8402` | Feedback out, to the sender's address (or the port given in `/subscribe`) | api |
| `data_dir` | `"data"` | `ui.json` (mode, marks), `schedules.json`, `sys_hist.json`, state files | all |
| `storage.root` | `/mnt/raid0_old/timeshift` | Recording path, one folder per session | all |
| `storage.retention_hours` | `3.0` | Recordings older than this are deleted; `0` = no age limit | recorder |
| `storage.keep_free_gb` | `900` | Free space to keep: below it the oldest recordings go first (never what the playout still has to play, never the last 10 min). Old name `min_free_gb` is still read | recorder |
| `channels.record_input` | `DeckLink Duo (1)` | SDI input recorded (names as `ffmpeg -sources decklink` lists them) | recorder |
| `channels.playout_output` | `DeckLink Duo (2)` | SDI output of the timeshifted program | playout |
| `channels.monitor_input` | `DeckLink Duo (3)` | Loopback of the output, used only with `preview.pgm_source` `"decklink"`; `""` = none | api |
| `recorder.codec` | `"intra"` | `intra` = MPEG-2 4:2:2 I-frame only (~45 GB/h, needed for the 1.5 s minimum delay); `xdcam50` = long GOP 50 Mb/s (~26 GB/h, minimum delay ~3.5 s) | recorder |
| `recorder.video_bitrate` | `"100M"` | `intra` only (`xdcam50` is always 50M) | recorder |
| `recorder.threads` | `8` | Encoder threads | recorder |
| `recorder.default_minutes` | `120` | START button: recording length | recorder |
| `recorder.extend_minutes` | `10` | +10 button | recorder |
| `recorder.stall_sec` | `8` | No new segment for this long → ffmpeg restarted (20 s before the first one) | recorder |
| `recorder.retry_sec` | `[2, 3, 5, 8, 10]` | Wait before each restart attempt (last value repeats) | recorder |
| `recorder.socket`, `recorder.state` | `run/recorder.sock`, `data/recorder.state` | Control socket, resume state | recorder, api |
| `playout.min_delay` | `2.0` (here `1.5`) | Shortest delay, LIVE goes here (s). 1.5 needs `intra` | playout, api |
| `playout.max_delay` | `10800.0` | Longest delay = how far back scrubbing goes (s); keep it equal to `retention_hours` | playout, api |
| `playout.start_delay` | `10.0` | Delay at the very first start (later starts restore the last state) | playout |
| `playout.filler` | `"hold"` | Nothing to show (gap, underrun): `hold` = last picture, `black` | playout |
| `playout.freeze` | `"field"` | Paused picture: `field` (one field line-doubled, no flicker) / `frame` | playout |
| `playout.preroll`, `playout.lead` | `5`, `6` | Frames handed to the card ahead / prepared in the queue. Lower = faster response, less margin | playout |
| `playout.decoders` | `2` | Segment decode threads (plus one for seeks only) | playout |
| `playout.preview_shm` | `/dev/shm/tm_pgm` | Shared memory of the PLAYHEAD preview (`pgm_source` `"playout"`) | playout, api |
| `playout.binary`, `.socket`, `.state` | `playout/build/tm-playout`, `run/playout.sock`, `data/playout.state` | Program, control socket, last rate/delay/position | playout, api |
| `preview.enabled` | `true` | Web previews (MediaMTX must run). They never touch the air path | recorder, api |
| `preview.rtsp_base` | `rtsp://127.0.0.1:8554` | MediaMTX RTSP in | recorder, api |
| `preview.webrtc_port` | `8889` | MediaMTX WebRTC (WHEP) port the browser uses | api |
| `preview.input_path`, `preview.pgm_path` | `tm_in`, `tm_pgm` | MediaMTX paths of INPUT and PLAYHEAD | recorder / api |
| `preview.pgm_source` | `"playout"` | PLAYHEAD preview: `playout` = frames the playout hands to the card (no SDI needed); `decklink` = loopback into `monitor_input` | playout, api |
| `peer.url`, `peer.mirror` | `""`, `false` | Backup system to repeat operator commands on (see Main / Backup) | api |
| `ui.scene_seconds` | `5` | SCENE analysis: ± seconds around the playhead | api |
| `ui.direct_seek` | `false` | Reserved, not used by the current UI | — |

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
