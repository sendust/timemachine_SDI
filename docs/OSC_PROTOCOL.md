# TIMEMACHINE OSC 프로토콜

Stream Deck(Bitfocus Companion), TouchOSC, ESP32 같은 외부 장치에서 TIMEMACHINE을 제어하고 상태를 받는 방법이다.
구현은 `backend/osc.py`(코덱, 서버)와 `backend/main.py`(`osc_handle`, `osc_state`)에 있다.

## 1. 전송과 포트

| 항목 | 값 |
|---|---|
| 프로토콜 | OSC 1.0, UDP. 번들(`#bundle`)도 받는다(안의 메시지를 순서대로 처리) |
| 받는 포트 | `timemachine.json` → `osc.listen_port` (기본 **8401**) |
| 피드백 포트 | `osc.send_port` (기본 **8402**). 피드백은 **명령을 보낸 쪽 IP**의 이 포트로 간다 |
| 바인드 주소 | `osc.host` (기본 `0.0.0.0`) |
| 끄기 | `osc.enabled: false` |
| 주소 접두사 | 모든 주소는 `/timemachine/`으로 시작한다 |

```json
"osc": { "enabled": true, "host": "0.0.0.0", "listen_port": 8401, "send_port": 8402 }
```

- OSC는 tm-api(웹 서버) 안에서 돈다. 설정을 바꾸면 tm-api만 재시작한다(`./run.sh restart api`). SDI 출력에는 영향이 없다.
- 시작하면 로그에 `OSC listening on udp/8401, feedback to <sender>:8402`가 남는다.
  포트가 이미 쓰이고 있으면 `OSC bind udp/8401 failed`가 남고, OSC 없이 나머지는 정상 동작한다.
- **인증이 없다.** 방송 LAN 안에서만 쓴다. 방화벽 밖으로 8401을 열지 않는다.

## 2. 규칙

- 명령은 웹 페이지와 **같은 경로**로 처리된다.
  - **ON AIR 모드**에서는 웹과 똑같이 잠긴다. 거절된 명령에는 `/timemachine/error`(사유 문자열)가 보낸 쪽으로 간다.
  - ON AIR에서도 되는 것: `mode`, `mode/toggle`, `rec/start`, `rec/extend`, `rec/openend`, `status`, `subscribe`.
  - 예약 송출 대기 중(`cue/state` = `ARMED`)에는 재생·이동·`mode onair`가 거절되고 `cue/cancel`, `cue/take`, 녹화, 마크 추가만 된다.
  - Main에서 `peer.mirror`가 켜져 있으면 Backup으로도 전달된다.
  - 로그에는 `(from osc:<ip>)`로 남는다. 예: `playout pause (from osc:10.0.0.21) -> ok`.
- 숫자 인자는 `i`(int)와 `f`(float) 모두 받는다. `T`/`F`는 숫자로 보지 않는다.
- 응답은 따로 없다. 성공은 피드백 값이 바뀌는 것으로 확인하고, 실패만 `/timemachine/error`로 온다.

## 3. 명령

### 재생

| 주소 | 인자 | 동작 |
|---|---|---|
| `/timemachine/play` | | 재생 |
| `/timemachine/pause` | | 정지(화면 유지) |
| `/timemachine/toggle` | | 재생 ↔ 정지 |
| `/timemachine/live` | | 최소 delay(`playout.min_delay`)로 재생 |
| `/timemachine/delay` | `f` 초 | 이 delay로 재생. 예: `/timemachine/delay 30.0` |
| `/timemachine/jump` | `f` 초 | 현재 위치에서 상대 이동(+ 앞으로, − 뒤로). 재생/정지 상태는 유지 |
| `/timemachine/step` | `[i]` 프레임 | 프레임 단위 이동 후 정지. 인자가 없으면 +1 |
| `/timemachine/seek` | `s` `"HH:MM:SS"` 또는 `"HH:MM:SS.ff"` | 그 시각으로 이동(ff = 프레임 0–29). 오늘 기준이고, 지금보다 뒤의 시각이면 어제로 본다 |

- 녹화 범위 밖으로 가는 명령은 범위 끝(가장 오래된 기록 / 최소 delay)에서 멈춘다.
- 이동 명령은 목표 프레임이 디코드될 때까지(최대 1.5 s) **준비 중** 상태가 된다. 피드백 `state`가 `PREP_PLAY` / `PREP_PAUSE`가 된다.

### 마크

| 주소 | 인자 | 동작 |
|---|---|---|
| `/timemachine/mark` | `[s]` 메모 | 지금 송출 중인 위치에 마크 추가 |
| `/timemachine/mark/go` | `i` 번호 | n번 마크로 이동(1부터, 웹 목록 순서). 재생/정지 상태는 유지 |

### 모드

| 주소 | 인자 | 동작 |
|---|---|---|
| `/timemachine/mode` | `s` `onair` \| `search` | 모드 전환. ON AIR로 바꿀 때 정지 상태였으면 재생을 시작한다(웹과 같음) |
| `/timemachine/mode/toggle` | | ON AIR ↔ SEARCH |

### 예약 송출

| 주소 | 인자 | 동작 |
|---|---|---|
| `/timemachine/cue/arm` | `s` `"HH:MM:SS[;ff]"` `[i]` 마크 번호 | 정지된 PLAYHEAD(또는 n번 마크 프레임으로 이동 후 정지)를 그 시각에 재생 시작한다. 지난 시각이면 내일. SEARCH 모드, 정지 상태에서만 |
| `/timemachine/cue/cancel` | | 예약 해제(정지 상태 유지) |
| `/timemachine/cue/take` | | 예약 시각을 기다리지 않고 지금 재생 + ON AIR |

예약 시각이 되면 재생이 시작되고 모드가 ON AIR로 바뀐다(`/timemachine/mode` = `ONAIR`).

### 녹화

| 주소 | 인자 | 동작 |
|---|---|---|
| `/timemachine/rec/start` | `[i]` 분 또는 `s "open"` | 녹화 시작. 인자가 없으면 기본 길이(`recorder.default_minutes`, 120분). `"open"`이면 끝 시각 없음. 이미 녹화 중이면 길이만 새로 정한다 |
| `/timemachine/rec/stop` | | 녹화 정지(예약 녹화면 이번 회차 중단). **ON AIR에서는 거절** |
| `/timemachine/rec/extend` | `[i]` 분 | 끝 시각 연장. 인자가 없으면 `recorder.extend_minutes`(10분) |
| `/timemachine/rec/openend` | | 끝 시각 없애기(정지할 때까지 녹화) |

### 상태 받기

| 주소 | 인자 | 동작 |
|---|---|---|
| `/timemachine/status` | | 전체 상태를 보낸 쪽 `IP:send_port`로 한 번 보낸다 |
| `/timemachine/subscribe` | `[i]` 포트 | 상태가 바뀔 때마다 푸시한다. 목적지는 보낸 쪽 IP와 인자 포트(없으면 `send_port`). **10분 동안 유지**되고, 다시 보내면 연장된다. 처음 구독하면 전체 상태를 한 번 보낸다 |
| `/timemachine/unsubscribe` | | 이 IP의 구독을 모두 끝낸다 |

## 4. 피드백

`subscribe`한 목적지에는 0.25 s마다 **바뀐 값만** 보낸다. 한 번에 목적지마다 최대 24개를 보내고, 나머지는 다음 주기에 보낸다(작은 수신기가 몰린 패킷을 잃지 않게).

| 주소 | 형식 | 값 |
|---|---|---|
| `/timemachine/state` | `s` | `PLAY`, `PAUSE`, `PREP_PLAY`(준비 중 → 재생), `PREP_PAUSE`(준비 중 → 정지), `DOWN`(playout 연결 없음) |
| `/timemachine/rate` | `i` | 1 재생, 0 정지 |
| `/timemachine/pending` | `i` | 1 = 준비 중 |
| `/timemachine/delay` | `s` | `"HH:MM:SS.ff"` (ff = 프레임) |
| `/timemachine/delay_sec` | `f` | 초(소수 첫째 자리) |
| `/timemachine/src` | `s` | 지금 송출 중인 화면의 녹화 시각 `"HH:MM:SS.ff"` |
| `/timemachine/mode` | `s` | `ONAIR`, `SEARCH` |
| `/timemachine/onair` | `i` | 1 = ON AIR |
| `/timemachine/output` | `s` | 최근 5 s 출력 상태: `OK`, `HOLD`(filler 발생), `UNDERRUN`, `DOWN` |
| `/timemachine/ref` | `i` | 1 = 레퍼런스(genlock) 잠김 |
| `/timemachine/marks` | `i` | 마크 개수 |
| `/timemachine/name` | `s` | 시스템 이름(`system.name`, 예: `MAIN`) |
| `/timemachine/rec/state` | `s` | `REC`, `STOP`, `ERR`(녹화해야 하는데 안 되고 있음 / recorder 연결 없음) |
| `/timemachine/rec` | `i` | 1 = 녹화 켜짐 |
| `/timemachine/rec/remain` | `s` | 남은 시간 `"HH:MM:SS"`, `"OPEN"`(끝 없음), `""`(정지) |
| `/timemachine/rec/end` | `s` | 끝 시각 `"HH:MM"`, 없으면 `""` |
| `/timemachine/cue/state` | `s` | `ARMED`(예약 대기), `IDLE` |
| `/timemachine/cue/at` | `s` | 예약 시각 `"HH:MM:SS"`, 없으면 `""` |
| `/timemachine/cue/remain` | `s` | 남은 시간 `"HH:MM:SS"`, 없으면 `""` |
| `/timemachine/error` | `s` | 거절 사유(명령을 보낸 쪽에만, 구독과 관계없이) |

## 5. Bitfocus Companion 설정 예

1. Connection 추가: **Generic OSC**. Target host = TIMEMACHINE 서버 IP, Target port = **8401**, Listen port = **8402**.
2. Trigger 추가: 30 s마다 `/timemachine/subscribe` 보내기. Companion이 재시작돼도 다시 구독된다.
3. 버튼 예:

| 버튼 | 누를 때 | 피드백 |
|---|---|---|
| PLAY/PAUSE | `/timemachine/toggle` | `/timemachine/state` = `PLAY` 초록, `PAUSE` 노랑, `PREP_*` 파랑 |
| LIVE | `/timemachine/live` | 텍스트에 `/timemachine/delay` |
| −10 s / +10 s | `/timemachine/jump -10.0` / `10.0` | |
| −1 / +1 프레임 | `/timemachine/step -1` / `1` | |
| MARK | `/timemachine/mark` | 텍스트에 `/timemachine/marks` |
| ON AIR | `/timemachine/mode/toggle` | `/timemachine/mode` = `ONAIR` 빨강 |
| REC +10분 | `/timemachine/rec/extend` | 텍스트에 `/timemachine/rec/remain` |
| 예약 TAKE | `/timemachine/cue/take` | `/timemachine/cue/state` = `ARMED` 노랑, 텍스트에 `/timemachine/cue/remain` |

## 6. 시험 방법

명령 없이 상태만 읽는 예(운영 중에도 안전하다):

```python
import socket, sys; sys.path.insert(0, "/home/sendust/timemachine_radio")
from backend.osc import encode, decode
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("0.0.0.0", 8402)); s.settimeout(1)
s.sendto(encode("/timemachine/status"), ("127.0.0.1", 8401))
while True: print(decode(s.recvfrom(65535)[0]))
```

명령 시험은 운영 중인 출력을 움직인다. 방송 중이면 테스트 체인(다른 `TM_CONFIG`, 출력 Duo (4), 다른 OSC 포트)에서 한다.
2026-12-18 테스트 체인에서 모든 명령, ON AIR 거절, 알 수 없는 주소 오류, `PREP_PAUSE`/`PREP_PLAY` 피드백을 확인했다.
