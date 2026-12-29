# HV 축의 exit 줄이기

HV 엔진(KVM 네이티브 실행)이 **장치 접근마다 VM exit 를 내는 것** 중, exit 없이도 같은 뜻으로 처리할 수
있는 것을 걷어 낸다.  HV 가 빨라지면 HYBRID 판정(DESIGN-HYBRID)의 HV 쪽 값이 올라 HV 에 머무는 장면이 는다.

계측: `HYB_METER=1000` (1 초마다 `[hyb-meter]` 줄) — `exits=` (사유별) · `slots=수/ms` (진입 전 슬롯 다시 짜기) ·
`coal=MMIO/PIO` (링으로 간 쓰기) · `ports` (단일 IO 상위 넷) · `mm` (MMIO 64 KB 칸 상위 넷 · 읽기 수) · `guest=` (perf 게스트 몫).

## 1. coalesced MMIO/PIO (`kvm.c §hv-coalesce` · 2026-11-22)

KVM 의 coalesced 구역에 든 **쓰기**는 exit 없이 커널이 vCPU 링(`kvm_run` 뒤 페이지)에 쌓고 게스트는 계속 돈다.  읽기는
여전히 exit 다.  **KVM_RUN 이 돌아올 때마다 — 그 exit 를 처리하기 «전» 에 — 링을 순서대로 비워** 장치 입구
(`mmio_try_access` · `ioport_dispatch`)에 준다(밀린 완료 두 자리 — flush · completion — 도 같다).  그래서 읽기 · 포트 ·
인터럽트 주입 · 스냅샷 · 엔진 전환은 늘 앞선 쓰기를 다 본 뒤다.  QEMU 가 VGA 창에 쓰는 것과 같은 장치.

구역의 조건 = **쓰기만으로는 게스트에 되돌려 줄 것도, 매핑을 바꿀 것도 없다.**

| 구역 | 묶음 | 까닭 |
|---|---|---|
| MMIO A0000–BFFFF | 늘 (아래 줄만 예외) | 덫으로 잡힌 VGA 창 (평면 · Cirrus 창 · S3 옛 MMIO).  RAM 으로 매핑된 동안은 KVM 이 안 본다 |
| MMIO B8000–BBFFF, Cirrus BitBLT 레지스터 창이 서 있는 동안 | **안 묶음** (§cl-blt-order · 12-16) | BLT 시작 쓰기가 LFB 를 덫으로 바꾼다 — GR31 과 같은 까닭.  묶었더니 Win95 GD5446 드라이버의 글자 데이터가 시작보다 먼저 VRAM 으로 가 첫 바탕화면 글자에서 영영 BUSY (HV 부팅 멎음) |
| Voodoo 1/2 창의 LFB · 텍스처 (+400000–FFFFFF) · 명령 큐 (+200000, 게스트가 CMDFIFO 를 켠 동안) | 늘 (§vd-coalesce · 12-30) | 아래 |
| PIO 3C8–3C9 (DAC) · 402 (SeaBIOS 디버그) | 늘 | 팔레트 · 로그 |
| PIO 80 (POST 코드) · E1 (I/O 지연) | 늘 (§io-delay · 12-11) | BIOS · DOS 드라이버의 «ISA 한 사이클 기다림».  exit 이면 쓰기 하나 ~8.7 µs (VMSCAPE IBPB) — 실 Award POST 경고음 (E1h 6 만 번) 이 HV 520.9 ms ↔ JIT 79.9 ms → 묶으니 HV 57.4 ms (쓰기 ≈ 0.95 µs · 실기 ISA ≈ 1 µs) |
| PIO 1F0–1F3 · 170–173 (IDE 데이터 · 기능 · 섹터 수 · LBA 낮은 바이트) | **HV 시작일 때만** (§ide-coalesce · 12-11) | 아래 |
| PIO 3C4–3C5 · 3CE–3CF (시퀀서 · GC) | **창 전체가 덫이고 카드가 Cirrus 가 아닐 때만** | 아래 |

★시퀀서 · GC 쓰기 일부는 매핑을 바꾼다 — SR04 chain-4 · GR06 창 · Cirrus GR09/0A 은행 · Cirrus GR31 BLT 시작의 LFB 덫.
링에 쌓인 동안 게스트가 RAM 으로 매핑된 곳(LFB · 직접 창)에 바로 쓰면 그 쓰기는 옛 매핑으로 간다.  실측: 늘 묶었더니
cirrus-real Win98 드라이버가 1024×768 에 못 올라섰다(640×480 로그온 · 다음 판은 멎음).  창이 통째로 덫이면 창 쓰기도
같은 링이라 순서가 지켜지고, S3 · 표준 VGA 의 은행·LFB 는 CRTC(3D4/3D5 — 안 묶음)가 정한다.  슬롯을 다시 짤 때마다
등록·해제한다(`kvm_cm_seqgc_update`).

★**§vd-coalesce** (`voodoo.c` · `VOODOO_COALESCE=0` 끔 · `1` 강제).  레지스터 쓰기 · 읽기는 exit 그대로라 순서가 지켜진다.
명령 큐 구역이 서 있으면 상태 사본(§3c)을 안 건다 — 사본 읽기는 링을 비우지 않아 «큐가 비었다» 로 읽힌다.  게스트가 쓰고 나서
커널 안에서 쉬면 꼬리가 남으므로 Voodoo 타이머 스레드가 한 바퀴(~200 µs) 안 비워진 링을 보면 vCPU 를 걷어낸다.
Win98 · Voodoo2 · HV_ONLY 실측: Quake 2 (3dfxgl) 콘솔 화면 초당 4 장 → 16.  Test Drive 6 로고 동영상 (640×480 한 장 = 화면 쓰기 153 600 번 ·
한 판씩 혼자 · 24 초 · 12-30 ★정정 — 처음 적은 «1–2 → 20–32 장» 은 새 그림이 아니라 화면을 넘긴 횟수였다):

| | 새 그림 /초 | 화면 넘김 /초 | 새 그림 없이 넘김 | 한 장 쓰는 시간 |
|---|---|---|---|---|
| HV_ONLY · 안 묶음 | 2.0 | 2.5 | 14 | 464 ms |
| HV_ONLY · 묶음 | 4.5 | 25.1 | 494 | 119 ms |
| HYBRID | 28.3 | 28.3 | 0 | 23 ms |
| JIT_ONLY | 28.4 | 28.4 | 0 | 22 ms |

HV_ONLY 의 깜빡임 = «새 그림 없이 넘김»: 게임은 그림이 늦으면 안 그리고 버퍼만 번갈아 넘긴다 → 새 그림과 앞 그림이 번갈아 보인다.  표시 경로의
결함이 아니라 쓰기 하나가 ~0.8 µs 인 값이다.  없애려면 화면 쓰기를 램에 바로 받아야 한다 (안 함 · 줄 간격이 달라 (게스트 2048 바이트 ↔ 카드 안
row_width) 그대로 매핑은 못 하고 사본 + 바뀐 곳 찾기가 필요).
HYBRID 에서도 묶는다 (사용자 12-30): 안 묶으면 계산과 쓰기가 섞인 장면에서 HV 의 고점을 못 내고, 가 봐도 느린 HV 만 보여 스스로 바로잡지
못한다.  켜서 잘못된 때의 손해 (헛걸음) 는 DESIGN-HYBRID §fx-futile-hv 가 제한한다.  혼자 돌린 Quake 2 q2demo1 (3dfxgl · 640×480):
묶음 평균 141.7 fps · 안 묶음 141.7 · JIT_ONLY 138–141 — 이 데모는 쓰기가 많아 JIT 이 정답인 장면이다 (HV 가 앞서는 장면은 아직 못 봤다).
두 판을 동시에 돌린 콘솔 화면에선 묶음 163 ↔ 안 묶음 171 장.
남은 바닥은 묶인 쓰기 하나의 커널 몫이다 (초당 약 130 만 번에서 참).

판정 모델(§hyb-decide): 묶인 쓰기는 exit 가 아니다 — `HYB_CCOAL_NS`(기본 1100 ns, Doom2 실측의 커널 MMIO 에뮬 몫)로
센다.  JIT 계측은 비트맵 `g_hyb_hvc` · 썽크 계수 `g_hyb_thunk_c`(썽크 여유 48 → 64 B).

노브: `HV_COALESCE=0`(전부 끔) · `HV_COALESCE_PIO=0`(PIO 만 끔).

## 2. 슬롯 변경 비용 (`§slot-zap` · `§a20-fast` · `§a20-alias`)

KVM 은 기본으로 슬롯 하나를 지울 때 EPT 를 통째로 비운다(`KVM_X86_QUIRK_SLOT_ZAP_ALL` — 배포판 사용자 헤더엔 없는 비트 7).
끄면 그 범위만.  A20 토글은 HMA 별칭 창 mremap 으로 슬롯 ioctl 없이 — DESIGN-A20 D4′.

노브: `HV_SLOT_ZAP_ALL=1` · `HV_A20_FAST=0` · `HV_A20_ALIAS=0`.

## 3. 잰 값 (2026-11-22 · HV_ONLY · msdoskr/trio64 bench · 끈 판 = 위 노브 전부)

| 짐 | 끈 판 | 켠 판 |
|---|---|---|
| Doom2 (1 초 안) | exit 84 k · VGA 쓰기 80 k · 게스트 2 % | exit 7 k · VGA 쓰기 690 k · 게스트 16 % |
| heretic timedemo | 44 realtics | 36 |
| quake timedemo | 317.8 fps | 562.6 fps |
| pcpb | 2757 fps | 2750 (계산 — 변화 없음) |
| 벤치 판 전체 (부팅 포함) | 33.8–63.1 s | 26.3–56.3 s (HIMEM 의 A20 구간) |
| Win98 full-p9x «로그온 감지» (SeaBIOS 셋) | 31.3–32.2 s | 28.1–28.8 s |
| Win98 cirrus-real (실 VBIOS) | 54.8 s | 49.4 s |

★Win98 줄의 «로그온 감지» 는 픽셀 (400,250) 이 회색이 되는 때 — 로그온 창은 실제론 ~16 s 에 이미 떠 있고 감지는 그 뒤
화면 변화에 걸린다.  두 판을 같은 감지기로 잰 비교값이지 로그온 시각 자체가 아니다.

Doom2 의 남은 몫: 묶인 쓰기도 쓰기마다 커널 진입 + MMIO 명령 에뮬(~1.1 µs)이다 — 평면 모드의 바닥.

## 3a. SeaBIOS INT 13h 를 BM DMA 로 (`§ata-dma-vds` · 2026-11-22)

SeaBIOS PIO 경로는 섹터마다 3F6 한 번 · 1F7 BSY 폴링 · PM 타이머 (608) 를 읽는다 — 읽기라 묶을 수 없어 HV 의 DOS 로딩이
50–70 k exit/s 였다.  `third_party/seabios/.config` 에 `CONFIG_ATA_DMA=y` → INT 13h 가 PIIX BM DMA 로 가고 폴링은 명령당 몇 번
(BM 상태 C022 · 608 · 끝의 1F7).  JIT 축에도 같은 BIOS 동작이다 (BIOS 가 바뀌는 것이지 엔진이 아니다).

★**VDS 가드** (`third_party/seabios/src/hw/ata.c` `ata_try_dma`): SeaBIOS 는 버퍼를 `seg*16+off` 선형 주소 그대로 PRD 에 넣는다 (VDS 지원 없음).
V86 메모리 관리자 (EMM386 · Win386) 아래에선 UMB · EMS 프레임 · VM 별 메모리의 선형 ≠ 물리라 DMA 가 남의 물리 페이지에
쓴다 (PIO 는 CPU 가 페이징을 거쳐 쓰므로 안전).  그래서 BDA 40:7B bit 5 (VDS 있음) 가 켜져 있으면 PIO 로 떨어진다 —
당시 BM BIOS 들의 방식.  ★가드 없는 판의 실제 깨짐은 재현하지 않았다 (코드로 본 결론).

| 판 (HV_ONLY · msdoskr/trio64 bench) | PIO | DMA |
|---|---|---|
| heretic 로딩 1 초 칸 디스크 포트 읽기 | 608 19.7 k · 1F7 18.3 k · 3F6 6.3 k | C020 5.5 k · 608 5.0 k · C022 3.9 k |
| quake 앱 구간 (BMARK 틱) | 132 (7.25 s) | 113 (6.2 s) |

확인: BENCH (HIMEM 만) heretic · quake 결과 같음 · BOUT 쓰기 정상 / EMMBIG (EMM386 32 MB RAM) quake — HV · JIT 둘 다 VDS 가
켜진 뒤의 BM 시작 0 번 (임시 계측) · 끝까지 돎 / Win98 trio64 full (JIT) 바탕화면 / Win3.1 KR trio64 프로그램 관리자.
범위: SeaBIOS PCI 판 (`.config`) 만 — 486vlb (`.config-isa`, PCI 없음) · 실 Award ROM 은 그대로.  EMM386 를 쓰는 DOS 구성은 이득 없음.

## 3b. exit 한 번의 값 (2026-11-22 · `§sync-regs` · `§gdbg-cache` · `§iostr-page`)

잰 장면: Win98 trio64 full-p9x · HV_ONLY · 로그온 뒤 Voodoo 상태 폴링 (읽기의 99.5 % 가 오프셋 0x000 status ·
같은 페이지의 다른 읽기는 fbiInit0–7 만 72 번 · vRetrace 류 0 번 · LFB 0x400000대 2 k).  exit ≈ 12.9 µs 를 perf (dwarf 콜체인 ·
`OSA_HUGE=0` 이면 우리 심볼이 풀린다 · 커널 심볼은 kptr_restrict=0) 로 나눴다:

| 몫 | exit 당 | 비고 |
|---|---|---|
| KVM_RUN 안 (커널) | ≈7.5 µs | 그중 `write_ibpb` ≈2.4 µs — 커널 vmscape 완화 «IBPB before exit to userspace» (Zen1 Ryzen 3 2200G) |
| `kvm_pull_regs` — GET_REGS · GET_SREGS · GET_DEBUGREGS | ≈2.4 µs | 우리 |
| `kvm_guest_debug_apply` — 매 진입 SET_GUEST_DEBUG | ≈0.6 µs | 우리 |
| 유저스페이스 처리 | ≈1.7 µs | 고르게 퍼짐 |

호스트 바닥 (최소 KVM 벤치, 코어 3): 유저 왕복 MMIO 읽기 7.9 µs · 커널 안 coalesced 쓰기 1.19 µs · getppid 0.36 µs ·
게스트 진입 없는 KVM ioctl 0.43 µs.  유저 왕복의 커널 분기 미스 241 / exit (coalesced 21) — IBPB 가 예측기를 비운 여파.

고친 것 (각각 노브 0 = 예전 길):
- `§sync-regs` (`HV_SYNC_REGS`) — KVM_CAP_SYNC_REGS 로 regs · sregs 를 run 페이지에서 읽는다.  DR 은 거기 없어 «쓸 때» 가져온다
  (`vm_ops.sync_dr` — JIT 창 시작 `jit_load_cpu` · 스냅샷 저장 · dr6/dr7 접근자 · push 에서 그림자가 바뀐 때).  push · tlb-cross ·
  MSR · 이벤트 · XSAVE 설정 · immediate_exit 완료 뒤엔 사본을 안 믿는다.  ★사본의 `interrupt_bitmap` 은 비운다 — KVM_RUN 끝
  시점 값이라 뒤이은 GET_SREGS 와 어긋났고 (벡터 8), SET_SREGS 는 켜진 비트를 다시 건다.  `HV_SYNC_VERIFY=1` = 매 pull 을
  ioctl 과 대조 (Win98 p9x 부팅~폭풍 어긋남 0).
- `§gdbg-cache` (`HV_GDBG_CACHE`) — 설정이 같고 그 사이 SET_REGS/SREGS/DEBUGREGS 를 안 보냈으면 SET_GUEST_DEBUG 를 건너뛴다.
- `§iostr-page` (`HV_IOSTR_PAGE`) — `kvm_io_is_string` 이 페이징 중 바이트마다 KVM_TRANSLATE (16 번) 하던 것을 페이지마다 한 번.

| 같은 장면 (폭풍 한 초 칸 전체) | 끈 판 | 켠 판 |
|---|---|---|
| exit/s | 73–77 k | 91–94 k |
| exit 당 | ≈13.5 µs | ≈10.8 µs |
| 상태 읽기 ~41 만 번에 걸린 시간 | ≈5.6 s | ≈4.4 s |

남은 큰 몫은 커널 (IBPB 와 유저 왕복) — 부팅 인자 `vmscape=off` 는 보안 완화를 끄는 일이라 사용자 판단.

### 3b-2. push 쪽 (2026-12-02 · `§sync-push` · `§iostr-walk`)

잰 장면: Pandemonium 오프닝 동영상 (Win98 trio64 full-p9x · HV_ONLY · 게임이 8237 카운트 포트 3 을 초당 ~6 만 번 폴링).
ioctl 을 LD_PRELOAD 래퍼로 세었더니 (ptrace 는 막혀 있다) exit 마다 KVM_RUN 말고 셋이 더 붙었다:
KVM_SET_REGS 0.81 µs (IN 의 RAX) · KVM_SET_GUEST_DEBUG 0.45 µs (SET_REGS 가 `state_pushed` 로 §gdbg-cache 를 무력화) ·
KVM_TRANSLATE 1.31 µs (`kvm_io_is_string` — KVM_EXIT_IO 에는 문자열 표시가 없어 명령 바이트를 읽는다).

고친 것 (각각 노브 0 = 예전 길):
- `§sync-push` (`HV_SYNC_PUSH`) — GPR 만 바뀐 push 는 run 페이지 사본 + `kvm_dirty_regs` (커널이 다음 KVM_RUN 첫머리
  `sync_regs` 에서 싣는다).  게스트 디버그가 켜져 있거나 sregs 가 같이 바뀌면 예전 길.  꺼진 디버그 설정 (control 0) 은 상태를
  밀었어도 다시 안 보낸다.  맡겨 둔 GPR 이 있는 채로 ioctl pull 을 하면 먼저 SET_REGS 로 싣고, ioctl push 는 그 표시를 지운다.
- `§iostr-walk` (`HV_IOSTR_WALK`) — 명령 바이트를 우리 페이지 표 걷기 (`guest_lin_to_phys` · 2 단계 · PSE · PAE) 로 읽는다.
  long mode 는 예전 KVM_TRANSLATE 길.  `io.count > 1` 은 걷기 없이 문자열.

| 같은 장면 (2 초) | 고치기 전 | 뒤 |
|---|---|---|
| KVM_RUN | 157 k | 185 k |
| exit 당 붙는 ioctl | 3 | 0 |
| exit 당 (2 s ÷ KVM_RUN) | ≈12.7 µs | ≈10.8 µs |

`HV_SYNC_VERIFY=1` 대조 어긋남 0 (Win98 HV 부팅 · MS-DOS EMM386 HV 부팅 · Pandy HYBRID 초당 ~100 번 전환).

### 3b-3. 커널 쪽 — sregs 를 쓸 때만 (2026-12-11 · `§sregs-lazy`)

잰 법 (같은 게스트 코드를 두 VMM 에서 — BENCH-COMPARISON §exit-cost): DOS `EXITRATE.COM` (미점유 포트 `in al,dx` 고리) ·
XP `QPCRATE.EXE` (QueryPerformanceCounter = PM 타이머 포트 exit 한 번 + 시스템콜 · io_exits 와 호출 수가 1 : 1).
같은 exit 꼴인데 QEMU 대비 exit 당 DOS +0.6 µs · XP +1.2 µs.  vCPU 스레드 perf (사용자 · 커널 사이클을 exit 수로 나눔):
**사용자 공간은 우리가 오히려 싸다** (exit 당 ~4 250 ↔ ~4 410 사이클) — 차이는 다 커널 안.  커널 쪽 내역 (표본 차 → µs):
`KVM_CAP_SYNC_REGS` 의 sregs 싣기 (`svm_get_segment` · `kvm_get_segment` · `__get_sregs_common` …) ≈0.45 ·
인터럽트 창 판정 (split irqchip — PIC 이 사용자 공간: `kvm_check_and_inject_events` · `kvm_cpu_has_extint` …) ≈0.24 ·
vapic 페이지 쓰기 (§vapic-hc 의 대가) ≈0.19 · `KVM_SET_SIGNAL_MASK` 의 마스크 교체 ≈0.07 · IBPB · VMRUN 차이 ≈0.3 (원인 미확인).

고친 것: `§sregs-lazy` (`HV_SREGS_LAZY=0` = 예전) — `kvm_valid_regs` = REGS 만.  sregs 캐시 (`sregs_`) 는 `SR(k)` 로만 읽고 쓰며,
마지막 KVM_RUN 뒤 처음 쓸 때 GET_SREGS 한 번.  sregs_dirty 를 표시만 한 push 도 먼저 가져온다 (낡은 값을 밀지 않게).
가져온 수 = `[kstat] sregs_fetch=` — XP QPC 고리 · TopBench MMIO 폭풍 = 0 · 부팅 (SeaBIOS · DOS) ≈20 % of exit.

| | 예전 | §sregs-lazy | QEMU-KVM |
|---|---|---|---|
| XP QPC 한 번 (µs · 2 판) | 9.84–9.92 | 9.40–9.49 | 8.56–8.58 |
| DOS 포트 읽기 한 번 (µs) | 8.49–8.53 | 8.23–8.27 | 7.88–7.90 |
| DOS TopBench (HV · 3 판) | 108 · 111 · 110 | 116 · 116 · 116 | 121 |
| XP Quake 2 (fps · 2 판) | 47.1 · 47.1 | 47.3 · 47.4 | 50.9 |

검증: gate-quick 19 개 통과 · XP 무결성 시나리오 HV (+ 도중 스냅샷 저장 → 로드) · HYBRID · Win98 std HV · HYBRID.
남은 것 (exit 당 ≈0.85 µs): 인터럽트 창 판정은 PIC 을 커널로 옮기는 경계 결정 · 신호 마스크는 QEMU 식 immediate_exit (신호 구조 바꿈) — 기록만.

## 3c. Voodoo 첫 페이지의 RAM 사본 (`§vd-status-ram` · 2026-11-22)

드라이버가 status (0x000) 를 횟수로 수십만 번 읽는 장면 (§3b) — 그 4 KB (status · fbiInit · vRetrace · hvRetrace …) 를 HV 에서
읽기 전용 RAM 슬롯 (KVM_ROPAGE_SLOT 420 · KVM 만) 으로 비춘다.  읽기는 exit 없이 · 쓰기는 MMIO exit 로 장치에.
JIT 은 늘 장치 핸들러 (사본을 안 본다).

- **걸 때**: 같은 창에서 같은 값의 status 읽기가 64 번 이어지고 (`VOODOO_SR_RUN`) 카드가 한가할 때 (FIFO · CMDFIFO · 렌더 스레드가
  비었다 · SLI 면 짝도).
- **사본의 값**: 레지스터 읽기 switch 를 `voodoo_reg_value(…, peek)` 로 떼어 부작용 (FIFO 비우기 · 깨우기 · 로그) 없이 256 칸을
  채우고 1 KB 그림을 넷 (읽기는 addr & 0x3fc 로 갈린다).
- **정확도**: 카드 상태가 바뀌는 길은 셋 — 게스트 쓰기 (모두 exit → 사본을 끈다) · FIFO/렌더 스레드 (한가할 때만 켜고, 타이머가
  한가하지 않음을 보면 끈다) · Voodoo 타이머 스레드 (줄 · 귀선 · swap · 수평 위치에 쓰는 `tsc` — 그 스레드가 한 바퀴 (≈200 µs)
  돌 때마다 사본을 다시 쓴다).  타이머가 만드는 값은 trap 판에서도 그 바퀴 단위로만 바뀌므로 같은 정밀도.  읽기 부작용은 한가할
  때 할 일이 없다.  창이 옮겨 가면 (map/unmap) 끈다.  `VOODOO_STATUS_RAM=0` = 끔 (대조축).
- ★peek 은 모든 레지스터를 읽으므로 화면 타이밍이 서기 전 (line_time 0) 의 hvRetrace 가 0 으로 나누기 (SIGFPE — 크래시 처리기가
  안 받아 조용히 죽었다) — 이때는 줄만 돌려준다 (h_pos 0).  trap 판의 같은 0 나누기도 함께 고쳤다 (미관측 잠복 결함).

| Win98 trio64 full-p9x · HV_ONLY · 로그온 Enter 뒤 | 사본 끔 | 사본 켬 |
|---|---|---|
| 폭풍이 끝난 때 | +7 s | +2 s |
| trap 된 Voodoo 읽기 | 412 k | 12 k |

정확성: vootest (그리기 단계별 LFB CRC 24 줄) — JIT · HV 끔 · HV 켬 같음 · `VOODOO_SR_RUN=1` (사본 21 번 걸림) 도 같음.
Win98 p9x 바탕화면.  ★3D 게임 (Glide) 의 걸고 풀기 빈도는 안 쟀다 (프레임마다 슬롯을 바꾸면 비용).

## 3b. PIT 읽기 이어 실행 (`kvm.c §pit-fuse` · 2026-12-11)

정품 커널 호스트에선 8254 를 커널에 못 둔다 (카운터 2 GATE · DESIGN-LINUX-KVM-PIVOT §kirq-pit).  Win98 메모장 창 열기의 사용자 공간 exit 는
사실상 전부 VMM 의 카운터 0 읽기 한 루틴 (c0053bb1 · 링 0 · 1 ms 틱마다):

    out 43h,al ; jmp $+2 ; jmp $+2 ; in al,40h ; jmp $+2 ; jmp $+2 ; mov ah,al ; in al,40h ; xchg ah,al ; ret

= exit 3 번.  PIT 포트 (40–43) 단일 IN/OUT exit 를 서비스한 뒤 뒤따르는 단순 명령 (jmp $+2 · nop · PIT 포트 `in al,ib` / `out ib,al` ·
mov ah,al · xchg ah,al) 을 백엔드가 이어 실행하고 RIP · RAX 를 그 뒤로 둔다 → exit 1 번.  첫 명령의 효과도 우리가 싣는다 — RIP 가
바뀌면 KVM 은 미뤄 둔 완료 (complete_fast_pio_in/out) 를 linear rip 검사로 버린다.  조건: 보호 모드 링 0 또는 실 모드 · V86 아님 ·
TF 꺼짐 · 게스트 디버그 꺼짐 · long mode 아님 · 최대 12 명령 · 모르는 명령에서 멈춤.  ★게스트 DR7 실행 중단점은 안 본다.
`HV_PIT_FUSE=0` = 끔.

| Win98 w98v HV 메모장 중앙값 (3 판) | 1 | 2 | 3 |
|---|---|---|---|
| 이어 실행 (기본) | 10.3 | 11.3 | 10.7 |
| 끔 | 12.8 | 12.6 | 12.6 |
| 8254 커널 (`KIRQ_PIT=1` · 기준점) | 9.9 | 9.4 | 9.7 |

QEMU-KVM 9.4 ms 대비 +15 % 가 남는다 — 카운터 읽기마다 남는 exit 1 번.  정품 커널에서 포트 읽기를 사용자 공간 없이 끝내는
수단은 커널 PIT 뿐이다.  회귀: 실 Award · SeaBIOS DOS HV TopBench OK (BIOS 틱 66.95 · 67.01 s) · Win98 시계 0.997 · HYBRID 1.002.

## 4. 남은 후보 (잰 것)

- 3DA 귀선 폴링 · RTC 70/71 · PIC EOI 20/A0 — 읽기이거나 IRQ 주입 시점에 걸려 묶지 않는다.
- SB16 DSP 상태 22E 폴링 (부팅 구간 ~43 k/s) · PIIX BM DMA 레지스터 (C000–C00A) — 읽기 / DMA 시작이라 묶지 않았다.
- ★IDE PIO **쓰기** `rep outsw` = 워드마다 exit 하나 (2026-12-11 실측 · Win98 ESDI_506 · w98v).  KVM 은 INS 는 한 exit 에 묶어
  주지만 OUTS 는 원소 하나씩이다 → 섹터당 256 exit.  **→ §ide-coalesce 로 묶음 (12-11):**
  - 데이터 쓰기는 버퍼에 쌓일 뿐이라 링에 둔다.  링이 차면 (~170) KVM 이 exit 한다 → 섹터당 사용자 공간 exit 1 번.
  - 섹터 · 블록 끝의 꼬리가 링에 남으면 BSY · IRQ 가 비울 때까지 늦는다 (게스트가 커널 안 HLT 로 IRQ14 를 기다리면 계기가 없다)
    → ata.c 가 쓰기 단계 (PIO 쓰기 · ATAPI 패킷 · MODE SELECT) 동안만 게스트 시간 20 µs 타이머 (`ATA_POKE_US`) 를 건다 — 그 기한이
    KVM_RUN 을 끊고 exit 이 링을 먼저 비운다.  주기 5 / 20 / 100 µs = 8.35 / 8.28 / 8.91 s.
  - w98v 9.5 MB xcopy: HV 42.5 s → **8.3 s** · 217 파일 원본과 같음 (호스트 mtools 대조).  같은 날 JIT 4.97 s · HYBRID 6.27 s.
  - 남는 몫 = KVM 커널 안의 OUTS 원소당 exit + 에뮬 (~1.2 µs × 256).  번들 커널이면 INS 처럼 묶는 KVM 패치가 다음 후보.
  - ★HYBRID 로 시작하면 안 묶는다: 사용자 공간 exit 가 사라져 미터에겐 HV 가 싸 보이고 (커널 안 exit 는 KVM_RUN 시간에 묻힘)
    복사 동안 HV 에 머물러 6.33 → 8.24 s 로 나빠졌다.  `HV_COALESCE_IDE=0|1` = 강제.
