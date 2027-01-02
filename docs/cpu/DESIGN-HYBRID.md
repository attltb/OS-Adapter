# DESIGN-HYBRID — 성능을 보고 HV 와 JIT 을 오가는 CPU 모델

> 상태: **구현** — `CPU=HYBRID` · Setup ▶ Execution Engine = Hybrid (코드 `src/tools/hyb_meter.c` · `vm/vcpu.c` §hybrid).
> 상위: [DESIGN-CPU-BACKEND.md](DESIGN-CPU-BACKEND.md) · 시간 이음매: [DESIGN-PACER.md](DESIGN-PACER.md) §9.2.
> 이 문서는 지금 동작을 적는다 — 날짜별 판 기록은 두지 않는다 (git log).  열린 것은 맨 끝 §8.

## 지금 상태 (2026-12-14)

| 영역 | 상태 |
|---|---|
| 판정 | ms 창 판정 (§hyb-fast · §3.1) 기본 · k = 5 고정 (§k5) · HV 쪽 c_exit · 게스트 몫은 실측 (§3.2) · 왕복 비용을 판정에 (§hyb-rt · PIT 위상 기다림 포함 §rt-align) |
| 기본 엔진 | Execution Engine (auto) = P4 (i845) 만 Hybrid · 나머지 JIT (§4) |
| 전환 | HV → JIT 0.06–0.1 ms + 첫 JIT 진입 더티 알림 0.13–0.3 ms · JIT → HV ~5 µs (리눅스 KVM) · 윈도우 WHPX 왕복 ~0.8 ms |
| 정확성 | 강제 전환 판 (`HYB_FORCE_MS`) 으로 DOS · Win98 · XP (IDE · virtio-blk) · Debian 반가상 장치 · 3D 패스스루 통과 (§6.2 · §7) |

## 1. 목표

게스트 구간마다 더 빠른 엔진으로 돌린다.  HV 는 순수 계산에서 이기고, 장치 접근이 몰리면 exit 비용으로 진다.
JIT 은 장치 접근이 «함수 호출» 이라 그 구간에서 이기고, 순수 계산에서는 진다.  두 엔진의 정확성 실패는
상보적이라 (BACKEND §coverage-gap) 전환은 정확성이 아니라 **성능** 의 문제다.

## 2. 사용자 결정

| 결정 | 내용 |
|---|---|
| D1 — 하위 옵션 (11-21) | **CPU Speed (Real-time / Max / 1/2 … 1/64) 는 JIT 엔진 고유의 하위 옵션**이다.  HYBRID 에는 없다 (HV 와 같이 «n/a»).  Fast Forward 는 엔진과 무관하게 유효하다 (HYBRID 에도). |
| D2 — 시간 모델 (11-21 · §mode-g 11-22) | HYBRID 안의 JIT 구간은 **벽시계 G** — HV 와 같은 시간 원천이라 엔진 전환마다 G 이음매 (PACER §9.2) 가 필요 없다.  G 의 원천은 **지금의 실행 모드** 가 고른다 — 부팅 방식이 아니다 (사용자 «고른 JIT 은 어떻게 부팅했든 같은 JIT 이어야»).  번역 코드는 실행 모드와 상관없이 같은 JIT (부팅 때 CPU Speed 로 정한 페이서 판 — `JIT_PACE` 4·5) 이고, HYBRID 에서는 엔진이 JIT 여도 «JIT 를 떠난» 상태 (§gt-leave — 장부 청구는 굽힌 대로 · 기다리지 않음 · 포트 시간은 C 가) 로 돈다.  실행 모드를 바꾸면 그 자리에서 G 를 넘긴다: → HYBRID 는 장부 → 시계, → JIT_ONLY 는 다음 페이서 자리에서 장부를 다시 켠다 (Fast Forward 배율은 이어진다).  그래서 HYBRID 로 부팅했다가 JIT_ONLY 로 바꿔도 CPU Speed 를 고를 수 있다. |
| D3 — HV 금지 opt-out 없음 (11-22) | HV 에 들어가면 안 되는 게스트 (예: patcher9x 안 건 Win98 — VMM.VXD TLB 버그) 를 막는 머신 단위 opt-out 은 두지 않는다.  Execution Engine 이 이미 머신 단위다 — 그 위험을 아는 사용자는 그 머신을 JIT 으로 둔다 («Hybrid 이되 HV 금지» = JIT).  게스트 OS 를 미리 알거나 감지해 막지 않는다.  ★위험이 실제로 문제 되는 자리는 **기본 엔진** — 머신 클래스별로 따진다 (§4). |
| D4 — 역할 (11-22) | HYBRID 는 «두 엔진 중 최고 속도» 가 아니다.  **HV 가 기본이고, exit 폭풍일 때만 JIT 으로 피하는 최악 헤지**다.  주 대상은 JIT 이 성능을 따라가기 힘든 XP 이후 머신.  예측 정밀도는 100 % 가 필요 없다. |
| D5 — 판단 기준 = 틀릴 때의 대가 (11-22) | HV 가 빠른 구간을 JIT 으로 돌리면 손해는 몇 배 (JIT 은 최소 속도가 보장된다) · exit 폭풍을 HV 로 계속 돌리면 수십~수백 배.  애매하면 JIT.  **폴링도 어지간히 확실하지 않으면 실제 IO 비용으로 친다** (폴링 판별은 판정에 안 쓴다 — 계측 정보로만). |
| k 고정 (12-05 §k5 · 12-06) | k (같은 게스트 계산이 JIT 에서 HV 보다 몇 배 느린가) = **500 %** 고정 (`HYB_K_PCT`).  적응 · 부팅 보정은 안 한다 (§3.2). |
| `HYB_FX_HDL` 기본 1 (12-05) | HV 창의 «JIT 이었다면» 에 처리기 시간을 넣는다 (§3.2). |
| ms 창 판정 (11-30) | §3.1 — 전환이 µs 급이 된 뒤의 절충안. |
| 창 모드는 장면 단위 (12-14) | 정품 커널 (박스 러너) 에서는 JIT → HV 넘김이 PIT 위상을 기다린다 (§kirq-align · DOS 18.2 Hz 면 최대 ~55 ms) — «ms 분해능으로 오가며 이득» 은 불가능하다 (사용자).  기다림을 왕복 비용에 넣어 같은 코드가 양쪽에서 맞는 정책을 고른다 (§rt-align).  창 모드에서 일부 이득 장면 (Win98 데운 창 뜨기) 이 HV 수준이 되는 것은 감수 · ms 전환 이익은 위상을 잇는 번들 커널 (베어메탈) 에서만 노린다. |

## 3. 판정

k 가 짐마다 2.3–20 으로 흔들려 (§3.2) 정밀한 예측 모델은 못 쓴다 — 그래서 D4 · D5 의 «헤지» 꼴이다.

### 3.0 틀 — 100 ms 틱 장부 (§hyb-decide · `HYB_FAST=0` 이면 이것이 판정)

100 ms 틱마다 «이 틱을 다른 엔진으로 돌렸다면» 을 추정해 고리에 넣는다.  HLT 대기는 두 엔진이 같이 치르므로 그대로 둔다
(쉬는 구간은 속도비가 저절로 1 에 가까워진다).
- HV 에서: G = 바쁨 − exit × c_exit · JIT 이었다면 = HLT + k × G + exit × c_jit.
- JIT 에서: n = α × (단일 IO + MMIO + 문자열 IO 페이지) · HV 였다면 = HLT + 바쁨 ÷ k + n × c_exit (폴링도 센다 — D5).
  α 150 % = JIT 계수가 HV 실제 exit 을 0.5–0.9 배로 적게 세는 몫 (인터럽트 창 · 문자열 IO 런 단위 · HV 만의 exit).
- «HV 였다면 exit» 은 HV 가 실제로 트랩하는 접근만 (`kvm_hv_would_trap` · §hyb-hvt 트랩 비트맵) — LFB 등 HV 가 RAM 으로 매핑하는 영역은 안 센다.
- 창 비대칭: HV → JIT 100 ms (`HYB_HV_WIN_MS` — 300 ms 는 Super Tetris 에서 버벅임 · 사용자 11-26) · JIT → HV 500 ms (`HYB_JIT_WIN_MS`).
  JIT → HV 뒤 bounce (`HYB_BOUNCE_MS` 1 s) 안에 다시 JIT 이면 JIT → HV 창 두 배 (최대 `HYB_HOLD_MAX_MS`) · HV 에 10 s 머물면 되돌림.
- `HYB_FAST=1` (기본) 에서도 이 틱은 돈다 — §irq-keepup 판정 · `[hyb-est]` · §cexit-meas 고리가 여기 있다.

### 3.1 ms 창 판정 (§hyb-fast · 기본 · 사용자 2026-11-30)

- **HV → JIT**: HV 가 자기 비용을 직접 잰다 — 따로 타이머를 걸지 않고 원래 나는 exit 자리에서, 지난 판정 뒤 1 ms 가 지났으면 그 창을
  본다 (게스트 계산 = perf 게스트 사이클 · 윈도우 = VP 카운터).  `HLT + 바쁨` ÷ `HLT + 게스트 계산 × k + exit × c_jit` > 2 면 JIT
  (§hyb-rt 를 지나야 — 아래).  exit 이 없으면 판정도 없다 — 그때 HV 는 어차피 JIT 보다 훨씬 빠르다 (사용자).
- **JIT → HV**: «HV 였다면» 추정 (장치 접근 × c_exit) 은 HV 비용을 정확히 못 재지만 (§7 Voodoo3) 극값을 헤지하는 데는 충분하다 (사용자).
  R' = HV 였다면 ÷ 지금.  짧은 창 1 ms: R' ≤ 0.55 (계산 루프 — 1/k = 0.2) 면 바로 HV.  긴 창 8 ms: R' ≥ 10 (극명한 폭풍) 일 때만
  JIT 유지 · 아니면 HV.  극명한 차이가 없는 대부분은 «무조건 HV 로» 와 같다.
- **§hyb-rt (12-07 · 사용자)**: HV → JIT 은 2× 를 넘은 창들의 손해 (지금 − JIT 이었다면) 가 이어서 쌓여 왕복 비용 C_rt × 2 에 닿아야
  넘어간다.  C_rt = →JIT 전환 동작 + JIT 진입의 더티 준비·알림 + →HV 전환 동작 — 늘 잰다 (1/8 이동 평균).  왕복이 싼 호스트 (리눅스
  C_rt 40–190 µs) 는 첫 창에서 넘어가고, 비싼 호스트 (윈도우 ~0.8 ms) 는 손해의 세기에 따라 늦게.  `[hyb-rt]` 줄 · `HYB_RT=0` = 끔.
- **폴링을 빼지 않는다** (D5) — 창이 프레임보다 짧아진 이상 폴링 때 JIT 으로 도는 것이 오히려 안전하다 (사용자).
- §irq-keepup 보류 중이면 JIT 에서 HV 로 안 간다 (§3.2).
- 노브 (값은 시작점): `HYB_FAST_HV_US` 1000 · `HYB_FAST_SHORT_US` 1000 · `HYB_FAST_LONG_US` 8000 · `HYB_FAST_CALM_X100` 55 ·
  `HYB_FAST_STORM_X100` 1000 · `HYB_FAST_UP_X100` 200 · `HYB_FAST_MINBUSY_US` 100 · `HYB_RT_M_X100` 200.  `[hyb-fast]` 줄.
- ★§fx-lazy (12-13) — JIT→HV 판정 타이머 (`fx_jit_tick` · 1 ms · BSP) 는 HV 위에선 «lazy» (vCPU 를 깨우지 않고 어차피 나오는 지점에서
  돈다) · JIT 로 가는 순간 급함으로.  예전엔 HV 위에서도 매 ms 신호로 KVM_RUN 을 끊었다 (콜백은 곧장 돌아옴) — Win98 HYBRID 가 HV 로
  머문 동안 signal exit 초당 ~1 000 · Quake 2 soft 타임데모 396–398 ↔ HV_ONLY 423 fps → 고친 뒤 420–423 (`bench-results/20261213-fxlazy`).
  XP 는 47.2–47.4 → 47.4–48.1 ↔ HV 48.5–48.6 (RTC 1 kHz 로 어차피 exit 가 많아 몫이 작다).  `HYB_FX_LAZY=0` = 예전 길.
- ★§fx-futile (12-13) — 헛걸음 되물림 (손익 판정).  빠른 판정이 보낸 JIT 머무름의 이득 Σ(HV 였다면 − 지금) 이 C_rt 에 못 미치면 헛걸음 →
  다음 HV→JIT 의 §hyb-rt 문턱 ×2 (`HYB_FX_FUTILE_CAP` 16 까지) · 이득 낸 왕복이나 헛걸음 없는 1 s (`HYB_FX_FUTILE_DECAY_MS`) 면 ×1.
  머문 시간은 안 본다 — ms 단위로 exit 구간 · 계산 구간을 오가는 게스트에 맞춰 오가는 판도 머무름은 짧지만 그 JIT 창들엔 장치 접근이
  몰려 이득이 양수다.  헛걸음의 꼴: HV 의 짧은 묶음 (IDE PIO 섹터 · 커널 PIT 폴링 지연 루프) 이 1 ms 창에 잡혀 넘어갔는데 JIT 에 닿을
  무렵 묶음은 끝나 있다 (JIT 창 «dev 0–15 · 지금 975 · HV 였다면 195»).  잰 것 (`bench-results/20261213-futile2-np` · `-futile-doom2b`):
  Win98 메모장 ×40 왕복 ~300 중 헛걸음 101–107 · 전환 330 → 282–311 · 중앙값 차이는 판 흔들림 안 (줄어든 왕복 ~30 × ~100 µs ≈ 열기당
  0.08 ms — 이 판으로는 못 보는 크기) · Doom2 demo3 (JIT 이 크게 이기는 짐) 왕복 76–81 중 헛걸음 3–8 · 305.6–306.8 ↔ 예전 305.0–308.0 fps
  (회귀 없음).  `HYB_FX_FUTILE=0` = 예전 길.
- ★§fx-futile-hv (12-30 · 사용자) — 거울 쪽.  긴 창 (8 ms · R' < 10) 이 떠본 HV 가 8 ms 안에 손해로 되돌아오면 헛걸음 → 다음 떠보기까지 JIT 에
  머물 최소 시간을 8 → 16 → 32 → 64 ms (`HYB_FX_FUTILE_HV_CAP` 8) · 이득을 낸 떠보기나 헛걸음 없는 1 초면 처음으로 · 계산 루프 (1 ms 창) 는
  안 기다린다.  **문턱 10 을 낮추지 않은 까닭 (사용자)**: JIT 의 «HV 였다면» 은 추정이라 빗나가면 JIT 에 갇힌다 — HV 가 직접 잰 손익으로만
  늦추고, 늦춰도 64 ms 마다 다시 잰다.  `HYB_FX_FUTILE_HV=0` = 예전.
  실측 (bench-results/20261230-hf): 묶은 Voodoo 쓰기의 Quake 2 · 두 판 동시 140 → 163 장 (JIT_ONLY 170) · 전환 초당 ~155 → ~30.
  혼자 돌린 Trio64 · Cirrus DOS (Heretic · Quake 둘 · Doom2) · Win98 Quake 2 soft · XP 복사 · 7-Zip 은 예전과 같다.  ★머문 시간을 안 보고 다 세면
  XP 의 짧은 복사가 190 → 237–251 ms.
- ★§fx-futile-calc (12-30 · 사용자) — «계산 루프» (1 ms 창) 로 간 HV 가 잇달아 헛걸음 (HV 가 잰 이득 < C_rt) 이면, 끊기지 않고 이어진 계산 창들의
  이득이 C_rt × m × 배수만큼 쌓여야 간다.  4 번까지는 봐주고 (`_FREE`) 그 뒤 배수 1 · 2 · … 16 (`_CAP`) · 이득 낸 왕복이면 0 · 헛걸음 없는 1 초마다 반.
  평소 (배수 0) 는 창 하나에 간다 — 잦은 왕복이 이득인 장면을 늦추지 않으려고.  `HYB_FX_FUTILE_CALC=0` = 예전.
  까닭 (왕복별 손익 · 윈도우 10 · Ryzen 3 2200G): BM98 (XP) = 헛걸음 100 % · HV 에 31 ms 씩 · 번마다 −18 ms — JIT 이 1 ms 에 떠나 JIT 왕복이 헛걸음이
  되고 §fx-futile 이 HV→JIT 문턱을 ×16 으로 올려 HV 에 갇혔다.  도스 Heretic = 초당 62 왕복 · 헛걸음 25 % · 잇단 것 최대 4 · 합은 큰 이득.
  `HYB_RT_NETJ` 는 0.1 초 순합이라 화면 쓰기 창이 계산 창을 지워 Heretic 을 JIT 에 가둔다 (왕복 초당 1–6).
  결과 (끔 → 켬): BM98 19–20 → 28–30 fps · 도스 (Trio64 · Cirrus) Heretic · Quake · PCPBench · Doom2 같음 · Test Drive 6 = JIT_ONLY 와 같음 (28–30).
  리눅스 박스 (Ryzen 7 7745): 도스 전부 99–101 % · XP 시나리오 같음 (한 판씩) · Win98 네 판씩 = 창 · 풀기는 흔들림 안, zip 만 2 215 → 2 401 ms 로 갈렸으나
  그 구간에 배수가 한 번도 안 섰다 (켜진 2 분 동안 0–3 줄) → 이 규칙 탓이 아님 · 원인 미상.
- ★§cexit-win (12-30 · `HYB_CEXIT_WIN` · 윈도우 기본 켬 · 리눅스 기본 끔 — 안 잼) — c_exit 배움은 엔진이 안 바뀐 100 ms 틱에서만 돌아, ms 단위로 오가는 장면은 옛 장면의
  값에 굳는다.  Win98 Test Drive 6 주행 (저쪽 PC · 윈도우 · 출발선에 멈춘 차 · 새 그림 = 경주 시계 자리): 메뉴에서 배운 7.8 µs ↔ 실제 49–64 µs (꼭짓점을 `fstp` 로 써서
  §simd-mmio 길 — 하이퍼바이저 호출 하나 6–7 µs × 여러 번) → JIT 이 1 ms 만에 «계산 루프» 로 HV 에 되돌림 → §fx-futile ×16 → HV 95 %.  이제 섞인 틱엔 HV 의 ms 창으로 배운다.
  새 그림 초당: Hybrid 0.8–1.3 → 16.0–17.0 · JIT_ONLY 24.8.  남은 차이 = 한 장에 세 번쯤의 왕복 (초당 43–50 · 그 절반쯤이 헛걸음) — 안 고침.
  같은 꼴 하나 더 (12-30 · 같은 PC · 윈도우 · XP 머신 · BM98 같은 곡 · 게임이 보이는 FPS): Hybrid 20 · JIT_ONLY 26 · 베어메탈 Hybrid 30.  HV 97 % · Banshee 상태
  읽기 (e6000000) 초당 ~7 만 × 11 µs · JIT 은 1 ms 만에 «계산 루프» 로 돌아옴 (왕복 30 번 모두 헛걸음 · 문턱 ×16).
  안 통한 것: x87 명령에 XMM 안 옮기기 · 네이티브 스텁 기억 (16.5 장 · c_exit 그대로).
- ★§simd-cost (12-31) — 게스트 시간을 못 재는 호스트 (perf 권한 없음 — Ubuntu 기본값) 는 «바쁨 − exit × c_exit» 로 추정한다.  게스트가 x87/MMX/SSE 로 장치에 쓰면
  KVM 이 못 해 우리가 대신하고 (`kvm_simd_mmio` · FPU 상태를 통째로 옮김) exit 하나가 ~12 µs — 보통 값 6.6 µs 와의 차가 «게스트 계산» 으로 보였다.  이제 그 시간을
  직접 재서 뺀다.  Win98 Test Drive 6 주행 (리눅스 박스 · Ryzen 7 7745 · Voodoo2 · 초당 화면 넘김): Hybrid 1–2 (HV 100 % · R 0.82) → 55–61 · JIT_ONLY 60.
- ★로고 깜빡임 (같은 게임 · 베어메탈 Ryzen 3 2200G · 12-31) 은 판정 탓이 아니었다 — 로고 내내 JIT 이었다.  한 장 = LFB dword 쓰기 153 600 번을 33 ms 안에 못 쓰면 게임이
  그림 없이 버퍼만 넘긴다 (초당 15 장 · 4 귀선 주기).  쓰기 하나의 값을 줄여 풀었다: §fifo-batch · §x87-dev-once (DESIGN-DEVICE-OPTIONS §qword-bytes 아래).
- ★§rt-align (12-14) — 정품 커널 + 커널 PIT 이면 KVM_SET_PIT2 가 카운터 0 주기를 «지금» 부터 다시 세므로, JIT → HV 넘김은 우리 PIT 의
  주기 머리까지 미뤄진다 (§kirq-align).  미뤄진 동안 JIT 에 머물며 잃은 몫 = 기다림 × (1 − HV 였다면 ÷ 지금) (그 →HV 를 낸 JIT 창의 값 ·
  없으면 k) 을 C_rt 에 더한다 → HV → JIT 문턱 (m × C_rt) 이 기다림만큼 높아진다.  번들 커널은 위상을 이어 기다림 0 → 더할 것도 0 —
  같은 코드가 양쪽 정책을 낸다.  잰 것 (`bench-results/20261214-hyb-quake` · 같은 바이너리 `HYB_RT_ALIGN=0` 대조): DOS Trio64 Quake demo1
  888–929 ↔ 596–641 fps (HV_ONLY 1 006) · Chris 10 972 ↔ 7 671 · Win98 시나리오 97.7 ↔ 107.3 s · 7-Zip 풀기 603 ↔ 10 431 ms ·
  대가 = Win98 데운 창 뜨기가 HV 수준 (그림판 81 → 117 ms).  Win98 계측: 미뤄진 →HV 60 번 · 기다림 평균 4.4 ms · 배운 C_rt 1.8–4.9 ms.
  `[hyb-rt] §rt-align` 줄 · `HYB_RT_ALIGN=0` = 예전 길.
- ★§rt-net · §rt-span (12-15 · 사용자: «전환 비용은 잦은 왕복을 막아야지 JIT 이 안정적으로 빠른 곳에서 JIT 으로 가는 걸 방해해선 안 된다» ·
  «무한히 누적되면 안 된다 — 0.1 초면 장면이 바뀐다») — HV→JIT 의 손해는 «2× 창이 끊김 없이 이어지는 동안» 이 아니라 최근 `HYB_RT_SPAN_MS`
  (100) 안의 바쁜 창마다 (지금 − JIT 이었다면) 의 부호째 합이다.  §rt-align 으로 C_rt 가 8.5 ms 로 부풀자 Cirrus DOS 가 2× 창 사이의 덜 진 창에
  매번 0 으로 돌아가 HV 에 갇혔었다 (PC Player 91 · Heretic 184 fps).  고친 뒤 (`bench-results/20261214-rtspan` · `20261215-rt1`): Cirrus
  PC Player 786 · Heretic 793 · Trio64 Heretic 2 595–2 909 · Quake 948–959 · Win98 시나리오 97.1 s (HV 97.9) · 7-Zip 풀기 4 판 592–598 ms.
  JIT→HV 에 같은 문턱 (`HYB_RT_NETJ=1`) 은 기본 끔 (BM98 은 §fx-futile-calc 가 맡음) — Cirrus Quake 225 · 3DBench 866 이지만 Trio64 Heretic 1 920 (사용자 12-15 ①).
  12-30 윈도우 10 (Ryzen 3 2200G · 박스 · 끔 → 켬): BM98 (XP) 19–20 → 25–30 fps (왕복 0) · Heretic Trio64 34 → 51 · Cirrus 33 → 52 realtics
  (−33 %) · Quake demo1 Cirrus 1 010 → 930 · Trio64 1 021 → 1 056 · PCPBench · Doom2 같음 → 윈도우에서도 기본 끔.
  Test Drive 6 주행은 켜도 16–17.5 fps (JIT 100 % 인데) ↔ JIT_ONLY 27 — 왕복 탓이 아니다: 같은 JIT 인데 Voodoo 읽기가 HYBRID 초당
  850 만–1 740 만 번 ↔ JIT_ONLY 0–110 만 번 (계측을 켜도 27 이라 계측 비용도 아님).  원인 = 소리의 1 ms 타이머가 호스트 코어를 헛돌림 — 고침 (DESIGN-WINDOWS-PORT §win-spin-late).
  `HYB_RT_NET=0` = 예전 길.
- **§rt-either · §fx-openj · §fx-eager (12-17 사용자 결정: 번들 커널에서만 기본 켬 · 정품 커널은 예전 값 — §fx-osa)** — 베어메탈 (번들 커널 · Ryzen 7 PRO 7745) 에서 12-14/15 규칙 넷을
  하나씩 꺼 보니 Win98 창 열기를 늦추는 것은 §rt-net 하나였다 (그림판 58 → 41 ms · 워드패드 73 → 41 · 도움말 136 → 102).  Cirrus Quake 는 넷과
  무관하게 HYBRID 213–266 fps (JIT_ONLY 392): JIT 으로 넘어온 직후 1 ms 를 안 재 이득이 안 보였고 §fx-futile 이 헛걸음으로 셌다 (191 번 중 184).
  - `HYB_RT_NET=2` — 0.1 s 합 또는 끊김 없이 이어진 폭풍의 손해, 둘 중 큰 쪽이 문턱을 넘으면 JIT 으로.
  - `HYB_FX_OPENJ=1` — JIT 으로 넘어오는 순간 창을 연다.
  - `HYB_FX_EAGER_US=150` · `HYB_FX_EAGER_GAIN=8` — 왕복이 잇달아 왕복 비용의 8 배 넘게 벌 때만 HV 창을 1 ms → 150 µs.  문턱 없이 (1) 는 Trio64 Quake −6 %.
  - 넷 다 켠 판 ↔ 기본값: Cirrus Quake 236 → 388 · demo2 271 → 386 · Win98 창 위와 같음 · Trio64 Quake 1359 → 1322 (−3 %) · demo2 1292 → 1270 (−2 %).
    노브 없이 기본값으로 켠 판 = 384 · 385 (로그 `§fx-osa … 번들 커널 기본`).
    Win98v · XP · 나머지 DOS 앱은 흔들림 안.  Win95 는 8 배 문턱 전의 후보로만 쟀다 (흔들림 안).
  - **정품 커널 (박스 러너) 에서는 아직 안 쟀다** — §rt-net 은 거기서 얻은 이득이 크다 (PC Player 91 → 786).  원자료 bench-results/20261217-bmpolicy.
- ★§rt-align-meas (12-15) — 미뤄진 →HV 동안 게스트는 JIT 으로 계속 돈다.  그 손해를 →HV 를 정한 창의 비율로 늘려 세면, 그사이 게스트가 JIT 이
  이기는 단계로 넘어간 경우를 손해로 친다 (Cirrus Quake: 계산 단계 창이 →HV 를 정함 → 미뤄진 10–30 ms 동안 VRAM 쓰기 단계로 → C_rt 11–18 ms ·
  HV 에 남음).  이제 미뤄진 동안의 1 ms 창마다 (지금 − HV 였다면) 을 부호째 더한 합 (0 아래는 0) 을 쓰고, 창으로 못 덮은 끝자락만 마지막 창의
  비율로.  같은 바이너리 대조 (`bench-results/20261215-almeas`): Cirrus Quake 207 ↔ 68 · 3DBench 704 ↔ 529 · Heretic 923 ↔ 667 · Trio64 그대로
  (Quake 961 · Heretic 2 909) · Win98 시나리오 97.3 s.  `[hyb-rt] §rt-align-meas` 줄 · `HYB_RT_ALIGN_MEAS=0` = 예전 길.
- ★§hyb-kpio (12-15) — 커널 8254 · 8259 판의 HV 에선 그 포트 (40–43h · 20/21/A0/A1/4D0/4D1h) 가 커널 안에서 끝난다 → JIT 쪽 «HV 였다면» 을
  사용자 공간 exit 대신 커널 처리로.  Trio64 Quake 91 % 는 이것으로 안 풀림 (판 흔들림 안 · `bench-results/20261215-triq`).  `HYB_KPIO=0` = 예전.
- ★§hyb-outs (12-15) — KVM 은 `rep ins` 는 한 exit 에 한 페이지까지 묶지만 `rep outs` 는 원소마다 exit 한다.  미터가 둘 다 4 KB 에 exit 하나로
  세서 IDE PIO 쓰기 (WRITE SECTORS) 구간의 HV 비용을 2048 배 작게 봤다 → «계산 루프» 로 HV 에 보냄 → 1F0h exit 초당 8 만.  Win98 7-Zip 풀기의
  느린 무리 (풀기 안에서 디스크 쓰기가 나가는 판) 가 HYBRID 만 7–8 s (HV 2.0 · JIT 2.7).  이제 OUTS 원소를 단일 IO 로 (coalesced · 커널 포트는
  커널 처리) — 되풀이 판 느린 무리 1.5–1.7 s (`bench-results/20261215-unzip`) · DOS 두 카드 A/B 흔들림 안 (`20261215-outs/ab.log`).  `HYB_OUTS=0` = 예전.
- Cirrus 의 HV 가 느린 정체 (HV_ONLY Quake 61 fps): vCPU 사이클의 95 % 가 커널의 VRAM MMIO 명령 에뮬레이션 (x86_emulate_insn) — exit 수는
  초당 ~1.9 만으로 적고 exit 하나가 길다 (`bench-results/20261215-cirhv`).
- 까닭이 된 관찰: 2–16 ms 마다 강제로 섞은 판이 순수 HV 보다 덜 바빴다 (XP 그림판 열기 HV 3.7 s · JIT 2.7 · 섞음 1.6–1.9) — 한 작업 안에
  HV 가 느린 단계와 JIT 이 느린 단계가 같이 있다.

### 3.2 비용 항

- **k = 5 (§k5)** — 실측은 장면마다 6~20 (Quake 9.5 · Heretic 6.1 · Debian 8–11 · BTB·캐시가 넘치는 장면 20+) · 근사 10 에 «비슷하면
  JIT 이 더 안정적» 을 더해 5.  예전 2.3 (Win98 부팅의 관측 하한) 은 HV 의 JIT 비용 추정을 반 아래로 깎아 HV → JIT 을 쉽게 만들었다.
  장면별 실측 k (JIT `JIT_ICNT` · HV perf 게스트 명령) 는 안 한다: HV 의 게스트 모드 시간이 exit 뒤처리로 부풀어 비율이 계산 몫의 비가
  아니고, 부팅 보정은 호스트 CPU 차만 잡고 장면 차는 못 잡는다.  ★JIT → HV 문턱은 k 보다 작아야 한다 (장치 0 이어도 R ≤ k).
- **HV 의 게스트 계산 = perf** — 바쁜 시간 × (perf 게스트 모드 사이클 ÷ 전체) (윈도우 = VP 카운터).  못 여는 판 (`perf_event_paranoid` > 1)
  만 고정 c_exit 로 추정 — 그때도 링에 쌓인 쓰기 (coalesced × `HYB_CCOAL_NS`) 와 비우기 시간을 뺀다 (§noperf-coal · 12-17: 빼지 않아 Doom2 가
  HV 에 남아 310 → 10 fps · ★Ubuntu 기본값이 4 라 보통 사용자의 박스 실행이 이 길이다 · 어플라이언스는 root 라 perf 를 연다).  (고정 추정이던 때 소닉 화면 보호기 폭풍 — exit ~24 µs — 에서 JIT 전환이 4 s 늦었다 · perf 로 ~0.2 s.)
- **§fx-kx** — perf 게스트 몫에는 «exit 마다 붙는 게스트 모드 몫» (VM 진입·탈출 전이 · 그 뒤 캐시·TLB) 이 들어 있다 (Doom2 녹아내림 폭풍:
  g ≈ 220 ns × 커널 exit).  그것은 JIT 에서 실행되지 않는 부분 (사용자) → g 에서 커널 exit × c 를 빼고 k 를 곱한다.  c = exit 이 몰린
  창 (1 ms 에 200 ↑) 의 g / exit 최근 32 개 최솟값 (틀려도 덜 뺄 뿐) · 8 개 전에는 안 뺌 · 상한 1 µs.
- **`HYB_FX_HDL`** (기본 1) — HV 창의 «JIT 이었다면» 에 처리기 시간을 넣고 게스트 계산 ≤ KVM_RUN 으로 자른다 (처리기가 잠든 시간을
  perf 가 못 봐 몫이 부풀던 Q2 Glide PT 핑퐁).  `=2`: KVM_RUN 밖 시간 전부를 공통으로 (`HYB_FX_OUT_NS` 5 µs 는 HV 몫) · `=0` 예전.
  `HYB_FX_LOG=<n>` = HV→JIT 판정 창 n 개를 찍는다.
- **c_exit 실측 (§cexit-meas)** — HV 틱마다 (바쁨 − 게스트 시간 − 장치 처리 − coalesced × `HYB_CCOAL_NS`) 를 exit 수와 함께 2 s 고리에
  넣어 합 ÷ 합 (사용자 11-27: «상수로? 부팅 때 재 보는 계획 아니었나» — WHPX 의 PIO exit 는 리눅스 15 µs 의 2–3 배).  Hybrid 부팅은 HV 로
  시작해 BIOS·POST 가 첫 보정.  시작 · 전환 직후 틱은 빼고 5 틱 · exit 2000 개 전엔 상수 (`HYB_CEXIT_US` 15) — 스냅샷 직후 300 µs 가
  JIT 에 스스로를 가뒀었다.  **§cexit-kern**: KVM 통계 exit 이 우리 exit 의 1.5 배 + 500 을 넘는 틱은 안 잰다 (커널 안에서 끝나는
  NPT 폴트 시간을 사용자 공간 exit 로 나눠 160 µs 가 나왔다).  `HYB_CEXIT_MEAS=0` = 끔.
- **coalesced 쓰기** — 사용자 공간 exit 은 아니지만 커널 에뮬 몫 (`HYB_CCOAL_NS` 1100 · Doom2 실측).  JIT 쪽 계측의 coalesced 페이지
  표는 장치가 건 구역까지 안다 (§hvc-zone).
- **§time-fidelity** — 틱마다 «이 엔진에서 끝내 잃은 IRQ0 몫 f» 를 실측해 지금 엔진의 비용을 (HLT + 바쁨) ÷ (1 − f) 로 센다 (엣지 20 개
  미만 · 스틴트 첫 틱 제외 · f ≤ 90 %).  상수 없이 그 기계에서 잰다 (사용자 11-27: «우리 실험 기기는 대표성이 없다»).
- **§irq-keepup** — HV 에서 최근 3 틱 IRQ0 엣지 (≥ 60) 의 25 % 이상이 앞 것이 걸린 채 오면 (엔진이 게스트 타이머를 못 따라감) JIT 으로
  가고 그 빈도를 기억 · JIT 에서는 게스트 IRQ0 빈도가 그 3/4 이상인 동안 돌아가지 않는다 (`HYB_HOLD_MAX_MS` 뒤 잊음).  시간으로 진행하는
  장면 (게스트가 타이머 IRQ 로 표본을 씀 — Super Tetris 효과음) 은 계산량 판정이 못 본다.  **§keepup-dev**: vCPU 가 장치 처리기 안 (HLT
  기다림 제외) 일 때 온 엣지는 안 센다 — 같은 처리기는 JIT 에서도 vCPU 를 잡는다 (Q2 Glide PT 호스트 호출 ~2.4 ms 가 HV_ONLY 에서
  keepup 961 번을 세웠다).
- **§kpit-floor** (2027-01-01) — 8254 가 KVM 커널 것인 동안엔 우리 IRQ0 계수가 서 있어 §irq-keepup 이 0 만 봤다.  그때는 «HV 시간 ÷ 게스트가 건
  주기» 를 기대 엣지로, KVM 통계 `irq_injections` 를 배달로 삼아 같은 규칙에 넣는다 (그 통계는 다른 벡터 · 다시 넣기도 세므로 «따라간다» 쪽으로만 틀린다).
  KVM 의 주기 하한이 게스트의 주기를 자르면 추정이 아니라 사실이므로 3 틱을 안 기다리고 한 틱에 JIT 으로 간다.

## 4. 머신 클래스별 기본 엔진 (사용자 2026-12-06)

Execution Engine (auto) 를 머신이 푼다 (`machine_def.engine_auto_hybrid` · `setup_cfg_engine`): **Pentium 4 (i845) = Hybrid** ·
Pentium II = JIT (CPU Speed (auto) Max) · 486 = JIT (CPU Speed (auto) Real-time — `speed_auto_realtime`).  Setup 표시 «(auto (Hybrid))» ·
Hybrid 일 때 CPU Speed 행은 숨김 (D1).  (auto) 는 «실제로 돌 엔진» 이다: 게스트용 하이퍼바이저가 없으면 (§soft — 윈도우 하이퍼바이저
플랫폼 꺼짐 · KVM 없음 · `OSA_NO_HV=1`) P4 도 «(auto (JIT))» + CPU Speed 행 (`host_hv_present` — 판 안에선 vmm_main 이 얻은 답 ·
VM 없는 Manager/Setup 은 /dev/kvm · WHPX 탐지).

## 5. 계측 (§hyb-meter)

두 엔진이 같은 장부를 적는다.  노브 `HYB_METER=<ms>` → 그 간격마다 `[hyb-meter]` 한 줄 (`src/tools/hyb_meter.c`).
(코드 주석의 옛 절 번호: §5.7 → §3.2 k · c_exit · §5.17 → §7 Voodoo3 · §5.18 → §6.1 전환 비용 · §5.20 → §6.2 §tsc-mono · §5.22 → §6.2 §leaf-msr · §nogap-leaf ·
§5.25 → §7 §vio-bulk · §3.2 `HYB_FX_HDL`.)

| 항목 | 자리 |
|---|---|
| 장치 접근 (단일 IO · 문자열 IO 원소 · MMIO 읽기/쓰기) · 폴링 · 폴링 상위 주소 | `ioport_dispatch` · `mmio.c` 의 `region_read/region_write` (두 엔진 공통 입구) |
| HV exit 사유별 · exit 핸들러 시간 | `vcpu_handle_exit` 끝 |
| KVM_RUN 안 시간 · KVM 이 센 exit 전부 (`kx=`) · `pf=` | `kvm_vmrun` 의 ioctl · §kexit-stat |
| HLT 대기 | HV 파크 (`vcpu_run`) · JIT 파크 (`run.c`) |
| 게스트 모드 점유율 | perf `exclude_host` 사이클 / 전체 사이클 — `perf_event_paranoid ≤ 1` 일 때만.  ★JIT 판에서는 «링 0 런타임 VM 안의 시간» 이다 (JIT 도 KVM 게스트 모드에서 돈다) |

- ★**계수기는 HYBRID (와 계측 판) 에만 비용을 낸다 — 일반 JIT 판의 뜨거운 길에는 명령이 하나도 늘지 않는다** (사용자 11-21).
  - 장치 입구는 기존 dev-stat 문을 한 바이트 `g_dev_tap` (`DEV_TAP_STAT | DEV_TAP_HYB`) 으로 합쳐 그 느린 갈래 안에서 센다.
  - 문자열 IO 원소 표시는 원소 구조체의 상수 `is_rep = TRUE` (읽는 곳은 계측뿐) — 원소마다 저장 없음.
  - JIT 이 발행하는 코드에 계수기를 넣을 때는 **번역 시점에** HYBRID/계측 판만 그 꼴을 굽는다 — 런타임 검사로 가르지 않는다.
    JIT 장치 직행 썽크 (`jit_emit_dev_thunk` — 영역 입구를 안 지난다) 는 계측 판에서만 콜백 갈래에 «gpa → 트랩 비트맵 → inc» 다섯 명령
    (§hyb-hvt · 비트맵은 읽기 · 쓰기 각 128 KB · 백엔드가 매핑을 바꾸는 자리에서 고친다).  §vram-direct 갈래 (LFB) 는 안 센다 (HV 에서
    RAM 매핑).  벌크 쓰기 런은 원소 수로 센다.  `hyb_meter_init` 은 `jit_ensure` 맨 앞 (썽크를 굽기 전).  직행을 끄면 JIT 이 2.3 배 느려진다.
  - HV exit · KVM_RUN · HLT 자리는 전역 하나 읽고 분기 하나.
  - 계측 판 자체의 비용: Doom2 timedemo 498 → 501 realtics.
- 도구:
  - `[hyb-rec]` (§hyb-rec) — 계측이 도는 판은 늘 최근 100 틱 (10 s) 을 고리에 둔다 (엔진 · 바쁨 · HLT · exit 처리 · HV 게스트 시간 ·
    exit 사유별 · 장치 접근 io1 ios mmr mmw mmb ram poll · 창 R · 판정 · c_exit · 상위 장치 자리 둘).  창 닫기 · 전원 끔 · Manager 로
    돌아가기에서 로그에 쓴다 (`hyb_rec_dump`).
  - **§hist** (2027-01-02 사용자: «로그로는 안 내보내더라도 기록은 계속») — 적용된 엔진 전환을 늘 4096 번까지 메모리에 (엔진 모드와 무관 ·
    비용 = 전환마다 한 칸).  판정 자리는 수치만 남기고 (`hs_note`) 적는 자리는 하나 (`hyb_meter_engine_changed`).  읽기 = 콘솔 `hist` ·
    `hist save` · 수동 캡처의 `FZnn_HIST.TXT` · 판이 끝날 때 로그의 `[hist]` 줄 (마지막 64 번 · 죽은 판은 256 번).  게스트가 재부팅하면
    프로그램이 새로 뜨므로 기록도 새로 시작한다 (앞 판의 꼬리는 로그에).
  - `[hyb-est]` — 10 초마다 지금 엔진 시간 · 다른 엔진 추정 (HLT + 계산 + 장치).
  - `HYB_FORCE_MS` / `HYB_FORCE_US=<n>` (§hyb-swcost) — 판정 끄고 n 마다 강제 전환 (제 타이머 · 전환 비용 · 정확성 판).  `[hyb-sw]` 줄에
    전환 동작 단계별 시간.  ★`1e8` 은 1 로 읽힌다 (1 ms 강제 전환).  HV 가 HLT 로 쉬는 동안은 루프 머리까지 밀려 실제 횟수는 간격보다 적다.
  - `HYB_WATCH=<물리 주소>` · `HYB_PEEK=<물리 주소 | ivN>[:<바이트>]` (3 초에 한 번 게스트 바이트 · ivN = IVT[N] 처리기) ·
    `[IRQ0-DLV]` (잡힌 IRQ0 위로 잃은 엣지 내역 · 엣지 간격) · `WHPX_STAT=1` (kick 시점 CS:IP 상위 6 칸과 코드 바이트) ·
    `HYB_TLB_FULL=1` (전환 때 TLB 통째).

## 6. 전환

### 6.1 동작과 비용

- 요청 = `vcpu_cpu_request` → vCPU 루프 머리에서 바꾼다 (§engine-live).  JIT → HV 는 레지스터를 넘기고 끝.
- **§hyb-dirty** — HYBRID 는 KVM 더티 로그를 켠다 (`HYB_DIRTY=0` 끔 = 대조축).  HV 구간 뒤 JIT 진입은 «모든 블록 무효» 대신 HV 가 쓴 페이지만
  `jit_note_backing_change` (SMC 가드 · §ptw · §pte-watch 가 C 쓰기와 같은 규칙 — 바이트가 같은 블록은 산다).  전환은 소프트 TLB 만 비운다.
  슬롯을 지우기 직전 더티 비트를 거둔다 · 슬롯의 호스트 주소로 실제 게스트 페이지를 되짚는다 (§a20-hma 의 HMA 겹침) · 알림은
  §smc-blkcap 의 «뜨거운 페이지» 로 안 찍는다.  RAM 바깥 백킹 페이지 (섀도 DRAM 등) 의 HV 쓰기도 거둔다 (§dl-backing).
  (통째 비우던 때 HV → JIT 은 11–38 ms 였다.)
- `JIT_ONLY` 도 더티 로그 (사용자 11-22): jit-gap 리프 뒤 그 명령이 쓴 페이지만 알린다.  시험 도구 판 (TEST_ENGINE · markverify ·
  JIT_BUDGET · JIT_RECORD/REPLAY · perm-HV) 은 예전 그대로 · `JIT_DIRTY=0` 끔.
- 전환 한 번 (리눅스 KVM · Ryzen 3 2200G · 평균): **HV → JIT 60–100 µs** (대부분 소프트 TLB + 창 PT 비우기 `tlb_flush_all` · SMM 검사 ·
  SMBASE 각 수 µs) + 첫 JIT 진입 **더티 알림 130–290 µs** (페이지 수보다 고정 비용 — 슬롯마다 KVM_GET_DIRTY_LOG 가 링 0 VM 에서 넘기는
  시스템콜) · **JIT → HV 5–7 µs** (그중 SMBASE MSR 쓰기 4 µs).  프레임 간격 왕복 (초당 60–120) 이면 직접 비용 ≈ 1–4 %.  윈도우는 더티
  조회가 거의 전부 (~0.85 ms · §dl-split).
- **§hyb-live** — Hybrid 라이브 켜기 · 끄기 (Setup · 성능 메뉴 · 핫키 · 콘솔 `engine hybrid`).  사용자 (11-22): 사용자 조작에 의한 엔진
  변경은 드물어 캐시를 다 날리거나 방출기를 다시 굽는 비용을 내도 된다 — 문제는 잦은 «자동» 전환의 비용이다.
  - 켜기: 계측 시작 → 장치 썽크를 계수 판으로 «같은 자리» 에 다시 굽기 → 더티 로그 켜기 → JIT 블록 · 소프트 TLB · 디코드 캐시 통째
    비우기 (켜기 전 HV 가 쓴 페이지는 기록이 없다) → 판정 켬.  14–32 ms.
  - 끄기: 판정 끔 → (Hybrid 부팅 · `HYB_METER` 판이 아니면) 썽크를 계수 없는 판으로 · 장치 입구 문 닫기 — 일반 판 비용 0.
  - 같은 자리에 다시 굽는 까닭: 썽크 주소는 스텁 · proc · 번역된 블록에 박혀 있다 — 자리는 처음 구울 때 잰
    두 꼴 (계수 켬 · 끔) 중 긴 쪽 (12-08).  예전 고정 여유 64 B 는 모자라 첫 전환에서 strict 로 얼었다 (18 개 모두 104–160 B 더 길다).  리눅스 확인
    (12-19 · 7745): DOOM2 시연 중 성능 메뉴로 JIT → Hybrid → JIT 세 번 — trio64 · cirrus 정상 · 예전 크기로 되돌린 빌드는 둘 다 첫 전환에서 얼림.

### 6.2 정확성 계약 — 전환 자리에서 지켜야 하는 것

모두 HYBRID (특히 강제 전환) 에서만 드러난 결함을 고치며 생긴 규칙이다.

- **§switch-complete** — KVM 은 IN · MMIO 읽기 · RDMSR 을 명령 중간에 내보낸다 (RAX 적재 · RIP 전진은 다음 KVM_RUN 머리).  HV → JIT 직전에
  밀린 완료를 «명령이 은퇴할 때까지» 돌린다 (§leaf-complete 와 같다).  안 하면 JIT 이 IN 을 다시 돌고 다음 HV 진입에서 커널이 옛 완료로
  레지스터를 덮는다 (XP 부팅 리셋 · SeaBIOS 멈춤).
- **§leaf-msr** — §leaf-complete 루프에 VM_EXIT_MSR 도 (실 Award POST 의 L2 캐시 루틴 `rdmsr` 완료가 JIT 뒤 리프에 적용돼 `popad; ret` 가
  엉뚱한 곳으로).
- **§nogap-leaf** — 틈이 아닌 창 (`jit_exit_nogap` — 외부 요청으로 끝난 JIT 창) 뒤에는 KVM 에서도 리프 없이 루프 머리로.  (`loop` 는 DR 로
  못 묶여 KVM 이 남은 반복을 IRQ 주입 없이 다 돌았다 — 실 Award 타이머 시험 실패.)
- **§loop-self-shadow** — 그림자 명령인 LOOP-self 스핀의 출구는 `int_shadow = 0` 을 쓴다 (`sti; loop $` 에서 그림자가 남아 IRQ 배달이 ≥ 1 ms
  늦었다 · 고친 뒤 PIT 발화 3–6 µs 뒤 배달).
- **§smm-switch** — ① SMM 안에서는 엔진 전환을 미룬다 (소프트웨어 SMM · KVM SMM 둘 다) ② 전환 때 SMBASE 를 KVM MSR 9Eh 와 주고받는다
  (SeaBIOS 가 HV 에서 재배치한 뒤 JIT 에서 온 SMI 가 옛 0x30000 으로 뛰었다).
- **§smi-pending** — KVM 에 밀린 SMI (`ev.smi.pending` — `KVM_SMI` 는 다음 KVM_RUN 에서 받는다) 도 SMM 으로 본다 (`kvm_backend_in_smm`).
  SeaBIOS call32_smm (`out 0xb2; rep nop; hlt`) 의 OUT 뒤에 전환이 오면 밀린 SMI 를 JIT 상태 위에서 받아 삼중 폴트 (XP virtio-blk 부팅
  HYBRID 매번).  `[smi-pending]` 줄 (처음 4 번).
- **§smm-rearm** — SMM 안에서 미룬 요청은 RSM (smm.c) 이 루프 머리를 다시 부른다 (`vcpu_cpu_req_rearm`) — JIT 창을 끝낼 초인종은 요청 때
  한 번뿐이라 부팅 첫 초부터 JIT 에 묶였다.
- **§ops-dtr-dirty** — `iops_set_seg` 가 GDTR/IDTR/LDTR/TR 을 쓰면 더티 플래그를 켠다 (run.c).  store_cpu 는 이것들을 더티일 때만 백엔드로
  옮긴다 — JIT 의 소프트 SMM RSM 이 되쓴 TR 이 KVM 에 안 가 XP NTLDR 이 TR = 0 으로 멈췄다.
- **§tsc-mono** — 게스트 TSC 는 전환에서 뒤로 가지 않는다: HV → JIT 은 백엔드가 지금 내는 값 (`kvm_backend_guest_tsc` — KVM MSR 10h ·
  WHPX WHvX64RegisterTsc) 에서 JIT 쪽을 잇고 (`gtsc_continue_from`) · JIT → HV 는 HV 쪽이 뒤면 문턱 없이 맞춘다.  (뒤로 간 TSC 가 XP
  블루스크린 0x8E 를 냈다.)

### 6.3 POST 동안은 JIT — §post-jit (2027-01-02 사용자)

`machine_def_t.post_needs_jit` 보드 (지금 vli486sv2g) 는 BIOS 가 CPU 속도를 재다가 호스트 속도에서 나눗셈 오류로 멈춘다
(DESIGN-486-CLASS §5).  HYBRID 면 전원 투입과 게스트 재시작의 POST 를 JIT_ONLY (장부 시계) 로 돌리고 부트 섹터 (0x7C00) 에서 Hybrid 를 켠다.
시작 = `hyb_post_begin` (`vcpu_cpu_select` · SiS 471 의 DRAM 설정 쓰기 = CPU 리셋 없는 웜 POST) · 끝 = `hyb_post_end` (부트 섹터 번역 ·
스냅샷 로드 · 180 초).  그동안 Setup 은 Hybrid 로 보이고, 다른 엔진을 고르면 보류를 거둔다.  hist 사유 = «BIOS start».

## 7. 짐별 결과 — 지금 수

리눅스 KVM · Ryzen 3 2200G · 한 판씩 (따로 적지 않으면).  DOS = `msdoskr/trio64/bench.ini` · SeaBIOS.  JIT 은 페이서 없음 (`JIT_PACE=0`)
또는 Max.

| 짐 | HV_ONLY | HYBRID | JIT_ONLY | 메모 |
|---|---|---|---|---|
| Doom2 timedemo (realtics · 작을수록 빠름) | 지금 수 없음 | 525 (12-08) | 538–549 | 평면 VGA 쓰기 (프레임당 ~7 만) = HV 에서 쓰기마다 커널 트랩 (coalesced ~1.1 µs · DESIGN-HV-EXITS §1 — 그 전엔 사용자 공간 exit ~12 µs 라 300 s 안에 못 끝냈다) → 게임은 첫 창에서 JIT |
| Quake (fps) | 834 | 799–808 | 221 | |
| Heretic (realtics) | 34 | 35 | 81 | 판이 1–2 초라 게스트 시간이 HV 에서 부푼다 — 같은 무리인지만 읽는다 |
| PC Player (fps) | 2741–2785 | 2646 | 1311–1326 | |
| Dhrystone (벽시계) | 0.54 s | — | 3.2–3.7 s | |
| XP xpwork (busy · 150–260 s · `p4/xp-hd.ini`) | 11.0 s | 12.0–12.2 s | 26.6–26.8 s | 12-08.  RAM FIFO (`OSA_RAMFIFO=1`) 7.4 · 8.7 · 27.4 · 윈도우 WHPX (RAM FIFO) 9.9 · 10.9 · 29.4 |
| Q2 Glide PT timedemo (swaps/s · `tmp/x2-g4-q2` (소실)) | 219–226 | 217–233 | 96 | 12-05 |
| Debian `dd` vda 1 MB 읽기 (`tmp/hyb-vio-debian`) | 0.13 s | 0.11 s | 0.98 s | 12-05 |

- xpwork = `p4/xp-hd.ini` 새 디스크 · 150 s 부터 Win+R 로 제어판 · `%windir%\Help` PgDn ×6 · 메모장 · 그림판 (각각 Alt+F4) · 키는 VMM 안 주입 ·
  150–260 s `[hyb-meter]` busy 합.  HYBRID 의 이 구간은 거의 HV (110 초 중 103–106) · 전환 ~1 100 번.
- **Voodoo3 (XP)** — JIT 쪽 «HV 였다면» 추정이 25–200 배 과대: Voodoo3 레지스터 (e6000000) 상태 폴링 — JIT 에서 10 초에 100–600 만 번 ·
  같은 작업의 HV 는 1–3 만 번.  2D 엔진이 끝나길 «시간으로» 기다리는 루프라 HV 에서는 한 바퀴가 느린 만큼 덜 돌 뿐이다.  D5 대로 그대로
  센다 (의도한 과대).  HV 쪽의 큰 몫은 CMDFIFO (e4000000) 쓰기 — coalesced 라 사용자 공간 exit 은 아니지만 쓰기마다 커널 트랩 · 에뮬
  (xpwork 에 659 만 번) → RAM FIFO 가 없앤다 (§whpx-ramfifo).  HV_ONLY 폴링 합 2.0 s (`BNS_POLL_STATS`).
- **Win98** (11-21 · DESIGN-HV-EXITS 의 exit 줄이기 전) — «장치를 PIO 로 쓰면 HV 가 진다»: IDE PIO (`IN 1F0` 단일 워드 · 초당 ~4 만) 면 HV 부팅 27 s · 바탕화면 바쁜 시간 18.8 s
  (JIT 13 · 2.3) · DMA 로 바꾸면 HV 20 · 6.5 s.  남은 HV 몫은 NE2000 PCI 초기화 · PIT 시간 묻기 · SB DSP 대기.
- **반가상 · 3D 패스스루 강제 전환 판** (`HYB_FORCE_MS=10` · 초당 100 번 · 12-05): virtio rng · blk · scsi · net · IVSHMEM plain · doorbell ·
  vhost-user-blk · fs · virtio-vga + virgl · VMware SVGA II · Mesa GL PT · Glide PT · vmdisp9x — 모두 PASS / 그려짐 · 장치 쪽 결함 없음.
- HYBRID 를 돌리다 드러나 다른 자리에서 고친 것 (정의는 코드):
  - §irq-relatch (pic.c) — ACK 를 배달 확인까지 미루는 HV 백엔드에서 배달 중 벡터의 IRR 에 합쳐 사라지던 엣지를 보관했다 다시 세운다.
  - §pit-reinject (pic.c · `HV_PIT_REINJECT=0` 끔) — 게스트 시간이 벽시계인 곳 (HV · Hybrid) 에서 잃을 IRQ0 틱을 8 개까지 쌓아 다시 세운다
    (IF=0 구간 AdLib 상태 포트 읽기 ~40 exit 가 PIT 주기를 넘었다).  JIT_ONLY (장부 G) 는 칩 그대로.  **§pit-reinject-space** — 쌓인 틱은
    ACK 자리에서 곧바로가 아니라 틱 원천 반 주기 뒤 한 발 타이머 (BSP) 가 하나씩 세운다 (진짜 엣지가 래치돼 있으면 건너뜀) → 간격 ≥ 실기
    주기의 절반 (곧바로면 IRQ0 셋이 ~60 µs 간격으로 몰려 DOS/4GW 처리기가 EOI 를 빠뜨렸다).  로컬 APIC 의 보충 (`lapic.c` g_backlog —
    LAPIC 타이머 · I/O APIC 핀 0 의 PIT) 도 같은 꼴 · `LAPIC_STATS` 의 `backlog-out`.
    리눅스 확인 (12-19 · 7745 · prun): DOOM2 를 JIT_ONLY 로 띄워 메뉴로 Hybrid (이 시작이면 8259 는 우리 것) 뒤 VMM 을 200 ms 마다 45 ms 씩 멈춤 —
    고침 전 (ACK 자리에서 곧바로) 은 3/3 SB16 ack 0 · 화면 얼림 (틱 셋을 쌓은 자리) · 지금은 3/3 정상 (trio64 · cirrus) · 고침 전 + `HV_PIT_REINJECT=0`
    정상 1/1.  멈추지 않으면 고침 전도 정상 (1/1 · 쌓인 틱 0).
    Super Tetris (Win98 trio64 full) 는 박스 러너 (Manager · Hybrid · 기본 설정) 에서 사용자가 조작해 «쾌적» — 기본은 윈도우가 뜬 뒤 HV 구간의
    8259 · 8254 가 커널이라 이 코드의 직접 증거는 아니다 · 낙하 속도는 안 잼.
    천하수담2000 · 삼국지공명전도 같은 머신 · 같은 조건에서 사용자가 조작해 문제를 발견하지 못함 (12-19).
  - §inj-nowin — ACK 를 미루는 백엔드가 주입 직후 인터럽트 창을 요청하지 않는다 (IRQ 마다 exit 하나 더).
  - §prd-bytes (piix3_ide.c) — PRD 를 바이트 흐름으로 (512 배수 아닌 항목에서 남의 메모리를 덮었다).
  - §vio-bulk · §dma-bulk — virtio · IDE BM DMA · EHCI · UHCI 의 게스트 메모리 복사를 페이지 조각마다 memcpy (바이트마다 `mem_write8` 이면
    JIT 을 한 번 다녀온 뒤 SMC 가드 비트 검사가 붙어 HV 의 virtio-blk 가 0.66 → 1.0 s/MB).
- **§cl-shadow-jit** (12-30 · `cirrus_gd54xx.c` · `CL_SHADOW_JIT=0` = 예전) — Cirrus 13h 의 그림자 RAM (§cl-shadow) 이 HV 의 exit 자리에서만 켜져서,
  13h 로 들어간 순간의 엔진이 그 뒤를 정했다: DOS Heretic timedemo 가 한 판 안에서 28 ↔ 62 틱으로 갈렸다.  이제 JIT 구간에서도 덫 쓰기가
  16 KB 쌓이면 켠다.  박스 러너 · 한가함 · 정품 커널 · 잇달아 16 번씩 (번갈아): 고침 28.2 · 28.2 (28–30) ↔ 예전 42.4 · 52.6 (28–66).
  PCPBench · Quake 둘 · Doom 둘은 그대로 (각 1 판).  JIT_ONLY 는 전처럼 그림자를 안 쓴다.
  번들 커널용 규칙 넷 (`HYB_RT_NET=2` · `OPENJ` · `EAGER` 둘) 을 정품 커널의 이 장면에 켜 보면 이득이 없었다 (고침 전 · 끔 46.2 · 47.3 ↔ 켬 51.6 · 51.4).
- 해 보고 안 넣은 것: §ptw 사본 비교 (감시 PT 프레임의 4 KB 사본으로 바뀐 칸만 처리) — 통째 알림 한 번이 ~2 → ~3 µs 로 늘고 XP 작업
  차이 없음.

## 8. 열린 것

- **판정이 못 보는 «시간으로 진행하는 장면»** — 게스트가 바쁜 대기로 시계를 기다리면 계산 속도는 무관하고 타이머 충실도가 진행을 정한다.
  §irq-keepup · §time-fidelity 가 IRQ0 손실 · 몰림만 본다 — 지연 자체를 실측 항으로 넣을지는 미정.  §keepup-dev 뒤 원 사례 (Super Tetris
  · WHPX · IF=0 구간의 exit) 의 양성 재현은 리눅스에서 못 했다 (거기선 HV 가 따라간다).
- **HYBRID 가 HV_ONLY 보다 느린 XP xpwork** (리눅스 RAM FIFO 8.7 대 7.4 s · 윈도우 10.9 대 9.9) — DESIGN-WINDOWS-PORT «할 일» 5.
- **XP xpwork HV_ONLY 19.0 (12-05) → 11.0 s (12-08) 미해명** — 같은 호스트에서 HYBRID 는 11.4 → 12.0 이라 클럭 탓은 아니다.  그 사이 코드
  또는 조작 스크립트 차이 — 안 가름.
- 로컬 APIC 보충 (§pit-reinject-space 의 lapic 판) 이 많이 쌓이는 장면에서의 효과는 아직 못 봤다.  12-19 리눅스 (`SPLIT_IRQCHIP=0` · 위와 같은
  멈춤): Debian HV · HYBRID 는 backlog-out 1–2 뿐 · `sleep 25` = 25.00 s · APIC HAL XP (HYBRID) 는 0 · 정상 응답.
- 3DBench: JIT `JIT_PACE=0` 판 점수가 Max 판보다 7 배 낮은 까닭 미해명 (측정 구간이 1 초 미만 · HV 는 매 판 587.2 로 같아 양자화 의심).
