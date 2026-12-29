# VGA 래스터 스캔아웃 — 설계

> 게스트 화면은 실기처럼 스캔라인 단위로 만든다.  정본은 86Box `vid_svga.c: svga_poll()` — 우리
> 렌더러가 그 계보라 줄 단위 진입이 자연스럽다.  관련: [DESIGN-GUEST-TIMER.md](DESIGN-GUEST-TIMER.md)
> §1.4.4(두 래치) · [DESIGN-VGA-VERIFIER.md](DESIGN-VGA-VERIFIER.md).
>
> 코드: `src/guest/vga/vga_raster.[ch]` (유일한 스캔아웃 — 프레임-통째 경로는 없다).

---

## 0. 한 문장

**빔이 줄 n 을 지나는 시각의 레지스터로 줄 n 을 그린다.**

CRTC 가 줄마다 «그 순간의» 레지스터를 읽는 실기·86Box 의 동작을 시간 축에서 재현한다.  그래서
시작주소·팬 같은 시간 의미가 있는 값에 특례 래치가 필요 없고, 상태기계의 이벤트가 된다.

이 설계가 건드리지 않는 것: 호스트 프레젠트(완성 프레임을 게시하고 호스트 프레임마다 마지막
것을 복사) · 0x3DA 위상 계산(«앵커 + `since % vtotal`» = 클럭에서 계산한 빔 위치, `vga_regs.c`
§scanout-cadence) · 타이머 격자.

## 1. 우리 축의 제약이 정하는 모양

| 제약 | 결과 |
|---|---|
| 게스트(vCPU)는 워커와 **동시에** 돈다 — 실기의 CPU/CRTC 와 같다 | 「줄 n 의 시각」은 벽시계 위의 격자다.  워커가 그 줄에 닿은 순간의 상태로 그린다 — 오차는 워커 지각 v 하나 |
| VRAM 쓰기는 직접 스토어 — **시각을 찍을 수 없다** | 연속 레지스터도 되돌리지 않는다 (§2-b).  둘 다 «지금» 을 읽어야 한 줄 안에서 서로 일치한다 |
| 실기가 «엣지에서 샘플» 하는 상태는 따로 있다 | 그것만 쓰기에 시각을 찍는다 (§edge-latch).  VRAM 짝이 없으니 «부분 시간여행» 이 아니다 |
| 0x3DA 가 이미 `anchor + since % vtotal` 로 빔 위치를 준다 | 같은 앵커로 `vc(t)` 를 만든다 → **게스트가 보는 빔과 그림을 그리는 빔이 한 시계** |

## 2. 구성요소

```
vCPU 스레드                                  렌더 워커 (밴드 타이머, 프레임당 vga_raster_bands() 회)
  포트 쓰기 → 라이브 vs                         시각이 지난 줄마다:
    엣지 샘플 상태는 덤으로                         svga_poll 상태기계 한 줄 전진
    (값, tsc) 를 링에 남긴다 (§edge-latch)          표시 줄이면 «지금» 의 vs + «지금» 의 VRAM 으로
  VRAM 쓰기 → 라이브 VRAM                        vc==vsyncstart: 게시 + 시작주소 = «그 시각의 값»(링)
                                                vc==vtotal: 팬 등 = «그 시각의 값»(링) · 프레임 꼭대기
프레젠트 워커: 마지막 게시 프레임을 호스트 프레임마다 복사
```

### 2-a. 워커가 읽는 것은 «지금» — 엣지 샘플 상태만 «그 시각»

줄 n 의 차례가 오면 그 순간의 레지스터와 VRAM 으로 줄 n 을 그린다.  워커가 v 만큼 늦으면 줄 n 은
T_n+v 시점의 것 — **오차는 시간 이동 v 하나**, 한 줄 안에서 VRAM 과 연속 레지스터는 서로 일치한다.

예외 = 실기가 **엣지에서 샘플** 하는 상태.  v 만큼 늦게 샘플하면 «어느 쓰기를 잡느냐» 가 바뀐다 —
게스트는 3DA 로 귀선을 본 직후(µs) CR0C 를 쓰므로 늦은 워커는 거의 항상 새 값을 잡는다.  그래서
이 상태만 쓰기에 시각을 찍어(§edge-latch, `vga_raster_note_edge` · 항목마다 256 칸 링 — §edge-over) 워커가 «엣지
시각의 값» 을 꺼낸다(`vga_raster_edge`).  실기 자신이 그 순간에 샘플하는 값이고 VRAM 짝이 없다.
DAC·마스크·피치처럼 픽셀마다 연속으로 읽히는 것은 VRAM 과 함께 «지금» 이어야 한다.

엣지 항목 (`vga_edge_t`, 86Box svga_poll 의 래치 자리):

| 엣지 | 항목 |
|---|---|
| vc == vsyncstart | 시작주소 (`VGA_EDGE_SA` — CR0C/0D/1B/1D · S3 ma_ext 뒤 `vga_raster_note_sa`) · 텍스트 커서 주소 · ViRGE 스트림 프라이머리 베이스 (`VGA_EDGE_S3_STR_SA`, §str-sa-latch) |
| vc == vtotal | 펠 팬 (AR13, `vga_raster_note_pan`) · HW 커서 (Cirrus / S3) · Cirrus 비디오 오버레이 창 (CR30..3F) |
| 줄마다 | 화면 꺼짐 (`VGA_EDGE_BLANK`, §blank-line) |

한 엣지 사이에 같은 항목을 링 크기보다 많이 쓰는 게스트는 가장 오래된 값으로 퇴화한다.

★**§edge-over** — 링 256 칸.  §one-band (1 띠) 에서 걸음은 최대 한 프레임 전 줄 시각을 묻는다 — Keen1 (Win3.1kr Trio64) 의
페이드는 팔레트를 쓸 때마다 PAS 를 껐다 켜 `VGA_EDGE_BLANK` 를 한 프레임에 16 번 넘게 쓴다 (16 칸이면 밀려나 켜진 줄을 검게 그렸다).
찾기는 새것부터 첫 일치에서 멈춘다 (쓰기 시각은 단조) — 칸이 늘어도 줄마다 비용은 그대로.  계수 `[raster] §edge-over` (넘침 답 · 검게 그린 줄).

### 2-a-1. 렌더 입력의 샘플 시점 — 실기 · 86Box · 우리

렌더가 밀릴 때 (워커 지연 · 띠 · 페이지 폴트 수백 µs) 무엇이 틀어지나를 보려고 렌더 입력 전부를 «언제 샘플되나» 로 나눈 표.
86Box 근거 = `tools/86box/src/src/video/vid_svga.c` `svga_poll` (줄 시작 `linepos 0` 에서 `svga_do_render` 가 줄 하나를 통째로
그린다 — 86Box 의 해상도는 «줄», 실기는 «픽셀») · 레지스터 쓰기는 `svga_out` 에서 바로 반영 (`pallook` · `egapal` 갱신,
CRTC 는 카드 out → `svga_recalctimings`).  «우리» 의 `v` = 그 줄을 실제로 그린 시각 − 그 줄의 빔 시각.

| 입력 | 실기 / 86Box 샘플 | 우리 지금 | 밀림 v 의 효과 |
|---|---|---|---|
| **VRAM 내용** | 픽셀 / 줄을 그리는 순간 (`svga->render`) | 그리는 순간 (`v` 늦게) · §band-snap 기록이 있으면 띠 닫는 시각 · §retrace-freeze 뒤면 귀선 관측 시각 | 빔 뒤에서 쓴 것이 섞인다 |
| DAC 팔레트 · pel mask · DAC 폭 (`pallook`) | 픽셀 / 쓰기 즉시 반영 → 그 줄 | 줄마다 실시간 (`vga_pal256`, `v` 늦게) | 같은 시간 이동 `v` (VRAM 과 같은 시각) |
| 속성 팔레트 AR0–0F · AR10 · AR12 · AR14 (`egapal`) | 픽셀 / 쓰기 즉시 → 그 줄 | 띠마다 (`indexed_prepare` → `lut16` · `pmask` · `bmask`) | `v` + 띠 안쪽 오차 (줄 단위 변경을 못 따라간다) |
| CR14 / CR17 / SR07 (주소 함수) | 글자 클럭마다 / 그 줄 | 줄마다 실시간 (`v` 늦게) | 시간 이동 `v` |
| 행 간격 CR13 (`rowoffset`) | 행 넘김 순간 (`memaddr_backup +=`) | 띠마다 (`row_step`) | `v` + 띠 안쪽 |
| 최대 스캔줄 CR09 (`rowcount`) · 줄 두 번 (`linedbl`) | 줄 끝마다 비교 | 띠마다 | `v` + 띠 안쪽 |
| 줄 비교 split · 표시 끝 dispend · vsync 줄 · vtotal | 줄마다 `vc ==` 비교 (쓰기 즉시 recalctimings) | 프레임 머리 (`frame_top`) | 프레임 중간 변경 반영 안 됨 (밀림과 무관한 기존 차이) |
| 표시 갈래 · bpp · 피치 · 폭 (`svga->render` · `hdisp`) | 쓰기 즉시 recalctimings → 다음 줄 | 프레임 머리 + 띠마다 prepare | `v` + 띠 안쪽 |
| 시작 주소 (`memaddr_latch`) | **vc == vsyncstart 래치** | 엣지 기록 `VGA_EDGE_SA` | 없음 (그 시각 값) |
| 텍스트 커서 주소 (`cursoraddr`) | vc == vsyncstart 래치 | 엣지 기록 `VGA_EDGE_CURSOR` | 없음 |
| 펠 팬 AR13 (`scrollcache`) | **vc == vtotal 래치** · 줄 비교에서 AR10 b5 면 0 | 엣지 기록 `VGA_EDGE_PAN` · 줄 비교의 AR10 b5 는 실시간 | 없음 / 줄 비교 쪽만 `v` |
| 프리셋 행 CR08 (`scanline`) | vc == vtotal | 프레임 머리 | 프레임 머리가 늦으면 그만큼 (값은 프레임 머리 시각) |
| HW 커서 (S3 · Cirrus) · Cirrus 오버레이 창 | vc == vtotal 래치 (`hwcursor_latch` 1823) | 엣지 기록 (프레임 머리 시각) | 없음 |
| 텍스트 커서 모양 CR0A/0B · 깜빡임 | 모양: 줄마다 비교 · 깜빡임 카운터: vc == dispend | 텍스트 프레임을 그릴 때 실시간 | 텍스트는 프레임 통째 그리기라 `v` = 프레임 머리 지연 |
| 화면 꺼짐 (SR01 b5 등) | 픽셀 / 그 줄 | 엣지 기록 `VGA_EDGE_BLANK` (줄마다 판정) | 없음 |
| ViRGE streams 시작 주소 | vsync 래치 | 엣지 기록 `VGA_EDGE_S3_STR_SA` | 없음 |

**읽는 법.**  위 «래치» 항목들은 실기 자신이 한 순간에 샘플하므로 엣지 기록이 맞고 이미 있다.  나머지는 실기가 «그 줄 (픽셀)
의 순간» 에 읽는다 — 우리는 그것을 «그리는 순간» 에 읽으므로 오차가 `v` 다.  §2-a 의 원칙대로 VRAM 과 이 연속 입력들이 **같은
시각** 이면 한 줄 안에서 서로 일치한다 (오차 = 시간 이동 하나).  따라서 연속 입력만 줄 시각으로 되돌리고 VRAM 을 «지금» 으로
두면 오히려 서로 어긋난다 — 팔레트를 줄 시각 엣지로 옮기는 것은 **VRAM 도 줄 시각일 때만** 맞다.  어긋남의 두 번째 원천은
«띠마다» 읽는 항목 (속성 팔레트 · CR13 · CR09 · 표시 갈래) 이다 — 실기는 줄마다 반영하는데 우리는 띠 안쪽 줄들에 같은 값을 쓴다.

### 2-b. 쓰지 않는 형태

| 형태 | 왜 틀리나 |
|---|---|
| 모든 레지스터를 쓰기 로그로 «줄 시각» 에 되돌리고 VRAM 은 지금 것 | 한 줄 안에서 연속 레지스터(과거)·VRAM(현재)이 갈려 «존재한 적 없는 프레임» 이 된다 (지운 DAC 로 지금 VRAM 을 그림) |
| 엣지 상태도 «지금» | 래치가 게스트의 CR0C 쓰기 «뒤» 에 잡혀 찢김 |
| vCPU 가 그리기까지 (86Box 식 직렬화) | 순서는 정확하나 고해상도에서 게스트 시간을 크게 잡아먹는다 |
| vCPU 가 레지스터+VRAM 창을 꼭대기에 복사, 워커가 변환 | 비용·복잡성 대비 이득 없음 (사용자 기각) |

엣지 샘플은 «값에 시각» 으로 충분하고, 연속 샘플은 되돌리면 안 된다.  예외는 VRAM «사본» 을 뜨는
§2-j · §retrace-freeze 로, 이들은 레지스터가 아니라 줄 단위로 «그 줄의 시각» 을 고정한다.

### 2-c. 래스터 드라이버 = `svga_poll` 이식

vc·scanline(sc)·linecountff·memaddr/backup·split·dispon·cursor/overlay 래치·blink 를 **시간에
대해 연속으로** 굴린다 (프레임 사이에서 상태가 이어진다).  이벤트 자리도 그대로: `vc==split`
(line compare) · `vc==dispend` · `vc==vsyncstart`(귀선 비트·**시작주소 래치**) · `vc==vtotal`
(꼭대기: **펠 팬**·커서/오버레이 래치·sc 초기값).  → DESIGN-GUEST-TIMER §1.4.4 의 «두 래치
비대칭» 은 상태기계의 두 이벤트다.

시각 함수: `vc(t) = ((t − anchor) mod vtotal_usec) / htotal_usec` — 0x3DA 와 같은 앵커
(`g_vga_frame_tsc`, 격자 예정 시각), 같은 htotal.  앵커 = vc 0 (표시 꼭대기).

§deinterlace — 인터레이스 모드에서 CRTC 는 필드 줄을 센다.  선형 프레임버퍼의 줄 걸음은 필드
단위로 걷고 필드 줄 하나마다 표시 줄 두 개를 낸다(저장된 그림은 선형이므로 한 프레임에 완전
디인터레이스).

### 2-d. 줄 렌더러 (§raster-line)

`render_line(vc)` = 「현재 모드의 렌더러로 표시줄 dl 하나」.  인덱스 렌더러는
«프레임 상수 준비 / 줄 하나» 로 갈라져 있다 (`vga_render_gfx.c` `indexed_prepare` / `indexed_line`
+ `vga_indexed_raster_*`).  프레임 상수(LUT·마스크·row step)는 밴드마다 살아 있는 레지스터에서
다시 접는다.  커서·오버레이 후처리는 줄이 끝난 뒤 finish 단계에서 얹는다(꼭대기 엣지 값).

줄 경로 아암 (`vga_indexed_raster_set_arm`, `render.h`):

| 아암 | 대상 |
|---|---|
| `ARM_LEGACY` | 표준 VGA 2/4/8 bpp 인덱스 |
| `ARM_CIRRUS_IL_PACKED` / `_PLANAR` (§raster-cirrus-il) | Cirrus 엔진-맵 레거시 셋 (packed 13h/X · planar16 · CGA).  `combine8` 은 GR05 가 아니라 `cirrus_render_mode()` 결정 (`vga_indexed_raster_force_combine8`) |
| `ARM_CIRRUS_SVGA` (§raster-cirrus-svga) | Cirrus packed SVGA.  기하 = `vga_cirrus_geometry`(꼭대기), 시작주소 = 귀선 래치.  8 bpp 는 공유 인덱스 스캔아웃, 15/16/24 bpp 는 `vga_cirrus_svga_raster_line` (vbe_render.c).  32 bpp 는 그리지 않는다 |
| `ARM_S3_SVGA` / `ARM_S3_ENH8` / `ARM_S3_ENH4` (§raster-s3-svga) | S3 enhanced 8/15/16/24/32 + 스트림 프라이머리, §s3-enh8 · §s3-enhanced4bpp.  평면은 `vga_s3_raster_line`; 스트림 프라이머리 베이스는 §str-sa-latch.  세컨더리 스트림 오버레이·HW 커서는 `vga_s3_raster_finish` |

**프레임-통째로 남은 아암**: 텍스트 · VBE(DISPI) · §s3-2bpp.  이들은 프레임 꼭대기에 프레임 전체를
그린다.  텍스트 렌더러는 시작주소를 `cirrus_start_latch()` 로 라이브로 읽는다(커서만 엣지).  다시
볼 조건: 텍스트 모드 줄 단위 효과(코퍼 바·줄마다 팔레트)를 검증 대상에 넣을 때.

`vga_frame_begin/dispatch/end` (vga_device.c) 가 프레임 세 조각이다.  `FRAME_PROBE` 는 아암만 고르고
그리지 않는다.

### 2-e. 페이싱

워커는 밴드마다 깨어 «시각이 지난 줄» 만 그린다.  렌더 타이머 주기 = `vga_render_period_us()`
= vtotal / `vga_raster_bands()`.  줄 분할된 아암은 찢김 위치가 밴드 정밀로 실기와 같아지고,
프레임-통째 아암은 꼭대기 시각이다.  워커가 늦으면 한 번에 더 그릴 뿐 의미는 불변.  게시는
프레임당 한 번(귀선).

**§band-split** — 밴드 수는 프레임 꼭대기마다 `vga_raster_bands_pick` 이 고른다:
§band-snap 사본이 도는 모드(페이서 vCPU 시간 · S3 평면 아암 또는 §band-snap-idx 대상 · 비인터레이스
· `BAND_SNAP=1` — 기본 꺼짐, §band-snap-off) 면 `VGA_RASTER_BANDS` (32), 아니면 `VGA_RASTER_BANDS_BASE` (★1 — §one-band).  페이서 판에서는
매 울림을 vCPU 가 처리하므로(`timer_vcpu_fire_due`) 사본이 없는 모드에서 띠는 비용만 낸다.

★**§one-band (2026-12-05 사용자 결정) — 기본 = 프레임당 한 번.**  걸음은 다음 프레임 꼭대기에서 직전 프레임을 통째로 그린다.  안전한
근거: ① §retrace-freeze 가 게스트가 귀선을 본 순간 그 프레임의 VRAM 을 떠 둔다 (표준 VGA 아암 포함 — §frz-std) ② 엣지 링이 한 프레임
전 줄 시각까지 답한다 (§edge-over).  사용자 눈 확인: Keen1 · SR (COMAN 파도 하단 포함) · BM98 · 대항해시대4pk — 진동·띠 없음.
Fast Forward ×N 도 1 띠이고 `turbo_skip_frame` 이 프레임 N 개에 한 번 그린다 (×2 = 둘에 하나 · ×8 = 여덟에 하나) ·
FF 중에도 §retrace-freeze 가 돈다 (건너뛴 프레임은 발행이 없어 복사도 없다).  `RASTER_BANDS=<1..256>` 은 측정용 고정.  바뀔 때
`[raster] §band-split:` 한 줄.

### 2-g. 상시 자가검사 (DESIGN-GUEST-TIMER §0.2(3) 의 이 장치 판)

기본 ON, 게스트 시간 무간섭(뺄셈·비교뿐), 종료 시 한 줄 (`RASTER_LOG=<초>` 면 주기적으로):
`[raster] frames N, lines M, band late>2ms L (worst W us), resync R, skipped S` — `late` 가 §2-a 의 v.
§band-snap · §retrace-freeze 가 켜져 있으면 각자의 계수 줄이 뒤따른다.  렌더/게시 정체인지 게스트
쪽인지를 로그 없이 가른다.

### 2-i. 블랭킹 — 신호는 엣지 이력, 판정은 줄마다 (§blank-line)

**규칙은 86Box 그대로** (`vid_svga.c svga_recalctimings`): `render = blank unless !scrblank && CR17 bit7
&& attr_palette_enable` — SR01 bit5 · CR17 bit7 · AR 인덱스 bit5(PAS).  SR00 리셋·3C3 은 규칙에 없다.
86Box 는 `svga_poll` 이 **줄마다** 판정한다 — 수 µs 의 PAS-off 창은 빔이 그때 지나는 0~1 줄만 지우고,
귀선 안에 떨어지면 흔적이 없다.  카드 계층(Cirrus/S3)은 이 게이트 안쪽에서만 자기 렌더러를 고른다.
규칙 자체는 `vga_display_blanked()` (라이브).

우리는 이 신호를 **엣지 이력**으로 다룬다: SR01/CR17/AR 인덱스를 쓸 때마다 vCPU 가
`vga_raster_note_blank()` 로 «꺼짐/켜짐 + 시각» 을 링에 남기고(값이 바뀔 때만), 걸음이 줄 n 에서
«내 줄의 시각에 꺼져 있었나» 로 판정해 그 줄만 0 으로 쓴다.  인덱스 아암은 그리는 대신,
프레임-통째 아암은 꼭대기에 그린 위에 덮어서.  표본점(줄 시작)이 86Box 와 같고 밴드 폭·워커
지각과 무관하다.  밴드마다 한 번 «지금» 읽으면 µs 창이 밴드 전체를 검게 만든다 — 그래서 줄마다다.
표시 줄 전부가 지워진 프레임은 트레이스에 «kind 없음·0x0» 으로 기록.  DISPI(Bochs VBE) 아암만
예외 — 실기에 없고 모드 설정이 AR 를 안 거친다(QEMU vga.c 와 같은 예외).

(§blank-active 는 다른 것이다 — 블랭크 구간 레지스터가 활성 표시 영역 안으로 들어오는 경우, `vga_regs.c`.)

**모드셋 순서** — SeaVGABIOS `stdvga_set_mode` 는 실기 VGA BIOS 처럼 진입에서 ATC PAS 를 끄고
(`attrindex 0x00`) 클리어·폰트 적재 뒤 켠다(`0x20`) — `third_party/seabios/vgasrc/stdvgamodes.c`.
그래서 모드셋 도중 프레임이 보이지 않는다.

**언블랭크 줄의 되감기 (`unblank_rearm`)** — 블랭크 중에도 CRTC 주소 카운터는 돈다(86Box: `memaddr`
는 line-compare 와 vc==vtotal 에서만 다시 실린다).  우리 인덱스 아암은 기하 상수를 밴드마다 접으므로
반쯤 프로그램된 CRTC 가 한 밴드 내내 카운터를 잘못 밟을 수 있다(실기는 한두 줄의 과도).  그래서
언블랭크 줄에서 카운터를 **프레임 꼭대기부터** «지금 상수» 로 다시 밟는다 = 새 기하로 온전히 걸은
프레임의 값.  같은 자리에서 아암을 다시 고르고(모드셋은 프레임-통째 ↔ 인덱스를 넘나든다) 프레임-통째
아암은 지금 상태로 다시 그린다; 이미 걸은 줄은 블랭크로 남긴다.

### 2-j. 띠 사본 — 줄은 «그 띠가 닫히는 게스트 시각» 의 VRAM 으로 (§band-snap)

§2-a 의 «워커가 줄에 닿은 순간의 라이브 VRAM» 은 샘플 시각에 호스트 지연(게시 지점·휠·워커 깨움·
띠 그리기)을 들인다 — 같은 게스트 실행이 판마다 다른 그림이 된다.  실기는 시계가 하나라 «줄 n 은
Tₙ 의 VRAM» 이다.

- **vCPU (렌더 타이머의 edge, `vga_band_snap_edge` — JIT_PACE=4 에서는 vCPU 가 자기 장부 시각에 부른다,
  `timer_vcpu_fire_due`)**: 지금 끝난 줄들의 기하(S3 평면: `vga_s3_snap_geom`, 시작주소는 그 프레임의
  귀선 래치 · 스트림 베이스는 §str-sa-latch)를 정하고 그 줄들의 VRAM 바이트만 사본 버퍼(프레임 짝·홀
  두 벌, VRAM 오프셋 그대로)에 복사한다.  CPU 는 멈추지 않는다 — 정확성 기준은 «줄 n 이 Tₙ 의 VRAM».
- **워커**: 줄의 기록이 이번 프레임 것이면 기록된 기하 + 사본으로 그린다(`vga_s3_raster_line_snap`),
  아니면 라이브(계수 `[raster] §band-snap … live`).  기록이 그리는 도중 덮였으면 라이브로 다시.
- **범위**: S3 평면 15/16/24/32 bpp (streams 포함) · §band-snap-idx = S3 · Cirrus packed 8 bpp 인덱스 아암(줄만
  기록, 그리기는 인덱스 렌더러가 DAC·팬과 함께) · 비인터레이스.  그 밖 (Cirrus 직접색 · 표준 VGA) 은 라이브.  덮개(보조
  스트림)·HW 커서는 프레임 끝 라이브.
- **오차**: 최대 띠 하나 (lines / 밴드 수).  이 오차는 게스트 실행만이 정한다(판마다 같다).
- 노브: `BAND_SNAP=1` (켬) · `RASTER_BANDS=<1..256>` (모든 모드를 그 값으로 고정 — 측정용).
- ★**§band-snap-off (2026-12-02 사용자) — 기본 꺼짐.**  사본은 페이서 판 (JIT) 에만 있었고 HV · HYBRID 는 늘 라이브로 그려 왔는데
  큰 문제가 없었다.  vCPU 쪽 복사 비용도 든다.  `BAND_SNAP=1` 이면 켠다 (32 띠 · 행 복사 시점 = 빔 순간 ± 반 띠 · -idx).  꺼지면 §band-split 은 늘 1 띠 (§one-band).
  §retrace-freeze (아래) 는 별개라 늘 돈다.

### §retrace-freeze — 귀선을 본 뒤의 쓰기는 이 프레임에 닿지 않는다

실기에서 게스트가 0x3DA 로 수직 귀선을 봤다면 빔은 이미 표시를 끝냈다.  우리 걸음은 띠 하나만큼
늦게 라이브 VRAM 을 읽으므로, 귀선에 플립한 뒤 화면에 있던 버퍼를 덮어쓰는 게임은 아직 안 그린
하단 줄이 덮인 바이트로 그려진다.  그래서 귀선 뒤 게스트의 첫 상태 읽기(`vga_raster_retrace_seen`)에서 vCPU 가
걸음이 아직 안 그린 줄들의 바이트를 복사하고(걸음이 seqlock 으로 «남은 줄 범위» 를 게시), 걸음은 그
줄들을 사본에서 읽는다(`VGA_SCAN_MEM()`).  대상 아암: 직접색(15/16/24/32 bpp 평면) · §frz-idx — packed 8 bpp
(§band-snap-idx 와 같은 조건 · 행 범위 = `vga_idx_snap_row` · ~12 KB · ~3 µs) · ★§frz-std — 그 밖의 인덱스 아암 (표준 VGA
평면·체인4·텍스트 등 · 행 범위를 못 셈) 은 표준 VGA 범위 256 KB 통째 (`vga_idx_whole_span` · 확장 주소가 꺼진 S3 포함 · 1 띠의
Keen1 ~24 µs).  §band-snap 기록이 없는 줄에만 적용된다.  노브 `RETRACE_FREEZE=0`.

★**거는 순간 = 귀선이 시작된 뒤의 첫 0x3DA 읽기** (§frz-due · 2026-12-29) — 비트 3 이 선 읽기가 아니다.  귀선 펄스는 두 줄 (~60 µs) 인데
HYBRID 는 게스트의 귀선 대기 고리 안에서 엔진을 바꿔 읽기가 0.2–0.5 ms 빈다: 게스트는 펄스를 못 본 채 나아가 방금 보인 페이지에 그린다.
이미 다음 프레임이 게시돼 있으면 (아직 귀선 전) 걸지 않는다.  실측 = DX-Ball (Win98 Trio64 · 페이지 두 장 플립 · HYBRID): 플립 프레임
1000 장 중 보호 없이 읽힌 것 16 → 0/3000, 화면의 0 · 3 · 2 · 3 (공이 뒤로 감) 사라짐.

★**걸음은 렌더 락을 못 잡으면 그 틱을 버린다** (`[raster] … lost N`) — 그 프레임은 보호 없이 늦게 읽힌다.  그래서 합성기는 SWAP 게시에서
락을 잡지 않는다 (§compose-nolock · `compositor.c`): 게시된 칸은 렌더러가 못 만지므로 지킬 것이 없다.  COPY 게시 (`PRESENT_SWAP=0`) 만 잡는다.

보기: BM98 인게임 (Win98 Trio64 · 256 색) 은 ~200 줄에서 페이지를 뒤집고 귀선을 본 직후 화면에 있던 페이지를 채우기부터 다시
그린다 — 이것 없이는 하단 줄이 단색이 된다.

## 2-h. 구현 메모

- 코드: `vga_raster.[ch]`(드라이버·밴드 틱·§edge-latch 링·§band-snap·§retrace-freeze·자가검사) ·
  `vga_render_gfx.c` §raster-line · `vga_device.c` `vga_frame_begin/dispatch/end` · `vga_regs.c`
  `vga_render_period_us` · `vga_effective_scroll` 이 래스터 스레드에선 드라이버의 값을 돌려준다 ·
  `vtotal_lines/vrstart_line` 은 스냅샷 헤드 `text_snapshot` 뒤에 둔다(헤드 안에 넣으면 기존 스냅샷이
  안 열린다).
- 노브: `RASTER_LOG=<초>` · `SCROLL_BACK=1`(§scroll-back 판정 출력) · `ROW_PROBE=<y0>-<y1>`
  (§row-probe — 그 표시 줄들의 스캔 시각·CRC·주변 게스트 사건을 `./row-probe.log` 로) · `BAND_SNAP=1` ·
  `RASTER_BANDS=<n>` · `RETRACE_FREEZE=0`.
- 단위 테스터 캡처(`snap_capture`)는 **게시된 프레임**(`guest_present_peek`)을 읽는다 — 그리는 중인
  슬롯은 빔 아래가 이전 프레임이라 두 프레임이 섞인다.
- 미구현: 텍스트/VBE/§s3-2bpp 줄 분할 · CR17 bit2(vertical total double) · 줄 단위 팔레트(연속
  레지스터라 «지금» 규칙대로 밴드 정밀).

## 4. 위험

- **워커 지각 v** — 호스트가 바쁘면 그림이 v 만큼 «뒤의 것» 이 된다(찢김 위치 이동).  틀린
  프레임은 아니다.  자가검사 `late` 로 보인다.  §band-snap (`BAND_SNAP=1`) 대상 모드는 영향 없음.
- **라이브 레지스터 경합** — 워커가 쓰는 도중의 값을 볼 수 있다(인덱스/데이터 쌍, 유도 필드
  재계산 중).  피해는 줄 하나.  줄이 아니라 프레임이 이상하면 이건 아니다.
- **엣지 링 넘침** — §2-a.
- **워커 지각 ≥ 1 프레임 + 엣지 시간여행** — 지난 프레임의 귀선 시각으로 SA 를 꺼내면서 VRAM 은
  지금 것을 읽어 «존재하지 않는 프레임» 이 나온다.  §2-a 의 «오차는 시간 이동 하나» 가 깨지는 유일한
  자리 (미해결).
- **스냅샷** — 라이브만 저장.  복원 = 드라이버 앵커 재시작(`vga_raster_request_resync`).
