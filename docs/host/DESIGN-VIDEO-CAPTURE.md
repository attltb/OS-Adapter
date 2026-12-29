# Video Capture — Design Doc

> 게스트 화면 동영상 녹화.  사용자 경험 + 큰 줄기 결정 (2026-11-22 사용자와 정리).
> 구현 = §vidcap · `src/tools/vidcap.c` (녹화 · 인코더) · `src/tools/mkv.c` · `src/tools/mp4.c` (컨테이너) · 믹서 G 시계 §g-mix
> (`audio.c` · `audio_out.c`).  입구 = L1 메뉴 «Start / Stop Video Capture» · 핫키 `video_capture` (기본 없음) · 콘솔 `rec [start|stop]`.
> 단발 캡처는 [DESIGN-SCREENSHOT.md](DESIGN-SCREENSHOT.md) — 이 문서는 그 «무엇을 찍나» 불변을 이어 받는다.

## 0. 왜 · 무엇이 아닌가

머신 폴더가 호스트 볼륨에 살게 되면서 (2026-11-13 · [DESIGN-INSTALL-LAYOUT.md](../platform/DESIGN-INSTALL-LAYOUT.md))
동영상의 용량은 더 이상 걸림돌이 아니다.  사용자가 게스트에서 본 것을 영상으로 남기는 기능이다.

- **소개 영상 · 조작 시연 (호스트 UI 포함) 은 이 기능이 아니다** (2026-11-22 사용자).  그건 앱 밖에서 찍는다:
  - 앱 화면 (Setup · 토스트 · 핫키 조작) = dev-box (`tools/prun.sh`) 의 SDL 창을 데스크톱 녹화기 (OBS ·
    `ffmpeg -f x11grab`) 로.  중첩 가상화가 없어 거의 제 속도.
  - GRUB → 앱 진입 = 어플라이언스 디스크를 QEMU+OVMF (`tools/run-appliance-qemu.sh`) 로 띄운 창을 녹화하거나,
  - 실기 + HDMI 캡처 장치 (UVC) — 펌웨어 로고부터 앱 POST 까지 한 번에.
- 앱 안의 «호스트 모드» 녹화 (합성 끝난 화면 · 호스트 시간 — 어플라이언스 사용자가 조작법을 공유하는 용도) 는
  자리만 남긴다 (§9).

## 1. 불변 — 재논의 금지 (2026-11-22 사용자)

- **게스트 화면만** — 스크린샷과 같다.  L1 메뉴 · Setup · 토스트 · 모달 · REC 표시 · 커서 오버레이 (호스트 것) 는
  찍히지 않는다.  게스트가 그린 하드웨어 커서는 게스트 화면의 일부이므로 찍힌다.
- **게스트 시간 (G) 축** — 영상 1 초 = 게스트 1 초.  각 프레임의 시각 (pts) 은 그 프레임 주사가 시작된 (화면 맨 위) G —
  모니터가 그 프레임을 보이기 시작하는 순간 (귀선 G 로 하면 한 프레임 늦다 — §5.5).
  - 녹화 중 Setup · 메뉴 · 일시정지에 있던 구간 (G 정지) 은 영상에서 **이음매 없이 붙는다**.
  - Fast Forward · 터보 구간은 영상에서 **실기 속도**로 나온다 (30 초 걸린 설치가 영상에선 몇 분).
  - 호스트가 잠깐 멈춘 구간도 영상엔 흔적이 없다.
- **세부는 Setup 에서 바꾼다** — 크기 처리 방식부터 형식까지 전부 항목이고, 이 문서가 정하는 건 **기본값** 이다 (§3).

## 2. 사용 흐름

```
사용자 트리거 (L1 메뉴 «Start Video Capture» / 변동 핫키 «Start / Stop Video Capture»)
   │
   ├─ 녹화 시작 — 그 순간의 Video Capture 설정을 고정 (녹화 중 바꾼 값은 다음 녹화부터)
   │   토스트 `Recording: VIDEO/VID007.MKV` · 화면 구석에 REC 표시 (호스트 UI — 영상엔 안 찍힘)
   │
   ▼
게스트 실행 … (메뉴 · Setup 에 들어가도 녹화는 이어진다 — 그 동안 G 가 멈추니 영상엔 안 나옴)
   │
   ├─ 같은 트리거로 정지 → 토스트 `Saved: VIDEO/VID007.MKV (3:42)`
   ├─ 스냅샷 로드 → 자동 정지 (G 가 되돌아간다) · 토스트에 그 사실
   ├─ 머신 리셋 → 새 파일로 이어 찍기 (§7.1)
   ├─ 엔진 전환 (JIT↔HV) · 화면 모드 전환 → 계속 (G 는 이어진다)
   ├─ 전원 끄기 · 앱 종료 → 정지 · 파일 마무리
   └─ 실패 (ENOSPC · 인코더 오류) → 정지 · 그때까지는 재생 가능한 파일로 남김 · 경고 모달
```

- 핫키 = Hotkey Bindings 의 «Snapshot, Screenshot & Video» 분류 (Video Capture 소제목) · **기본값 없음** —
  스크린샷과 같은 정책.  L1 메뉴 항목이 늘 있는 입구.
- REC 표시 = 경과 시간 (G 기준) 을 함께 보인다.  Show REC Indicator 로 끈다 (§3).
- **부분 파일**: 스크린샷은 «부분 파일 잔존 금지» 지만 동영상은 반대다 — 실패나 크래시 전까지 찍힌 것은
  사용자의 작품이다.  그래서 컨테이너가 끝까지 안 쓰여도 재생되는 MKV 가 기본값이다 (§3 · §6).

## 3. Setup 항목 — Tools ▶ Video Capture (사용자 선호 층 · 라이브)

| 항목 | 선택지 (목록 이름) | 기본값 |
|---|---|---|
| Frame Size | Fixed Canvas · Follow, New Files · Follow, One File | **Fixed Canvas** |
| `  Canvas Size` | 960x720 · 1440x1080 · 1920x1440 · 2880x2160 | **1440x1080** — Fixed Canvas 일 때만 보인다 |
| Aspect | 4:3 (CRT) · Square Pixels | **4:3 (CRT)** |
| Scaling | Sharp · Nearest · Bilinear | **Sharp** |
| Display Effects | Off · Same as Display | **Off** |
| Frame Rate | Guest Refresh · 60 · 30 | **Guest Refresh** |
| Video Quality | Lossless · High · Standard | **High** |
| File Format | MKV (H.264 + FLAC) · MP4 (H.264 + AAC) | **MKV** (값 칸 «MKV (H.264+FLAC)») |
| Source Monitor | (auto) · Monitor-1 · Monitor-2 | **(auto)** — 둘째 카드가 있을 때만 보인다 |
| Show REC Indicator | On · Off | **On** |
| Open Video Folder… | — | 머신 폴더의 `VIDEO/` 목록 (§8) |

- 페이지 (`ui_setup.c` `tools_video_items`) = 소제목 Picture (Frame Size · Canvas Size · Aspect · Scaling · Display Effects) ·
  Encoding (Frame Rate · Video Quality · File Format) · Recording (Source Monitor · Show REC Indicator) + Open Video Folder….
  행 표 · 도움말 = `setup_cfg.c` `vcap_rows` · `VCAP_HELP_*` (Setup 과 Manager 가 한 벌).
- **층 = 사용자 선호** (DESIGN-SETUP-LAYOUT §4.2 · 2026-11-22 사용자): 값의 주인은
  OS Adapter Manager ▶ Settings ▶ Video Capture.  머신의 각 행은 기본 `(auto)` = 그 값 · 머신마다 다르게 둘 행만 고른다.
  Source Monitor 는 머신의 카드에 달린 행이라 머신 몫 그대로 (그 행의 `auto` 는 값이다).
- **라이브 항목** (DESIGN-SETUP-LAYOUT §5 — 어두운 마젠타 값 칸 · `setup_cfg_copy_live`) — 즉시 디스크에 기록.  녹화가
  **시작할 때** 값을 읽으므로 (`vc_cfg_from_setup`) 녹화 중에 바꾸면 다음 녹화부터 (도움말에 적음).
- SETUP.INI `[video_capture]` — `frame_size = fixed|follow_new_file|follow_one_file` · `canvas = 1440x1080|960x720|1920x1440|
  2880x2160` · `aspect = 4:3|square` · `scaling = sharp|nearest|bilinear` · `frame_rate = guest|60|30` · `quality = high|
  standard|lossless` · `source_monitor = auto|1|2` · `rec_indicator = on|off` · `file_format = mkv|mp4` ·
  `display_effects = off|same_as_display` (머신 쪽은 각 키에 `auto` 도).

### 3.1 각 항목의 뜻

- **Frame Size**
  - *Fixed Canvas* — 녹화 내내 Canvas Size 한 크기.  게스트 프레임은 Aspect 대로 그 안에 확대되고 남는 곳은 검정
    (Square Pixels 일 때 · 또는 4:3 이 아닌 게스트 모드).  모드가 바뀌어도 파일 하나 — 모니터가 하는 일과 같다.
  - *Follow, New Files* — 게스트 해상도 그대로 (Aspect 가 4:3 이면 화면비 보정만큼은 키움).  모드가 바뀌면 새 파일
    `VID007-02.MKV` … (DOSBox 방식).  어디서나 열리지만 파일이 여러 개다.
  - *Follow, One File* — 해상도가 스트림 중간에 바뀌는 한 파일.  mpv · VLC 는 재생하지만 편집기는 자주 깨진다
    — 도움말에 그 말을 쓴다.
- **Aspect 4:3 (CRT)** — 실 CRT 처럼 모든 모드를 4:3 화면에 편다 (320×200 · 640×400 · 720×400 의 세로 늘임 포함).
  *Square Pixels* = 픽셀 1:1 비율 (640×480 · 800×600 · 1024×768 은 둘이 같다).
- **Scaling Sharp** — 캔버스를 넘지 않는 가장 큰 정수배로 최근접 확대한 뒤 남은 비율만 쌍선형 (sharp-bilinear).
  320×200 → 1440×1080 에서 픽셀 굵기가 들쭉날쭉하지 않고, 가장자리만 1 px 남짓 부드럽다.
- **Display Effects Same as Display** — 그 모니터의 CRT · Scanline · RGB Mask 를 영상에도 굽는다.  Stretch · Scale Cap ·
  AA 는 **안 따른다** (크기는 Frame Size · Scaling 이 정한다).  기본 Off = 스크린샷과 같은 «postfx 이전».
- **Frame Rate Guest Refresh** — 가변 프레임레이트 (VFR).  게스트가 새로 그린 프레임마다 G pts 로 한 장, 정지 화면은
  직전 프레임이 길게 남는다.  70.086 Hz (모드 13h) 스크롤이 60 고정 영상의 「1 초에 10 번 덜컥」 없이 그대로 나온다.
  *60 · 30* = G 격자 (1/60 · 1/30 s) 마다 그 시각에 보이던 프레임을 찍는 고정 레이트 (편집기 호환용).
- **Video Quality** — *Lossless* = x264 qp 0 (매우 큼) · *High* = CRF 16 · *Standard* = CRF 23.  프리셋 (속도) 은
  노출하지 않는다 (§4.1).
- **File Format** — MKV 는 끝을 못 써도 재생되고 VFR · FLAC 을 담는다.  MP4 는 Premiere · iMovie 호환용 — 조각난
  MP4 (fragmented) 로 써서 중간 실패에도 앞부분이 산다.  소리는 MP4 에 FLAC 이 잘 안 받히므로 AAC.
- **Source Monitor (auto)** = 지금 보이는 헤드.  출력이 하나인 듀얼 헤드에서 핫키로 헤드를 바꾸면 영상도 따라 바뀐다
  (Fixed Canvas 면 이음매 없음 · Follow 면 모드 전환과 같게 취급).  보조 카드가 자기 호스트 출력을 가진 판
  (`guest_view_head2`) 에서는 (auto) = Monitor-1.  Monitor-N → 그 모니터에 케이블된 카드 (Devices ▶ Display 의 `video_monitor`).

## 4. 비디오 경로

```
vga_raster_tick(G) ── 프레임 완성 ──▶ guest_present_publish(drew) ──▶ vidcap_frame (같은 스레드 · 게시 직후)
                                                                          │  원본 해상도 · 원본 형식 · G pts
                                                                          ▼
                                    녹화 큐 ──▶ 인코더 스레드: 같은 줄 건너뛰기 → 스케일 → 효과 → Y'CbCr → H.264
```

- **복사 시점 = 게시마다.**  presenter 처럼 «자기 박자로 최신 하나» 를 읽으면 G 축 프레임이 빠진다.  게시는 렌더러가
  «그렸을 때만» 하므로 (drew=FALSE 면 게시 없음) 정지 화면은 복사가 0 — VFR 의 «직전 프레임이 길게» 와 맞는다.
- 복사는 **원본 해상도 그대로** (320×200 이면 64 KB) — 스케일 · 효과 · 인코딩은 전부 인코더 스레드.
- 모드 정착 중 (`gv_mode_settling`) 프레임은 녹화하지 않는다 — 화면에도 안 보이는 프레임이다.
- 녹화 탭과 인코더 큐 사이 인터페이스는 «(프레임, pts, 크기)» — G 를 가정하지 않는다 (§9 호스트 모드 자리).

### 4.1 구현

- **pts**: 래스터의 `frame_close` 가 `g_vga_close_g = R.anchor` (그 프레임 주사가 시작된 G) 를 두고, `vga_frame_end` 가
  게시 «직후 같은 스레드에서» `vidcap_frame` 을 부른다.  게시 슬롯은 다음 게시 전까지 그리기용으로 안 뽑히고 그 다음
  게시는 이 스레드가 하므로 peek + seq 재확인이 필요 없다.  카드 두 벌 (`vga1.o`) 이 각자 부르고, 녹화 쪽이
  `guest_view_card()` (Source Monitor) 의 것만 받는다.  녹화 안 할 때 비용 = 원자 읽기 하나.
- **큐**: 256 MB 예약 (`MAP_NORESERVE`) 바이트 링 · 생산자 하나 (렌더 워커) · 소비자 하나 (인코더) — 640×400 이면 ~4 초 ·
  1024×768 이면 ~1.2 초.  넘치면 버린다 (§6.3).
- **인코더 스레드** `osa-vidcap`: `SCHED_OTHER` 명시 (★부르는 쪽이 실시간 우선순위인 vCPU 스레드면 x264 스레드까지
  그것을 물려받는다) · nice +5 · vCPU 코어 밖 (`host_pin_to_others` — x264 스레드도 물려받음).
- **같은 프레임 건너뛰기 · 줄 단위 증분**: SVGA 렌더러는 멈춘 데스크톱도 매 귀선 다시 그려 게시한다 (Win98 1024×768 판:
  게시 5413 중 3726 장이 직전과 같음).  인코더가 직전 원본과 줄마다 비교해 바뀐 줄만 Y'CbCr 변환 · 가로 리샘플하고,
  그 줄을 읽는 출력 줄만 다시 쓴다 (캔버스 · 가로 패스 버퍼는 프레임을 넘어 남는다).  바뀐 줄이 없으면 x264 에 안
  넣는다 — VFR 이라 직전 프레임이 길게 남는 것과 같다.
- **색**: BT.709 제한 범위 (16–235) · 4:2:0 — x264 VUI 와 MKV Colour 요소에 같은 값을 적는다.
- **프리셋**: 코어 6 개 이상 (또는 캔버스 ≤ 960×720) 이면 veryfast, 아니면 superfast 로 시작 · 큐가 절반 넘은 채 2 초면
  한 단계 빠르게 (`x264_encoder_reconfig` · 끝은 ultrafast).  키프레임 최대 300 장 · B 프레임은 프리셋대로 (MP4 는 끔 — §6.2).
- **Frame Rate 60 / 30** — G 격자 (k × 1000/fps ms) 의 칸마다 그 G 에 보이던 그림을 x264 에 넣는다 (새 프레임이 오면 그
  전 칸까지는 이전 그림 · 정지 화면이면 유휴 틱이 «지금 − 100 ms» 까지).  격자는 첫 그림의 칸부터.  x264 는
  `b_vfr_input = 0` · fps = 60/30.  MKV 타임스탬프가 ms 라 60 fps 는 16/17 ms 가 번갈아 나온다 (ffmpeg 이 MKV 에 쓰는 것과 같다).
- **Follow 의 캔버스** — 4:3 이면 W = max(게스트 폭, 높이 × 4/3) 를 8 의 배수로 올리고 H = W × 3/4 (320×200 →
  320×240 · 640×400 → 640×480 · 720×400 → 720×540) · Square 면 게스트 크기 (짝수로).  첫 프레임이 와야 크기를 알므로
  파일은 그때 연다.
- **New Files** — 크기가 바뀐 프레임의 G 에서 지금 파일을 닫고 (격자 · x264 지연 프레임 · 그 G 의 소리 표본까지
  FLAC · Cues/Duration) 다음 파일 `VID007-02.MKV` 를 연다 (pts 0 = 그 G).  소리는 그 표본에서 잘려 다음 파일로 이어진다 —
  믹서가 아직 거기까지 못 그렸으면 0.5 s 까지 기다린다.  새 녹화 번호는 `VID###-02.MKV` 가 남아 있어도 건너뛴다.
  토스트 «Saved: VIDEO/VID007.MKV +1 more (3:42)».
- **One File** — 크기가 바뀌면 x264 를 새 크기로 다시 열고 그 뒤로는 SPS/PPS 를 키프레임마다 스트림 안에 싣는다
  (`b_repeat_headers`) — 트랙 머리 (PixelWidth/Height · avcC) 는 첫 크기 그대로.  ffmpeg 은 오류 없이 두 크기로 디코드한다.
- **Display Effects = Same as Display** — 녹화하는 카드의 모니터 (Main ▶ Host Displays) 의 CRT · Scanline · RGB Mask 를
  presenter (render/postfx.c) 와 같은 식으로 CPU 에서 굽는다: 캔버스 행 짝/홀 = 스캔라인 · 열 mod 3 = R/G/B 마스크.  이 판만
  경로가 다르다 — 원본을 R · G · B 면으로 캔버스까지 키운 뒤 효과를 곱하고 Y'CbCr (Cb/Cr = 2×2 평균) 로.  바뀐 행만 하는 것은
  같다.  모니터의 CRT 가 꺼져 있으면 Off 와 같다.

### 4.2 비용 (2026-11-22 측정 · dev-box 4 코어 · JIT · Trio64 · 캔버스 1440×1080 · superfast)

| 판 | 게시 | 인코딩 | 같음 | 버림 | 솎음 | 렌더 워커 복사 | 준비 / x264 (장당) |
|---|---|---|---|---|---|---|---|
| Doom2 데모 ×1 (원본 640×400 · 45 초) | 3223 | 1114 | 2105 | 0 | 0 | 0.35 ms | 4.4 / 3.1 ms |
| Doom2 ×1 → FF ×4 → ×1 | 3264 | 473 | 2101 | 0 | 682 (FF 62.7 s) | — | 2.7 / 2.6 ms |
| Win98 부팅 · 로그인 창 (1024×768) ×1 → FF ×4 → ×1 | 4806 | 230 | 3298 | 0 | 1274 (FF 81.9 s) | — | 1.1 / 1.9 ms |

- **렌더 워커 복사 0.35 ms (1 MB)** 는 «읽기» 에 묶인다 — 렌더러가 프레임을 스트리밍 저장으로 쓰므로 게시된 프레임이
  캐시에 없다 (비시간적 저장으로 바꿔도 같았다).  70 Hz 면 렌더 워커의 ~2.5 %.
- **최악 (모든 줄이 바뀌는 프레임) 준비 비용** — 한 코어 벤치 (`-O3`): 320×200 1.8 · 640×480 4.1 · 800×600 5.4 ·
  1024×768 7.0 · 1280×1024 9.1 ms.  1024×768 이상의 전체 움직임을 70 Hz 로 받으면 준비 하나로 한 코어가 찬다 — 그때는
  큐 → 버림으로 간다 (영상에 구멍 · 게스트는 그대로).  준비를 여러 스레드로 나누는 일은 실제 장면에서 버림이 보일 때.
- Display Effects Same as Display (Doom2 · 1440×1080): 준비 3.4 → 10.5 ms/프레임 (x264 3.1 ms 별도) · 파일 +28 %.
- FF 판의 G 축 확인: 커서 깜빡임 (Win98) 이 FF 구간에서도 G 로 ~0.55 s 간격 — pts 가 G 를 따른다.

## 5. 소리 경로 — 믹서를 G 시계로 (2026-11-22 사용자 결정 · §g-mix)

까닭: 믹서가 내는 샘플 수가 호스트 벽시계 Δt 에 비례하면 FF ×N 구간에 G 축 N 초 분량의 소리가 존재하지 않는다 (스피커엔
제 음높이의 토막 + 건너뜀).  SB16 DMA 는 원래 G 시계다 (sb16.c §g-clock).

### 5.1 결정 — 두 층으로 나눈다

```
소스 (SB16 DMA · OPL3 · MIDI · GUS · AWE …)
   │  ★frames ∝ ΔG
   ▼
G 축 믹스 (클립 뒤 · 호스트 볼륨 전) ─────────────▶ 녹화 큐 (그대로 · G pts)
   │
   ▼  출력 변환 — 배율 N = ΔG / Δ벽시계
   │   N ≈ 1 : 드리프트 · 지터만 아주 작은 리샘플
   │   N > 1 : 피치 유지 타임 스트레치 (WSOLA) 로 1/N 로 줄임
   ▼
호스트 출력 링 (ALSA) — 벽시계
```

- **믹서 = G 시계.**  한 틱이 만드는 샘플 수 = 그 틱 동안의 ΔG × `AUDIO_RATE`.  소스의 DMA 소비 · 합성도 그만큼 —
  게스트에게 소리는 FF 에서도 «제 속도» 로 흐른다.  G 가 멈추면 (UI 일시정지) 0 샘플.
- **녹화 = G 축 믹스 그대로.**  G 와 벽시계를 맞추는 리샘플은 녹화에 들어가지 않는다 — 영상과 같은 G 축이라 맞출 게 없다.
- **스피커 = 출력 변환 뒤.**  링 수위 조절 (±8 프레임) 과 데드라인 처리는 이 층이다.
  - N > 1 은 **피치 유지 타임 스트레치** (WSOLA — YouTube 2 배속과 같은 꼴).  그냥 압축하면 피치도 ×N
    (×8 = 정확히 3 옥타브 위) 이라 쓰지 않는다.  ×2 · ×4 는 알아듣는 빨리 감기, ×8 은 짧은 조각이 이어 붙은 소리.
  - **소리를 끄는 선택지는 두지 않는다.**
- **비용** (호스트): 소스 합성이 FF 배율만큼 늘어난다 — OPL3 ×8 = 오디오 작업자 ~57 → ~302 ms/s (코어의 ~30 %).
  MIDI 합성기 (MT-32 · SC-55) · GUS · AWE 의 FF 비용은 재 본 적 없다.
- 믹서가 ΔG 를 따라잡지 못하면 (무거운 MIDI × 높은 배율) 지금은 한 틱 0.25 s 상한을 넘는 몫이 버려지고 소스 커서가
  재고정한다 — 기본안 «FF 실효 배율을 믹서 속도로 묶고 Performance 메뉴에 실효 배율 표시» 는 안 했다 (§10).

### 5.2 구현

- `audio.c` `audio_tick`: 틱마다 ΔG × 48 kHz (끝수 이월 · UI 일시정지 = 0 · 한 틱 0.25 s 상한) 를 `MAX_FRAMES` (256) 토막으로
  소스마다 렌더 → 믹스 → 클립 → `aout_push`.  호스트 링 쪽 (프레임 수 · ±8 수위 조절 · 데드라인 · 플러시) 은 벽시계 그대로
  → `aout_pull` 로 그만큼 꺼낸다.  G 렌더는 호스트 링의 이른 return (플러시) 보다 **앞** — 소스의 G 커서는 언제나 걷는다.
- `audio_out.c` (G 프레임 FIFO · 1.37 s):
  - **리샘플 모드** (G ≈ 벽시계): 목표 수위 12 ms.  스텝 = **장기 비율** r_long (ΔG/Δ벽시계의 τ ≈ 16 s 평균) + 걸러 낸
    수위에 약하게 기댐 (목표 하나만큼 = 0.05 %) · 합쳐 ± 0.5 % 상한.  짧은 G 흔들림은 음높이가 아니라 FIFO 수위가 받는다
    (수위를 «바로» 따르면 음마다 +0.04 … +0.61 % 로 흔들렸다).  장기 평균은 일시정지 (~100 ms G 정지) · 스트레치 끝에서
    새로 시작하고 첫 16 s 동안 1 에서 섞어 들어간다.  수위 + 60 ms 넘치면 오래된 것을 버리고, 바닥나면 무음으로 채운다.
  - **WSOLA 모드** (짧은 비율 r (τ 150 ms) > 1.15 에서 켬 · < 1.05 에서 끔): SoundTouch TDStretch 꼴 — 40 ms 시퀀스 ·
    8 ms 교차 페이드 · 15 ms 탐색 (정규화 상관 · 거칠게 → ±3 다듬기).  템포 = r × (수위 / 목표, ±25 %) · 목표 =
    탐색 + 시퀀스 + r × (홉 + 2 틱).  한 번의 건너뜀이 FIFO 보다 크면 그 차이만큼 다음 push 를 버린다 (`ws_debt`).
  - 진단: `AUDIO_GLOG=1` → 2 초마다 `[audio-g] r · r_long · 수위 최소..최대 · 모드 · 버림 · 채움` · 모드 전환은 늘
    `[audio] G/wall xN -> time-stretch on|off`.
- 지연: 리샘플 모드의 FIFO 목표만큼 (12 ms) 소리가 늦다 (호스트 쿠션 80 ms 위에).

### 5.3 음높이 (2026-11-22 측정 · dev-box JIT · `experiments/ini/sound/oplmelo.ini` · PipeWire null 싱크 = 시계 있는 출력)

| | 옛 믹서 (벽시계) | G 믹서 |
|---|---|---|
| ×1 OPL3 음 (긴 음 ~120 개 · 음 가운데 FFT) | 전부 +0.066 % (한 값) | +0.025 … +0.147 % (중앙 +0.057) = 옛 값 ±1.5 cent |
| ×1 SB16 8 비트 DMA 22 kHz 사인 (`sb16-tone.ini`) | +0.199 % · 끊김 0 | +0.242 % · 끊김 0 |
| FF ×4 · ×8 OPL3 음높이 | (토막 + 건너뜀) | 음마다 ±0.1 % 안 — 피치 유지 · 채움 0 |

- ALSA `null` 장치는 시계가 없어 호스트 링 조절이 과하게 당긴다 — 이 측정에 못 쓴다 (리샘플이 −0.5 % 에 붙음).
- 사용자 귀 확인 (2026-11-22): 평상 음악 새 문제 없음 · FF 소리는 «비슷한 느낌인데 섞이던 잡음이 확실히 줄어듬» · GUS 게임 문제 없음.

### 5.4 녹화 탭

- `audio_tick` 이 G 믹스를 만드는 자리에서 `vidcap_audio` (프레임 그대로) · 그 틱 머리에 `vidcap_audio_tick(g, g_frames)`.
  첫 틱의 구간 시작 G 가 트랙의 기준 (anchor) 이고, 샘플 n 의 시각 = 기준 + n / 48 kHz.
- **트랙은 G 에 묶인다**: 믹서가 렌더하지 않은 G 구간 (활성 소스 없음 · 한 틱 0.25 s 상한에 걸린 점프 · 큐가 차서
  버린 몫) 은 다음 틱에 무음으로 채운다 (10 ms 이상일 때).  그래서 소리 트랙 길이 = 녹화한 G 길이.
- 포맷: `AUDIO_RATE` (48 kHz) · 2 ch · FLAC (MKV — libFLAC 레벨 5 · 블록 4096 고정 — 블록 번호 × 4096 = 첫 샘플 ·
  CodecPrivate = libFLAC 이 처음에 쓰는 `fLaC` + 메타데이터 블록) / AAC 192 kb/s (MP4 — libavcodec 자체 인코더).
  오디오 큐 2 Mi 프레임 (43.7 s · 8 MB).  호스트 UI 소리 · 호스트 볼륨은 녹화에 없다 — 게스트 믹스만.
- **끼워 쓰기**: 소리 블록은 영상이 그 시각까지 써진 뒤에 쓴다 (재생기가 한쪽을 멀리 앞서 읽지 않게).  x264 는 정지
  화면에서 마지막 몇 프레임을 쥐고 있으므로 (lookahead · B · 프레임 스레드), 정지 중에는 바뀌지 않은 캔버스를
  G 기준 100 ms 마다 다시 넣어 밀어낸다 (`enc_idle` · 반복 그림은 x264 비용 거의 0).  그래도 소리를 3 초 넘게 쥐지 않는다.
  측정: 파일 순서에서 소리 − 영상 시각 차 −0.09 … +0.88 s.
- MKV 클러스터는 키프레임 없이도 5 초면 끊는다 (정지 화면 + 소리만 흐를 때 크래시 손실 상한).

### 5.5 A/V 싱크 (`tools/tests/device/avsync.c` · `experiments/ini/sound/avsync.ini` · `tools/avsync-analyze.py`)

AVSYNC.COM: 모드 13h 검은 화면 · ~1.1 s 마다 귀선 시작에서 팔레트 0 을 흰색 + 같은 순간 소리 (PC 스피커 · OPL3 ·
SB16 8 비트 DMA 차례로) · 24 회.  분석 = 흰 프레임이 시작된 pts ↔ 그 뒤 소리가 첫 정점의 1/4 에 닿은 시각.

| | PC 스피커 | SB16 DMA | OPL3 |
|---|---|---|---|
| 소리 − 그림 (MKV · 2026-11-22) | −4.2 ms (−6.1 … −2.5) | −3.4 ms (−5.2 … −1.1 · 첫 이벤트 +21.6) | +31.2 ms (+30.8 … +31.7) |

- pts 를 귀선 G 로 두면 스피커 −17 ms (그림이 한 프레임 늦음) — 그래서 주사 시작 G (§1).  그림이 실제로 바뀌는 순간 =
  귀선 시작 + (vtotal − vsync 시작) 줄 ≈ +1.2 ms — 스피커 −4 ms 는 그 1 ms 와 ms 반올림 · 시작 검출 문턱 안.
- **OPL3 +31 ms** 는 녹화 결함이 아니라 OPL 렌더 커서의 설계 지연이다 (§opl-gtime: G 보다 `OPL_LAG_US` 20 ms +
  페이서 빚 상한 `g_gtime_lag_us` 16.7 ms 뒤에서 합성 — OPL−스피커 차 35.4 ms 와 맞음).  호스트 스피커로 듣는 소리도
  같은 만큼 늦다.  방송 허용 범위 (소리 늦음 ≤ ~60 ms) 안이라 그대로 둔다 — 줄이려면 §opl-gtime 의 지연 자체를 다룬다.
- MP4 도 MKV 와 같다 (스피커 −3.6 · OPL3 +31.4 · SB16 −0.4 ms).
- FF ×4 판: 그림이 1/4 로 솎여 짝짓기는 못 하지만, 남은 8 개 오프셋이 솎음 간격 (~57 ms) 안이고 소리 길이 37.9 s =
  녹화 G 길이 37.8 s — 어긋남이 쌓이지 않는다.

## 6. 인코딩 · 파일

### 6.1 의존성 · 라이선스

| 쓰는 것 | 라이브러리 | 라이선스 | 비고 |
|---|---|---|---|
| H.264 | libx264 | GPL-2.0-or-later | 우리 (GPL-2.0 전용 · `LICENSE`) 와 맞음 |
| FLAC | libFLAC | BSD | |
| MP4 컨테이너 + AAC | libavformat · libavcodec (FFmpeg) | LGPL-2.1+ | MP4 선택지 때문 — MKV 만이면 필요 없다 |
| MKV 컨테이너 | 직접 쓴다 (EBML · `mkv.c`) | — | 블록 · 클러스터 · Cues 정도의 작은 작성기 |

- 빌드는 `pkg-config --libs x264 flac libavformat libavcodec libavutil` 을 링크한다 (`VIDCAP_LIBS`, vmm.mk).
  dev-box: x264 0.164 · libavformat 60.16 · libavcodec 60.31 · libFLAC 1.4.3.
- 어플라이언스 이미지는 따로 할 일이 없다 — `appliance/build-initramfs.sh` 가 `ldd build/kvm-vmm-drm` 폐포를 싣는다.
- **배제**: fdk-aac (GPL 비호환) · OpenH264 의 Cisco 바이너리 (배포 조건).

### 6.2 크래시 · 중단에도 사는 파일

- **MKV**: 클러스터 ~1 초 (키프레임에서 끊음 · 키프레임 없어도 5 초) 를 메모리에 모아 통째로 쓴다 · Segment 크기 «모름» ·
  정상 종료 때 Cues · SeekHead · Duration · 크기를 덮어 쓴다.  없어도 재생기는 처음부터 재생한다 (탐색만 느림 —
  `kill -9` 판 확인).
- **MP4**: fragmented (`empty_moov+default_base_moof+frag_keyframe` · `frag_duration` 1 s) — 끝의 moov 에 기대지 않는다
  (`kill -9` 로 자른 파일도 마지막 조각 앞까지 재생).  영상 트랙 단위 = ms.  ★MP4 는 B-프레임을 끈다 — x264 의 첫 dts 가
  음수라 먹서가 영상 트랙만 밀었다 (그림 140 ms 늦음).  끄면 dts = pts.  ffmpeg CLI 로 `-f null` 디코드하면 «non
  monotonically increasing dts» 가 찍히는데 파일 탓이 아니다 — CLI 가 VFR 파일을 평균 fps 로 내보내며 생긴다
  (`-enc_time_base -1` 이면 없음).
- 크래시 처리기 (`SIGSEGV` · `SIGFPE` …) 에서 인코더를 비우려 들지 않는다 — 이미 디스크에 간 클러스터까지가 결과.
- 컨테이너 · 소리 인코더는 `vidcap.c` 의 `ctr_*` · `audio_*` 두 갈래.

### 6.3 FF · 넘침

- **FF 중의 프레임 솎기**: G 축 영상은 FF ×N 이면 벽시계 1 초에 70 Hz × N 장 (×8 = 560 장) 이 들어온다 — 1440×1080
  x264 로는 못 따라간다.  그래서 FF 동안은 녹화 탭이 **G 기준 간격**으로 프레임을 솎는다: 직전에 받은 프레임에서 G 로
  (N × 게스트 프레임 주기) 이상 지난 게시만 받는다.  영상에서는 FF 구간이 실기 속도로 흐르되 초당 장수가 1/N
  (70 Hz ×8 → ~9 fps) 인 끊긴 화면으로 보인다.  소리는 솎지 않는다 (§5).  녹화 끝 토스트에 솎은 구간을 적는다.
  N = 1 로 돌아오면 바로 모든 프레임.
- **큐가 넘치면 프레임을 버리고** (G 축 영상에 구멍 — 직전 프레임이 길게 남는다) 녹화 끝 토스트에 버린 수를 적는다.
  게스트를 멈춰 기다리는 쪽은 택하지 않는다 — 녹화가 게스트 동작을 바꾸면 안 된다.  (G 축이라 게스트를 멈춰도 영상은
  완벽하겠지만, 플레이 중인 사용자에게 버벅임이 보인다.)

### 6.4 파일 이름 · 메타데이터

- 머신 폴더의 `VIDEO/VID###.MKV` (또는 `.MP4` — 번호는 둘이 함께 씀 · 스크린샷의 `SHOT###.PNG` 와 같은 8.3 꼴 · 다음 빈 번호).
  Follow, New Files 의 뒤 조각은 `VID###-NN.MKV`.
- 컨테이너 태그: 제목 = 머신 이름 (MP4 는 encoder «OS Adapter video capture» 도).

## 7. 사건별 동작

| 사건 | 동작 |
|---|---|
| UI 일시정지 · Setup · 메뉴 | 계속 (G 정지 → 영상엔 이음매 없이) |
| 화면 모드 전환 | Fixed Canvas: 이어서 · Follow: 새 파일 / 스트림 안 해상도 전환 |
| Source Monitor (auto) 의 헤드 전환 | 모드 전환과 같게 |
| 머신 리셋 | 계속 — **새 파일로** (§7.1: 리셋 = 앱 재실행) |
| 엔진 전환 (JIT↔HV) · HYBRID 전환 | 계속 (G 연속) |
| Fast Forward · 터보 | 계속 · 영상은 G 기준 1/N 로 솎음 (§6.3) · 소리는 온전 (§5) · 끝 토스트에 솎은 구간 |
| 스냅샷 저장 | 계속 (녹화 상태는 스냅샷에 넣지 않는다) |
| 스냅샷 로드 | **정지** — G 가 되돌아간다 |
| 전원 끄기 · 종료 | 정지 · 마무리 |
| 디스크 가득 · 인코더 오류 | 정지 · 앞부분 보존 · 경고 모달 |

### 7.1 구현

- **입구 셋** — L1 메뉴 행 (`ui.c` · 글자 V · 녹화 중이면 «Stop Video Capture») · 핫키 `video_capture` · 디버그 콘솔 `rec`.
  메뉴에서 고르면 먼저 게스트로 돌아간다 (찍을 것은 게스트다).
- **정지는 비동기** — `vidcap_request_stop` 이 그 순간의 G 로 파일 끝을 정하고 곧장 돌아온다 (프레임 · 소리는 더 안 받음).
  인코더가 자기 스레드에서 x264 지연 프레임 · FLAC 꼬리를 비우고 끝나면 UI 틱 (`vidcap_poll`) 이 «Saved: VIDEO/VID007.MKV
  (3:42)» 토스트를 띄운다 (FF 솎은 구간 · 버린 프레임 수가 있으면 뒤에 붙는다).  그 사이 REC 자리에 «SAVING».
- **REC 표시** — 왼쪽 위 빨강 «REC m:ss» (G 경과 — 일시정지 · 메뉴 동안 멈춘다, 영상과 같다).  post-compositor 요소라
  영상엔 안 찍힌다.  녹화 중엔 화면 합성을 건너뛰는 §passthrough 가 꺼진다 (토스트가 떠 있을 때와 같은 경로).
- **실패** — 인코더 · 디스크 오류 (ENOSPC 등) 는 녹화를 멈추고, 이미 쓴 클러스터까지 남긴 파일 + 모달 «Recording stopped:
  the disk is full.  VIDEO/VID007.MKV keeps the first 3:12.».  모달은 게스트 · 메뉴 화면에서만 뜨고 (Setup · Layer 3 위에선
  돌아올 때까지 기다린다) 게스트를 멈춘다 — 스크린샷 실패 모달과 같다.  파일 길이는 실패 순간의 G 까지.
- **스냅샷 로드** — `snapshot_load_from_path` 첫 줄에서 정지 요청 (G 가 되돌아가기 전).  토스트 «Snapshot loaded - Saved: …».
- **전원 끄기 · 재실행 · SDL 창 닫기** — `host_power_off` · `reexec_app` · `sdl_fb.c` 의 `_exit` 앞에서 `vidcap_shutdown`
  (정지 + 마무리 대기) — Cues · Duration 까지 쓴 온전한 파일.  `SIGTERM` · `SIGKILL` 은 잘린 파일 (§6.2 — 재생은 된다).
- **머신 리셋 = 새 파일로 이어 찍기** (2026-11-22 사용자 결정) — 리셋 (게스트 Ctrl+Alt+Del → SeaBIOS → 0xCF9 · 트리플
  폴트 · Save & Reset) 은 VMM 재실행 (`host/reset.c`) 이다.  재실행 앞에서 지금 파일을 마무리하고 (`vidcap_shutdown`)
  녹화 중이었으면 `OSA_VIDCAP_RESUME=1` 을 넘긴다.  새 이미지는 게스트가 첫 프레임을 게시한 뒤 (그 전 = POST 화면 · G 가
  아직 호스트 시계라 장부로 넘어갈 때 건너뛴다) 다음 번호로 다시 시작한다 — 토스트 «Recording: VIDEO/VID008.MKV (after
  reset)».  전원 끄기 (Manager 로 돌아가는 재실행 포함) 는 넘기지 않는다.

## 8. 보기

녹화한 파일을 **같은 세션 안에서** 보는 길은 스크린샷 갤러리와 같은 요구다 (어플라이언스엔 다른 OS 가 없다).  다만
영상 재생기 (디코더 · 소리 · 탐색) 는 이 기능보다 크다 — **넣지 않았다.**  Open Video Folder… (Video Capture 페이지 맨 아래 행 ·
핫키 `open_video_folder` · 기본 없음) = 스크린샷 갤러리 화면의 «영상 모드» (`ui_screenshot.c` `ui_screenshot_set_videos`):
VIDEO/ 의 MKV · MP4 목록 · Date · Length · Dim · Format · Size (libavformat 으로 머리만 읽음 · `vidcap_probe`) · Del 로 지우기
(녹화 중인 파일은 거절).  재생은 머신 폴더를 다른 OS 에서 열어서 한다 (호스트 볼륨이라 그대로 보인다).

## 9. 자리만 남김 — 호스트 모드

나중에 «Capture Source = Guest / Host Screen» 한 항목으로 붙인다.  Host Screen = `present_frame` 이 합성을 끝낸 화면
(토스트 · 메뉴 · 커서 포함) · 호스트 시간 축 · 호스트 해상도.  §6 의 인코더 · 파일 층을 그대로 쓴다.  그래서 §4 의
녹화 탭과 인코더 큐 사이 인터페이스는 «(프레임, pts, 크기)» 로 두고 G 를 가정하지 않는다.

## 10. 남은 것 · 안 본 것

- 믹서가 ΔG 를 못 따라잡을 때 FF 실효 배율을 믹서 속도로 묶기 + Performance 메뉴에 실효 배율 (§5.1 기본안) — 안 함.
- FF 판으로 안 본 소스: EMU8K · SC-55 (작업자가 G 앞서 렌더) · CD 오디오 · 핫키로 FF 끄기 (일시정지 없는 길).
  MIDI (§midi-gtime) 의 A/V 오프셋도 안 잼 (OPL 과 같은 꼴일 것).
- SB16 의 첫 재생 (DSP 리셋 · 스피커 켬 직후) 만 소리가 +9 … +22 ms 늦다 — 게스트 쪽 SB16 의 첫 DMA 시작 지연 (녹화와 무관 · 미조사).

## 결정 요약

| 축 | 결정 |
|---|---|
| 찍는 것 | 게스트 화면만 (호스트 UI · 토스트 없음) |
| 시간축 | 게스트 G — 정지 구간 붙음 · FF 구간은 실기 속도 |
| 세부 | 전부 Video Capture 페이지 (사용자 선호 층 · 머신 행은 (auto) 상속 · 라이브) — 문서는 기본값만 |
| 기본값 | Fixed Canvas 1440×1080 · 4:3 · Sharp · Effects Off · Guest Refresh (VFR) · High · MKV (H.264+FLAC) · Source (auto) |
| 프레임 수집 | 게시 직후 같은 스레드에서 원본 복사 · 주사 시작 G pts · 나머지는 인코더 스레드 |
| 소리 | 믹서를 G 시계로 · 녹화 = G 축 믹스 그대로 · 스피커 = FF 면 피치 유지 타임 스트레치 (§5) |
| FF 중 영상 | G 기준 1/N 로 솎음 · 끝 토스트 (§6.3) |
| 넘침 | 프레임 버림 + 끝 토스트 — 게스트를 멈추지 않는다 |
| 부분 파일 | 남긴다 (MKV · fragmented MP4) |
| 스냅샷 로드 | 녹화 정지 |
| 저장 | 머신 폴더 `VIDEO/VID###.MKV` |
| 재생기 | 없음 (목록 · 지우기만) |
| 호스트 모드 | 자리만 (§9) |
