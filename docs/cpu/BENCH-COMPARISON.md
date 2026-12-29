# 대조 벤치 — 우리 (HV · HYBRID · JIT) · QEMU-KVM · QEMU-TCG · DOSBox

현재 결과의 요약.  **갈래마다 측정 시점 · 우리 빌드 · 대조군 판을 같이 적는다.**
다시 재면 그 갈래의 표와 시점을 통째로 바꾼다 — 옛 값은 git 이력에 있다.
숫자를 옮길 때는 그 갈래의 «조건» 과 «⚠ 쓰지 않는 행» 을 같이 옮긴다.
★**⚠ 행 · 닫힌 조사 (원인 판정이 끝난 행) 는 «HV 가 느린 사례» · 조사 후보 목록에 다시 올리지 않는다** (12-13 사용자 — Heretic 을 H7 에서 이미
«같은 일을 잰 것이 아님» 으로 닫았는데 계통 차이 사례로 다시 들었다).  후보를 말하기 전에 그 행의 §8.5–§8.7 조사 기록부터 읽는다.

★**판별 값 · 조건은 [`docs/bench/`](../bench/README.md) 에 커밋돼 있다** (12-16 · 모든 PC · 윈도우 포함) — 다른 PC · 다른 날과의 비교는 `tools/bench-share.py compare`.
원자료 · 측정 정정 · 조사 기록의 정본 = 캠페인 폴더의 README (커밋 안 함 · 로컬):
지금 표 = `bench-results/20261213-full/README.md` («12-13 README» · 12-09 와의 비교 · 측정 정정) + HYBRID 열 `bench-results/20261215-hyb/` ·
§8 의 조사 기록이 짚는 옛 표 = `bench-results/20261209-xcmp/README.md` («12-09 README» · 옛 표 자체는 git 이력).

## 0. 갈래별 현재 값 — 시점

| 갈래 | 측정 시점 | 우리 빌드 | 대조군 | 판 | 이 문서 |
|---|---|---|---|---|---|
| Windows XP SP3 한글 (virtio-blk · Bochs VBE · 게스트 사운드 있음) | 12-13 · HYBRID 12-15 01:51–02:00 | 12-13 `c2087defb188654c` · HYBRID 0e6465733 (`375f17d30c8fd51f`) | QEMU 11.1.4 | 5 축 × 3 | §2 |
| Windows 98 SE 한글 · Cirrus · IDE DMA | 12-13 · HYBRID 12-15 02:00–02:07 | 같음 | QEMU 11.1.4 | 5 축 × 3 (JIT 2 판) | §3 |
| Windows 98 SE 한글 · std + vmdisp9x · IDE DMA | 12-13 · HYBRID 12-15 02:07–02:14 | 같음 | QEMU 11.1.4 | 5 축 × 3 | §4 |
| DOS · 축마다 유리한 카드 | 12-13 – 12-14 (DOSBox 12-14) · HYBRID 12-15 02:14–02:37 | 같음 | QEMU 11.1.4 · DOSBox Staging 0.83.1 | 6 축 × 9 앱 × 3 | §5.2 |
| DOS · 모든 축 Cirrus (+ Dhrystone · Whetstone) | 12-13 – 12-14 · HYBRID 12-15 02:37–03:03 | 같음 | 같음 | 6 축 × 11 앱 × 3 | §5.1 · §5.3 |
| Windows 95 WinBench 96 | 12-26 | 79d55eee7 | 없음 | 1 판 | §0.2 |
| **베어메탈** (설치한 앱 · 번들 커널 · Ryzen 7 PRO 7745) — 우리 세 엔진 | 12-17 | c33eb1b8d | 없음 (대조군은 OS 위에서만 돈다) | 1–10 판 | §0.1 |
| **베어메탈 ↔ 리눅스** · 같은 빌드 (Ryzen 3 2200G) — 우리 세 엔진 | 12-26 | 79d55eee7 | 없음 | 1–3 판 | §0.2 |

★HYBRID 열만 12-15 판이다 (§rt-net · §rt-span · §rt-align-meas 뒤 — DESIGN-HYBRID §3.1) · 나머지 축은 12-13 판.  같은 하니스 · 같은 마스터 · 같은 시나리오.

### 0.1 베어메탈 (12-17 · Ryzen 7 PRO 7745)

설치기로 설치한 앱을 Manager 에서 켠 판 — 실제 제품의 조건이다.  판별 값 · 조건 = `docs/bench/runs/20261217-{1615,1554,1525,1530,1533,1503}-…-baremetal-*.json`
(`tools/bench-share.py compare 20261217-1615`).  **다른 절 (Ryzen 3 · Ubuntu 위) 의 숫자와 절대값으로 잇지 않는다.**
HYBRID = 12-17 부터의 번들 커널 기본 규칙 · HYBRID 예전 = 그 전 기본값 (DESIGN-HYBRID §rt-either).  중앙값 · 판 수는 항목마다 다르다 (1 판짜리가 많다 — 기록 파일에 있음).

| fps ↑ | HYBRID | HYBRID 예전 | JIT | HV |
|---|---|---|---|---|
| Cirrus Quake demo1 · demo2 | **385 · 386** | 224 · 271 | 392 · 409 | 94 · 94 |
| Cirrus Heretic · PCPBench | 1444 · 1806 | 1455 · 1817 | 1372 · 1707 | 203 · 141 |
| Cirrus Doom · Doom2 demo3 | 333 · 340 | 331 · 340 | 351 · 361 | 11 · 10 |
| Trio64 Quake demo1 · demo2 | 1325 · 1270 | 1359 · 1292 | 416 · 431 | 1394 · 1327 † |
| Trio64 Heretic · PCPBench | 3311 · 7259 | 3311 · 7262 | 1548 · 2474 | 3200–3429 · 7269 † |
| Trio64 Doom · Doom2 demo3 | 331 · 344 | 329 · 342 | 349 · 356 | — · 11.6 † |

| Windows 98 · Cirrus (데운 창 ms ↓) | HYBRID | HYBRID 예전 | JIT | HV |
|---|---|---|---|---|
| 메모장 · 그림판 · 계산기 | 22 · 42 · 22 | 26 · 59 · 27 | 21 · 68 · 39 | 26 · 69 · 39 |
| 워드패드 · regedit · 도움말 | 43 · 28 · 103 | 71 · 35 · 134 | 70 · 30 · 287 | 68 · 53 · 245 |
| Quake 2 fps ↑ · 7-Zip MIPS ↑ | 767 · 6313 | 771 · 6344 | 116 · 2775 | 778 · 6462 |

- † = 같은 날 첫 판 (기록 `20261217-0852`).
- XP · Windows 98 (std + vmdisp9x) : HYBRID ≈ HYBRID 예전 ≈ HV, JIT 은 창이 한 자릿수 이상 느리다.  XP Quake 2 716 · 721 · 84 · 723 fps (같은 순서: HYBRID · 예전 · JIT · HV).
- Windows 95 WinBench 96 CPUmark32 : HYBRID 예전 36 300 · JIT 3 990.  지금 기본 규칙 그대로는 안 쟀다 (한 상수만 다른 규칙으로 36 300).
- ⚠ 복사 · 압축 · 풀기 · 지우기 · «첫» 창은 회전식 디스크라 같은 설정에서도 크게 흔들린다 (7-Zip 풀기 0.5–2.4 s) — 비교에 안 쓴다.

### 0.2 베어메탈 ↔ 리눅스 · 같은 PC · 같은 빌드 (12-26 · Ryzen 3 2200G · 79d55eee7)

윈도우 설치기로 설치한 앱을 Manager 에서 켠 판 ↔ 같은 머신 폴더 · 디스크를 Ubuntu (7.0.0-44) 에서 VMM 으로 바로 띄운 판.
기록 = `docs/bench/runs/20261226-*-amd-ryzen-3-2200g-{baremetal,linux}-*.json`.  DOS HYBRID · JIT = 3 판 중앙값 · DOS HV 와 윈도우는 **한 판씩**.
리눅스 쪽 조건: 코어 격리 없음 · governor performance · vCPU 는 코어 3 고정 (12-13 ~ 12-16 판은 격리 코어) · 바이너리는 같은 소스를 그 PC 에서 빌드.

| (베어메탈 / 리눅스) | HYBRID | JIT | HV |
|---|---|---|---|
| Dhrystone 5 억 회 (백만/s ↑) | 18.1 / 19.1 | 1.83 / 1.81 | 17.8 / — |
| Cirrus Quake demo1 · demo2 (fps ↑) | 996 / 913 · 975 / 899 | 210 / 210 · 215 / 215 | 1022 / — · 998 / — |
| Trio64 Quake demo1 · demo2 | 1001 / 925 · 968 / 909 | 225 / — · 231 / — | 1035 / — · 1011 / — |
| Cirrus PCPBench · Heretic · Doom2 | 2831 / 2821 · 2824 / 2824 · 306 / 301 | 812 / 791 · 932 / 932 · 312 / 315 | 2790 · 2909 · 9.9 |
| Win98 Cirrus Quake 2 fps · 7-Zip MIPS ↑ | 425 / 452 · 3283 / 3346 | 73.4 / 75.0 · 1446 / 1438 | 438 / 453 · 3394 / 3490 |
| Win98 vmdisp9x Quake 2 · 7-Zip | 432 / 452 · 3425 / 3392 | 73.5 / — · 1428 / — | 435 / — · 3537 / — |
| XP Quake 2 · 7-Zip | 351 / 365 · 3406 / 3400 | 53.1 / 54.9 · 1319 / 1353 | 354 / 371 · 3532 / 3538 |
| Win95 WinBench 96 CPUmark32 · 16 ↑ | 14 300 / 15 000 · 3920 / 3900 | 2130 / — · 898 / — | 14 300 / — · 3890 / — |

- 대부분 ±6 % 안.  베어메탈이 Quake 에서 7–9 % 빠르고, Dhrystone · Quake 2 · CPUmark32 에서 4–6 % 느리다.
- 느린 쪽의 후보 = 베어메탈에만 걸리는 Zen 1 스택 엔진 끔 (§se-off — 12-13 에 따로 잰 값이 Dhrystone −7.8 %).  이번에 켜고 끄며 가르지는 않았다.  Quake 가 빠른 까닭은 모른다.
- Cirrus Quake HV · HYBRID 가 12-13 ~ 12-17 기록 (HV 61 · HYBRID 211) 보다 훨씬 빠른 것은 양쪽 다 같다 = 빌드 차이 (그 사이 §cl-shadow 12-19 가 들어감).
- ⚠ «첫» 창 · 복사 · 풀기 · 지우기는 저장장치가 달라 (SATA SSD · NTFS ↔ NVMe · ext4) 비교에 안 쓴다.
- 안 잰 것: 점수가 화면에만 나오는 앱 (3DBench · TopBench · Chris) · 리눅스 쪽의 «—» 칸.

## 1. 공통 조건 (12-13 캠페인 · 12-09 와 다른 점은 12-13 README §1)

- 호스트: AMD Ryzen 3 2200G (Zen 1 · 4 코어 · SMT 없음 · L3 4 MB 공유) · 5.8 GB · Linux 7.0.0-44 ·
  `nohz_full=3 rcu_nocbs=3 isolcpus=domain,managed_irq,3 irqaffinity=0-2` · governor performance.
- 격리 코어 3 = 에뮬레이션 실행 스레드만 (우리 vCPU · QEMU vCPU · DOSBox 메인 루프).  장치 · 렌더 · I/O 스레드는 코어 0–2 —
  그래서 측정 중엔 다른 작업 (설치 · 빌드 · 큰 복사) 을 하지 않는다.  한 번에 VM 하나 · 판마다 마스터의 새 사본.
- 대조군은 최신판 · 권장 구성: QEMU 11.1.4 (서명 확인 소스 빌드 · linux-aio · io_uring · 오디오 pa) · DOSBox Staging 0.83.1 (소리 켬).
- 우리 축의 헤드리스 화면 내보내기는 1 초 주기 (`PRESENT_PERIOD=1000000`) — 헤드리스 SDL dummy 는 GL 이 없어 CPU 로 그리고 그게 vCPU 를 13 % 늦춘다.
  QEMU 축은 `-display none`.  게스트가 보는 귀선 · VRAM 은 둘 다 그대로.
- 시계 검증: 판마다 호스트 시간 / 게스트 시간 비율 — 0.97–1.03 밖이면 표에서 뺀다.  아래 표의 판은 모두 DOS 0.998–1.002 · Windows 0.99–1.01.
- 값 = 3 판 중앙값 · [ ] = 최소–최대 (흔들림이 큰 칸만).

## 2. Windows XP SP3

조건: i845 (우리) / `-machine pc` (QEMU) · 512 MB · vCPU 1 · 디스크 virtio-blk (viostor) · 화면 std (Bochs VBE · 1024×768×32 · 드라이버 프레임버퍼 WC) — 양쪽 같은 드라이버.
게스트 사운드 장치 있음 (12-13 사용자): 우리 = i845 내장 CT5880 (`onboard_audio = on`) · QEMU = **AC97** (82801AA · XP 내장 `wdma_int.inf` · osab-run 노브 `OSAB_QSND`).
마스터 `d44e28d253096c04` (사운드 없는 옛 마스터 = `build/xpbench/xp-master-nosound-20261213.img`) — **12-09 의 «사운드 없음» 숫자와 잇지 않는다** (12-13 README §2).
★12-16 부터의 판은 마스터 `23db238c8f13e502` — 위 마스터에 CD-ROM 장치 설치 한 번만 더한 것.  12-15 의 §ata-serial (87a597509) 이 둘째 채널 장치의 일련번호를 바꿔
옛 마스터로는 그 뒤의 우리 축 판마다 XP 가 로그온 때 CD-ROM 을 새로 깔았다 (HV · JIT · setupapi.log 로 확인 · 측정값에 준 영향은 안 잼).  이 표의 숫자는 그 전 판이라 해당 없음.
옛 마스터 = `build/xpbench/xp-master-preserial-20261216.img`.  마스터 파일은 git 밖이다 — PC 마다 복사하거나 다시 만들고, QEMU-KVM 축은 `mk-qmaster.sh` 를 다시 돌린다.
QEMU 축에 ES1370 (같은 Ensoniq 계열) 을 쓰지 않는 까닭: 순정 QEMU 11.1.4 의 ES1370 은 XP 에서 소리를 한 번도 못 내고 로그오프에서 멈춘다
(바이트 레지스터 접근 결함 · [UPSTREAM-DEFECTS §2.7](../oracle/UPSTREAM-DEFECTS.md)).  QEMU-KVM 은 기본값 하나 (12-09 의 iot · rec 구성은 이번엔 안 잼).
시나리오 = 게스트 안 하니스 osab (창 뜨기 3 바퀴 → 49.5 MB 복사 · 7-Zip 압축 · 풀기 · 지우기 → 7-Zip b → Quake 2 timedemo).

| 항목 | 우리 HV | 우리 HYBRID (12-15) | 우리 JIT | QEMU-KVM | QEMU-TCG |
|---|---|---|---|---|---|
| 시나리오 전체 (게스트 s) | 125.1 | 124.8 | 315.6 | 132.7 | 519.1 |
| 메모장 첫 / 데운 (ms) | 32 / 18 | 25 / 21 | 501 / 519 | 25 / 18 | 735 / 443 |
| 그림판 첫 / 데운 (ms) | 125 / 47 | 110 / 47 | 1,812 / 912 | 126 / 48 | 2,404 / 953 |
| 제어판 첫 / 데운 (ms) | 365 / 100 | 399 / 94 | 4,385 / 2,614 | 410 / 97 | 5,875 / 2,783 |
| system32 목록 첫 / 데운 (ms) | 358 / 337 | 362 / 327 | 8,708 / 8,198 | 379 / 331 | 8,769 / 8,164 |
| 복사 49.5 MB (ms) | 863 | 732 [700–955] | 5,763 | 653 | 10,062 |
| 7-Zip 압축 (ms) | 18,002 | 18,075 | 55,940 | 18,152 | 111,802 |
| 7-Zip 풀기 (ms) | 2,736 | 2,728 | 9,730 | 2,673 | 14,911 |
| 7-Zip b 평점 (MIPS) | 3,366 | 3,361 | 1,294 | 3,345 | 786 |
| Quake 2 timedemo (fps) | 356.6 | 354.8 | 50.5 | 367.8 | 10.9 |

- HV ↔ QEMU-KVM: 시나리오 125 vs 133 s · 창 데운 ±10 ms · 7-Zip b 같음 (12-09 의 «QEMU-KVM 5–8 % 빠름» 은 사라짐) · Quake 2 −3 % ·
  복사 863 vs 653 ms — 시간대를 탄다 (12-14 같은 날 저녁엔 5–8 % · 맨 끝 «XP 복사»).
- HYBRID = HV 와 같은 자리 (12-09 의 «7-Zip 압축 1.8 배 느림» 은 12-13 에 사라짐).
- JIT ↔ QEMU-TCG: 시나리오 1.6 배 · 7-Zip b 1.6 배 · Quake 2 4.6 배 · 복사 1.7 배.

## 3. Windows 98 SE · Cirrus · IDE DMA

조건: patcher9x 를 건 같은 마스터 (패치 없는 98 은 하드웨어 가상화에서 Explorer 가 못 뜸 · 모든 축 같음) · Cirrus GD5446 1024×768×16 · IDE (DMA 켬 ·
마스터 `60fe6b3a7c541ed6`) · SB16 · 128 MB · QEMU 축 펌웨어 = 우리 SeaBIOS 빌드 (QEMU 동봉판으론 이 비-ACPI 설치가 PCI 를 못 잡음).

| 항목 | 우리 HV | 우리 HYBRID (12-15) | 우리 JIT ¹ | QEMU-KVM | QEMU-TCG |
|---|---|---|---|---|---|
| 시나리오 전체 (게스트 s) | 97.9 | 97.7 | 134.2 | 397.4 | 317.8 |
| 메모장 첫 / 데운 (ms) | 56 / 42 | 71 / 53 | 93 / 70 | 242 / 260 | 390 / 266 |
| 그림판 첫 / 데운 (ms) | 146 / 119 | 141 / 107 | 236 / 196 | 1,492 / 1,450 | 773 / 772 |
| 워드패드 첫 / 데운 (ms) | 140 / 123 | 152 / 121 | 263 / 220 | 541 / 480 | 814 / 592 |
| 제어판 첫 / 데운 (ms) | 249 / 124 | 246 / 108 | 918 / 470 | 446 / 285 | 2,702 / 938 |
| HELP 폴더 첫 / 데운 (ms) | 339 / 310 | 201 / 196 | 729 / 748 | 590 / 602 | 2,364 / 1,979 |
| 복사 9.5 MB (ms) ² | 1,200 [1,199–2,212] | 2,230 | 2,913 | 1,200 | 7,222 |
| 7-Zip 압축 (ms) | 3,345 | 3,703 | 12,909 | 3,303 | 34,007 |
| 7-Zip 풀기 (ms) ⚠ | 1,880 [1,005–1,928] | 605 [593–3,062] | 2,726 | 1,245 [588–8,836] | 15,307 |
| 지우기 (ms) | 75 | 54 | 221 | 44 | 1,759 |
| 7-Zip b 평점 (MIPS) | 3,352 | 3,372 | 1,438 | 3,415 | 728 |
| Quake 2 timedemo (fps · 16 bpp 창) | 436.0 | 436.3 | 75.5 | ✗ 0 프레임 (3/3) | 6.3 |

¹ JIT 은 r2 · r3 두 판 (r1 은 복사 뒤 1 시간 멈춤 · 12-13 README §7 · 12-14 되풀이 35 판에선 재현 안 됨).
² 복사는 판마다 1.2 ↔ 2.2 s 두 무리 (IDE 쓰기 BSY · §write-bsy — 게스트가 복사 안에서 쓰기를 내보내는 판 · 맨 끝 «Win98 JIT 복사»).  첫 복사 하나만 잰 값이라 축 우열에 쓰지 않는다.
- 12-09 의 ⚠ «파일·콘솔 단계가 하드웨어 가상화에서만 10–60 배 느림» 은 IDE PIO 였다 — DMA 마스터에선 HV · QEMU-KVM 이 같은 자리 (압축 3,345 vs 3,303).
- 창 뜨기: 우리 HV · HYBRID 는 QEMU-KVM 보다 빠르다 (데운 1.9–12 배).  HYBRID 는 HV 수준 (12-14 사용자 결정 — 창 모드의 ms 전환 이익은 베어메탈만 · DESIGN-HYBRID §2).
- ⚠ 7-Zip 풀기는 HV · HYBRID · QEMU-KVM 모두 판마다 0.6 ↔ 수 s 로 갈린다 — 두 무리 = 풀기 «안에서» 게스트가 디스크 쓰기를 내보내는 판 (PIO WRITE SECTORS ·
  한 부팅 8 번 되풀이: 첫 번만 0.6–0.9 s · 그 뒤 HV 1.9–2.1 · JIT 2.6–3.8 s).  캠페인은 한 번만 재서 무리가 판마다 갈린다 — 이 행으로 우열을 말하지 않는다.
  HYBRID 의 느린 무리 3–8 s 는 미터 결함이었다 (§hyb-outs · 12-15 · 고친 뒤 1.5–1.7 s · `bench-results/20261215-unzip`).
- QEMU-KVM 은 Cirrus 에서 Quake 2 가 맵 로딩에서 멈춤 (세 판 · 12-09 부터) — 원인 미확인.

## 4. Windows 98 SE · std + vmdisp9x · IDE DMA

조건: §3 마스터 (`eebb89bd303f1f61`) 에서 화면만 std (Bochs VBE) + vmdisp9x 2D 드라이버 · 1024×768×16 · 디스크는 IDE 그대로 (9x 용 virtio 디스크 드라이버 없음).

| 항목 | 우리 HV | 우리 HYBRID (12-15) | 우리 JIT | QEMU-KVM | QEMU-TCG |
|---|---|---|---|---|---|
| 시나리오 전체 (게스트 s) | 94.1 | 96.8 | 137.5 | 94.9 | 270.0 |
| 메모장 첫 / 데운 (ms) | 22 / 8 | 27 / 8 | 135 / 93 | 20 / 8 | 423 / 239 |
| 그림판 첫 / 데운 (ms) | 58 / 27 | 66 / 27 | 378 / 331 | 54 / 26 | 921 / 809 |
| 워드패드 첫 / 데운 (ms) | 58 / 27 | 60 / 27 | 404 / 345 | 50 / 28 | 1,166 / 808 |
| 제어판 첫 / 데운 (ms) | 226 / 69 | 238 / 74 | 949 / 579 | 198 / 74 | 3,885 / 983 |
| HELP 폴더 첫 / 데운 (ms) | 78 / 67 | 84 / 59 | 1,038 / 1,031 | 78 / 61 | 3,027 / 2,299 |
| 복사 9.5 MB (ms) ² | 1,211 [1,196–2,200] | 2,214 [1,221–2,217] | 2,927 | 1,349 | 9,010 |
| 7-Zip 압축 (ms) | 3,284 | 3,332 | 13,250 | 3,409 | 34,234 |
| 7-Zip 풀기 (ms) ⚠ | 572 | 2,281 [594–3,484] | 2,760 | 634 | 19,103 |
| 지우기 (ms) | 51 | 73 | 226 | 211 | 1,886 |
| 7-Zip b 평점 (MIPS) | 3,386 | 3,383 | 1,413 | 3,352 | 728 |
| Quake 2 timedemo (fps) | 442.7 | 439.0 | 74.5 | 455.4 | 13.7 |

- HV ↔ QEMU-KVM: 시나리오 94.1 vs 94.9 s · 창 데운 0–6 ms 차이 · 첫 뜨기 QEMU-KVM 이 0–28 ms 빠름 (제어판 226 vs 198) · 7-Zip b 같음 · Quake 2 −3 %.
- HYBRID = HV 와 같은 자리 (창 · 7-Zip b · Quake 2).  JIT ↔ QEMU-TCG: 시나리오 2.0 배 · 창 데운 1.7–2.6 배.

## 5. DOS (MS-DOS 6.2 한글)

조건: 같은 이미지 · 부팅 메뉴 6 «bench (HIMEM only)» · 32 MB · SB16 · Pentium II · 앱마다 새 부팅 · 축을 판마다 번갈아 (앱 → 판 → 축).
카드는 §5.2 = 축마다 유리한 것 — 우리 세 축 S3 Trio64 (`experiments/ini/msdoskr/trio64/bench.ini`) · QEMU 둘 `-vga std` · DOSBox `machine=svga_s3`
(`cpu_cycles=max` · dynamic 코어) · §5.1 · §5.3 = 모든 축 Cirrus (DOSBox 만 S3).  DOSBox 열은 12-14 다시 잰 판 (12-13 판은 코어 묶기 결함 · 12-13 README §6-1).

### 5.1 CPU 짐 (Cirrus 판 · 카드와 무관)

| | 우리 HV | 우리 HYBRID (12-15) | 우리 JIT | DOSBox | QEMU-KVM | QEMU-TCG |
|---|---|---|---|---|---|---|
| Dhrystone 5천만 회 (Dhrystones/s) | 18,960,940 | 18,968,134 | 1,809,824 | 554,404 | 19,372,336 | 109,204 |
| Whetstone 10만 회 (MIPS) | 4,137 | 4,137 | 1,734 | 463 | 4,234 | 195 |

- HV ↔ QEMU-KVM: 같은 날 번갈아 다시 잰 판 (12-13 · trio64 ↔ std) = Dhrystone 0.0 % · Whetstone −1.5 % (값이 PIT 틱 단위) — 맨 끝 «DOS CPU 짐».

### 5.2 그림 짐 — 축마다 유리한 카드

| 앱 (단위) | 우리 HV | 우리 HYBRID (12-15) | 우리 JIT | DOSBox | QEMU-KVM | QEMU-TCG |
|---|---|---|---|---|---|---|
| PC Player Bench (fps) | 2,839 | 2,864 | 1,163 | 284 | 2,858 | 592 |
| 3DBench 1.0c (fps) ¹ | 587.2 | 587.2 | **970** | 587 | 587.2 | 98 |
| Doom2 demo3 (fps) | 10.3 | 307 | **313** | 211 | 8.9 | 11.9 |
| Doom2 demo1 (fps) | 11.2 | 256 | 256 | 179 | 9.5 | 12.8 |
| Heretic demo1 (fps) ⚠ | 2,824 | 2,824 | 1,116 | 429 | **3,429** | 62.7 |
| Quake demo1 (fps) | **1,003** | 915 [911–955] | 235 | 151 | 491 | 63.6 |
| Quake demo2 (fps) | **977** | 885 [881–932] | 236 | 161 | 460 | 68.3 |
| TopBench 0.38a 점수 ² | 120 | 2,878 | **4,311** | 532 [456–706] | 121 | 428 |
| Chris's Bench 점수 ³ | 10,272 | **10,479** | 1,606 | 1,136 | 10,003 | 923 |

¹ HV · HYBRID · QEMU-KVM 이 세 판 모두 정확히 587.2 · DOSBox 587 — 같은 천장에 닿은 꼴이나 원인 미확인.
² TopBench = 판 안 시간열 20 장 중 «커서가 보인 장» 의 중앙값 (`tools/tb-series.py` · 12-13 README §6-3) — TopBench 는 점수를 같은 자리에 다시 쓰고 짧아진 점수 뒤에
  예전 숫자가 남는다 (12-14 정정 · ddd1526e8).  12-09 의 DOSBox 3,943 은 그 찌꺼기를 읽은 판독 오류였다.
³ Chris = 결과 화면 판독 (`tools/chrisb-score.py`) · 판마다 한 장.
- 하드웨어 가상화 둘 (우리 HV ↔ QEMU-KVM): Quake 는 우리가 2.0–2.1 배 · PC Player · Chris 는 3 % 안.
- ⚠ Heretic (QEMU-KVM 이 1.21 배) 은 HV ↔ KVM 우열에 쓰지 않는다 — QEMU std VGA 가 3DAh 를 읽을 때마다 귀선 비트를 뒤집어 게임의 귀선 기다림이
  한두 번 읽기로 끝난다 (실기 타이밍 아님 · 우리는 빔 위치).  QEMU 처럼 뒤집으면 우리가 더 빠르다 (§8.5 H7 · 닫힘).
- Doom2 (평면 VGA 쓰기) 는 하드웨어 가상화 둘 다 9–11 fps — HYBRID 가 JIT 으로 넘겨 307 fps.
- TopBench 는 하드웨어 가상화 둘이 느리다 (120 · 121) — 원인 미조사.  HYBRID 는 2,878 (JIT 4,311 의 67 %).
- HYBRID: PC Player · Heretic · Chris 는 HV 와 같거나 빠름 · Doom2 는 JIT 과 같음 · Quake 는 HV 의 91 % (판 하나는 955 · 12-14 대조 판 961).
- 우리 JIT ↔ QEMU-TCG: Doom2 26 배 · Heretic 17.8 배 · 3DBench 9.9 배 · TopBench 10.1 배 · Quake 3.5–3.7 배 · PC Player 2.0 배 · Chris 1.7 배.
- 우리 JIT ↔ DOSBox: TopBench 8.1 배 · PC Player 4.1 배 · Heretic 2.6 배 · 3DBench 1.7 배 · Quake 1.5–1.6 배 · Doom2 1.4–1.5 배 · Chris 1.4 배.

### 5.3 모든 축 Cirrus

| 앱 (단위) | 우리 HV | 우리 HYBRID (12-15) | 우리 JIT | DOSBox (S3) | QEMU-KVM | QEMU-TCG |
|---|---|---|---|---|---|---|
| PC Player Bench (fps) | 94.0 | **811** | 800 | 288 | 78.4 | 196 |
| 3DBench 1.0c (fps) | 61.6 | 638 [637–658] | **787** | 579 | 54.8 | 216 |
| Doom2 demo3 (fps) | 8.8 | 309 | **317** | 211 | 8.9 | 11.7 |
| Doom2 demo1 (fps) | 9.4 | 256 | **259** | 178 | 9.6 | 12.6 |
| Heretic demo1 (fps) | 138 | 906 | 906 | 429 | 115 | 54.8 |
| Quake demo1 (fps) | 61.2 | 211 | 213 | 153 | 52.9 | 52.5 |
| Quake demo2 (fps) | 61.4 | 211 | **217** | 162 | 52.5 | 55.2 |
| TopBench 0.38a 점수 ² | 113 | 876 | **966** | 638 [615–692] | 120 | 430 |
| Chris's Bench 점수 ³ | 92.0 | **1,217** | 1,133 | 1,154 | 81.2 | 290 |

- 하드웨어 가상화 두 축 모두 Cirrus 에서 그림 짐이 크게 느리다 (HV PC Player 94 · Quake 61 ↔ Trio64 2,839 · 1,003).  우리 HV 의 vCPU 사이클 95 % 가 커널의
  VRAM MMIO 명령 에뮬레이션이다 (exit 수는 초당 ~1.9 만 · exit 하나가 길다 · `bench-results/20261215-cirhv`).  JIT · DOSBox · QEMU-TCG 는 카드에 거의 안 움직인다.
- HYBRID 는 JIT 수준 (PC Player · Chris 는 JIT 보다 빠름 · 3DBench 는 JIT 의 81 %).  12-14 판 (Quake 60 · PC Player 91) 의 HV 에 갇힘은 §rt-net · §rt-align-meas 로 고쳤다 (맨 끝).

## 6. 미해결 관측 (결과로 말하지 않음)

- XP: 복사 HV < QEMU-KVM 1.3 배 (12-13) — 시간대를 탄다 · 원인 조건 못 잡음 (맨 끝 «XP 복사»).  Quake 2 HV −3 %.
- Win98: 7-Zip 풀기 두 무리 (풀기 안 디스크 쓰기 유무 · §3 ⚠ · HYBRID 쪽 결함은 §hyb-outs 로 고침) · 복사 두 무리 (§write-bsy · 첫 복사만 잼) · QEMU-KVM Cirrus Quake 2 0 프레임 · JIT r1 멈춤 (12-13 · 재현 안 됨).
- DOS: 3DBench 587.2 천장 · TopBench · Doom2 가 하드웨어 가상화에서 느림 · Cirrus 에서 하드웨어 가상화가 느림 (커널 MMIO 에뮬 · §5.3) ·
  HYBRID Trio64 Quake 가 HV 의 91 % (판마다 861–985 · 데모가 1 초라 JIT 머무름 몇십 ms 가 그대로 드러남 · 12-15 사용자: 명백한 결함이 아니면 더 안 감 · `bench-results/20261215-triq`).

## 7. 다시 재는 법

- 윈도우: `tools/winbench/osab/osab-campaign.sh <os> <시나리오> <결과> <N> [축…]` → `osab-sum.py <결과>` (os = xp · w98 · w98v).
  마스터 보관본 = `experiments/masters/bench-20261209/` (하니스는 `build/xpbench/` · `build/w98bench/` 를 읽는다).
- DOS: `OSA_VMM=<고정 바이너리> BENCH_INI=… tools/bench-suite.sh -n 3 -a "<축…>" -o <결과> <앱…>`.
- 캠페인 중엔 빌드 금지 — 우리 바이너리를 결과 폴더에 고정 (`<결과>/kvm-vmm` · osab-campaign 은 자동).
- 마스터 · run 사본은 쓰기 가능해야 한다 (읽기 전용이면 게스트 쓰기가 실패 — 12-09 README §5).
- TopBench · Chris 는 결과 화면을 세 판 모두 읽는다 (한 장만 읽지 않는다).
- 다시 재면 §0 의 시점 · 빌드와 해당 절을 바꾸고, 원자료 README 경로를 새 캠페인 폴더로 적는다.

## 8. 최적화 조사 후보 (2026-12-10 · 위 표에서 기계적으로 뽑음)

기준 (사용자 12-10):
- ① 우리 HV 가 QEMU-KVM 보다 5 % 넘게 느림.
- ② 우리 JIT 이 DOSBox 또는 QEMU-TCG 보다 5 % 넘게 느림.
- ③ 우리 HYBRID 가 우리 HV · JIT 중 빠른 쪽보다 20 % 넘게 느림.

«유의» = 중앙값이 기준을 넘고 세 판 범위도 겹치지 않음.  «겹침» = 중앙값은 넘지만 범위가 겹침 (후순위).  뽑는 스크립트 = 12-09 README 폴더의 `table.md` 들을 읽는다.
⚠ 행 (Win98 파일 · 콘솔 단계) 도 조사 대상으로는 넣는다 — 우열 판정에서만 뺀다.

### 8.1 ① HV < QEMU-KVM

| # | 갈래 | 항목 | 우리 HV | QEMU-KVM (구성) | 느림 | 유의 |
|---|---|---|---|---|---|---|
| H1 | XP | 7-Zip b 평점 (MIPS) — 순수 CPU 일 | 3199 | 3381 (기본) · 3460 (rec) | 6–8 % | 유의 |
| H1 | XP | 7-Zip 압축 · 풀기 (ms) | 19509 · 3013 | 17047–17796 · 2681–2802 | 10–14 % · 8–12 % | 유의 |
| H1 | XP | 바쁜 시간 합 (CPU s) | 81.8 | 77.0–77.7 | 5–6 % | 유의 |
| H2 | XP | Quake 2 (fps) | 45.9 | 49.7–50.9 | 8–11 % | 유의 |
| H3 | XP | 복사 49.5 MB (ms) | 1168 | 511 (기본) · 1091 (rec) | 129 % · 7 % | 유의 · 겹침 |
| H3 | XP | 지우기 (ms) | 86 | 67 (기본) | 28 % | 유의 |
| H4 | XP | 창 첫 뜨기 — regedit · fonts · control · notepad (ms) | 267 · 690 · 455 · 140 | 191 · 548 · 416 · 132 | 40 · 26 · 9 · 6 % | 유의 |
| H4 | XP | 창 데운 — fonts · control (ms) | 169 · 140 | 144 · 111 (iot) | 17 · 26 % | 유의 |
| H4 | XP | 부팅 → 첫 표식 (s) | 32.7 | 28.1–28.8 | 14–16 % | 유의 |
| H5 | Win98 std | 창 첫 뜨기 9 종 (ms) | 59–864 | 31–547 | 55–111 % | 유의 |
| H5 | Win98 std | 창 데운 7 종 (ms) | 10–94 | 8–78 | 15–43 % | 유의 |
| H5 | Win98 std | 7-Zip 압축 ⚠ (ms) · 시나리오 전체 (s) | 130246 · 361.9 | 87779 · 322.8 | 48 · 12 % | 유의 |
| H6 | Win98 Cirrus | 지우기 ⚠ (ms) | 19441 | 10158 | 91 % | 유의 |
| H7 | DOS (Trio64 ↔ std) | Heretic demo1 (fps) ⚠ | 2,880.7 | 3,513.4 | 22 % | **닫힘 — 비교 불가** (QEMU 3DAh 뒤집기 · §8.5 H7) |
| H7 | DOS (Trio64 ↔ std) | TopBench (점수) | 108 [108–109] | 121 [120–122] | 12 % | 유의 |

겹침 (후순위): ~~XP 창 cmd 첫~~ (⚠ 닫힘 — osab 의 Sleep(5) 15.6 ms 틱 · 맨 끝 «XP cmd 첫 열기») · calc 첫 · wordpad 첫 · notepad 데운 · Win98 Cirrus 복사 · 풀기 · 7-Zip b 전체 · 제어판 첫 · Win98 std Quake 2 · 지우기 · 풀기 · wordpad 데운.
5 % 안 (후보 아님): DOS Dhrystone · Whetstone · PC Player · Chris · Quake (우리가 2 배 빠름).

### 8.2 ② JIT < DOSBox · QEMU-TCG

| # | 갈래 | 항목 | 우리 JIT | 대조군 | 느림 | 유의 |
|---|---|---|---|---|---|---|
| J1 | XP | 7-Zip 압축 (ms) | 115719 | 101402 (QEMU-TCG) | 14 % | 유의 — 같은 판의 7-Zip b 평점은 JIT 이 1.5 배 빠름 |
| J2 | DOS | TopBench (점수) | 568 | ~~3,943~~ (DOSBox) ⚠ 판독 오류 | — | **닫힘 — 전제가 틀린 판독** (12-14 · §8.7 J2 · 지금 JIT 4,311 ↔ DOSBox 532) |
| — | XP | 메모장 데운 (ms) | 474 | 435 (QEMU-TCG) | 9 % | 겹침 |

### 8.3 ③ HYBRID < max(HV, JIT) × 0.8

| # | 갈래 | 항목 | HYBRID | 빠른 쪽 | 느림 | 유의 |
|---|---|---|---|---|---|---|
| Y1 | XP | 7-Zip 압축 (ms) | 35188 | 19509 (HV) | 80 % | 유의 |
| Y1 | XP | 바쁜 시간 합 (CPU s) | 101.2 | 81.8 (HV) | 24 % | 유의 |
| Y2 | DOS Trio64 | 3DBench (fps) | 587.2 | 892.2 (JIT) | 52 % | 유의 — HV 의 587.2 에 붙음 |
| Y3 | DOS Trio64 | Quake demo2 (fps) | 733.0 | 935.5 (HV) | 28 % | 유의 (demo1 은 13 %) |
| Y4 | DOS Cirrus | PC Player · 3DBench · Heretic (fps) | 437.7 · 493.1 · 564.7 | 788.9 · 750.3 · 911.4 (JIT) | 80 · 52 · 61 % | 유의 |
| Y5 | Win98 std | 메모장 데운 (ms) | 14 | 10 (HV) | 40 % | 유의 (절대 4 ms) |
| — | XP | 창 cmd 첫 (ms) | 71 | 39 (HV) | 82 % | 겹침 |

### 8.4 대조군 설정에 우리를 맞춘 측정

최적화 참조용 — «같은 조건에서 왜 우리가 느린가» 를 가르기 위해 우리를 대조군의 구성에 맞춘다.
- DOS · 우리도 std 카드 (`experiments/ini/tmp/msdoskr-std-bench.ini` (커밋 안 함) = trio64 bench 이미지에 `video = std`) — 2026-12-10 01:53–03:27 · 우리 세 축 × 9 앱 × 3 판
  (81 판 모두 시계 OK · 바이너리 = §5.2 와 같은 07:24 빌드 · 원자료 `bench-results/20261209-xcmp/dos-std/`).  QEMU 칸은 §5.2 의 `-vga std` 값 (같은 카드).

  | 앱 | 우리 HV std | 우리 HYBRID std | 우리 JIT std | QEMU-KVM std | QEMU-TCG std |
  |---|---|---|---|---|---|
  | PC Player (fps) | 2,859.7 | 2,789.1 | 1,122.3 | 2,900.5 | 597.8 |
  | 3DBench (fps) | 587.2 | 587.2 | 901.6 | 587.2 | 109.3 |
  | Doom2 demo3 · demo1 (fps) | 11.0 · 12.0 | 311.5 · 258.7 | 321.3 · 262.5 | 9.0 · 9.7 | 12.0 · 12.9 |
  | Heretic (fps) | 2,825.3 [2,743–2,909] | 2,852.2 | 1,070.7 | 3,513.4 [3,429–3,556] | 63.6 |
  | Quake demo1 · demo2 (fps) | 955.7 · 935.6 | 813.5 · 733.5 | 232.0 · 235.7 | 466.5 · 430.9 | 64.8 · 68.6 |
  | TopBench (점수) | 110 [110–110] | 615 [613–616] | 595 [592–597] | 121 [120–122] | 428 |
  | Chris (점수) | 10,072.1 [9,741–10,591] | 9,557.0 [9,365–10,218] | 1,575.6 [1,575–1,589] | 9,980.5 | 923.3 |

  → 우리 std 와 Trio64 는 모든 앱에서 3 % 안 (std 가 말이 안 되게 느린 곳 없음).  같은 std 카드에서도 **H7 은 그대로**: Heretic 24 % · TopBench 10 % 느림.
    Y2 · Y3 도 그대로 (HYBRID 3DBench 587.2 ↔ JIT 901.6 · Quake demo2 733.5 ↔ HV 935.6).
- DOS · 모든 축 Cirrus 는 이미 있다 (§5.3) — 같은 카드에서 우리 HV 가 QEMU-KVM 보다 PC Player 19 % · Heretic 18 % · Quake 16 % 빠르다.
- XP · Win98 은 디스크 · 화면 장치가 이미 같다.  남은 차이: 칩셋 (우리 i845 · 90s i440fx ↔ QEMU `pc`) · 우리 쪽에만 있는 장치 (DOS ini 의 ne2000 · fluidsynth MIDI).

### 8.5 조사 기록 — HV 축 (2026-12-10 새벽 · 자율 진행)

도구 (커밋에 같이): `KSTAT_PERIOD=<s>` (vCPU 의 KVM 누적 통계 · 주입 벡터별 수 · bsp_only 발화 · bsp_kick 부른 자리를 `[kstat]` 줄로) ·
`tools/winbench/osab/osab-probe.py` (vCPU 스레드 게스트/호스트 사이클 · 명령어 (perf) · 스레드별 CPU · QEMU 는 QMP query-stats 로 같은 KVM 통계) ·
`osab-probe-sum.py` (바쁜 구간별 IPC · exit 이유별 /s) · 시나리오 `scen/xp-h1.txt` (복사 → 7-Zip 압축 → 7-Zip b).
원자료 `bench-results/20261210-probe/` (커밋 안 함).

**H1 (XP 7-Zip · HV < QEMU-KVM 5–6 %)** — 7-Zip b 구간, 3 판씩 (`xp-h1ab/`):

| | 우리 HV | QEMU-KVM |
|---|---|---|
| 7-Zip b (s) | 31.1–31.5 | 29.2–29.6 |
| 게스트 IPC | 0.915–0.918 | 0.928–0.954 |
| vCPU 사이클 중 게스트 몫 | 97.7 % | 99.2 % |
| 사용자 공간 exit /s (io · mmio · signal) | 517 · 427 · 483 | 533 · 12 · 0 |

- 차이 = 게스트 몫 1.5 % (exit 처리) + 게스트 IPC 약 3 %.
- 호스트 쪽 vCPU 시간의 83 % 가 커널 (KVM 왕복) · 우리 코드 14 %.  이 호스트는 vmscape 완화 «IBPB before exit to userspace» —
  게스트를 돌린 뒤의 사용자 공간 exit 마다 IBPB (분기 예측기 비움 → 다시 든 게스트의 IPC 도 깎일 수 있음).  vmscape 완화는 최신 커널의 기본이라 이 PC 만의 사정이 아니다.
- ~~✗ THP (게스트 RAM 2 MB): 효과 없음 (3 판씩 IPC 0.915–0.918 ↔ 0.913–0.927)~~ → **12-16 뒤집힘 (§ram-huge · 기본값이 됨)**.  위 시험은 실제로 큰 페이지를 얼마나 받았는지 적지 않았다
  (받는 양은 호스트 메모리의 조각남에 달렸다).  12-16 에는 판마다 이미지 캐시를 비우고 AnonHugePages 를 같이 적음 — XP · HV · 켬/끔 번갈아 두 판씩 (켬 = 약 490 MB 더 받음):
  7-Zip 압축 17.3 · 17.4 s ↔ 18.9 · 19.2 s · 7-Zip b 30.1 · 28.9 s ↔ 32.1 · 31.0 s.  QEMU-KVM 도 THP 를 끄면 (prctl) 압축이 18.3 → 19.0 s (한 판씩).
  복사 · 풀기는 차이 없음 · JIT 은 차이 없음 (압축 48.8 · 51.0 ↔ 50.9 s · 복사 5 번 × 2 부팅).  ⚠끈 판이 같은 날 오전 캠페인의 우리 HV (압축 17.8–18.2 s) 보다 느린 까닭은 모른다.
  원자료 `bench-results/20261216-ramhuge`.  어플라이언스 커널도 12-16 부터 켬 (`config-fragment` · madvise) — QEMU+OVMF 로 XP 부팅 · 로그온 · 스스로 끄기 확인 · VMM 코드 12 MB 가 모두 큰 페이지 (로그 `[huge]`).  ★실기 속도는 아직 안 잼 (중첩 가상화 안의 비율은 실기를 말해 주지 않는다).
- 신호 exit 483/s 의 출처 (bsp_kick 부른 자리): 장치 쓰기 핸들러 (LAPIC EOI · TPR 의 doorbell 등 — vCPU 스레드 «자기 자신») ~310/s ·
  IRQ 하나에 gsi_spark · lapic_accept 두 번 ~160/s.  → §kick-once (`timer_timerfd.c`): 자기에게 차는 신호 버림 + 안 비운 신호가 있으면 다시 안 보냄 →
  신호 exit 483 → 114/s.  그러나 7-Zip 시간은 그대로 (자기 깨움은 게스트에 들어가기 전 -EINTR 이라 원래 쌌다 · IBPB 도 안 붙는다).
- LAPIC MMIO exit 427/s: vapic (QEMU kvmvapic 포팅) 은 켜져 TPR 자리 44 곳을 패치했다 — 남은 것의 내역은 아래.
- 우리 쪽 다른 스레드 0.13 코어: `vga_render_vbe` 가 가장 크다 — 정지 화면에서도 1024×768×32 프레임버퍼 (3 MB) 를 매 프레임 통째로 다시 그린다
  (바뀐 곳 추적 없음).  QEMU 는 바뀐 VRAM 페이지만 그린다 (이 판은 `-display none` 이라 아예 안 그림).
  그 밖: 하니스 화면 찍기 (`shot_dump_tick` · 벤치에서만) · `postfx_blit`.
- ★A/B (진단 노브 `VBE_RENDER_DIV=60` = 초당 한 번만 그림 · 3 판씩 · `xp-render/`): 게스트 IPC 0.917–0.924 → **0.945–0.948** (QEMU 0.928–0.954) ·
  7-Zip b 31.0–31.2 → 30.1–30.2 s · 7-Zip 압축 18.9–19.0 → 18.1 s · 다른 스레드 0.13 → 0.07 코어.
  → **H1 의 절반 이상 = 정지 화면 통째 렌더가 공유 L3 를 다툼.**  남은 2.5–3 % = 게스트 몫 97.8 ↔ 99.2 % (사용자 공간 exit).
- 남은 exit 의 LAPIC 몫 (`LAPIC_STATS=5`): EOI 100–160/s · ICR 쓰기 20–100/s (XP HAL 의 자기 IPI — DPC · APC 소프트웨어 인터럽트) ·
  그 밖 읽기 = ICR 쓰기의 약 2 배 (전달 상태 비트 폴링) → 자기 IPI 하나 = MMIO exit 3 번.  TPR 은 vapic 으로 0.

**H1 결론 (상의 필요 — 적용 안 함):**
1. VBE 렌더러의 «바뀐 곳만» (KVM dirty log 를 VRAM 슬롯에 — QEMU 방식).  걸리는 것: HV · JIT (ring 0 VM) 의 VRAM 쓰기 경로가 달라 엔진마다
   따로 · AMD 는 PML 이 없어 화면 전체를 매 프레임 바꾸는 게임에서 페이지마다 쓰기 보호 폴트 (1024×768×32 = 768 페이지 × 60 Hz).
   정지 화면의 이득 = 위 A/B (약 3 %) + 전력.  여러 장 단위 적응 (대부분 더러우면 잠시 끔) 이 하나의 안.
2. LAPIC 을 커널로 (split irqchip) — EOI · ICR 이 커널 안에서 끝나 사용자 공간 왕복 (+ vmscape IBPB) 이 없어진다.  in-kernel irqchip 미사용은 잠정 선택
   (CLAUDE.md) — 바꿀지는 사용자 결정.
3. 적용한 것: §kick-once (신호 exit 483 → 114/s) — 시간 효과는 잡음 안이지만 헛 왕복을 없앤 것이라 남김.

**H2 (XP Quake 2 soft · HV < QEMU-KVM 7 %)** — `scen/xp-h2.txt` (Q2 만) · 3 판씩 (`xp-h2/`): 우리 HV 47.4–47.6 fps · QEMU-KVM 50.9 (세 판 같음).

| Q2 구간 (/s) | 우리 HV | QEMU-KVM |
|---|---|---|
| 게스트 사이클 몫 | 91.0–91.3 % | 96.1–96.2 % |
| 주입 (클럭 1 kHz — Q2 가 timeBeginPeriod(1)) | 1 082 | 1 070 |
| io exit (양쪽 사용자 공간) | 5 160 | 5 130 |
| LAPIC MMIO exit | 1 220 | 15 |
| 신호 exit | 1 073 | 0 |

- 틱마다 사용자 공간 왕복 두 번이 더 붙는다: 타이머 스레드의 신호 (KVM_RUN 끊기) + EOI 쓰기.  QEMU 는 커널 LAPIC 이라 둘 다 커널 안에서 끝난다.
- ✗ 렌더 다툼 아님: `VBE_RENDER_DIV=60` 3 판 47.1–47.3 fps (그대로).
- 우리 JIT_ONLY 는 같은 판 51.0 fps — 틱 · EOI 가 함수 호출이라 왕복이 없다.
- exit 당 비용도 우리가 크다: 게스트 밖 몫 ÷ exit 수 ≈ 10 µs ↔ QEMU ≈ 5 µs.  vCPU 스레드 호스트 쪽 perf (`xp-h2/hv-perf/` · Q2 구간만):
  가장 뜨거운 커널 지점 하나가 호스트 표본의 21 % — 호출 사슬이 KVM_RUN ioctl 의 시스템콜 복귀 경로라 vmscape «IBPB before exit to userspace» 로 보인다
  (root 없이 심볼을 못 풀어 추정).  우리 코드 (사용자 공간) 는 다 합쳐 수 % — 처리 코드보다 «사용자 공간으로 나오는 횟수» 가 값이다.
- 결론: 근본은 H1 과 같은 사용자 공간 LAPIC (상의 항목 2) · 1 kHz 클럭을 쓰는 앱 (게임 · 멀티미디어) 에서 커진다.

**H3 (XP 파일 복사 · HV < QEMU-KVM)** — `scen/xp-h3.txt` (복사 · 지우기 × 3) · 2 판씩 (`xp-h3/`):

| (ms) | 우리 HV | QEMU 기본 (writeback) | QEMU rec (cache=none) |
|---|---|---|---|
| 첫 복사 (원본을 디스크에서) | 1147–1434 | 712–714 | 1064–1110 |
| 두·세 번째 복사 (쓰기 위주) | 418–589 | 278–307 | 288–364 |
| 지우기 | 37–75 | 36–48 | 40–70 |

- 지우기는 이번엔 차이 없음 (12-09 의 86 ↔ 67 은 판 사이 흔들림 안).  복사는 쓰기 위주에서도 cache=none QEMU 보다 1.4–1.6 배.
- vCPU 스레드 상태 표본 (`osab-syscall-sample.py` · /proc stat 1 ms): 복사 중 D (디스크 대기) 1–12 % · 나머지는 R (실행) 과 S (HLT 파크).
  → 동기 I/O 가 vCPU 를 막아서가 아니다 — 바쁜 시간 자체가 길다.
- exit 출처 (`KSTAT_PERIOD` 의 `port=` · `mm=` — 구간별 포트 · MMIO 주소 상위): 디스크 IRQ 하나에 사용자 공간 exit 약 12 번 —
  virtio ISR 읽기 1 · notify 쓰기 1 · LAPIC EOI 2.5 · ICR 읽기 3 (전달 상태 폴링) · ICR 쓰기 1.5 (자기 IPI = DPC) · vapic poll (포트 7Eh) 3.5.
  QEMU 는 ISR 읽기만 사용자 공간 (notify = ioeventfd · 나머지 = 커널 LAPIC · vmcall).  PM 타이머 (608h · IRQ 당 4) 는 양쪽 같다.
- 결론: H1 · H2 와 같은 뿌리 (사용자 공간 LAPIC) + virtio notify 가 exit.  (관측: LPT 상태 379h 를 몇 초마다 1 초에 6 천 번 읽는 덩어리 — XP parport · 대조군에도 LPT 가 있어 차이 원인은 아님.)

**H1–H3 공통 — 상의 필요 (적용 안 함):**
1. **split irqchip** (커널 LAPIC · 우리는 PIC · IOAPIC · PIT 유지 — `KVM_CAP_SPLIT_IRQCHIP`): EOI · ICR · TPR · vapic poll · LAPIC 타이머가 커널 안에서 끝난다.
   H1 의 남은 2.5 % · H2 의 7 % · H3 의 큰 몫이 한 번에 걸린다.  걸리는 것: LAPIC 상태 직렬화 (KVM_GET/SET_LAPIC) · 스냅샷 · HYBRID 의 JIT 쪽 LAPIC 과 상태 주고받기 ·
   우리 LAPIC 의 검증 라벨 · 정밀 에뮬과의 관계.  CLAUDE.md 의 «in-kernel irqchip 미사용 = 잠정 선택» 을 바꾸는 일이라 사용자 결정.
2. 사용자 공간 LAPIC 을 두고 줄이는 부분 안 (1 이 아니면): ⓐ LAPIC 페이지를 읽기 전용 메모리 슬롯으로 (읽기는 exit 없이 RAM · 쓰기만 exit — ICR 읽기 3/IRQ 가 사라짐 ·
   대신 읽히는 값을 늘 RAM 에 비춰야 하고 TMCCT 같은 시간 값은 못 씀) · ⓑ EOI 를 coalesced MMIO 로 (다음 exit 에 처리 — 막혀 있던 낮은 우선 IRQ 의 배달이 다음 exit 까지 늦을 수 있음).
   둘 다 의미론을 건드려 1 보다 나은지 따져야 한다.
3. virtio-blk 를 ioeventfd + 별도 스레드 (비동기 완료) 로: notify exit 이 사라지고 디스크 복사가 vCPU 밖으로.  스냅샷 (진행 중 요청 비우기) · IRQ 를 다른 스레드에서 올리기 · HYBRID 와의 관계를 정해야 한다.

**H4 (XP 창 첫 뜨기 · 부팅)** — `scen/xp-h4.txt` (로그온 + 1 회차 실행만) · 2 판씩 (`xp-h4/`):
- ★**구성 어긋남 발견**: 벤치 ini (`experiments/ini/p4/xb-xp.ini`) 는 «NIC · 사운드 없음» 이 의도인데 머신 기본값이 NE2000 (nic1) · fluidsynth (midi_out) 를 넣고 있었다
  (로그 `[setup_cfg] devices: … nic1=ne2000`) — QEMU 축은 `-nic none`.  XP 의 NE2000 드라이버가 부팅 중 2 초 동안 버퍼를 포트로 훑는다 (c080–c090 · 초당 약 10 만 io exit) ·
  뒤로는 `ne2k_rx_poll` 100 Hz.  → ini 에 `nic1 = none` · `midi_out = none` (12-10).  **12-09 의 XP 우리 축 숫자는 이 장치가 있는 채로 쟀다** (§2 — 다시 재면 바뀜).
  Win98 ini 는 원래 nic1 = none · SB16 은 QEMU 축에도 있어 맞음.
- 부팅 → 첫 표식 (s · 앞 sleep 22 s 포함): 우리 HV 32.0–32.4 → NIC 뺀 뒤 30.3–30.7 · QEMU-KVM 28.5–29.5.  남은 1.5 s 는 게스트 앞 단계 — VMM 이 게스트를 돌리기 전 1.8 s
  (`[boot-t]`: 호스트 디스크 훑기 70 → 620 ms · 빈티지 POST 화면 700 → 1700 ms).  제품 UX 단계라 «느림» 이 아니다 — 게스트 부팅 자체는 같은 수준.
- 창 첫 뜨기 (ms · NIC 뺀 2 판 ↔ QEMU 2 판): regedit 196–202 ↔ 191–195 · fonts 217–228 ↔ 446–477 (우리가 빠름) · notepad 139–144 ↔ 132 · control 458–475 ↔ 383–397 (남는 차이 ~20 %).
  12-09 의 regedit 40 % · fonts 26 % 는 첫 뜨기 판 사이 흔들림 (디스크 캐시 상태) 이 컸던 것 — 3 판 중앙값으로도 첫 뜨기는 흔들린다.  control 은 H1–H3 와 같은 exit 꼴로 보고 따로 파지 않는다.

**H5 (Win98 std 창 첫 뜨기 · 7-Zip 압축)** — `scen/w98-h5.txt` (로그온 · 1 · 2 회차 · 복사 · 압축) · w98v (std + vmdisp9x) · 2 판씩 (`w98v-h5/`):
- 압축은 128 MB 에서 페이징 — IDE PIO (1F0h 데이터 포트) exit 초당 ~9 만 · 판 전체 exit 수는 양쪽 같다 (1 900–2 000 만).  이 구간 게스트 몫 2–6 % (양쪽) — 시간은 exit 처리.
- vCPU 사이클 (perf stat · 정상 구간 2 초당): 사용자 1.0 · 커널 6.2 · 게스트 0.12 Gcyc · 사용자 IPC 0.33 → exit 당 사용자 공간 ≈1 800 명령 ≈1.5 µs.
  19 M exit × 1.5 µs ≈ 판 전체 차이 (~30 s) 와 맞는다.  사용자 공간 프로파일은 평평 — 루프 머리 (스냅샷 · UI 정지 문 · 디버그 감시 · 바인딩 · 부트 표시) ~30 % ·
  명령 바이트 디코드 (`kvm_io_is_string` — 페이지 표 걷기) ~10 % · exit 처리 · push/pull 나머지.  (DESIGN-HV-EXITS §3b 의 «유저스페이스 ≈1.7 µs · 고르게 퍼짐» 과 같은 것.)
- ✅ **적용 (12-10):** `§vm-quick` (vcpu.c · `HV_QUICK=0` 이면 끔) — VM 프라이머리에서 IO · MMIO exit 를 처리한 뒤 루프 머리가 할 일이 없으면 곧장 다음 VM 스텝.
  머리로 가는 조건 = IRQ dirty · 리셋 요청 · 신호로 끊긴 진입 · UI 정지 · 스냅샷 · 엔진 바꾸기 · 기록/재생 · vCPU 자신의 bsp_kick (`g_vcpu_self_kick` — §kick-once ① 이
  버린 자기 신호의 짝) · 64 번마다.  exit 처리 자체 (배달 확인 · vcpu_handle_exit · push/pull) 는 그대로.
  `§io-keep-rax` (vm.h · `HV_IO_KEEP_RAX=0`) — KVM 은 IN 결과를 PIO 버퍼에서 싣고 OUT 값도 버퍼에 있으니 단일 접근 뒤 RAX 를 늘 되돌린다 → 문자열 판별 디코드가 필요 없다.

| 판 전체 (게스트 s) | 압축 (ms) | 복사 (ms) |
|---|---|---|
| 예전 HV 260.8–269.7 | 103 076–112 568 | 44 895–45 214 |
| §io-keep-rax 만 258.3 | 102 472 | 44 977 |
| 둘 다 237.0–238.4 | 83 593–90 600 | 51 477–51 532 |
| QEMU-KVM 233.7–234.8 | 79 540–90 873 | 57 431–58 104 |

  복사가 늘어난 것은 회귀가 아니다: 그 구간의 초당 exit 는 90.0 → 94.5 k 로 빠른데 exit 총수가 396 → 475 만 — 판 전체 수는 같으니 게스트의 페이징 일이
  압축에서 복사 쪽으로 옮겨 갔다 (Win98 캐시 · 스왑 타이밍).  판 전체 시간이 척도.
  창 첫 뜨기는 거의 그대로 (제어판 850–879 → 767–778 · QEMU 572–575) — 남은 차이는 따로.
- 검증: gate-quick 전부 통과 (tcpustr · tcpuv86p 포함) · XP 7-Zip 시나리오 정상 (7-Zip b 31.2 s · 예전과 같음) · DOS trio64 HV 5 앱 판정 OK
  (Heretic 2 852 · Quake 963 (+3 %) · PC Player 2 818 · 3DBench 587 · TopBench 112 (108 →)).

**H7 (DOS Heretic · TopBench · HV < QEMU-KVM std)** — trio64 bench ini · HV_ONLY (`dos-h7/`):
- **Heretic = 귀선 폴링의 충실도 차이 (성능 결함 아님).**  데모 중 exit 의 절반이 3DAh (입력 상태 1) 읽기 (초당 ~4.3 만).  QEMU std VGA 는 3DAh 를 읽을 때마다
  비트 0 · 3 을 뒤집는다 (`st01 ^= ST01_V_RETRACE | ST01_DISP_ENABLE` — 실기 타이밍이 아님) — 게임의 «비트가 바뀔 때까지» 고리가 한두 번 읽기로 끝난다.
  우리는 빔 위치로 답한다 (86Box 계보).  진단 노브 `VGA_3DA_QEMU=1` (vga_regs.c · 제품 경로 아님) 로 QEMU 처럼 뒤집으면 데모 2.25 → 1.26 s (fps 환산 ~5 090 —
  QEMU 3 513 보다 빠름).  3DAh 페이싱 (`VGA_STAT_PACE_NS=0`) 은 영향 없음.  → 귀선을 폴링하는 DOS 게임의 우리 ↔ QEMU 비교는 같은 일을 잰 것이 아니다.
- **TopBench**: 비디오 읽기 시험이 텍스트 VRAM (B8000 한 줄) 을 `rep` 문자열로 읽는다 — KVM 이 원소마다 사용자 공간에 MMIO 읽기를 묻는다
  (`mmio_exits` 2 초에 46 만 · VM exit 는 1.4 만).  QEMU std 도 텍스트 모드 창은 MMIO (chain-4 일 때만 직접 사상) 라 같은 왕복.
  §vm-quick 으로 108 → 111–112 (QEMU 121).  남은 8 % = 왕복 한 번의 값.  후보 (상의): 텍스트 · 평면 모드의 «읽기» 를 직접 사상할 수 있는 경우 (래치 · 홀짝 배치에 달림 — VRAM 배치 분석이 먼저).

**H6 (Win98 Cirrus 지우기 19.4 ↔ 10.2 s)** — `scen/w98-h6.txt` (복사 · deltree 만) · w98 (Cirrus) · 2 판씩 · §vm-quick 들어간 바이너리 (`w98-h6/`):

| (ms) | 복사 | 지우기 | 복사+지우기 | 판 전체 (게스트 s) |
|---|---|---|---|---|
| 우리 HV | 49 411–49 490 | 307–309 | 49 718–49 799 | 88.1–88.9 |
| QEMU-KVM | 38 955–39 228 | 13 192–13 344 | 52 147–52 572 | 85.8–86.2 |

- 단계 하나씩은 크게 갈리지만 (우리 지우기 0.3 s · QEMU 13 s) 두 단계 합은 우리가 5 % 빠르다 — Win98 의 디스크 쓰기 미루기 · 페이징이 어느 단계에 떨어지느냐의 차이.
  H5 의 압축 ↔ 복사 옮김과 같은 꼴.  12-09 판의 «지우기 19.4 s» 도 이것 (그 판은 압축 · 첫 창 뒤라 캐시 상태가 달랐다).
- 복사 구간의 우리 exit 꼴 = H5 와 같다 (1F0h PIO 초당 ~8.8 만 · insn_emulation 이 그 몫).  판 전체 +3 % → 기준 (5 %) 안.  ✅ 닫음.
- ★교훈: Win98 디스크 단계 (복사 · 지우기 · 압축) 는 따로 보면 안 되고, 같은 시나리오의 단계 합 · 판 전체로 본다.

### 8.6 조사 기록 — HYBRID 축 (2026-12-10 아침 · 자율 진행)

**Y2 (DOS 3DBench · HYBRID 587.2 ↔ JIT 901.6)** — 성능 결함 아님 · 점수가 CPU 속도를 재지 않는다:
- HV 판 벤치 중 exit 초당 ~3 000 (전부 IRQ0 1 kHz 의 EOI · 20h) · MMIO 0 · HLT 0 — 게스트는 네이티브로 돈다 (`KSTAT_PERIOD=1`, trio64 bench ini).
- 그런데 점수는 HV · HYBRID · QEMU-KVM 6 판 모두 **정확히 587.2** — CPU 묶임이면 판마다 흔들려야 한다.  점수가 게스트 시계 (1 kHz IRQ0) 에 묶인 값.
- 세 엔진 모두 벤치 30 s 동안 IRQ0 올림 수가 같다 (HV 26 147 · JIT 26 200 · HYBRID 25 967 · 잃음 0–2 · `[bmark-t]`).  JIT 의 더 높은 점수는 IRQ 수가 아니라
  배달 시점 (블록 경계) 등 시계 «모양» 차이로 보인다 — DESIGN-HYBRID 의 «JIT_PACE=0 이 Max 보다 7 배 낮음 · 미해명» 과 같은 갈래 (JIT 축 충실도 문제).
- → HYBRID 가 HV 에 머문 것은 맞는 판정 (exit 폭풍 없음).  Y2 는 HYBRID 성능 목록에서 뺀다.  남은 일 = JIT 에서 3DBench 점수가 왜 시계를 벗어나는지 (JIT 충실도 · 후순위).

**Y3 (DOS Quake demo2 · HYBRID 733 ↔ HV 935)** — 원인 파악 · ★상의 필요 (판정 창 길이는 사용자 결정 11-30):
- 타임데모 1.3 s 동안 HYBRID 가 HV ↔ JIT 을 0.5 s 에 26–100 번 오간다 (`HYB_FX_LOG=400 HYB_METER=500`).  HV→JIT 근거 창 (1 ms) 은
  «지금 1 000 µs · JIT 이었다면 190–290 µs» — perf 게스트 몫 3–6 %.  같은 장면 HV_ONLY 는 게스트 40–63 % · JIT_ONLY 는 실제로 4 배 느리다 (231 fps).
- ✗ (12-10 정정 — 아래 «Y3 후속») 처음 적은 원인 «HYBRID 의 HV 창만 느린 까닭 = 전환이 남기는 데우기»: KVM `pf_fast` 초당 1.9 만 (HV_ONLY 0 — 더티 로그가 전환마다 다시 쓰기 보호한 페이지의 첫 쓰기) ·
  in-kernel exit (`kx`) 초당 35 만.  잰 왕복 비용 C_rt (§hyb-rt · 27–37 µs) 에는 이 몫이 없다 → 손해 문턱을 늘 넘는다.
- 시험 (trio64 bench ini · HYBRID · 한 판씩):

  | 노브 | Quake demo2 | Quake demo1 | Doom2 (realtics · 폭풍 장면) |
  |---|---|---|---|
  | 기본 (HV 창 1 ms) | 729–739 | (12-09: 813.5) | 516 |
  | `HYB_K_PCT=1000` · `2000` | 822 · 859 | | |
  | `HYB_FX_WARM=1` · `3` · `8` (새 노브 · 전환 뒤 HV 창 N 개 판정 빼기) | 792 · 831 · 837 | | |
  | `HYB_FAST_HV_US=3000` · `8000` | 876 · **902** | **928** | 515 |
  | HV_ONLY | 908–931 | 956 | — |

- 제안 (사용자 결정): ① HV 판정 창 1 → 8 ms (Doom2 폭풍 반응 그대로 · 반응 +7 ms) 또는 ② C_rt 에 «돌아온 HV 의 데우기» (전환 뒤 첫 창들의 pf · kx 증가분) 를 넣기.
  `HYB_FX_WARM` 은 기본 0 (동작 그대로) 으로 남겨 둔다.

**Y4 (DOS Cirrus PC Player · 3DBench · Heretic · HYBRID < JIT)** — 원인 파악 · ★상의 필요 (Y3 와 같은 판정 창 문제의 반대쪽):
- Cirrus 는 A0000 쓰기가 HV 에서 exit (HV_ONLY PC Player 94 fps · JIT 789).  HYBRID 는 프레임마다 계산 구간 (JIT 1 ms 창이 «계산 루프» → HV) 과
  블릿 구간 (HV 1 ms 창이 폭풍 → JIT) 을 오간다 — PC Player 0.5 s 에 164 번 (≈ 프레임마다 왕복).  왕복마다 HV 블릿이 판정까지 exit 로 돌고 데우기도 치른다.
- 시험 (HYBRID · 한 판씩 · 새 노브 없이 기존 노브만):

  | 노브 | PC Player Cirrus | 3DBench Cirrus | Heretic Cirrus (fps) | Quake demo2 trio64 | Quake demo1 trio64 | Doom2 trio64 (realtics) |
  |---|---|---|---|---|---|---|
  | 기본 (JIT→HV 짧은 창 1 ms · HV 창 1 ms) | 412–438 | 495 | 530 | 729–739 | 813 | 516 |
  | `HYB_FAST_SHORT_US=4000` | 654 | | | | | |
  | `HYB_FAST_SHORT_US=8000` | **722** | **738** | **835** | 573 ✗ | 591 ✗ | 517 |
  | `HYB_FAST_HV_US=8000` | 177 ✗ | | | **902** | **928** | 515 |
  | 둘 다 8000 | 535 | 533 | 662 | 899 | | |
  | 참고: JIT_ONLY · HV_ONLY | 789 · 94 | 750 · 62 | 911 · 138 | 231 · 931 | 236 · 956 | |

- 짧은 창을 늘리면 Cirrus 가 JIT 에 붙고 (Y4 해결) Quake 는 JIT 에 오래 머물러 나빠진다 · HV 창을 늘리면 반대.  둘 다 늘리면 중간.
  → 창 길이로는 한쪽을 잃는다.  근본은 «왕복의 진짜 비용» (전환 동작 27–37 µs 만이 아니라 돌아온 엔진의 데우기 — HV 는 더티 로그 쓰기 폴트 · JIT 은
  번역 · 블릿 구간을 HV 로 판정까지 도는 몫) 을 §hyb-rt 문턱에 넣는 것.  설계 결정 (D4 · §hyb-fast · §hyb-rt 는 사용자 결정) 이라 기본값은 그대로 둔다.

### 8.7 조사 기록 — JIT 축 (2026-12-10 아침 · 자율 진행)

**J2 (DOS TopBench · JIT 568 ↔ DOSBox 3 943)** — ⚠ **12-14 정정: DOSBox 쪽 숫자가 모두 판독 오류였다** (아래 «★12-14») · JIT 쪽 개선 (568 → 4 290) 은 그대로 유효:
- ★**12-14 정정 (ddd1526e8 · `bench-results/20261213-full/README.md` §6-3)**: TopBench 는 점수를 같은 자리에 다시 쓰는데 짧아진 점수 뒤에 예전 숫자가 남는다
  (화면 «2749» = 274 + 찌꺼기 «9» · 커서 밑줄이 그 칸 밑).  `tb-series.py` 는 그 찌꺼기까지 읽었다 — 판 안 점수 자릿수가 바뀌는 DOSBox 만 걸리고 우리 · QEMU 축은 영향 없음.
  이제 커서 칸에서 끊고 커서가 보인 장만 쓴다.  같은 화면들을 되읽은 DOSBox 판 중앙값: `j2s` 390 · 674 · 760 · `j2t` 361 · 470 · 793 (아래 옛 숫자 대신).
  → «0.54» · «0.965» 는 틀렸다: `j2s` 우리 JIT 2 453 ↔ DOSBox 674 = **3.6 배** · `j2t` 4 302 ↔ 470 = **9.2 배**.  (두 묶음 #1 의 DOSBox 는 코어 묶기 경쟁으로 일부만 묶인 판 — b75b92e8d.)
  12-14 정본 대조 (묶기 고친 판 · 각 3 판 × 커서 확인 장): Trio64 우리 JIT 4 311 ↔ DOSBox 532 [456–706] (**8.1 배**) · Cirrus 966 ↔ 638.
  ∴ J2 는 처음부터 «JIT < DOSBox» 가 아니었을 가능성이 크다 (12-09 DOSBox 화면은 커서가 안 보여 되읽을 수 없음).  아래는 그때 기록 그대로.
- 점수 고리 = 틱 동기 HLT 두 번 → 다음 틱까지 작업 (`call ed33`) 반복 수.  JIT_PROF 의 상위 두 블록 (66 %) 은 그 HLT 대기라 비용이 아니다.
  작업 중 장치 읽기 초당 ~60 만 (텍스트 VRAM B8000 · `es:` 접두 명령 섞음 + rep 문자열) — 블록 f904 는 명령 몫 19 % 에 시간 28 %.
- 페이서 탓 아님: `JIT_PACE=0` 610 (기본 563).
- perf (`JIT_RING0=0` · vCPU 스레드 · addr2line): `str_token` 16 % — 그중 3/4 가 원소 크기로 나누는 64 비트 나눗셈 셋.
  나머지는 원소마다의 장치 경로 (`jit_pace_rep_cap` · `region_for` · `vga_mem_write_byte` · `mmio_over_direct` · `vga_mem_read_byte` · `s3v_mmio_at_b8000` ·
  `dsl_str_mmio_tick` · `vga_window_decodes` …) 가 고르게 퍼짐.
- ✅ **적용 §strtok-shift** (handlers.c): 나눗셈 → 시프트 (esz 는 1·2·4·8).  TopBench JIT 563 · 563 → 601 · 593 (+6 %).  gate-quick 통과.
- ✅ **12-11 묶음** (링 0 표본 `R0_PROF` 으로 한 번 재고 고침 · TopBench JIT SeaBIOS 580 → 2 438–2 462):
  §id-refill (PG=0 의 살아 있는 항등 항목을 느린 길마다 다시 채우던 것 — 표본의 ~45 %) 829 ·
  §dev-copy-run (장치 원천 REP MOVS 를 원소 순서 그대로 런으로 · 비우기 수가 바뀌면 멈춤) 861 ·
  §rep-cap-div · 이정표 고리 · §win-live (VGA 창 디코드 검사를 바이트 → 접근마다) 1 159 ·
  §bwin-bulk (S3 B 창 = B8000 에 벌크 라이터가 없어 REP 쓰기가 원소마다 사양되던 것) 1 805 ·
  §scan-last (CMPS/SCAS 플래그를 멈춘 원소에 한 번) 2 430.  gate-quick 통과 · Win98 JIT 메모장 ×40 옛/새 번갈아 두 쌍 73.1/82.8 · 80.7/74.5 ms (차이 없음).
- ★**DOSBox 점수는 한 판 안에서 반복마다 1 000 ~ 9 400 을 오간다** (cpu_cycles=max · 2 초 간격 화면).  판 끝 한 장 (예전 규칙) 은 그 수열에서
  아무거나 집은 것이었다 — 같은 날 판 끝 값 2 074 · 1 050 · 7 333 · 1 577 · 6 645 · 7 319.
  ⚠ 12-14: 이 범위와 판 끝 값들은 찌꺼기 숫자가 섞인 판독 — 커서 확인 장으로는 75 ~ 9 029 (대부분 세 자리) · 판 중앙값 361–793.  «판 안 반복 중앙값» 규칙 자체는 그대로 쓴다.  ∴ TopBench 대조 규칙 = **한 판 안 반복 점수의 중앙값**
  (bench-app `series 20 2` → `tools/tb-series.py` — 글자 칸 본보기 판독 · 사람 대조 31 장 일치).
- 그 규칙의 같은 날 대조 (`20261211-j2s/`, 각 3 판 × 20 장): 우리 JIT 2 472 · 2 439 · 2 453 (판 안 범위 ±0.3 %) ↔ DOSBox 4 200 · 4 574 · 4 652 → **0.54**.  ⚠ 12-14 되읽기: DOSBox 390 · 674 · 760 → 우리가 3.6 배.
  (앞서 바깥 창 캡처 (xwd) 로 찍은 DOSBox 한 판은 눈으로 읽어 중앙 ~2 870 — 캡처 경로가 다르고 한 판뿐이라 맞춰지지 않았다.)
- ✅ **12-12 §tvga** (vga_mem.c — 텍스트 창 B0000/B8000 의 판정을 `vga_mem_ept_update` 에서 굳히고 원소는 옛 길의 평면 몫
  `vga_read_planar`/`vga_write_planar` 를 그대로 부른다 · 노브 `VGA_FASTTEXT=0|1|2` · 자가 검사 4.4 억 바이트 불일치 0) 2 455 → 3 700 ·
  폭별 원소 고리 (가변 폭 memcpy 호출 · `len % esz` 나눗셈) · `s3v_mmio_at_b8000` 검사 순서 3 920 ·
  §scan-fast (REPE CMPS 첫 다른 바이트 · REPNE SCASB memchr — 플래그는 멈춘 원소에 한 번) 4 290.  gate-quick 통과.
- 같은 날 대조 (`20261211-j2t/`, 각 3 판 × 20 장): 우리 JIT 4 302 · 4 280 · 4 302 ↔ DOSBox 3 726 · 4 815 · 4 451 → **0.965**
  (DOSBox 는 판 중앙값끼리도 ±13 % 흔들린다).  ⚠ 12-14 되읽기: DOSBox 361 · 470 · 793 → 우리가 9.2 배 · 판 중앙값끼리는 2.2 배 차이로 흔들린다.

**J1 (XP 7-Zip 압축 · JIT 115.7 s ↔ QEMU-TCG 101.4 s)** — 원인 미확정 · 가설 하나 기각:
- 단서: 7-Zip b 압축 속도가 사전 크기에 따라 JIT 만 크게 떨어진다 (사전 4 → 32 MB: JIT 964 → 422 KB/s = 0.44 · QEMU-TCG 585 → 414 = 0.71 · HV 3 170 → 2 385 = 0.75).
  작은 사전에선 JIT 이 TCG 보다 1.6 배 빠르고, 큰 사전 (= 압축 -mx5 의 작업 영역) 에서 따라잡힌다.
- ✗ 기각: 소프트 TLB 크기 (4 096 칸 = 16 MB 범위).  16 384 칸 시험 바이너리 (`TLB_N` · DSL 마스크 셋 — 커밋 안 함) vs 기본, XP JIT `scen/xp-h1.txt` 2 판씩:
  압축 111.8 · 110.1 s ↔ 111.6 · 108.6 s · 7-Zip b 평점 1 261 · 1 276 ↔ 1 251 · 1 234 — 차이 없음 (`j1-base/` · `j1-tlb16k/`).
- 남은 후보 (다음에 잴 것): 큰 작업 영역에서 접근마다 붙는 몫 — TLB 항목 64 B 가 접근마다 캐시 줄 하나를 더 끌어오는 것 (16 KB 넘는 표 · 256 KB) ·
  A/D 비트 · 쓰기 감시 (`dc_note_write`) 같은 쓰기 경로 검사.  `JIT_RING0=0` + perf 로 압축 구간만 따로 떠서 가른다.

**Y3 후속 (12-10 · 사용자: «HV 에 계속 있었으면 안 치를 비용은 대조에서 빼야» · «양쪽 다 치르는 일은 같이»)**
- 데우기 폴트 크기를 먼저 쟀다 (`HYB_FX_LOGALL` — HV 판정 창마다 kx · pf · 진입 뒤 시간).  Quake demo2 HYBRID HV 창 3 243 개로
  «KVM_RUN 안 비게스트 시간» 을 회귀: 폴트 0.08 µs/번 (빠른 경로) · 커널 안 exit 0.96 µs/번 · 사용자 exit 8.1 µs/번.  전환 직후 창도 폴트 ~64 개 ≈ 5 µs —
  **데우기는 판정을 못 바꾼다.**  진입 뒤 12 ms 넘고 폴트 ~0 인 창도 13/13 이 JIT 으로 갔다.
- 진짜 빠진 항 = «JIT 이었다면» 에 커널 안에서 끝나는 exit (coalesced PIO 등 · 1 ms 창에 600–800 개) 가 없었다 — JIT 에서도 장치 접근으로 그대로 치르는 일.
  `§fx-kxjit` (`HYB_FX_KXJIT_NS` · 기본 0 = 예전 그대로): «JIT 이었다면» += (kx − 사용자 exit − 폴트) × 값.
- 네 앱 (HYBRID · 한 판씩 · Doom2 는 세 판):

  | HYB_FX_KXJIT_NS | Quake demo2 trio64 | PC Player Cirrus | Doom2 trio64 (realtics) | Heretic Cirrus (realtics) |
  |---|---|---|---|---|
  | 0 | 698 | 434 | 508 · 517 · 508 | 170 |
  | 300 | 781 | 423 | 504 | 174 |
  | 1000 | **895** (HV 908–931) | 421 | 536 · 538 · 520 (+3–4 %) | 173 |

  → Quake (Y3) 풀림.  Cirrus (Y4) 는 이 항과 무관 (그쪽은 JIT → HV 짧은 창의 판정).  Doom2 가 조금 늦어진 까닭 (추정): 그 폭풍의 커널 안 exit 은
  coalesced MMIO (VGA 창 쓰기) 이고 JIT 에선 직행 썽크라 접근당 1 µs 보다 훨씬 싸다 — 상수 하나로는 포트와 창을 같이 못 맞춘다.
  다음 = KVM 통계 io_exits · mmio_exits 로 커널 안 exit 을 포트 / MMIO 로 갈라 값을 따로.

**Y3 해결 — §fx-share (12-10 · 사용자: «JIT 으로 가도 같은 장치 함수 호출인데 왜 추정이어야 하나»)**
- 잰 것 (Quake demo2 · JIT_ONLY · `[hyb-cb]` 새 줄 = 장치 함수 시간): 장치 함수 자체는 접근당 20–40 ns (타임데모 300 ms 창에 1–2 ms).
  단일 포트 I/O 의 JIT 전체 비용은 PIT 폴링 구간 (`in al,40h` 고리 · 300 ms 에 26.5 만 번) 에서 접근당 ~1.13 µs — 장치 함수 20 ns 를 빼면 JIT 전달 경로
  (IN/OUT 곁출구) ~1.1 µs.  VGA 창 쓰기는 직행 썽크.
- 판정을 셋으로: ① 장치 함수 몫은 공통 — HV 의 coalesced 링 비우기 (`kvm_coalesced_drain`) 시간이 처리기 시간 (공유분) 에 빠져 HV 쪽에만 있었다 → 넣음 (kvm.c).
  ② 전달 비용만 엔진별 — «JIT 이었다면» += coalesced 포트 쓰기 × HYB_CJIT_NS (1 000 · 잰 값과 맞음) + coalesced MMIO 쓰기 × `HYB_FX_CMM_NS` (50).
  ③ 게스트 계산 × k 만 추정으로 남는다 — k 는 그대로 (5) 두고도 풀렸다.  `HYB_FX_COAL=0` = 예전.  (앞의 `HYB_FX_KXJIT_NS` 는 기본 0 그대로 · 쓰지 않음.)
- 결과 (HYBRID · 한 판씩 · Doom2 두 판):

  | | Quake demo2 | Quake demo1 | PC Player Cirrus | Doom2 (realtics) | Heretic Cirrus (realtics) |
  |---|---|---|---|---|---|
  | 예전 (`HYB_FX_COAL=0`) | 729 | 838 | 424 | 510 · 506 | 171 |
  | §fx-share (기본) | **896** | **895** | 430 | 508 · 511 | 171 |
  | 참고 HV_ONLY | 908–931 | 956 | 94 | — | 138 fps 꼴 |

  Quake 는 HV 에 붙고 Doom2 · Cirrus 는 그대로.  Y4 (Cirrus) 는 이 판정과 무관 — JIT → HV 짧은 창 쪽 (남음).  Windows 게스트 (XP · 98 HYBRID) 는 아직 안 돌림.
- Windows 확인 (12-10 · HYBRID · `share-win/` · 같은 바이너리에 `HYB_FX_COAL` 1 ↔ 0 · ★첫 판은 핀 폴더 깊이를 잘못 잡아 예전 바이너리로 돌아 버림):

  | | 7-Zip 압축 (s) | 7-Zip b (s) | 판 전체 (게스트 s) |
  |---|---|---|---|
  | XP §fx-share (4 판) | 30.4 · 30.7 · 33.7 · 34.9 | 33.7 · 36.1 · 36.4 · 36.7 | 106.2 · 109.8 · 112.2 · 113.0 |
  | XP 예전 (4 판) | 27.3 · 28.0 · 33.8 · 43.3 | 32.4 · 33.7 · 38.0 · 48.8 | 103.1 · 107.9 · 108.2 · 134.3 |
  | Win98 std (`w98-h5`) §fx-share (2 판) | 8.7 · 10.1 | — | 96.4 · 97.4 |
  | Win98 예전 (2 판 + 바이너리 틀린 판 4 = 같은 예전 동작) | 13.0 · 13.9 (· 9.0 · 13.5 · 14.0 · 14.2) | — | 101.1 · 101.6 (· 96.5 · 101.3 · 101.8 · 101.8) |

  XP 는 판끼리 흔들림 (압축 27–43 s) 이 차이보다 커서 판정 불가 — 중앙값으로 압축 +4 % 쯤 (새 쪽이 느림) 이지만 범위가 겹친다.  Win98 은 새 쪽이 조금 낫다 (판 전체 −4 %).
  XP HYBRID 의 큰 흔들림 자체가 Y1 (HYBRID 압축 ≫ HV 19.5 s) 과 같은 갈래 — 따로 본다.

**Y1 해결 — §fx-pfwarm (12-10)**: XP HYBRID 압축의 흔들림 (27–43 s) 원인 = JIT → HV 마다 더티 로그가 다시 쓰기 보호한 페이지의 첫 쓰기 폴트.
압축 구간 HV 창 2 ms 에 폴트 ~1 500 · (KVM_RUN − 게스트) ÷ 폴트 = 1.1–1.3 µs (XP 4 000 창) → «지금» 2 000 ↔ «JIT 이었다면» 7–800 으로 JIT 행 →
JIT 은 압축이 느려 «계산 루프» 로 복귀 → 초당 ~190 왕복.  HV 에 머문 초는 폴트 0 — 머물면 사라지는 전환 비용이다.  이 고리에 빠지는지가 판마다 달랐다.
★정정: Y3 에서 «데우기 폴트 0.08 µs · 무시» 라 한 것은 폴트가 드문 Quake 창의 회귀값이라 틀렸다.
수정: HV 창 «지금» 에서 폴트 수 × `HYB_FX_PF_NS` (1 200 · 0 = 예전) 를 뺀다 (하한 = halt + 게스트).  결과 (HYBRID · 같은 바이너리):

| | XP 압축 (s) | XP 7-Zip b (s) | XP 판 전체 | Win98 압축 | Quake demo2 | PC Player | Doom2 | Heretic |
|---|---|---|---|---|---|---|---|---|
| §fx-pfwarm (3 판 / 1 판) | **20.9 · 19.7 · 19.9** | 33.5 · 32.3 · 32.3 | 96.6 · 94.1 · 94.2 | **7.9** | 901 | 426 | 510 | 174 |
| 예전 (`HYB_FX_PF_NS=0`) | 49.1 · 34.4 · 38.0 | 32.3 · 36.2 · 32.3 | 123.4 · 112.6 · 112.5 | 13.8 | 897 | 426 | 511 | 170 |

XP 압축은 HV_ONLY (19.5 s) 와 같아졌다.  Y1 닫힘.

**Y4 해결 — §bulk-coal (12-10)**: 원인은 판정 규칙이 아니라 계측 빈틈.  JIT 의 REP 문자열 → 장치 벌크 런 (`mmio_try_write_bulk`) 은 «HV 였다면» 을
트랩 비트맵 쓰기 비트로만 셌는데, coalesced 페이지 (VGA 창 A0000–BFFFF) 는 그 비트를 내려 두므로 어디에도 안 셌다.  Cirrus 는 A0000 을 제 덫 엔진으로
HV 에서도 트랩 (coalesced 링 · 원소마다 ~1 µs) 하는데, JIT 의 블릿 창이 «장치 접근 0 · 계산 루프» 로 보여 프레임마다 HV 로 갔다가 블릿을 창 하나
동안 HV 로 치르고 돌아왔다 (초당 ~320 왕복).  수정: 벌크 런이 coalesced 페이지면 `mmc` 로 센다.  (같이 썽크의 §vram-direct 갈래도 비트맵 판정으로
세게 했다 — HV 가 RAM 으로 사상하는 페이지는 그대로 안 센다.)  시험 중 만든 «되튐 비용» 문턱은 차이가 없어 뺐다.
결과 (HYBRID · 한 판씩): PC Player Cirrus 411 → **791–801** (JIT 789) · 3DBench Cirrus 493 → **654** (JIT 750) · Heretic Cirrus 170 → **105–111** realtics ·
Quake demo2 / demo1 896 / 897 · Doom2 507–509 · PC Player Trio64 2742 · XP 압축 19.6–19.8 s · Win98 압축 7.2–9.1 s (그대로).

**J1 해결 — §win-list (12-10)**: 원인 = 링 0 JIT 의 데이터 «창» (VM 안 하드웨어 페이지 표 · §win-pg) 추적 목록 한도 `PGW_LIST_MAX` 32 768.
페이지마다 감독자 · 사용자 창에 두 줄이라 실효 ~64 MB — XP 7-Zip -mx5 작업 영역이 넘쳐 압축 구간에 10 초마다 ~280 번 «목록 넘침 → 창 통째 비우기» ·
다시 붙임 초당 ~90 만 (`JIT_STATS=link` 의 `§win-large … 창 목록 넘침` · `§win-pg 붙임`).  사전이 클수록 JIT 만 떨어지던 까닭.
★정정: 앞의 «소프트 TLB» 단서는 `JIT_RING0=0` perf 였다 — 경로가 다르다 (링 0 판은 소프트 TLB 미스 0.2–1 %).  링 0 안 표본 (`R0_PROF=1`) 의 상위가
`lmem_get_core` · `win_pg_note` · `r0_win_map` · `xlate_data` · `pgw_rev_add` (창 다시 붙이기) 였다.
수정: 한도 262 144 (목록 1 MB · 창 PT 풀은 원래 4 GB 를 다 덮는다).  XP JIT_ONLY `xp-h1` 2 판: 압축 108–112 → **52–57 s** (QEMU-TCG 101.4) ·
7-Zip b 평점 1 234–1 276 → 1 335–1 347.  gate-quick 통과.

**H1 일부 해결 — §vbe-dirty (12-10 · VBE 바뀐 줄만 그리기):** 정지 화면에서도 매 프레임 1024×768×32 를 통째로 다시 그리던 렌더를
LFB 슬롯의 KVM 더티 로그로 «HV 가 쓴 페이지의 줄만» 으로 바꿈 (`vbe_render.c` `vd_plan` · `kvm.c` `kvm_backend_vram_dirty`).
우리 장치 코드 쪽 길 (VGA/DISPI 포트 · 장치 MMIO · 엔진 전환 · 슬롯 바뀜 · 스냅샷 — `g_vram_ugen`) 로 바뀌었을 수 있으면 통째로 · HV 엔진에서만.
- 화면 대부분이 매 프레임 바뀌는 앱의 위험 (사용자 지적): 로그의 쓰기 폴트 (PML 없는 AMD = 페이지마다 KVM 폴트) 가 이득보다 크다 —
  XP Quake 2 소프트 640×480 창 (보이는 페이지 59 % 가 매 프레임) 46.2 fps ↔ 로그 없음 47.5 (−2.7 %).
  → **적응**: 보이는 페이지 25 % (`VBE_DIRTY_PCT`) 넘게 바뀐 프레임이 3 번 잇달면 로그를 끄고 통째로 · 2 초 뒤 다시 켜 보고 또 바쁘면 쉼을 두 배 (최대 32 초).
- 결과 (XP HV · 3 판씩 · `VBE_DIRTY` 1 ↔ 0): Quake 2 47.5–47.6 ↔ 47.5–47.6 fps (차이 없음 · 판마다 로그 쉼 2 번) ·
  7-Zip b 30.23–30.25 ↔ 30.91–30.99 s (−2.3 %) · zip 17.9–18.0 ↔ 18.5 s (−2.9 %).  QEMU-KVM 7-Zip b 29.2–29.6 s.
- 정확성: `VBE_DIRTY_CHECK=1` (두 프레임 잇달아 안 그린 줄이 VRAM 과 다르면 셈) — XP 7-Zip 판 · Quake 2 판 (로그 끄고 켜기 포함) 모두 누락 0.
- ★§vd-burst (12-11 · 창 열기 지연): 창 열기·닫기 = 바쁜 프레임 (보이는 페이지 25–83 %) 이 1–2 개씩 몰려 오는 덩어리라 «3 번 잇달아» 적응이
  안 걸렸다 → XP cmd 창 한 번에 로그 쓰기 폴트 ~2 000 (pf_taken 2 048 ↔ QEMU 707 · 더티 페이지는 전부 보이는 화면 · 거두기는 헤드리스 벤치에서도 60 Hz).
  바쁜 프레임 «하나» 에 곧바로 `VBE_DIRTY_BURST` (기본 30 프레임) 동안 로그를 쉬게 바꿈 (잇단 3 번째면 예전의 긴 쉼).
  XP HV cmd ×40 중앙: 44.7 → **35.5 ms** (로그 아예 끔 40.0 · QEMU-KVM 34.5).  xp-win 2 판: 대부분 QEMU 대비 0.78–1.09.
  Quake 2 47.1–47.2 fps (같음).  `VBE_DIRTY_CHECK=1` xp-win 한 판 누락 0.
- 그 뒤 XP HV (vd-burst · 2 판): 창 대부분 QEMU 대비 0.78–1.09 · system32 ×15 중앙 350 ↔ QEMU 372 ms.  cmd 데운 것은 아래 «XP cmd 열기» (1.6 배는 표본 착시).

**XP cmd 열기 (12-11 · HV ↔ QEMU-KVM · «1.6 배» 조사):** cmd 열기 시간은 두 덩어리 (~30 · ~45 ms · 간격 ≈ XP 시계 틱 15.6 ms — 해석 · 미확인).
- ×40 판 여럿: 우리 320 번 = 빠른 37 % 평균 30.1 · 느린 63 % 평균 46.3 → 평균 40.3 ms ↔ QEMU 120 번 = 52 % 29.1 · 48 % 44.3 → 36.4 ms.
  덩어리 안 차이 +3–5 % · 느린 덩어리에 더 자주 떨어져 평균 +11 %.  판마다 덩어리 비율이 크게 흔들림 (QEMU 판 중앙값 31.3–40.5) — 판 두셋의 중앙값으로 비교 금지.
- 튀는 값 (243.6 · 275.7 · 564.9 ms) 은 12-11 새벽 13 판 중 3 판에만 · 그 뒤 지금 바이너리 8 판 · 그때 바이너리 (b6d90f951) 4 판 · 찬 캐시 4 판 모두 0 — 원인 미확인.
  관측: virtio-blk 읽기는 notify exit 안에서 동기라 캐시를 놓치면 게스트가 5–32 ms 멈춘다 (계측 판) — 튀는 순간과 맞춰 보진 못함.
- 고리 프로파일 (cmd 한 번당 · HV ↔ QEMU-KVM · 한 판씩): exit 4 172 ↔ 3 408 · io exit 같음 · pf_taken 1 582 ↔ 800 (VBE 더티 로그 — `VBE_DIRTY=0` 이면 52) ·
  signal exit 136 ↔ 0 (8259 를 다 가린 XP 에도 PIT · RTC 틱마다 `pic_spark_irq_coalesce` 가 vCPU 를 킥) · 게스트 명령 같음 · 게스트 IPC 0.208 ↔ 0.215.
  지운 가설 (cmd 시간 안 움직임): 더티 로그 끔 (빠른 덩어리 −0.5 ms) · 렌더 1 초에 한 번 (IPC 같음 — L3 다툼 아님) · 가린 줄의 킥 생략
  (signal exit 136 → 44 · 같은 바이너리 A/B 3 쌍 평균 40.1 ↔ 39.7 ms — 시간 이득은 없지만 쓸모없는 exit 라 넣음 · §pic-masked-kick ·
  회귀 확인 DOS TopBench HV 117 · JIT 580 / 616 (SeaBIOS / 실 Award) · Win98 JIT 메모장 ×40 중앙 76.1 ms · 시계 1.0005).  남은 것: 덩어리 안 ~1 ms · 느린 덩어리 비율 (우리 66 % ↔ QEMU 48–50 %).
  ★측정 함정: 결과 폴더를 `bench-results/<캠페인>/<하위>/<판>` 깊이에 두면 osab-run 이 `<캠페인>/kvm-vmm` (고정 바이너리) 을 잡는다 (`pin.log`).

**Win98 창 열기 (12-11 · w98v · HV ↔ QEMU-KVM · 원인 조사 · 수정 전):** 메모장 ×40 중앙 13.4–13.9 ↔ 9.4 ms · 첫 실행 1.3–1.6 배.
- 게스트 명령 수는 같다 (perf `instructions:G` 한 번 15.6 ↔ 16.4 M).  게스트 IPC 0.246 ↔ 0.301 · 게스트 사이클 63 ↔ 54 M.
- ★호스트 커널의 VMSCAPE 완화 («IBPB before exit to userspace» · 현행 커널 기본 · AMD Zen 1–5 와 여러 Intel) — 사용자 공간으로
  나가는 exit 마다 IBPB (vCPU 스레드 표본의 6 % · 한 번 ≈ 2 µs) 를 걸고 분기 예측기를 비운다 (게스트 IPC 하락).  QEMU 는 PIT · PIC 를
  커널이 쥐어 그 exit 이 사용자 공간으로 안 나온다.
- 창 한 번 (5 ms 묶음 합): 사용자 공간 exit ≈ 1 000 — IDE 1F0h ≈ 340 (QEMU 도 사용자 공간) · PIT 40h/43h ≈ 400 (QEMU 는 커널) ·
  사용자 공간 처리 ≈ 1.6 ms.  → IBPB + 처리 + 예측기 식음 ≈ 차 4 ms.
- 다른 몫: VBE 더티 로그 쓰기 폴트 ≈ 0.6–1 ms (`VBE_DIRTY=0` 12.8 ms) · IDE 읽기 BSY 200 µs (`ATA_READ_US=20` 시험 — 첫 실행 10–15 %).
  렌더 스레드 (호스트 L3 다툼) 는 아님 (`VBE_RENDER_DIV=60` 13.4 ms 같음).
- ★수정 §kirq (12-11 · 사용자 결정): 8259 · 8254 를 커널에.  메모장 ×40 13.4 → **9.8 ms** (QEMU 9.4) · 창 세트 2 판 = QEMU 대비 0.84–1.13
  (메모장 데운 것만 1.27 · 9 ↔ 7 ms) · 시계 1.009 / 1.012.  스냅샷 왕복 (복사 중 · 게스트 멈춤) 2/2 · 라이브 HV → JIT → HV 시계 = 대조군과 같음.
  대가: DOS Doom2 demo1 HV 3512 → 3788 realtics (+8 % · 커널 LAPIC 의 exit 당 일 — DESIGN-LINUX-KVM-PIVOT §kirq) · TopBench 같음.
- §kirq-align (12-11): HYBRID 에도 — JIT → HV 넘김을 카운터 0 틱 직후로.  Win98 HYBRID 메모장 9–10 ms (kirq 끔 11–14) · 시계 0.997.
  DOS HYBRID: Doom2 demo1 165 = 165 realtics (JIT 으로 넘기니 +8 % 없음) · TopBench BIOS 틱 67.28 ↔ 67.01 s.
- ★§kirq-pit (12-11): 정품 커널의 PIT 는 카운터 2 GATE 를 무시해 실 Award POST 가 HV 에서 멈췄다 → 기본 = 8259 만 커널 (메모장 HV 12.5 ·
  HYBRID 12.9 ms) · 8254 는 GATE 를 고친 번들 커널에서만 (9.8 ms).
  ★같이 고침: PIT 페이로드 불러오기가 위상을 세워 놓고 첫 틱은 «지금 + 한 주기» 로 걸었다 (스냅샷 불러오기 · HV → JIT 넘김마다 틱 밀림 · timer_set_next).
- §kirq-pause: 멈춤 (콘솔 · Setup · 스냅샷) 동안 8259 · 8254 를 우리 것으로 — 커널 PIT 가 멈춤 동안 틱을 재개 뒤 몰아 넣던 것 (DOS 30 s 멈춤 → +2.8–18 s).
- §io-delay: 80h · E1h 쓰기를 coalesced PIO 로 — 실 Award POST 경고음 HV 520.9 → 57.4 ms (JIT 79.9).
- §ide-coalesce: IDE 데이터 포트 쓰기를 coalesced PIO 로 (HV 시작만) — w98v 9.5 MB xcopy HV 42.5 → 8.3 s · HYBRID 6.27 s · JIT 4.97 s.
- §pit-fuse (정품 커널): PIT 포트 exit 뒤 단순 명령을 이어 실행 — 메모장 HV 12.7 → 10.8 ms.
- §kpit-late (정품 커널 · 사용자 결정): 부트 섹터부터 8254 를 커널로 — 메모장 HV 9.7 / 9.5 · HYBRID 9.5 / 9.7 ms (QEMU-KVM 9.4) · 시계 0.98–1.02.
- 남은 H1 (약 2–3 %) = 사용자 공간 LAPIC exit — 상의 항목 (split irqchip) 그대로.

**H1 · H3 — §split-irqchip (12-10 · 사용자 결정 «split irqchip 으로 가 보자»):** i845 의 HV 엔진에서 로컬 APIC 을 커널에 (정본 DESIGN-LINUX-KVM-PIVOT §2.3).
- XP HV_ONLY (split ↔ 예전): 7-Zip b 30.9 ↔ 31.0 s · Quake 2 47.1–47.2 ↔ 46.6–46.7 fps (LAPIC MMIO exit ~1 200/s → ~0) ·
  H3 첫 복사 989–1 020 ↔ 1 225–1 266 ms · 세 번째 복사 383–437 ↔ 414–436 ms.  xp-h1 한 판: zip 18.6 s · 7zb 30.9 s.
- XP HYBRID xp-h1 (2 판): zip 19.6 · 19.9 s · 7zb 32.2 · 32.1 s (예전 19.8 / 32.0 — 같음).  XP JIT_ONLY: zip 52.8 s · 7zb 92.9 s (같음).
- 시계 (host/guest): HYBRID 0.992 · 0.995 · HV 1.013 · JIT 1.003 (표본 ±0.7 s 안).
- 스냅샷: HV 의 7-Zip 구간에서 저장 → 4 초 뒤 로드 → 판 끝까지 (7zb 31.4 s).  Debian 12 HYBRID `HYB_FORCE_MS=10` (10 ms 마다 강제 전환): 로그인까지 · 리셋 0.
- 겪은 결함 (HYBRID): ① §tlb-cross 의 `KVM_SET_SREGS` 가 낡은 cr8 로 커널 TPR 을 덮음 → XP 부팅 IRQL_NOT_LESS_OR_EQUAL (0xA) ·
  ② 커널이 HALTED 로 쥔 vCPU 를 JIT 으로 넘김 → 로그온 뒤 IF=0 인 채 커널 HLT 에 영영 잠 (`exits` 고정 · `halt_wait_ns` 만 증가).
- 남은 H1 차 (QEMU-KVM 29.2–29.6 s) 는 exit 이 아니다 (H1 exit 초당 ~1.4 k).  Q2 의 남은 차 = RTC 70/71 exit · 신호 exit · exit 당 비용 (~10 µs ↔ QEMU 5 µs) — 따로.

**H3 — §vapic-hc (12-10):** split 뒤 H3 복사 구간의 사용자 공간 exit (초당 1.6–3.2 만) = PM 타이머 608h ~35 % · VAPIC 포트 7Eh ~20 % ·
virtio ISR 읽기 + notify 각 ~8 % · LPT 379h 덩어리.  7Eh 는 kvmvapic ROM 의 IRQ 폴 — QEMU 는 커널 irqchip 이면 vmcall 로 패치해 커널 안에서 끝낸다.
같이 했다 (커널이 쥘 때만 하이퍼콜 · 우리가 쥐면 포트 꼴).  같은 계측 (`KSTAT_PERIOD=1`) 조건의 복사 1 288 / 536 / 507 → 1 005 / 428 / 454 ms · 7Eh exit 0.
계측 없는 판 (912 / 415 / 425 ms) 은 호스트가 큰 다운로드 중이라 흔들림 (다음 판 1 373 / 1 026 / 399) — 조용할 때 다시 잰다.
HYBRID xp-h1 · HYBRID 스냅샷 저장→로드 판 끝까지 (리셋 0).
- ★virtio-blk 비동기 (단계 3) 의 몫: notify 는 이 exit 의 ~8 % 뿐 — 기대 이득이 작다.  더 큰 지렛대는 exit 하나의 비용 (우리 ~10 µs ↔ QEMU ~5 µs) 과 PM 타이머 exit.
- 조용한 호스트에서 다시 잼 (12-10 21 시 · split + vapic-hc · HV_ONLY): H3 복사 5 판 = 첫 979–1 158 · 두 번째 363–1 851 · 세 번째 350–385 ms ·
  xp-h1 zip 18.6 s · 7zb 31.0 s.  ★두 번째 복사가 다섯 중 셋에서 1.2–1.9 s 로 튄다 — 튄 판의 그 구간은 `irq_injections` 가 크고 LPT 379h 덩어리 ·
  PM 타이머 608h 가 몰린다.  원인 미확인 (다음 대상).

**H3 — §blk-async 시도 (12-10 · 단계 3 · 되돌림):** virtio-blk IN/OUT 을 디스크 층의 I/O 작업자 (§disk-async · IDE BM DMA 와 같은 것) 로 넘기고
완료는 BSP 타이머 (20 µs) 로 vCPU 에서 거두는 판 (링·IRQ 는 vCPU 스레드 · 스냅샷은 저장 전 끝내기 · 리셋/로드는 버리기).
같은 바이너리 A/B (H3 × 3, `VIRTIO_BLK_ASYNC=1/0` 번갈아): 첫 복사 984 / 1 004 / 1 032 ↔ 926 / 897 / 807 ms · 세 번째 345 / 403 / 334 ↔ 319 / 382 / 350 ms ·
튀는 두 번째 복사는 양쪽 다 (1 457 ↔ 1 271).  xp-h1 (비동기) zip 18.9 s · 7zb 31.6 s.  **이득 없음 — 첫 복사는 오히려 +100 ms 꼴.**
- 까닭: 복사의 디스크 I/O 는 호스트 페이지 캐시에 맞아 µs 단위라 vCPU 밖으로 빼도 숨길 것이 없고, notify 는 여전히 사용자 공간 exit 이며
  (ioeventfd 아님) 완료를 거두는 폴 타이머가 지연·exit 을 더한다.  QEMU 의 이점은 «비동기» 보다 notify 가 ioeventfd 로 vCPU 를 안 세우는 데 있다 —
  그러려면 큐 처리와 INTx 올리기를 I/O 스레드에서 해야 하는데 pci_irq_set_level 은 BSP 전용 · 락 없음 (XP viostor 는 MSI 아님) — 상의 항목.
- 패치는 bench-results/20261210-probe/ba/blk-async.patch (커밋 안 함).
- 12-11 같은 꼴로 다시 넣었다 되돌림 (0a1678e38 · 7296bd8b5): 같은 바이너리 A/B 4 쌍 H3 첫 복사 769 / 893 / 910 / 853 ↔ 905 / 790 / 778 / 733 ms (같은 결과) ·
  찬 캐시 (C.IMG 를 페이지 캐시에서 비움) XP 첫 cmd 30–46 ↔ 60–61 ms · 부팅 −0.4 s — 이득보다 손실이 큼.

**H3 — 같은 호스트 조건 재측정 · 프로파일 · §blk-wb (12-10 밤 ~ 12-11):**
- 같은 조건 (호스트 여유 메모리 ~4 GB) 에서 다시 (ms · 중앙값): 우리 HV 첫 / 두 번째 / 세 번째 복사 ~829 / ~366 / ~335 (8 판) ↔
  QEMU-KVM 기본 652–679 / 283–293 / 257–281 · qkvm-iot 652–671 / 252–280 / 274–282 (5 판).
- vCPU 스레드 프로파일 (perf · 복사 구간 · 게스트 실행 시간 빼고 호스트 쪽만): KVM_RUN 경로 ~47 % · **디스크 쓰기 pwrite ~21 %** (QEMU 기본은 작업자 스레드에서 한다) ·
  시스템콜 진입의 IBPB (`write_ibpb` — 이 dev PC 의 Zen 1 완화) ~12 % · 우리 코드 ~12 %.  ★pwrite 안의 fsnotify (~6 %) 는 이 dev PC 에서 다른 프로세스가
  프로젝트 폴더를 inotify 로 감시해서다 (사용자 호스트 조건 아님).  사용자 공간 왕복 = 복사 1 초에 ~7.5 천 (PM 타이머 608h ~4 천 · virtio MMIO ~2 천).
- §blk-async (완료를 폴 타이머로 거두는 판) 를 조용한 호스트에서 다시 A/B (4 쌍): 여전히 이득 없음 · 첫 복사는 4 판 모두 느림 (886–1 019 ↔ 776–841) — 원본 읽기에
  폴 지연이 그대로 붙는다.  되돌린 채.
- **§blk-wb — 쓰기만 write-behind** (데이터를 슬롯에 복사 → 작업자 · 게스트엔 바로 완료 · FLUSH/읽기/스냅샷이 비움 · 폴 지연 없음 · ATA PIO 쓰기와 같은 꼴).
  같은 바이너리 A/B 8 쌍 (`VIRTIO_BLK_WB=1/0`): 첫 ~740 ↔ ~829 · 두 번째 ~303 ↔ ~366 · 세 번째 ~294 ↔ ~335.  QEMU 대비 +11 / +7 / +7 % (전 +24 / +29 / +22 %).
  무결성: `scen/xp-integrity.txt` (7-Zip t · fc /b) HV · HYBRID · JIT_ONLY 통과 · HV 압축 도중 스냅샷 저장 → 로드 뒤 통과.
- 튀는 두 번째 복사 (1.1–1.9 s): 계측 켠 8 판 연속 0 번 → 다음 A/B 에서 양쪽 다 다시 (16 판 중 3).  QEMU 0/5.  호스트 메모리 부족은 아니다 (가용 4.3 GB 일 때도 남).
  원인 미확인 — 기록만.
- 남은 차이의 몫: 첫 복사 +11 % (읽기는 동기 · 사용자 공간 exit 당 비용) · 두·세 번째 +7 %.  다음 지렛대 = notify 의 ioeventfd (INTx 를 다른 스레드에서 — 상의 항목 그대로).

**§exit-cost — exit 한 번의 값 (12-11):**
- ★정정: 위 H2 · H3 의 «exit 당 우리 ~10 µs ↔ QEMU ~5 µs» 는 틀렸다 — split irqchip 전, «게스트 밖 몫 ÷ exit 수» 로 셈한 것이라 QEMU 쪽 분모에
  커널 안 exit (LAPIC 등) 이 섞였다.  같은 게스트 코드를 두 VMM 에서 잰 값: DOS `EXITRATE` (미점유 포트 읽기) 우리 8.5 ↔ QEMU 7.9 µs ·
  XP `QPCRATE` (PM 타이머 exit 한 번) 9.8 ↔ 8.6 µs.  **H2 · H3 의 차이는 exit 값보다 exit «수»** (사용자 공간으로 나오는 exit 꼴) 에 있다.
- 차이는 다 커널 안 (사용자 공간은 우리가 더 싸다) → §sregs-lazy (DESIGN-HV-EXITS §3b-3): XP 9.4 µs · DOS 8.25 µs.
  TopBench (H7) 108–111 → 116 (QEMU 121 · 차이 4 % — 기준 안) · Quake 2 (H2) +0.5 % · H3 는 판 흔들림 안.
- 남은 ≈0.85 µs: split irqchip 의 인터럽트 창 판정 · vapic 쓰기 · 신호 마스크 · IBPB/VMRUN — 앞 둘은 경계 결정 · 기록만.
- 도구: `tools/tests/exitrate.c` (bench-app `exitrate`) · `tools/winbench/osab/qpcrate.c` (`scen/xp-exit.txt` · `xp-exit-long.txt` = 호스트에서 표본 뜰 40 초 고리).

**H2 다시 잼 (12-13 04:00 · 같은 시간대 · 빌드 197caee03 · `bench-results/20261213-h2/`):** XP Quake 2 soft — 우리 HV 47.9–48.0 fps (3 판 · 시계 1.000–1.014) ↔
QEMU-KVM 49.6 · 49.6 (시계 0.984–0.993).  **차 3.3 % — ① 기준 (5 %) 안.**  (QEMU 도 12-09 의 50.9 에서 내려옴 — 호스트 커널 · 마이크로코드 바뀜 추정 · 미확인.)
- Q2 구간 exit (`KSTAT_PERIOD=2` 한 판 · 초당): 전체 ~4 k · io ~2.3–3 k 중 RTC 70h/71h 각 ~2 040 (XP 클럭 = RTC 1 kHz · 틱마다 C 레지스터 두 번) ·
  커널 안 irq exit ~1 050 (KVM_SIGNAL_MSI 의 IPI) · 사용자 공간 신호 exit 18 · LAPIC MMIO ≈ 0.  RTC 는 QEMU 도 사용자 공간 — 같은 꼴.
- 남은 3 % 는 exit 꼴이 아니라 exit 값 (§exit-cost 9.4 ↔ 8.6 µs) 과 게스트 몫 쪽 — 기준 안이라 더 파지 않는다.
- 같은 시간대 스택 엔진 (Zen 1 · DE_CFG bit 19 — Win98 그림판 오류 원인) 켬/끔 대가: XP 창 세트 · Win98 메모장 ×40 은 판 흔들림 안
  (메모장 우리 켬 9.4–9.6 · 끔 9.5–9.8 · QEMU 8.9–9.4 ms · `bench-results/20261213-secost2/`) · DOS HV 의 CPU 짐만 2–8 % (`20261213-secost/`).

**전체 다시 잼 (12-13 04:30–05:30 · 빌드 197caee03 · `bench-results/20261213-recheck/` · 우리 HV · HYBRID · QEMU-KVM 번갈아 3 판 · 시계 모두 통과):**
- XP (`xp.txt`): 창 첫/데운 · 7-Zip · 풀기 · 지우기 대부분 QEMU 와 판 범위가 겹침.  기준 (5 %) 넘고 범위 안 겹치는 것:
  cmd 첫 52 [50–55] ↔ 24 [18–36] · cmd 데운 41 ↔ 34 · fonts 데운 166 ↔ 154 · regedit 첫 206 ↔ 190 · 복사 HV 813 ↔ 735 (H3 그대로 +11 %) ·
  Quake 2 HV 48.0 ↔ 49.9 (−4 %) · HYBRID 46.9 (−6 %) · HYBRID 7-Zip b 평점 3195 ↔ HV 3279 · QEMU 3306.
- ★XP HV 제어판 첫 1124 [548–1344] ↔ 455 — 이 캠페인 세 판만.  같은 바이너리로 이어 돌린 xp-h9 (1 회차만) 3 판 394–431 · xp.txt 2 판 409 · 417 ·
  찬 캐시 (`OSAB_COLD=1`) 3 판 458 [448–484] ↔ QEMU 471 → 재현 안 됨.  그 세 판은 QEMU 판 바로 뒤 (또는 캠페인 첫 판) — 호스트 메모리 상태 탓 추정 · 미확인 · 기록만.
- Win98 반가상 (`w98.txt`): 디스크 짐은 우리가 크게 빠름 (7-Zip 압축 HV 19.7 · HYBRID 14.0 ↔ QEMU 91.2 s · 복사 9.1 · 6.3 ↔ 54.5 s — QEMU 의 IDE PIO).
  창은 대부분 겹침 · 메모장 데운 HV 9 · HYBRID 12 ↔ 7 ms (×40 정밀 판은 9.5 ↔ 9.1 — 위 secost2) · HYBRID Quake 2 389 ↔ HV 415 (−6 %).
- 찬 캐시 노브 `OSAB_COLD=1` (osab-run · 첫 표식에서 게스트 C 이미지를 fsync + POSIX_FADV_DONTNEED · root 불필요 · 축마다 같은 조건) ·
  시나리오 `scen/xp-h9.txt` (xp.txt 1 회차 + typeperf) — 찬 캐시 XP 1 회차: 우리 HV · HYBRID · QEMU 판 범위 모두 겹침 (`bench-results/20261213-cold/`).
- 남은 후보 (다음): HYBRID 가 HV 로 머문 구간의 손실 (XP Q2 −2.3 % · 7-Zip b −2.6 % · Win98 Q2 −6 % · 메모장 데운 +3 ms) — §vm-quick 은 HYBRID 의 HV 에서도
  켜져 있음 (cpu_mode = VM_ONLY) 을 확인 · perf 는 vCPU 스레드 심볼을 못 풀어 (memfd 바이너리 → [JIT]) 미결.

**HYBRID 가 HV 로 머문 구간의 손실 — 원인 · 고침 (12-13 §fx-lazy · DESIGN-HYBRID §3.1):** JIT→HV 판정 타이머 (1 ms) 가 HV 위에서도 vCPU 를
신호로 깨웠다 (초당 ~1 000 번 KVM_RUN 끊김 · 할 일 없음).  더티 로그 (§hyb-dirty) 는 아님 — `HYB_DIRTY=0` 도 같은 손실 (`bench-results/20261213-y6b`).
같은 바이너리 노브 대조 (`bench-results/20261213-fxlazy*` · 2 판씩 번갈아 · 시계 통과):

| 짐 | HYBRID 고침 | HYBRID 예전 (`HYB_FX_LAZY=0`) | HV_ONLY |
|---|---|---|---|
| Win98 Quake 2 soft 타임데모 (`w98-y6` · fps) | 420.0 · 422.6 | 397.6 · 396.1 | 422.8 · 422.8 |
| XP Quake 2 soft 타임데모 (`xp-h2` · fps) | 47.4 · 48.1 | 47.2 · 47.4 | 48.5 · 48.6 |

- XP cmd 첫 열기만 따로 (`scen/xp-h10.txt` · 세 번 · `bench-results/20261213-cmd` · 2 판씩): 우리 HV 95.8 · 46.1 · 41.2 / 43.2 · 81.0 · 44.2 ↔ QEMU 46.6 · 47.8 · 40.7 / 62.3 · 31.4 · 40.8 ms
  — 판 사이 흔들림이 차이보다 커서 따로 떼면 뚜렷한 차이 없음 (전체 시나리오의 52 ↔ 24 는 앞 창들과 겹친 조건 · 미결).

**§fx-futile (12-13 · DESIGN-HYBRID §3.1):** HYBRID ms 창 판정의 헛걸음 (JIT 머무름의 이득 < 왕복 비용) 마다 HV→JIT 문턱 ×2.  Win98 메모장 ×40: 왕복 ~300 중
헛걸음 101–107 을 잡음 · 중앙값 10.0 · 9.8 ↔ 예전 9.9 · 10.0 ↔ HV_ONLY 9.5 · 9.8 ms (판 흔들림 안).  Doom2 demo3 (`bench-app doom2` · HYBRID):
305.6 · 306.2 · 306.8 ↔ 예전 308.0 · 305.0 · 306.2 fps — 회귀 없음.

**XP cmd 첫 열기 (12-13 · `scen/probe/xp-h11.txt` · `osab/cmdprobe.c` · `bench-results/20261213-cmdprobe` · 우리 HV_ONLY ↔ qkvm 3 판씩 번갈아):**
round1 의 cmd 자리에서 탐침 CMDPROBE 가 ① 게스트 타이머 분해능 ② `Sleep(5)` 실제 길이 ③ cmd 첫 열기를 busy poll (Sleep 없이) 로 잰다.
- 타이머 분해능 = 두 축 다 15.625 ms (156250 × 100 ns · 끝까지 안 바뀜) · `Sleep(5)` 중앙값 15.6 ms (두 축 같음).
- cmd 첫 열기 (busy poll): 우리 17.6 · 16.0 · 18.3 ↔ QEMU 16.5 · 36.4 · 8.8 ms — **우리가 느리지 않다**.
- osab `launch cmd` (같은 판 · 세 번째 열기): 우리 46.2 · 42.5 · 44.7 ↔ QEMU 43.6 · 44.8 · 43.7 ms.
- 원인: 콘솔 프로그램은 `WaitForInputIdle` 이 곧바로 실패해서, osab 는 창을 `Sleep(5)` 간격으로 찾는다 → 숫자가 15.6 ms 틱에
  묶인다 (창은 ~17 ms 에 떴는데 3 틱 뒤 ~45 ms 로 기록).  §2 의 «cmd 첫 52 ↔ 24» 는 틱 위상의 흔들림이지 VMM 차이가 아니다.
- ⚠ 그래서 osab 의 `cmd` 행 (첫 · 데운) 은 축 비교에 쓰지 않는다.  GUI 창 (WaitForInputIdle 이 기다리는 것) 은 해당 없음.

**HV 축 계통 차이 — XP Quake 2 (12-13 · §rtc-coalesce):** 사용자 «5 % 안이라도 늘 조금씩 느린 건 조사할 가치».  지금 판 (`20261213-recheck`)
에서 남은 뚜렷한 차이 = XP Quake 2 soft 48.0 ↔ 49.9 fps (7-Zip b 는 1 % 안 · 따로 잰 판 3380 ↔ 3373 · `20261213-perf7z`).
- Q2 구간 KVM 통계 (`20261213-q2probe` · 초당): exit 전체 7 897 ↔ 7 910 · io 5 120 ↔ 5 096 — **수는 같다**.  게스트 사이클 몫 93.9 ↔ 96.1 % ·
  vCPU 호스트 쪽 사이클 커널 177 M ↔ 128 M · 사용자 공간 29 M ↔ 21 M (perf `cycles:kH/uH` · `20261213-perfq2`).
- root perf (`20261213-q2krec/*/r2`): 커널 1 위 = `write_ibpb` (VMSCAPE «IBPB before exit to userspace») 1.28 ↔ 0.80 % — 사용자 공간으로 나오는 횟수가 1.6 배.
  io exit 수는 같은데: QEMU 는 RTC 색인 70h 쓰기를 coalesced PIO 로 커널 링에 쌓는다 (`hw/rtc/mc146818rtc.c` memory_region_add_coalescing).
  XP 클럭 = RTC 1 kHz · 틱마다 70h 쓰기 + 71h 읽기 → 우리만 70h 가 초당 ~2 045 사용자 공간 왕복.
- 고침 §rtc-coalesce (`src/kvm.c` · 70h 를 coalesced PIO 에 · 노브 `HV_COALESCE_RTC=0` = 예전): 같은 바이너리 A/B 3 판씩 번갈아 (`20261213-rtccoal`):
  **47.9 · 48.0 · 47.9 → 48.8 · 48.8 · 48.8 fps** (QEMU 49.5–49.7) · 70h exit 2 045/s → 0 · 시계 0.997–1.028.  Win98 HV (w98v 메모장) 부팅 · 시계 0.997 확인.
- 남은 ~1.6 %: exit 값 (§exit-cost 9.4 ↔ 8.6 µs × 사용자 공간 ~3 k/s ≈ 0.3 %) · 우리 다른 스레드 0.14 ↔ 0.02 코어 (공유 L3) — 다음 후보.

**DOS CPU 짐 다시 잼 (12-13 · `bench-suite.sh -n 3 -a 'ours@HV_ONLY qkvm'` · trio64 bench ini ↔ `-vga std` · `bench-results/20261213-doscpu` · 시계 모두 0.999–1.002):**

| 앱 | 우리 HV | QEMU-KVM | 차 |
|---|---|---|---|
| Dhrystone 5천만 (Dhrystones/s) | 19,364,834 (세 판 같음) | 19,367,335 [19,364,834–19,372,336] | 0.0 % (12-09 −2.8 % 는 사라짐) |
| Whetstone 10만 (MIPS) | 4,169.5 [4,137.4–4,233.7] | 4,233.7 (세 판 같음) | −1.5 % · 범위 겹침 (값이 PIT 틱 단위로 떨어짐) |
| PC Player (fps) | 2,822.2 [2,810.4–2,828.4] | 2,857.7 [2,857.1–2,858.8] | −1.2 % · 안 겹침 — 번갈아 다시 잰 판 −0.6 % (아래) |
| Chris's Bench (점수 · 화면) | 9,883.7 [9,720.9–10,301.5] | 9,969.4 [9,894.1–9,994.6] | −0.9 % · 겹침 |

- PC Player 구간 (`20261213-pcpbperf`): exit ~1.3 k/s (VGA 3D4/3D5/3CC/3C4 · RTC 71h) · vCPU 호스트 쪽 커널 36 M ↔ 33 M 사이클/s · 게스트 IPC 1.131 ↔ 1.131 ·
  vCPU 문맥 전환 0 (2 초 표본 · 잠금 기다림 없음).  다른 스레드 0.075 ↔ 0.000 코어 — QEMU 축은 `-display none` 이라 게스트 화면을 아예 안 그리고
  우리는 헤드리스에서도 게스트 프레임을 그린다 (mode 13h 는 매 프레임 바뀜).
- ✗ 렌더 다툼 아님: 진단 노브 `VGA_RENDER_DIV=N` (12-13 · `vga_raster.c` · §turbo 의 건너뛰기로 N 프레임에 하나만 그림 · 귀선 위상 그대로 · 제품 경로 아님)
  A/B 3 쌍 번갈아 (`20261213-vgadiv2`): 다른 스레드 0.076 → 0.034 코어 · fps 2873.8/2871.1 · 2856.6/2856.3 · 2844.6/2837.5 (짝마다 같음).
- 위 −1.2 % 는 축을 몰아서 돌린 순서 (우리 3 판 → QEMU 3 판) 의 시간대 흔들림이 섞였다 — 우리 축 같은 날 판끼리 2,810–2,874 로 2 % 흔들린다.
  두 축을 판마다 번갈아 (`20261213-pcpbalt`): 우리 2,834.3 · 2,836.8 · 2,835.3 ↔ QEMU 2,858.0 · 2,852.1 · 2,847.4 → **−0.6 %** (판 흔들림 크기) — 더 파지 않는다.
  ★대조 판은 축을 판마다 번갈아 돌린다 (bench-suite 는 축을 몰아 돈다).

**HYBRID Quake 회귀 (12-14 · §rt-align · `bench-results/20261214-hyb-quake`):** 12-13 캠페인 Trio64 HYBRID Quake demo1 이 12-09 보다 −29 %.
- 원인: 정품 커널 + 커널 PIT (§kpit-late) 이면 JIT → HV 넘김이 PIT 주기 머리를 기다린다 (§kirq-align · 18.2 Hz 면 최대 ~55 ms · 잰 최대 67.9 ms).
  그동안 JIT 에 머문다 — 같은 판 `KERNEL_IRQCHIP=0` 은 921–929 fps.
- 고침 = 기다림으로 잃은 몫을 왕복 비용에 (DESIGN-HYBRID §3.1 §rt-align · ea164b80f).  같은 바이너리 `HYB_RT_ALIGN=0` 대조: Quake demo1 888–929 ↔
  596–641 · Chris 10 972 ↔ 7 671 · Win98 시나리오 97.7 ↔ 107.3 s · 대가 Win98 데운 창 뜨기 HV 수준 (사용자 결정 — 창 모드는 이 길).

**Win98 JIT 복사 +35 % (12-14 · `bench-results/20261214-jitcopy`):** 12-13 캠페인 JIT 복사 2 153 → 2 913 ms 는 측정 꼴의 산물이다 — 시나리오는 첫 복사 하나만 잰다.
- 복사 6 번 되풀이 (`scen/probe/w98-copy-loop.txt`): JIT · IDE DMA 마스터 2.6 s 로 고르다.  PIO 마스터는 2.6 ↔ 5.9 s 두 무리.
- 두 무리 = 게스트가 복사 «안에서» 쓰기를 내보내는 판 (DSK 기록 쓰기 14–17 k 섹터 ↔ 14 섹터) × §write-bsy (534af3fd6 · 쓰기 섹터마다 ~200 µs BSY ·
  86Box 셈).  `ATA_WRITE_BSY=0` 이면 12-09 꼴 (2.2 → 3.0 s).  §write-bsy 는 Win98 부팅 소리 되풀이를 고친 것이라 그대로 둔다.
- ★Win98 디스크 단계는 첫 판 하나로 말하지 않는다 — 되풀이의 고른 값 · 두 무리면 무리별로.

**XP 복사 HV ↔ QEMU-KVM 1.3 배 (12-14 · `bench-results/20261214-xpcopy`):** 시간대를 탄다 — 원인 조건 못 잡음.
- 같은 날 오후 우리 HV 848–955 (가끔 642–685) ↔ QEMU 627–661 ms · 저녁엔 우리 622–732 ↔ QEMU 646–693 (5–8 %).
- 아님: 호스트 페이지 캐시 (미리 읽어도 931–956) · 원본 읽기 (복사 중 0.7 MB · 두 축 같음) · virtio-blk write-behind 슬롯 (64 슬롯 · 대기 0 · 642–915) ·
  게스트 RAM 첫 폴트 (POST 가 RAM 을 미리 채우는 판 A/B 4 쌍 · 634–680 ↔ 622–667 · KVM pf ~20 만으로 같음 — 되돌림).
- ⚠ 오후 «미리 채우면 QEMU 와 같다» (GUEST_RAM_MLOCK 669–691) 는 이미 빨라진 뒤의 판이었다 — 한 판씩 번갈아 돌리지 않아 시간 흐름을 고침으로 읽었다.
- **원인 하나를 찾음 (12-16 · Ryzen 3 2200G · HV_ONLY · `scen/xp-copydel.txt`):** 호스트 쓰기를 4 KB 씩 쪼갠다 (`host_disk.c` `HD_CHUNK_SECTS 8` — 베어메탈 시절 전역 락을
  짧게 쥐려던 것 · 그 락은 지금 꺼져 있다).  작업자가 느려 write-behind 슬롯 8 개가 차고 vCPU 가 기다린다.  같은 바이너리 · 번갈아 3 판씩:
  첫 복사 쪼갬 790 / 937 / 1010 ↔ 안 쪼갬 594 / 613 / 643 ms (QEMU-KVM 545 / 698 / 763) · 나머지 복사 중앙값 310 ↔ 272 (QEMU 295).
  지우기는 그대로 (72 ↔ 70).  슬롯만 256 개로 늘린 한 판은 이득 없음.
- **고침 (12-16):** 쪼개기를 없앰 — 요청 하나 = 호스트 전송 하나.  옛 ↔ 새 빌드 번갈아 3 쌍: 첫 복사 784 / 811 / 743 ↔ 692 / 512 / 575 ms · 복사 열 번의
  쓰기 호출 ~105 천 ↔ ~12 천.  ⚠ 쌍 밖의 새 빌드 한 판은 첫 복사 989 ms 로 튀었다 (원인 안 봄).  무결성: XP `xp-integrity` HV · JIT_ONLY · Win98 IDE (HV) 복사 + 7-Zip t 통과.
- 남는 것: 판마다 한두 번 튀는 복사 (0.5–1.3 s) 는 안 쪼개도 남고 QEMU 에도 있다 (최대 996 ms).  우리 쪽에서 튄 때는 슬롯 대기였다 (호스트 쓰기 하나가 90–215 ms).
- **튀는 복사의 원인 (12-16 · 이 PC · HV_ONLY):** XP 파티션이 섹터 63 에서 시작 → 게스트 쓰기의 양 끝이 호스트 4 KB 쪽에 어긋난다.  그 쪽이 호스트 캐시에 없으면
  pwrite 가 먼저 디스크에서 읽고 (`__wait_on_buffer`), 호스트가 밀린 쓰기를 내려쓰는 중이면 그 읽기 하나가 최대 ~100 ms 다.  2 판에서 5 ms 넘은 쓰기 60 개 모두
  이것 · 안 읽은 쓰기 26 천 개는 최대 2 ms.  작업자가 하나라 줄줄이 기다리고 슬롯 8 개가 찬다.
  임시 노브 A/B (번갈아 3 판씩 · 복사 열 번의 합 / 첫 복사를 뺀 최댓값 ms): 지금 3908 · 4344 · 4509 / 877 · 1442 · 1236 ↔ 양 끝 쪽을 미리 읽기 (`posix_fadvise WILLNEED`)
  3664 · 3324 · 4214 / 837 · 417 · 1009 ↔ 슬롯 64 3649 · 3760 · 3622 / 885 · 1009 · 723 ↔ **둘 다 3078 · 3262 · 3506 / 428 · 405 · 578**.
- **넣음 (12-16 · §wb-edge):** 쓰기를 줄 세울 때 양 끝 쪽을 미리 읽기 (`host_blockdev_write_soon`) · virtio-blk 슬롯 8 → 64 · I/O 큐 32 → 128 · virtio-blk 읽기는 **겹치는 쓰기가 줄에 있을 때만**
  줄을 비운다 (`disk_read_past_writes`) — 슬롯만 늘리면 읽기마다 기다릴 쓰기가 늘어 첫 복사가 1530 ms 까지 튀었다 (5 판 · 겹칠 때만: 542–597).
  앞 빌드 (쪼개기만 없앤 것) ↔ 이것 · 3 판씩: 합 3558 / 3089 / 3113 ↔ 3110 / 3152 / 3009 · 첫 복사 1159 / 545 / 566 ↔ 519 / 557 / 562 · 첫 복사를 뺀 최댓값 304 / 355 / 434 ↔ 390 / 320 / 322 ms.
  무결성 `xp-integrity`: HV (압축 도중 스냅샷 저장 → 로드) · JIT_ONLY 통과.  ATA · virtio-scsi 쓰기에는 미리 읽기를 안 넣었다.
- 위 «64 슬롯 · 대기 0» 은 근거로 약하다 — 그 뒤의 큐 (`DISK_IO_Q` 32) 가 찬 대기는 세지 않는다.

**XP 지우기 · 되풀이 복사 (새 PC · Ryzen 7 PRO 7745 · 12-16 · §avic-off · `bench-results/20261216-{copydel,chunk,blkreq,avicoff}` · `scen/probe/xp-copydel.txt`):**
- 이 PC 에서 XP 지우기가 우리 HV 59 ↔ QEMU-KVM 39 ms (캠페인 다섯 번 모두) · 되풀이 복사 ~186 ↔ ~140 ms (본 시나리오는 첫 복사만 재서 안 보였다).
- 원인 = AMD AVIC.  QEMU 도 `kernel_irqchip=split` 이면 같은 느림 (복사 182–195 · 지우기 32–33) · 우리가 AVIC 을 막으면 빨라진다.
  까닭은 추정: AVIC 이면 TPR 접근이 exit 를 안 내서 §vapic 패치가 안 걸린다 (막은 판에서만 «[VAPIC] active»).  TPR 접근 한 번의 값은 안 쟀다.
- 고침 §avic-off (`src/kvm.c` · 로컬 APIC 머신 · AMD · `HV_AVIC=1` = 예전).  같은 바이너리 번갈아 두 판씩 (3–6 번째 값 · ms):

| 축 | 복사 막음 | 복사 예전 | 지우기 막음 | 지우기 예전 |
|---|---|---|---|---|
| HV_ONLY | 150–184 | 183–209 | 20–21 | 31–33 |
| HYBRID | 178–183 | 211–220 | 24–27 | 35–38 |

- 대가 (Debian 12 i386 · HV_ONLY · virtio-blk · 세 판씩): cpu · pipe · fork · tmpfs 트리 = 차이 없음 · 50 µs 잠 2.7 % 느림 · 4 KB 직접 읽기 12 000 번 266 [258–286] → 305 [290–314] ms
  (요청마다 ~3 µs — 인터럽트를 소프트웨어가 넣는 값).  Intel 호스트 (APICv) 는 안 쟀다 — 그대로 둠.
- 아님: 디스크 요청 (수 · 크기 같음 · 우리 처리 합 ~5 ms/1 000 개 · 지우는 동안 요청 거의 없음) · 보이는 CPU (QEMU 에 Pentium 4 를 줘도 빠름) ·
  호스트 I/O 4 KB 쪼개기 (`host_disk.c` HD_CHUNK_SECTS · 안 쪼갠 판도 같음 — 이 PC 에서만 잰 것).
- **합친 빌드 (e6e469663 = §avic-off + 안 쪼갬 + §wb-edge · `scen/xp-copydel.txt` · HV_ONLY · `bench-results/20261216-first`):** 첫 복사 §ram-huge 켬 419 / 396 / 346 ↔ 끔 338 / 333 ms ·
  나머지 복사 148–204 · 지우기 35–41.  QEMU-KVM 은 앞 라운드 (e705fa596 과 같이 잰 두 판) 값: 첫 복사 352 / 387.  §wb-edge 앞뒤로 첫 복사 (켬) 는 402 / 402 → 346–419.
- 첫 복사의 남은 차이 (켬): vCPU 가 호스트 파일 캐시 쪽을 기다린다 (`folio_wait_bit_common` · 세 판 중 둘).  부팅 동안 커널이 큰 쪽을 만들려고 직접 거둬들인 쪽이 켬 57–115 천 (230–450 MB) ↔ 끔 2–8 천 개
  (QEMU 74 천) → 캐시에 있던 디스크 이미지가 밀려나 다시 읽는다고 **본다** (이미지 상주를 직접 재지는 않았다).  호스트 14 GB 가 파일 캐시로 차 있던 조건.
