# timemachine SDI — 시스템 구조 (v2, 2026-12-18, 구현 기준)

HD-SDI 입력을 녹화하면서 녹화 중인 파일을 곧바로 읽어 HD-SDI로 내보내는 타임시프트 시스템.
라이브 방송용이므로 **출력이 끊기지 않는 것**을 최우선으로 한다.

## 0. 요구사항 (확정)

| 항목 | 결정 |
|---|---|
| 포맷 | 1080i59.94, 임베디드 오디오 8ch, SDI 타임코드 없음 |
| delay | 1.5 s~3시간 (`max_delay` 10800 s, 보관 `retention_hours` 3과 맞춤). 실제 범위는 남아 있는 가장 오래된 녹화까지 |
| 최소 delay | 기본 2.0 s (`min_delay`). 1 s 세그먼트에서 안정적으로 가능한 값 |
| 운용 | 운영자가 pause / seek를 수시로 한다 |
| 레퍼런스 | 지금은 free-run. 나중에 외부 레퍼런스를 연결하며 코드 변경은 필요 없다 |
| 출력 엔진 | C++ playout 데몬 (Claude가 유지보수) |
| 이중화 | Main / Backup 동일 시스템 2대. **프레임 단위 일치는 필요 없다**(명령 미러로 대략 따라감) |
| 녹화 경로 | `/mnt/raid0_old/timeshift` |
| 채널 구성 | `timemachine.json`의 `channels`에서 설정. 기본값: Duo (1) 녹화 입력, Duo (2) 재생 출력, Duo (3) 출력 모니터(루프백) |

## 1. 구성

```
 SDI IN ─► [Duo (1)] ─► tm-recorder (ffmpeg, Python 감시) ─► /mnt/raid0_old/timeshift/<session>/seg_*.ts
                              └─ tee(onfail=ignore) ─► MediaMTX tm_in (입력 프리뷰)
                                                              │ 닫힌 세그먼트만
                                                              ▼
                              tm-playout (C++, DeckLink SDK 12.4 + 정적 ffmpeg libav)  ◄─ unix socket
                                                              │
 SDI OUT ◄────────────────── [Duo (2)]
                              tm-playout ─(공유 메모리 /dev/shm/tm_pgm, 640×360 + 8ch)─► tm-api 의 ffmpeg ─► MediaMTX tm_pgm
                              (pgm_source "decklink"이면 예전처럼 [Duo (2)] ─루프백─► [Duo (3)] ─► ffmpeg)
                              tm-api (FastAPI :8400): REST/SSE, 장면 분석, Backup 명령 미러, 웹 UI(www/)
```

- 세 서비스는 **서로 의존하지 않는다**(systemd unit 3개, 각각 `Restart=always`).
  - tm-api가 죽어도 녹화와 출력은 계속된다.
  - tm-recorder가 죽으면 그 구간만 기록에 gap이 생긴다.
  - tm-playout이 죽으면 약 1.5초 출력이 끊긴 뒤 같은 상태로 복귀한다.
- 녹화와 재생은 **파일만 공유한다.** 녹화 중인 파일은 읽지 않는다.

## 2. 타임라인: 절대 프레임 번호 `idx`

`idx = round(unix_time × 30000/1001)`. 화면에 표시하는 시각은 idx를 되돌린 벽시계 시각이다.

- **세션 시작 정렬**: 녹화 시작 시 `t0` = 지금 + 3 s(정수 초)를 `session.json`에 먼저 쓴다. 그리고 ffmpeg 로컬 패치 `-wait_for_ntp`로 **t0에 가장 가까운 프레임**부터 녹화한다.
  실측 결과 첫 프레임은 목표 대비 −10.5 ms였다.
- **세션 안**: 프레임 번호는 카드 하드웨어 클럭(`-video_pts video`)으로 센다. 그래서 끊김과 중복이 없다(실측 960프레임, 모든 간격 정확히 3003/90 kHz).
  - `-video_pts abs_wallclock`은 쓰지 않는다. 프레임 도착 시각을 시스템 시계 기준으로 반올림하므로, 입력 클럭과 시스템 시계의 위상이 반 프레임 경계에 오면 지터 때문에 같은 번호가 두 번 나오거나 번호가 건너뛴다.
- **세그먼트 위치**: ffmpeg segment list(csv)의 시간은 세션마다 일정한 값(mux delay, 1.4 s)만큼 어긋나 있다. 또 첫 줄은 0으로 기록된다. 그래서 다음과 같이 처리한다.
  - 1번째 세그먼트는 파일에서 첫 pts와 프레임 수를 읽는다.
  - 2번째 세그먼트로 csv 오프셋을 보정한다.
  - 이후 세그먼트는 csv만으로 위치를 정한다(600개마다 파일과 대조). 시작할 때 파일 1만 개를 열지 않기 위해서다.
- **입력 클럭 드리프트**: 세그먼트 파일의 mtime(닫힌 시각)과 idx를 비교해 `live_offset`(입력 클럭 대 시스템 시계, 프레임 단위)을 추정한다.
  - "지금 입력되는 프레임" = `FPS × now + live_offset`
  - 세션이 바뀌면 추정을 새로 시작한다.

## 3. 녹화 (tm-recorder = `backend/recorder.py`)

- ffmpeg 설정(요지): DeckLink Hi59, 8ch, `-audio_depth 32`, `-raw_format yuv422p10`, `-wait_for_ntp`.
  - 영상: XDCAM HD422 50M(mpeg2video 4:2:2, closed GOP 15, B 2, CBR 50M, ildct/ilme, TFF).
  - 오디오: s302m(24 bit 8ch). `asetnsamples=1600`이 필요하다. DeckLink 오디오 패킷이 s302m 프레임 한도를 넘기 때문이다.
  - 세그먼트: `-f segment -segment_time 1.001`, mpegts, 30 프레임 = 2 GOP.
- **감시**: ffmpeg가 종료되거나 새 세그먼트가 8 s 동안 없으면 재시작한다. 재시도 간격은 2→3→5→8→10 s다.
  - 실측: ffmpeg를 끈 직후에는 DeckLink 입력이 1~2 s 동안 "Cannot enable video input"을 낸다. 재시도로 해결된다.
  - 세그먼트를 하나도 만들지 못한 세션 폴더는 지운다.
  - stderr pipe는 1 MB로 늘린다. 입력 신호가 없어지거나 돌아오는 것도 감지한다.
- **보관**: 10 s마다 `storage.root`(녹화 경로)를 다음 조건으로 정리한다. 언제나 오래된 세그먼트부터 지운다.
  - 나이: `retention_hours`(3 h)보다 오래된 세그먼트를 지운다. 0이면 나이 제한 없음.
  - 여유 공간: 디스크 여유가 `keep_free_gb`(기본 900 GB) 아래면, 다시 그만큼 비워질 때까지 오래된 것부터 지운다
    (한 번에 최대 3000개, 10 s마다 반복). 예전 이름 `min_free_gb`도 읽는다.
  - 두 규칙 모두 playout의 현재 위치 − 60 s보다 앞쪽은 절대 지우지 않는다. 여유 공간 규칙은 최근 10분도 지우지 않는다.
    보호된 부분 때문에 다 비우지 못하면 5분마다 `disk: still … below keep_free_gb` 경고를 남긴다.
  - 녹화 경로 밖의 파일은 건드리지 않는다. 같은 디스크의 다른 데이터가 늘어도 이 폴더의 녹화만 줄어든다.
  - 시험(2026-12-18, 가짜 디스크): 0.5 GB 부족 → 0.5 GB 삭제, 큰 부족 → 최근 10분만 남김, playhead 보호 확인.
- **녹화 상태**(`data/recorder.state`, JSON: wanted, until, by, handled)는 재시작 후에도 유지된다.
  - 상태 파일이 없으면(첫 실행) 녹화 on, OPEN END. 재시작이 녹화를 스스로 끝내는 일은 없다.
  - 예전 형식("on"/"off")도 읽는다.
- **녹화 길이**: 녹화마다 끝 시각(`until`, None = OPEN END)이 있고, 그 시각에 recorder가 스스로 정지한다(`REC END` 로그).
  - START = `recorder.default_minutes`(120분), +10분 = `extend_minutes`, OPEN END = 끝 시각 없앰.
  - 소켓 명령: `start [분|open]`, `stop`, `extend [분]`, `openend`.
- **예약 녹화**(`backend/schedule.py`, `data/schedules.json`):
  - 일정 = 이름, 사용 여부, 요일(0=월 … 6=일, 7개 = 매일), 시작 HH:MM(서버 현지 시각), 길이(분), 건너뛸 회차 목록.
  - tm-api가 파일을 쓰고, tm-recorder가 mtime을 보고 다시 읽는다. 웹 페이지가 열려 있지 않아도 동작한다.
  - 회차가 시작되면(진행 중인 회차에 recorder가 늦게 떠도) 녹화를 켜고 끝 시각 = 회차 끝으로 둔다.
  - 이미 녹화 중이면 끝 시각만 회차 끝까지 늘린다(OPEN END면 그대로).
  - **사용자 개입**: 진행 중 STOP = 이번 회차 중단(다음 회차는 그대로). 시작한/중단한 회차는 `handled`에 남아 재시작 후에도 다시 켜지지 않는다. 다가오는 회차는 하나씩 건너뛰기/복원할 수 있다.
  - 시험(2026-12-18, 합성 입력 테스트 인스턴스): 길이 도달 정지, 연장, OPEN END, 예약 시작·종료, 건너뛰기, 중단 후 재시작해도 꺼진 채 유지, 수동 녹화 중 예약 시작 시 연장. 모두 정상.
- 데이터량: 약 26 GB/h(50M 영상 + 8ch 24bit 오디오).

## 4. 출력 (tm-playout = `playout/`, C++17)

| 파일 | 역할 |
|---|---|
| `segindex.cpp` | session.json과 index.csv를 50 ms마다 읽어 닫힌 세그먼트를 등록. live_offset 추정 |
| `decoder.cpp` | 세그먼트 1개를 UYVY 프레임과 8ch s32 오디오로 디코드(워커 2개 + 탐색 전용 1개). 목표 프레임부터 디코드하고 프레임마다 바로 공개한다. 실측: 목표 프레임까지 약 21 ms, 세그먼트 전체 약 210 ms |
| `engine.cpp` | DeckLink 스케줄 출력, 앵커 모델, 명령, 오디오, 드리프트 보정, 상태 저장 |
| `main.cpp` | 설정 인자, unix socket 제어, 5 s마다 상태 로그 |

- **녹화 코덱**(`recorder.codec`):
  - `intra`(기본): MPEG-2 4:2:2 I-프레임만, 최대 100 Mb/s VBR. 45 GB/시간.
  - `xdcam50`: GOP 15, 50 Mb/s.
  - 둘 다 `flush_packets=1`이라 프레임이 인코드되자마자 파일에 쓰인다(약 40 ms 간격으로 커진다).
- **라이브 엣지 리더**(`playout/src/tail.cpp`):
  - 녹화 중인 세그먼트를 프레임 단위로 따라가며 디코드한다.
    - 파일이 커질 때까지 기다리는 AVIO를 쓴다.
    - 스트림 probe 없이 mpegts를 demux하고, slice 스레드로 디코드한다.
  - 디코드한 프레임은 미리 할당한 `Decoded`(n/na는 atomic)에 바로 들어간다. 캐시와 인덱스(growing 항목)에 등록되어 있으므로 producer가 곧바로 쓴다.
  - 세그먼트가 닫히면 csv 줄이 growing 항목을 대체한다. 위치나 프레임 수가 다르면 tail 사본을 버리고 일반 디코드로 넘어간다.
  - 이전에는 닫힌 1 s 세그먼트를 통째로 디코드해야 해서 최소 delay가 약 3 s였다. 2 s에서는 초당 5~6회 filler가 났다(2026-12-18 실측).
  - 합성 I-프레임 녹화로 Duo (4)에서 측정했다.

    | delay | 결과 |
    |---|---|
    | 1.0 s | 60 s 동안 filler 0 |
    | 0.9 s | 45 s 동안 filler 0 |
    | 0.8 s | filler 53 |
    | 0.6 s | filler 27% |

  - `make test && build/tail_check <root> N`: tail 디코드와 닫힌 파일의 일반 디코드를 비교한다. 비디오 바이트, abase, 오디오 샘플이 모두 같았다(8/8).
  - 실제 입력(2026-12-18):
    - 녹화 지연: 디스크에 쓰인 최신 프레임은 시계보다 약 0.57 s 늦다(캡처 + 인코드). `playout_calib` off0(약 −17 프레임)와 같은 값이다.
    - tail의 mpegts 헤더 스캔은 기본 probesize 5 MB(인트라 약 12 프레임)를 읽은 뒤에야 패킷을 낸다. 그래서 엣지가 0.57~1.52 s 톱니로 늦었고, 1.5 s delay에서 filler가 8% 났다. probesize를 32 KB로 줄이면 0.56~0.71 s로 일정하다.
    - 재시작 직후 tail이 로딩 중인 인덱스의 닫힌 세그먼트부터 하나씩 따라가 몇 분 동안 엣지에 못 미쳤다. 이제는 아직 쓰이는 파일만 따라간다.
    - LIVE filler(2026-12-19): 재생 위치가 live에서 5 s 넘게 떨어져 있으면 producer의 캐시 정리(`trim(src−90, src+150)`)가
      tail이 채우던 세그먼트까지 지웠다. 쓰이는 중인 파일은 일반 디코드가 거절하므로(tail 몫), LIVE 명령은 파일이 닫혀 다시 디코드될
      때까지 0.4 s~1.5 s 넘게 기다렸고 1.5 s를 넘으면 filler가 났다(시작 직후, 먼 과거에서 LIVE). 이제 tail의 최근 세그먼트 2개
      (쓰이는 것과 csv를 기다리는 바로 앞 것)는 trim하지 않는다(`SegCache::keep_from`). Duo (4)에서 지연 3~300 s, −150 s에서 LIVE 10번:
      filler 0, 전환 2~250 ms(이전: 3번 중 2번 filler 6~11 프레임).
  - `make test` 외에 `build/tail_lag <root> [초]`(엣지 지연 측정), `build/index_check <root>`(세그먼트 위치를 mtime·calib와 대조)가 있다.
- **세션 위치 기준**(`playout_pts0`): 세션 폴더에 프레임 0의 pts를 저장한다.
  - 보관 정리로 첫 세그먼트들이 지워져도 세션 위치가 밀리지 않는다.
  - 2026-12-18 버그: 남은 첫 파일을 프레임 0으로 잡아 13:47 세션 전체가 약 13분 앞당겨졌다.
  - 파일이 없는 옛 세션은 첫 파일의 mtime과 calib로 위치를 정한다(실측 오차 0.4 프레임 이내).
  - csv 상수는 둘째 줄 이후에서 잡는다. 첫 줄에서 잡으면 세그먼트가 1 프레임 어긋났다.
- 드리프트 보정은 30 프레임 넘게 어긋나면 하지 않는다(로그만 남긴다). 예전에는 2 s마다 1 프레임씩 기어가며 맞췄다.
- **카드 출력 클럭이 마스터다.** 프레임 1개 출력이 끝나는 콜백마다 정확히 1개를 스케줄한다(preroll 5).
  - 큐가 비면 마지막 그림을 반복하고 무음을 낸다(`underrun`).
  - 기록이 없는 구간은 filler로 채운다(`hold` = 마지막 그림, `black` 설정 가능).
  - 출력은 프로세스가 끝날 때까지 멈추지 않는다.
- **앵커 모델**: 출력 프레임 o의 소스 = `src + rate × (o − o_anchor)`. rate는 0(정지) 또는 1(재생)이다.
- **명령**(socket, 한 줄): `status | delay S | live | pause | play | toggle | seek UNIX [play|pause] | seek_idx IDX [play|pause] | step N | rel S | play_at UNIX | cancel_at | gaps A B | seg IDX`
  - `play_at UNIX`(예약 송출): 정지 상태에서만 받는다(1 s ~ 24 h 뒤). 출력 프레임 → 시스템 시각 맵(카드의 `GetScheduledStreamTime`, 0.1 s마다)으로
    그 시각에 나가는 출력 프레임 `o_T`를 구하고, 카드에 넘기기 15프레임(0.5 s) 전에 정지 위치를 rate 1로 `o_T`에 commit한다(앵커가 그 프레임부터 적용, 그 앞은 정지 화면 유지).
    5 s 전부터 이후 프레임·다음 세그먼트를 미리 디코드 요청한다. 다른 이동 명령은 예약을 취소한다. 상태 파일에 `arm`으로 남아 재시작 후 복구되고,
    꺼져 있는 동안 시각이 지났으면 재생하지 않는다. status: `armed_at`, `fired{target, air, src}`.
    실측(Duo (4), 2026-12-20): 오차 +1~+4 ms(시스템 시계 기준, 반 프레임 = 16.7 ms 이내), underrun 0.
  - 명령은 목표 세그먼트가 디코드될 때까지 대기하고, 그동안 기존 위치를 계속 출력한다. 최대 1.5 s 기다린다.
  - 그다음 카드에 아직 넘기지 않은 다음 프레임에서 전환한다. 실측 지연은 3~530 ms다.
  - 카드에 넘길 차례인 프레임이 아직 큐에 없으면, 바로 그 프레임부터 전환한다(2026-12-18 수정).
    - 이전에는 그 칸을 건너뛰어 underrun이 1회 났다. 초당 60회 seek가 몰린 스크럽 중에 실제로 발생했다.
  - **빠른 탐색**(2026-12-18):
    - 녹화가 I-frame only라 모든 프레임을 단독으로 디코드할 수 있다. 탐색은 목표 프레임의 패킷부터 디코드한다(앞의 패킷은 demux만).
      세그먼트의 앞부분은 그다음에 다시 열어 채운다(`Decoded`의 유효 범위 `[lo, n)`, 앞부분이 끝나면 lo = 0).
    - 디코드 중인 세그먼트도 캐시에 먼저 올라가고, producer는 프레임이 나오는 대로 쓴다(tail과 같은 방식).
    - PAUSE로 가는 명령은 목표 프레임 하나가 나오면 전환한다. PLAY로 가는 명령은 6프레임과 앞 프레임들의 오디오까지 나온 뒤 전환한다
      (첫 프레임만으로 전환하면 곧바로 filler가 났다).
    - 세그먼트를 열 때 `avformat_find_stream_info`와 5 MB probe를 쓰지 않는다(PMT로 코덱을 안다): 세그먼트 디코드 355 → 213 ms.
    - 작업 우선순위: SEEK(목표 프레임부터) / NEXT(탐색 지점의 다음 세그먼트) / AHEAD(재생 중 미리 읽기). SEEK·NEXT가 먼저이고,
      워커 하나는 SEEK·NEXT만 처리한다. 이전에는 재생 중 점프가 옛 위치의 미리 읽기 뒤에서 ~370 ms 기다렸다.
    - 세그먼트 버퍼(약 150 MB)는 0으로 채우지 않고(`NoInit` allocator, 이전에는 첫 프레임 전에 ~100 ms) 풀에서 재사용한다.
      버퍼를 해제하는 데 20~118 ms가 걸려, producer의 캐시 정리(trim) 중에 출력 준비가 그만큼 멈췄다(underrun의 유력한 원인).
      이제 해제는 디코드 워커가 하고, 풀에는 12개까지 남긴다(playout 메모리 최대 약 2 GB).
    - 진단 로그: `filler from out O: src K recorded|NOT recorded, <캐시 상태>`(filler가 이어지는 구간의 첫 프레임),
      `underrun at out O`, `cache trim took N ms`(5 ms 초과). status에 `seek_first_ms`(마지막 탐색의 목표 프레임까지 시간).
    - 시험(Duo (4) 테스트 체인, 실제 녹화 20분, 같은 명령 100개, 기존 → 새 버전):
      명령 → 전환 중앙값 410 → 44 ms, p90 1052 → 94 ms, 최대 1510 → 331 ms. 명령 때문에 생긴 filler 131 → 0, underrun 0.
      커지는 합성 녹화로 LIVE 1.5 s 60초: filler/underrun/tail 불일치 0. 녹화 끝 근처 명령 40개: filler 15 → 0, LIVE 복귀 652 → 247 ms.
    - `build/seek_check <root> [n]`: 중간 프레임부터 디코드한 결과가 처음부터 디코드한 결과, 예전 디코더 결과와 화면·오디오·abase까지
      같은지 확인하고 시간을 잰다(20/20 일치).
  - 재생 상태로 점프할 때 목표 위치가 세그먼트 끝 24프레임 안이면, 다음 세그먼트까지 디코드된 뒤 전환한다(최대 1.5 s 안). 점프 직후 filler가 생기지 않게 하기 위해서다.
  - 디코드를 기다릴 때 filler 결정은 출력 3프레임 전에 내린다(이전에는 1프레임 전). 마지막 순간에 생산 스레드가 잠깐 멈춰 underrun이 나던 것을 막는다.
  - 시작 시 정지 상태를 복원할 때, 세그먼트 목록이 그 프레임을 담을 때까지 최대 5 s 기다린다. 이전에는 항상 재생으로 복원됐다.
  - 범위는 `[max(가장 오래된 기록, live − max_delay), min(live − min_delay, 기록 끝)]`으로 제한한다.
- **정지 화면**: top field를 line-double한다. 인터레이스 떨림을 막기 위해서다.
- **오디오**: 연속 재생 중에는 커서를 이어 간다. 점프하면 다시 맞추고 5 ms 페이드인을 넣는다. 59.94의 1601.6 샘플/프레임 패턴을 정확히 지킨다.
- **클럭 드리프트 (보정하지 않음)**: 송출 중 프레임을 건너뛰지 않는다. 출력은 카드 클럭으로만 나가고, 입력과 출력 클럭이 다르면 delay가 그만큼 천천히 늘거나 준다.
  - free-run(REF FREE)인 지금 Duo 2 출력은 입력보다 약 13.5 ppm 느리다. delay가 약 41분에 1 프레임(하루 약 1.2 s) 늘어난다.
  - 근본 해결은 출력 카드를 입력과 같은 하우스 싱크로 genlock 하는 것이다. 그러면 drift는 0이다.
  - status `drift`는 delay가 잠근 값에서 몇 프레임 움직였는지를 보여 준다. 1 프레임 움직일 때마다 로그 `drift: delay +N frames …`를 남긴다. UI 하단 통계에도 `drift`로 나온다.
  - 예외 하나: delay가 `min_delay` 아래로 줄어들면(출력이 입력보다 빠를 때) live edge를 따라잡아 filler가 나므로, 그때만 1 프레임을 **반복**한다(건너뛰지 않음). 로그는 `min-delay-repeat`, 횟수는 status `slips`(UI `repeat`)다.
  - 새 명령(LIVE, 점프, delay 변경)이나 playout 재시작은 delay를 다시 잠근다. 재시작하면 쌓인 drift만큼 앞으로 옮겨 간다.
- **상태 저장**: 명령마다 `data/playout.state`(rate/delay/src)에 기록한다. 재시작하면 같은 delay로, 정지 중이었다면 같은 프레임으로 복귀한다.
- **빌드**: `/usr/local`의 정적 ffmpeg(libav 63)와 DeckLink SDK 12.4 헤더로 빌드한다. apt로 libav를 업그레이드해도 영향이 없다.

## 5. tm-api / 웹 UI

- **REC 패널**(오른쪽, ON AIR 정보 아래): 상태, 남은 시간(5분 이하면 빨간 점멸), 종료 시각, 예약 이름, 다음 예약.
  - 정지 상태: `● START 2h`, `● OPEN END`. 녹화 중: `+10분`, `OPEN END`, `■ STOP`.
  - ON AIR에서도 START / +10분 / OPEN END는 된다(녹화를 이어 가는 조작뿐이다). STOP과 예약 편집은 잠긴다(서버 423).
  - `⏰ 예약` 대화상자: 일정 추가/편집/삭제, 요일 칩(매일), 24시간 HH:MM, 다가오는 회차(녹화 중/중단됨/건너뜀) 건너뛰기·복원.
  - API: `POST /api/v1/recorder/{start|stop|extend|openend}` `{minutes, open_end}`, `GET/PUT /api/v1/schedules`, `POST /api/v1/schedules/skip` `{id, start, skip}`. 모두 Backup으로 미러된다.

- `/api/v1/events`(SSE): playout 5 Hz, recorder/sys 1 Hz.
- **예약 송출**: `POST /api/v1/cue {at | clock, idx | mark_id, label}`, `DELETE /api/v1/cue`, `POST /api/v1/cue/take`.
  - 검증: SEARCH, 정지, 3 s ~ 24 h, 시작 시점 지연 < min(`max_delay`, `retention_hours`) − 60 s. `mark_id`/`idx`면 먼저 `seek_idx … pause`.
  - 예약 중(`ui.json` `cue` 또는 playout `armed_at`)에는 `/playout/*`와 `mode onair`가 423. 녹화와 마크 편집은 된다.
  - 시각은 tm-playout이 지킨다. tm-api는 poll에서 `armed_at`이 0이 되고 `fired.target`이 맞으면 로그 + ON AIR, 아니면 `CUE lost` 경고.
  - Backup으로 미러된다(같은 idx, 같은 시각: 각자 자기 카드 시계로 시작).
- `/api/v1/playout/{verb}`: 감사 로그가 남는다. `peer.mirror`가 켜져 있으면 Backup에도 같은 명령을 보낸다(헤더 `x-tm-mirror`로 반복 전송을 막는다).
- `/api/v1/logs`, `/api/v1/logs/summary` (`backend/logs.py`): 세 서비스의 `logs/*.log`를 끝에서부터 읽어 시간순으로 합치고 거른다(레벨·텍스트·status 줄). playout 줄은 레벨이 없어 문구로 정한다. 요약은 지난 N시간의 status JSON 카운터(재시작으로 줄면 그 값부터 다시 더함)와 이벤트를 모은다. 3시간 ≈ 0.05 s.
- `/api/v1/scenes`: playhead-scene-audio-strip 스킬(sendust_player_allnew `scenes.py`/`scenes.js`)을 적용했다.
  - 분석 기준은 CUE(없으면 송출 위치)이고 앞뒤 ±N초를 본다.
  - idx 구간의 세그먼트를 concat해서 **프레임을 센다**(첫 세그먼트의 first idx부터).
  - 영상은 top field로 scene 점수를 낸다.
  - 오디오 peak는 ch1+2, `-copyts`, 기준 0 = 첫 비디오 pts다.
- 프리뷰: MediaMTX WHEP.
  - INPUT: 녹화 ffmpeg의 tee 출력.
  - PLAYHEAD(`preview.pgm_source`):
    - `playout`(기본): tm-playout이 카드에 넘기는 프레임을 그대로 쓴다(`playout/src/pgmshm.*`, `backend/pgmtap.py`).
      - playout의 `schedule_one()`이 매 프레임 참조 하나를 더 잡아 큐(최대 3, 넘치면 가장 오래된 것을 버림)에 넣는다.
        별도 스레드가 잠금 밖에서 top field 640×360 UYVY와 8ch 오디오를 공유 메모리 링(16 슬롯, seqlock)에 쓴다. 송출은 기다리지 않는다.
      - tm-api는 링을 읽어 파이프 2개(영상 raw, 오디오 s32le)로 ffmpeg에 넘긴다. 파이프마다 쓰기 스레드를 따로 둔다
        (쓰기 스레드 하나일 때 ffmpeg가 다른 입력을 기다리는 동안 서로 막혔다). 인코더가 3 s 넘게 밀리면 프리뷰 프레임만 버린다.
      - playout이 0.5 s 넘게 아무것도 쓰지 않으면(재시작 등) 마지막 그림과 무음을 29.97로 채워 스트림을 유지한다.
      - 보이는 것: 홀드, 정지, 스텝, 필러까지 송출과 같다. 카드 이후(BNC로 나간 신호)는 확인하지 못한다.
      - 시험(Duo (4) 테스트 체인): 30 fps 끊김 없음, 오디오 정상, playout 재시작 뒤 자동 복귀.
        송출 프로세스 CPU 증가 약 1%(코어 0.82 → 0.83), 리더 약 4%, 인코더 약 19%(코어 기준).
    - `decklink`: Duo (3) 루프백. 카드에서 실제로 나간 신호다.
  - 각각 640×360(top field)이고 ch1/2 dBFS 미터를 붙인다.
- **모드**(`data/ui.json`, 모든 클라이언트와 Backup이 공유, 상단 버튼으로 전환):
  - **ON AIR**: 모드 전환 버튼 말고는 아무것도 동작하지 않는다.
    - ON AIR로 바꾸면 서버가 PGM을 그 자리(PLAYHEAD)에서 재생한다. 이미 재생 중이면 명령을 보내지 않는다(커밋마다 오디오 페이드인이 생기므로).
    - 서버가 playout, 녹화, 마크, SCENE 요청을 **423으로 거부**한다. 페이지에서 버튼을 막는 것만으로 끝나지 않는다.
    - 타임라인 확대(휠)는 보기 기능이라 허용한다.
    - ON AIR + 재생 중일 때: 램프가 맥동하고 패널 테두리가 빛나며, PLAY 표시에 줄무늬가 흐른다.
  - **SEARCH**: 타임라인을 드래그하면 스크럽된다. 드래그하는 동안에는 **SDI 출력이 움직이지 않는다**.
    - 드래그 중: PLAYHEAD 창 위에 서버가 만든 정지 화면을 덮어 보여준다 (`GET /api/v1/frame?idx=&exact=0`).
      - 각 GOP의 I-프레임이라 0.5 s 간격이다. 한 장에 20~50 ms이며 서버 LRU(400장)에 캐시한다.
      - 응답 대기 중 요청은 항상 하나뿐이고, 늘 마지막 포인터 위치를 요청한다.
    - 놓을 때: `seek_idx IDX play|pause` 한 번(드래그 전에 재생 중이었으면 play)과 정확한 프레임의 정지 화면(`exact=1`, 40~140 ms)을 보낸다.
      - 출력이 그 프레임에 서고 0.65 s(PGM 리턴 경로 지연)가 지나면 정지 화면이 사라지고 실제 PGM RETURN이 보인다.
    - 마크 이동, 시각 GO, SCENE 클릭, 정지 중 step/rel도 같은 정지 화면을 즉시 보여준다.
    - 정지 화면은 top 필드를 640x360으로 줄인 것이다. 작은 probe로 mpegts를 열면(기본 probe는 약 70 ms) PyAV(`backend/frames.py`)로 처리한다.
    - 프레임 번호 규칙은 playout, SCENE과 같다(세그먼트 첫 프레임부터 표시 순서로 센다). 움직이는 세그먼트 10개를 ffmpeg 기준 프레임과 비교해 10/10 일치했다.
    - 전환 시 확인 창을 띄운다.
- **타임라인 보기**: 오른쪽 끝은 LIVE다. 확대해서 PLAYHEAD가 화면 밖으로 나가면 PLAYHEAD를 따라간다(반 화면씩 이동, 드래그 중에는 고정).
  - SCENE 분석 구간은 분홍 띠로, 컷은 분홍 선과 번호(1-9 키와 같음)로 표시한다.
- **마크 리스트**:
  - 추가(M 또는 + MARK, 현재 PLAYHEAD 위치). 커서를 메모 칸으로 옮기지 않으므로 M을 연속으로 누를 수 있다(새 줄이 잠깐 강조된다), 메모 입력(Enter 또는 포커스 이동 시 저장), ▶ 이동, ⟲ 현재 위치로 옮기기, ✕ 삭제.
  - 타임라인에 번호 깃발로 표시한다. 녹화가 삭제된 마크는 흐리게 "기록 삭제됨"으로 표시한다.
- **시스템 정보**(페이지 맨 아래, 1 Hz): sendust_player_allnew의 `sysinfo.py` 수집기(psutil, nvidia-smi 상주 루프)를 그대로 쓴다.
  - CPU: % 막대, 60 s 그래프, 스레드 수, load.
  - RAM: 사용/전체, 여유.
  - GPU: 사용률, ENC/DEC, VRAM, 온도, 전력.
  - 녹화 DISK: 사용률, 여유/용량, 블록 장치(md0)의 R/W MB/s와 busy%. 페이지 캐시가 몰아서 쓰므로 10 s 평균이다.
  - NIC(IP가 있는 인터페이스마다): 링크 속도 대비 사용률, RX/TX, 60 s 그래프.
  - 그래프의 지난 60 s 기록은 서버가 가지고 있다(`data/sys_hist.json`, `GET /api/v1/sys/history`).
- REC 진행 중: 배지의 점이 맥동하고 세션 녹화 시간을 보여준다. 타임라인의 녹화 끝부분도 깜박인다.
- 키(SEARCH만):
  - ↑/↓ ±1분, ←/→ ±10 s, J/L ±0.5 s: **I-프레임 이동**이다.
    - 목표(PLAYHEAD + d)를 서버가 그 GOP의 I-프레임으로 내림한다(`/api/v1/frame?exact=0`의 x-idx).
    - 그 정지 화면(캐시, 즉시)을 보여주고 출력을 정확히 그 프레임으로 seek한다(재생/정지 상태는 유지).
    - 키를 누르고 있으면 목표가 누적되고, 요청은 한 번에 하나다.
  - `,` / `.`: ±1 프레임(정지, 정확한 프레임).
  - K 또는 Space: 재생/정지. Home: LIVE. M: 마크. /: SCENE.
  - 1-9 / Shift+1-9: 컷 / 컷 직전으로 이동. Ctrl+←/→: 이전/다음 컷.

## 5a. OSC (`backend/osc.py`, tm-api 안, UDP)

- 프로토콜 전체(주소, 인자, 피드백, Companion 설정)는 [OSC_PROTOCOL.md](OSC_PROTOCOL.md)에 있다.
- 받는 포트 `osc.listen_port`(8401), 피드백은 보낸 쪽 IP의 `osc.send_port`(8402). 주소는 `/timemachine/`으로 시작한다.
- 명령은 웹과 같은 함수를 지난다: ON AIR 잠금(거절 시 `/timemachine/error`), Backup 미러, 로그 `(from osc:<ip>)`.

**"준비 중" 표시**: playout `status`가 `pending_rate`/`pending_verb`(명령이 적용된 뒤의 상태)를 준다.
웹은 파란 상자 + 움직이는 막대 + "→ ▶ PLAY / → ❚❚ PAUSE"(다음 상태의 색)로 보여 주고, 최소 0.4 s 유지한다. PLAYHEAD 창 제목에도 "· 준비 중"이 깜빡인다.

## 6. Main / Backup

- 두 시스템은 각자 독립적으로 녹화하고 출력한다(공유 스토리지 없음). 후단 라우터에서 전환한다.
- `peer.url` + `peer.mirror: true`: Main UI의 명령을 Backup에 그대로 전달한다.
  - delay와 seek는 절대값이라 거의 같은 위치가 된다. rel과 step은 근사적으로 따라간다. 프레임 일치는 보장하지 않는다(요구사항에 따름).
- 두 시스템의 시계를 chrony로 맞춰 두면 seek(시각)와 delay가 같은 의미를 가진다.

## 7. 검증 결과 (nagoya1, 2026-12-18)

| 항목 | 결과 |
|---|---|
| 세그먼트 연속성 | 960 프레임, 간격 전부 3003, 세그먼트 30 프레임 |
| 송출 프레임 정확도 | 정지 시 Duo (3) 캡처 = 기록 프레임 `src` 정확히 일치(평균 차 0.00, 인접 프레임 ±1.0~4.5) |
| 컷 TAKE | 2번 컷 CUE → Enter → `src` = 컷 idx 정확히 일치 |
| 오디오 | 8ch 모두 출력. 소스 ch1/2/7/8 -10.5 dBFS peak |
| 녹화 중단/재시작 | 출력은 gap 동안 마지막 그림을 유지(underrun 0)하고, 새 세션에서 같은 delay로 자동 재개 |
| playout 재시작 | 저장된 delay 30.006 s로 복귀, 출력 공백 약 1.5 s |
| 명령 | pause/step/play/rel/delay/live/seek_idx 모두 정상. 범위 밖 delay는 거부 |
| 장면 분석 | ±5 s(301 프레임), 1.4 s |

## 8. 남은 일

1. **24시간 soak 테스트**: underrun 0, drift 누적량, 메모리, 보관 정리 동작을 확인한다.
2. 장애 주입: 디스크 가득 참, MediaMTX 중단(녹화가 영향을 받지 않는지), 입력 SDI 뽑기, 손상된 세그먼트.
3. Backup 서버 구성 및 미러 테스트. chrony 설정.
4. 레퍼런스 연결 후: genlock 확인(REF LOCK 표시), drift가 0에 머무는지 확인, 라우터 전환 확인.
5. 추가하면 좋은 것: 하드웨어 리모트(OSC/HTTP 한 줄 명령), 타임라인 썸네일, 프리뷰 8ch 미터, UI 인증.
6. TS pts 33bit wrap(연속 녹화 26.5시간마다): playout 인덱스는 처리한다. scene 분석에서 wrap을 가로지르는 구간 처리는 미검증이다.
