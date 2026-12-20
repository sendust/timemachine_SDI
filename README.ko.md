# TIMEMACHINE — HD-SDI 타임시프트 송출

[English](README.md) | **한국어**

TIMEMACHINE은 HD-SDI 입력(1080i59.94, 오디오 8채널)을 녹화하면서, 다른 SDI 포트로 **1.5초 ~ 3시간** 사이의 원하는
지연을 두고 다시 송출합니다. 방송이 나가는 동안 운용자는 정지, 스크럽, 프레임 단위 이동, 마크 이동, LIVE 복귀를
언제든 할 수 있습니다. 생방송용으로 만들어 안정성을 최우선으로 했습니다. 출력은 멈추지 않고, 프레임을 건너뛰지도
않습니다.

![TIMEMACHINE 운용 화면, SEARCH 모드](screenshot/%EC%BA%A1%EC%B3%90_20261219_093318.png)

*SEARCH 모드의 운용 화면. 윗줄: INPUT / PLAYHEAD 미리보기와 오디오 미터, ON AIR 패널(상태, 지연, 시각).
가운데: 3시간 타임라인과 마크, 트랜스포트, SCENE 띠. 오른쪽: 녹화 패널과 마크 목록. 아래: 시스템 정보.*

## 주요 기능

| | 기능 | 한 줄 요약 |
|---|---|---|
| ⏰ | [**예약 송출**](#-프레임-정확한-예약-송출) | 프레임에 정지하고 시각을 넣으면, 그 시각에 그 프레임부터 정확히 송출하고 ON AIR로 잠김 |
| 📅 | [**예약 녹화**](#-예약-녹화) | 매일 / 요일별 녹화 일정. 연장, 끝 없이 녹화, 회차별 건너뛰기 |
| ✂ | [**장면 분석**](#-장면-분석-첫-프레임-찾기) | PLAYHEAD 앞뒤의 장면 전환과 오디오 peak를 띠로 표시. 키 하나로 샷의 첫 프레임으로 이동 |
| 🎛 | [**OSC로 Stream Deck 연동**](#-osc로-stream-deck-등-하드웨어-연동) | 모든 운용 조작과 실시간 상태를 OSC로: Companion, TouchOSC, ESP32 |

### ⏰ 프레임 정확한 예약 송출

![예약 송출 대기: 카운트다운 바, 시작 프레임에 정지, 조작 잠김](docs/img/scheduled_playout.png)

- **사용법**: SEARCH 모드에서 시작할 프레임에 정지하거나 마크 행의 ⏰를 누릅니다. **예약** 칸에 시각을 넣고
  (숫자만: `140000` → 14:00:00, `14000015` → 14:00:00;15) **⏰ 예약 송출**을 누릅니다.
- **대기 중**: 노란 바가 카운트다운하고, 마지막 10초는 빨갛게 깜빡입니다. **TAKE NOW**(지금 시작)와
  **CANCEL**(정지 유지) 말고는 모든 조작이 잠깁니다. 녹화 조작은 계속 됩니다.
- **예약 시각**: tm-playout이 DeckLink 카드 자체 클럭으로, 그 시각에 나가는 출력 프레임에서 정지 화면을 재생으로
  바꿉니다. 웹 서버는 이 경로에 없어서, 웹 서버가 죽어 있어도 송출은 시작됩니다. 그다음 화면이 ON AIR로 바뀌고,
  첫 프레임이 나간 시각과 오차를 보여 줍니다.
- **정확도**: 카드 클럭 맵 기준으로 시험 12회가 모두 목표 시각 ±16 ms(반 프레임 이내)에 시작했고, underrun과
  filler는 없었습니다. 서버 시계는 NTP로 맞춰 두어야 합니다.
- **안전장치**: 정지 상태가 아니거나, 3초 ~ 24시간 범위를 벗어나거나, 그 시각에 해당 프레임이 남아 있지 않으면
  (그때의 지연이 `max_delay` / `retention_hours`에서 1분을 뺀 값을 넘으면) 거부합니다. tm-playout이나 tm-api를
  재시작해도 예약은 유지됩니다. tm-playout이 꺼져 있는 동안 시각이 지났다면 늦게 재생하지 않습니다.
  Backup에도 미러됩니다.
- Stream Deck에서도 됩니다: `/timemachine/cue/arm "14:00:00" [마크 번호]`, `/cue/take`, `/cue/cancel`.
  피드백은 `/cue/state`, `/cue/remain`입니다.

### 📅 예약 녹화

![예약 녹화: 요일 선택, 시작 시각, 길이, 다가오는 회차와 건너뛰기](docs/img/scheduled_record.png)

- **수동 녹화**: **● START**는 2시간(`recorder.default_minutes`) 녹화하고, **+10분**은 연장, **OPEN END**는 끝
  시각을 없앱니다. 남은 시간은 마지막 5분 동안 빨갛게 깜빡입니다.
- **⏰ 예약**으로 일정 편집 창을 엽니다: 이름, 매일 또는 요일, 시작 시각(서버 시각), 길이.
- **다가오는 회차**가 목록으로 나오고, 회차마다 건너뛰기와 복원을 할 수 있습니다. 녹화 중에 회차가 시작되면 끝
  시각만 늘어납니다. 예약 회차 진행 중에 **■ STOP**을 누르면 그 회차만 중단됩니다.
- tm-recorder가 `data/schedules.json`을 직접 읽으므로, 웹 서버가 꺼져 있어도 예약 녹화는 실행됩니다.
- **디스크 관리**: 시스템 바에 남은 공간을 녹화 가능 시간으로도 보여 줍니다. 여유 공간이 `keep_free_gb` 아래로
  내려가면 가장 오래된 녹화부터 지웁니다. 송출에 아직 필요한 구간은 지우지 않습니다.

### ✂ 장면 분석: 첫 프레임 찾기

![SCENE 띠: 프레임별 장면 전환 점수와 컷 번호, 아래는 오디오 peak](docs/img/scene_strip.png)

- **`/`**(또는 ✂ SCENE)를 누르면 서버가 PLAYHEAD 앞뒤 ±N초(기본 5초, 최대 30초. ±5초는 1초 안팎)를 분석해
  프레임마다 한 칸씩 그립니다.
  - **위 띠**: 장면 전환 점수. 노란 기준선을 넘는 프레임이 컷이며 1~9 번호가 붙습니다.
  - **아래 띠**: 오디오 peak(초록 / 노랑 / 빨강).
- **컷으로 이동**: **1~9**는 그 컷의 첫 프레임으로 가서 정지합니다. **Shift+1~9**는 바로 앞 프레임(이전 샷의 마지막
  프레임)으로 갑니다. **Ctrl+←/→**는 이전 / 다음 컷으로 이동합니다. 띠를 클릭하면 가까운 컷에 맞춰집니다.
- **프레임 단위로 정확**: 프레임을 playout과 같은 방식으로 세고, 1080i 원본은 먼저 나가는 필드로 점수를 냅니다.
  그래서 컷 프레임이 곧 방송에서 새 샷이 시작되는 프레임입니다. 운용자는 거기에 정지해서 예약 송출을 걸거나
  마크를 찍으면 됩니다.
- 기준선 슬라이더를 바꾸면 다시 분석하지 않고 바로 다시 그립니다.

### 🎛 OSC로 Stream Deck 등 하드웨어 연동

<img src="docs/img/streamdeck.svg" alt="Stream Deck 페이지 예: 재생, LIVE, 이동, ON AIR, 프레임 이동, 마크, 예약 송출 / TAKE / CANCEL, 녹화" width="520">

- tm-api가 UDP로 OSC를 받습니다(명령 8401, 피드백은 보낸 쪽 8402). Bitfocus Companion을 쓰면 Stream Deck이
  그대로 조작반이 됩니다. TouchOSC, ESP32 등 OSC를 보내는 것은 무엇이든 같은 방식으로 됩니다.
- **웹 화면과 같은 규칙**: ON AIR 잠금, 예약 대기 잠금, Backup 미러, 감사 로그(`… (from osc:<ip>)`).
- **키에 실시간 피드백**: 재생 상태(PLAY / PAUSE / 준비 중), 지연, 모드, 출력 상태, 예약 카운트다운, 녹화 상태와
  남은 시간.
- 전체 주소 목록과 Companion 설정 방법: [docs/OSC_PROTOCOL.md](docs/OSC_PROTOCOL.md).

### 그 밖에

- **최소 지연 1.5초**: 아직 쓰고 있는 세그먼트를 프레임 단위로 읽고(live-edge reader), I-프레임만으로 녹화합니다
  (`intra`).
- **출력은 멈추지 않음**: 카드 클럭이 출력을 이끕니다. 프레임이 없으면 마지막 화면을 반복할 뿐 건너뛰지 않습니다.
  클럭 drift는 화면에 보여 주기만 하고, 프레임을 버려서 맞추지 않습니다.
- **서버가 거는 ON AIR 잠금**: ON AIR에서는 화면이 회색이 되는 것만이 아니라 서버가 모든 조작을 거부합니다. 다른
  브라우저나 Stream Deck으로도 송출을 움직일 수 없습니다.
- **즉시 스크럽**: 드래그하는 동안 PLAYHEAD 창에는 서버가 만든 정지 화면(I-프레임)이 나옵니다. 출력은 손을 뗄 때
  한 번만 움직입니다.
- **Main / Backup**: 똑같은 시스템 두 대. Main의 모든 운용 명령을 Backup에 그대로 보낼 수 있습니다.
- **화면 안의 로그**: 세 서비스의 로그를 걸러 볼 수 있고, **playout 요약** 버튼은 최근 1~3시간을 정리해 줍니다
  (underrun, filler, drift, 재시작, 주요 이벤트).

![최근 3시간 playout 요약](docs/img/log_summary.png)

![ON AIR 모드: 조작 잠금, 빨간 테두리와 하단 바](screenshot/%EC%BA%A1%EC%B3%90_20261219_093329.png)

*ON AIR 모드: 모드 전환과 녹화를 이어 가는 버튼 말고는 모두 잠깁니다.*

## 동작 구조

```
SDI 입력 (Duo 1) ─► tm-recorder (ffmpeg) ─► 1초 MPEG-TS 세그먼트 + 인덱스 ─► tm-playout (C++) ─► SDI 출력 (Duo 2)
                       │                    /mnt/raid0_old/timeshift              ▲    │
                       └► INPUT 미리보기 (MediaMTX)                                │    └► PLAYHEAD 미리보기 (공유 메모리)
                                                        tm-api (FastAPI :8400, OSC :8401) ─┘ unix 소켓
                                                        웹 화면 · Stream Deck · Backup 미러
```

- 세 서비스는 서로 독립입니다. tm-api가 멈춰도 녹화와 송출은 계속되고, 웹 화면을 닫아도 방송에는 아무 변화가
  없습니다.
- 설계, 타이밍, 측정 결과는 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)에 있습니다.

## 파일 구성

| 경로 | 내용 |
|---|---|
| `timemachine.json` | 설정: 채널 배치(DeckLink 장치), 저장소, 지연 한도, 미리보기, peer |
| `backend/recorder.py` | **tm-recorder**: 입력 → 1초 TS 세그먼트, 워치독, 보관 기간 관리 |
| `backend/schedule.py` | 예약 녹화(`data/schedules.json`): 매일 / 요일, 건너뛰기. recorder와 api가 함께 사용 |
| `playout/` | **tm-playout**(C++): 세그먼트 → SDI 출력, 녹화 중인 파일을 읽는 live-edge reader. `make -C playout`; 점검: `make -C playout test` (`build/tail_check`, `build/tail_lag`, `build/index_check`, `build/seek_check`) |
| `backend/run_playout.py` | `timemachine.json`의 인자로 tm-playout을 실행 |
| `backend/main.py`, `www/` | **tm-api** + 웹 화면, 포트 8400 |
| `backend/osc.py` | tm-api 안의 UDP OSC: 명령 8401, 피드백은 보낸 쪽 8402 ([docs/OSC_PROTOCOL.md](docs/OSC_PROTOCOL.md)) |
| `backend/frames.py` | 스크럽 / 이동용 정지 화면(`/api/v1/frame`) |
| `backend/sysinfo.py` | 시스템 정보 바(CPU, RAM, GPU, 디스크, NIC) |
| `backend/scenes.py`, `www/js/scenes.js` | SCENE 띠(PLAYHEAD 주변 장면 전환 + 오디오 peak) |
| `scripts/tmctl.py` | playout에 명령 보내기: `scripts/tmctl.py -s run/playout.sock delay 60` |
| `scripts/uicheck.py` | 헤드리스 브라우저로 화면 점검(콘솔 오류 + 스크린샷) |
| `deploy/install_services.sh` | systemd 서비스 3개 설치 |
| `deploy/hold_kernel_update.sh`, `hold_driver_update.sh`, `hold_security_update.sh`, `prevent_all_updates.sh` | 송출용 OS 업데이트 동결(`apply` / `status` / `undo`) |

## 실행

```
make -C playout                 # tm-playout 빌드 (/usr/local 정적 ffmpeg, DeckLink SDK 12.4)
python3 -m venv .venv && .venv/bin/pip install fastapi 'uvicorn[standard]' psutil av
./run.sh start                  # 개발용: recorder, playout, api 시작 (logs/ *.log)
./run.sh status | stop | restart [recorder|playout|api]
sudo ./deploy/install_services.sh   # 운용: systemd 서비스, 부팅 시 자동 시작
```

웹 화면: `http://<host>:8400/`. 미리보기에는 MediaMTX(RTSP :8554, WebRTC :8889)가 필요합니다.

| 포트 | 누가 | 용도 |
|---|---|---|
| TCP 8400 | tm-api | 웹 화면 + REST |
| UDP 8401(수신) / 8402(송신) | tm-api | OSC (`timemachine.json`의 `osc`) |
| `run/playout.sock`, `run/recorder.sock` | tm-playout, tm-recorder | unix 소켓, 로컬 전용(네트워크 포트 없음) |

## 운용

- **모드**: ON AIR는 모드 전환(과 녹화 START / +10분 / OPEN END) 말고 모든 조작을 잠급니다. SEARCH에서는 스크럽,
  이동, 마크, SCENE을 쓸 수 있습니다.
- **단축키(SEARCH)**: ↑/↓ ±1분, ←/→ ±10초, J/L ±0.5초, `,`/`.` ±1프레임, K 또는 Space 재생/정지, Home LIVE,
  M 마크, `/` SCENE, 1~9 컷, Ctrl+←/→ 이전/다음 컷.
- **미리보기**: INPUT과 PLAYHEAD 사이의 바를 끌면 너비 비율이 바뀝니다(각각 16:9 유지, 최소 260 px). 브라우저마다
  기억되고, 바를 더블클릭하면 반반으로 돌아갑니다. 화면 너비가 1100 px보다 좁으면 위아래로 쌓입니다.
- **SCENE**: ✕로 띠를 접고, SCENE(또는 `/`)으로 다시 엽니다. 컷 이동(1~9, Ctrl+←/→, 클릭)은 그 프레임에서 정지합니다.
- **DISK**(시스템 바): 남은 공간을 녹화 가능 시간으로도 보여 줍니다. 최근 1분 세그먼트의 실측 속도로 계산하고,
  녹화가 없으면 `intra` 45 GB/h, `xdcam50` 26 GB/h로 계산합니다. 자동 삭제가 시작될 때까지 남은 시간도 나옵니다.
- **녹화 경로와 삭제**(`timemachine.json`의 `storage`, tm-recorder 재시작 시 적용): `root` = 녹화 경로.
  `keep_free_gb`(기본 900) = 유지할 여유 공간으로, 이보다 줄면 오래된 녹화부터 지워 다시 확보합니다.
  `retention_hours`(3) = 보관 시간, 0이면 제한 없음. 두 규칙 모두 playout이 아직 재생할 구간은 지우지 않고,
  공간 규칙은 최근 10분도 남깁니다.
- **지연 범위**(`timemachine.json`의 `playout`, tm-playout + tm-api 재시작 시 적용): `min_delay` 1.5초 ~
  `max_delay` 10800초(3시간, `retention_hours`와 같게 유지). 스크럽은 남아 있는 가장 오래된 녹화에서 멈춥니다.
- **클럭 drift**: 출력은 프레임을 건너뛰지 않습니다. genlock이 없으면(REF FREE) 지연이 출력 카드 클럭을 따라
  변합니다(현재 41분에 약 1프레임씩 길어짐). LIVE나 다른 명령을 주면 다시 맞춰집니다. 아래 통계의 `drift`(프레임)와
  `repeat`(지연이 `min_delay` 아래로 내려갈 때만 반복한 프레임)으로 확인합니다. 출력을 genlock하면 drift가 없어집니다.
- **예약 송출**: [주요 기능](#-프레임-정확한-예약-송출) 참고. 오늘 이미 지난 시각은 내일로 잡힙니다. 상태는
  `data/playout.state`(`arm`)와 `data/ui.json`(`cue`)에 저장됩니다.
- **"준비 중"**(파란색): 명령이 프레임 디코드를 기다리는 중입니다(최대 1.5초). 그다음 상태(PLAY / PAUSE)를 함께
  보여 줍니다.
- **녹화**: START는 `recorder.default_minutes`(120분) 동안 녹화하고, +10분은 연장, OPEN END는 끝 시각을 없앱니다.
  남은 시간은 마지막 5분에 빨갛게 깜빡입니다. **⏰ 예약**: 매일 / 요일 일정. 예약 회차 중 STOP은 그 회차만 중단하고,
  회차 하나씩 건너뛸 수 있습니다.
- **녹화 포맷**(`recorder.codec`): `intra`(기본, MPEG-2 4:2:2 I-프레임 전용, ≤100 Mb/s, 약 45 GB/h, 최소 지연
  1.5초에 필요) 또는 `xdcam50`(long GOP 50 Mb/s, 약 26 GB/h, 최소 지연 약 3.5초).

## 로그

각 서비스는 `logs/<서비스>.log`에 이어서 씁니다(run.sh와 systemd 모두). 통계 줄 아래 **로그** 버튼으로 로그 패널을
엽니다.

- **필터**: 소스 `api` / `playout` / `recorder`(시간순으로 합침), 최소 레벨(전체 / INFO+ / WARN+ / ERROR),
  `status`(playout의 5초 상태 JSON 줄, 기본 꺼짐), 텍스트(`a|b` = 둘 중 하나), 줄 수, 자동 갱신(2초. 위로 스크롤해
  읽는 동안은 끝으로 넘어가지 않음). 설정은 브라우저마다 기억됩니다.
- **playout 요약 1h / 2h / 3h**: 그 시간 동안 tm-playout의 상태 줄과 이벤트를 정리합니다. 판정(정상 / 주의 / 문제),
  underrun / late / dropped / filler / repeat / tail-drop 횟수(playout 재시작을 넘어 합산), (재)시작, 상태 줄 공백,
  지연과 drift 범위, buffered / queue 최소값, 가장 느린 디코드와 seek, 종류별 명령, 주요 이벤트(같은 줄 반복은
  `×N`으로 접음).
- REST: `GET /api/v1/logs?src=api,playout,recorder&n=500&level=WARNING&q=drift|filler&status=0`,
  `GET /api/v1/logs/summary?hours=3` (0.1 ~ 24).

명령과 오류 말고 서비스가 남기는 줄:

| 서비스 | 줄 | 언제 |
|---|---|---|
| tm-playout | 상태 JSON | 5초마다 |
| tm-playout | `output: N late, M dropped frame(s) …` | 카드가 늦은 / 버린 프레임을 알린 초에 |
| tm-playout | `drift: delay +N frames …`, `filler …`, `underrun …`, `commit …` | 생길 때마다 |
| tm-playout | `play_at fired: … error ±N ms` | 예약 송출이 시작될 때 |
| tm-playout | `index: cannot read …` | 세션마다 처음 3개, 그 뒤로는 인덱스를 훑을 때마다 개수 한 줄 |
| tm-recorder | `health: session …, N segment(s) in 300 s (expected 300), input ok, …` | 5분마다(개수가 2% 넘게 어긋나거나 신호가 없으면 WARNING) |
| tm-recorder | `retention: deleted N segment(s) … in the last 10 min` | 10분마다(공간 규칙 삭제는 즉시) |
| tm-recorder | `ffmpeg: …`(오류, overrun, drop, 잘못된 / 손상된 데이터) | 최대 10초에 한 줄, 생략한 개수 표시 |

tm-playout 줄에는 날짜가 붙습니다(날짜가 없는 예전 줄은 요약이 파일 시각으로 날짜를 추정합니다).
로그 파일은 회전되지 않습니다. playout.log는 하루 약 10 MB씩 늘어납니다.

## 채널 배치

`timemachine.json`의 `channels`에서 정합니다. 이름은 `ffmpeg -sources decklink`가 보여 주는 그대로 씁니다.
바꾼 뒤에는 그 장치를 쓰는 서비스를 재시작합니다.

```json
"channels": {
  "record_input":   "DeckLink Duo (1)",
  "playout_output": "DeckLink Duo (2)",
  "monitor_input":  "DeckLink Duo (3)"
}
```

**PLAYHEAD 미리보기 소스**(`preview.pgm_source`, tm-playout + tm-api 재시작 시 적용):
`"playout"`(기본) = tm-playout이 카드에 넘기는 프레임을 공유 메모리(`playout.preview_shm`, `/dev/shm/tm_pgm`)로
받습니다. SDI 루프백이 필요 없어 `monitor_input`은 쓰지 않고 Duo (3)은 비어 있습니다.
`"decklink"` = `monitor_input`으로 들어오는 SDI 루프백(카드를 거친 신호). playout은 미리보기를 기다리지 않습니다.
미리보기가 느리거나 멈춰도 미리보기 프레임만 빠집니다.

## 설정 (`timemachine.json`)

세 서비스가 같은 파일을 읽습니다(`backend/config.py`). 빠진 키는 아래 기본값을 씁니다(깊은 병합). 그래서 파일에는
기본값과 다른 것만 있으면 됩니다. 상대 경로는 프로젝트 폴더 기준이고, `TM_CONFIG=/path/file.json`으로 다른 파일을
쓸 수 있습니다. 실행 중에 다시 읽지 않으므로, 바꾼 뒤에는 "재시작" 열의 서비스를 재시작합니다
(`./run.sh restart <서비스>`). **playout**을 재시작하면 SDI 출력이 약 1.5초 끊깁니다. recorder를 재시작하면 녹화에
몇 초 공백이 생깁니다. api 재시작은 방송에 영향이 없습니다.

이 시스템의 현재 파일:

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

| 키 | 기본값 | 의미 | 재시작 |
|---|---|---|---|
| `system.name` | `"MAIN"` | 화면 상단과 브라우저 제목에 나오는 이름 | api |
| `system.role` | `"main"` | `main` / `backup`, 표시용 | api |
| `http.host`, `http.port` | `"0.0.0.0"`, `8400` | 웹 화면과 REST API | api |
| `osc.enabled` | `true` | OSC 제어([docs/OSC_PROTOCOL.md](docs/OSC_PROTOCOL.md)) | api |
| `osc.host`, `osc.listen_port` | `"0.0.0.0"`, `8401` | 명령 수신(UDP) | api |
| `osc.send_port` | `8402` | 피드백 송신. 보낸 쪽 주소로(또는 `/subscribe`에서 지정한 포트로) | api |
| `data_dir` | `"data"` | `ui.json`(모드, 마크, 예약 송출), `schedules.json`, `sys_hist.json`, 상태 파일 | 전부 |
| `storage.root` | `/mnt/raid0_old/timeshift` | 녹화 경로, 세션마다 폴더 하나 | 전부 |
| `storage.retention_hours` | `3.0` | 이보다 오래된 녹화는 삭제. `0` = 시간 제한 없음 | recorder |
| `storage.keep_free_gb` | `900` | 유지할 여유 공간. 이보다 줄면 가장 오래된 녹화부터 삭제(playout이 아직 재생할 구간과 최근 10분은 제외). 예전 이름 `min_free_gb`도 읽음 | recorder |
| `channels.record_input` | `DeckLink Duo (1)` | 녹화할 SDI 입력(`ffmpeg -sources decklink`의 이름) | recorder |
| `channels.playout_output` | `DeckLink Duo (2)` | 타임시프트 송출 SDI 출력 | playout |
| `channels.monitor_input` | `DeckLink Duo (3)` | 출력 루프백. `preview.pgm_source`가 `"decklink"`일 때만 사용. `""` = 없음 | api |
| `recorder.codec` | `"intra"` | `intra` = MPEG-2 4:2:2 I-프레임 전용(약 45 GB/h, 최소 지연 1.5초에 필요). `xdcam50` = long GOP 50 Mb/s(약 26 GB/h, 최소 지연 약 3.5초) | recorder |
| `recorder.video_bitrate` | `"100M"` | `intra` 전용(`xdcam50`은 항상 50M) | recorder |
| `recorder.threads` | `8` | 인코더 스레드 | recorder |
| `recorder.default_minutes` | `120` | START 버튼의 녹화 길이 | recorder |
| `recorder.extend_minutes` | `10` | +10 버튼 | recorder |
| `recorder.stall_sec` | `8` | 새 세그먼트가 이만큼 없으면 ffmpeg 재시작(첫 세그먼트 전에는 20초) | recorder |
| `recorder.retry_sec` | `[2, 3, 5, 8, 10]` | 재시작 시도마다 기다리는 시간(마지막 값 반복) | recorder |
| `recorder.socket`, `recorder.state` | `run/recorder.sock`, `data/recorder.state` | 제어 소켓, 재개용 상태 | recorder, api |
| `playout.min_delay` | `2.0`(여기서는 `1.5`) | 최소 지연, LIVE가 가는 곳(초). 1.5는 `intra` 필요 | playout, api |
| `playout.max_delay` | `10800.0` | 최대 지연 = 스크럽으로 갈 수 있는 과거(초). `retention_hours`와 같게 유지 | playout, api |
| `playout.start_delay` | `10.0` | 맨 처음 시작할 때의 지연(이후에는 마지막 상태를 복구) | playout |
| `playout.filler` | `"hold"` | 보여 줄 것이 없을 때(공백, underrun): `hold` = 마지막 화면, `black` | playout |
| `playout.freeze` | `"field"` | 정지 화면: `field`(한 필드를 줄 복제, 떨림 없음) / `frame` | playout |
| `playout.preroll`, `playout.lead` | `5`, `6` | 카드에 미리 넘기는 / 큐에 준비하는 프레임 수. 낮을수록 반응이 빠르고 여유가 적음 | playout |
| `playout.decoders` | `2` | 세그먼트 디코드 스레드(seek 전용 1개 별도) | playout |
| `playout.preview_shm` | `/dev/shm/tm_pgm` | PLAYHEAD 미리보기 공유 메모리(`pgm_source` `"playout"`) | playout, api |
| `playout.binary`, `.socket`, `.state` | `playout/build/tm-playout`, `run/playout.sock`, `data/playout.state` | 프로그램, 제어 소켓, 마지막 rate/지연/위치/예약 | playout, api |
| `preview.enabled` | `true` | 웹 미리보기(MediaMTX 필요). 송출 경로에는 영향 없음 | recorder, api |
| `preview.rtsp_base` | `rtsp://127.0.0.1:8554` | MediaMTX RTSP 입력 | recorder, api |
| `preview.webrtc_port` | `8889` | 브라우저가 쓰는 MediaMTX WebRTC(WHEP) 포트 | api |
| `preview.input_path`, `preview.pgm_path` | `tm_in`, `tm_pgm` | INPUT과 PLAYHEAD의 MediaMTX 경로 | recorder / api |
| `preview.pgm_source` | `"playout"` | PLAYHEAD 미리보기: `playout` = playout이 카드에 넘기는 프레임(SDI 불필요). `decklink` = `monitor_input` 루프백 | playout, api |
| `peer.url`, `peer.mirror` | `""`, `false` | 운용 명령을 똑같이 보낼 Backup 시스템(Main / Backup 참고) | api |
| `ui.scene_seconds` | `5` | SCENE 분석: PLAYHEAD 앞뒤 ±초 | api |
| `ui.direct_seek` | `false` | 예약됨, 현재 화면에서는 쓰지 않음 | — |

## 업데이트 동결 (송출 장비)

스크립트마다 `apply`(기본, sudo 필요), `status`(읽기만), `undo`를 받습니다. undo는 그 스크립트가 건 hold만 풉니다
(`/var/lib/timemachine-hold/`에 기록). 예전에 손으로 건 hold는 그대로 둡니다.

| 스크립트 | 하는 일 |
|---|---|
| `hold_kernel_update.sh` | 커널 메타 + image/modules/headers/firmware를 `apt-mark hold`. unattended-upgrades에서 linux-* 제외 |
| `hold_driver_update.sh` | Desktop Video(DeckLink), NVIDIA 드라이버/CUDA, dkms hold |
| `hold_security_update.sh` | 자동(보안) 업그레이드 끔. 목록은 계속 갱신되어 `status`로 대기 중인 업데이트를 볼 수 있음 |
| `prevent_all_updates.sh` | 위의 전부 + 모든 자동 업데이트 끔(apt 타이머, snap refresh, fwupd, PackageKit, update-notifier, motd-news, 릴리스 업그레이드 안내) + 설치된 패키지 전부 hold |

계획된 업데이트: `sudo deploy/prevent_all_updates.sh undo && sudo apt update && sudo apt upgrade` 뒤에 DeckLink /
NVENC / 녹화 + 송출을 시험하고, `sudo deploy/prevent_all_updates.sh`를 다시 실행합니다. Main이 방송하는 동안
Backup을 먼저 업데이트합니다.

## Main / Backup

두 시스템은 똑같고 완전히 독립입니다. 둘 사이의 전환은 후단 라우터가 합니다.
Main에 `"peer": {"url": "http://<backup>:8400", "mirror": true}`를 넣으면 모든 운용 명령을 Backup에서도 똑같이
실행합니다. 두 출력은 거의 같이 움직이지만 프레임 단위로 일치하지는 않습니다.
