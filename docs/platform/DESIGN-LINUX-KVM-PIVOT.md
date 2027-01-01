# thin Linux + 유저스페이스 VMM — 플랫폼 구조

우리 앱은 **thin Linux 커널 + custom PID 1 + 유저스페이스 VMM(`/dev/kvm`)** 위에서 돈다.
이 문서는 그 구조의 불변·책임 경계·런루프/타이머/표시 리듬 계약과 호스트 백엔드 지도를
정리한다.  코드 주석이 이 문서의 절 번호(§2.2 · §2.3 · §2.4 · §3 · §5.x)를 인용한다.

## 불변 (정체성/UX — 동결)

> **우리가 만드는 건 «베어메탈 앱» 이다.**  Linux 커널은 사용자에게 **보이지 않는
> 펌웨어-유사 기반**일 뿐이다.  전원을 켜면 *즉시* 우리 앱의 빈티지 POST 화면이 뜨고 그게
> 게스트로 이어진다.  Linux 부팅 메시지·로그인·셸·desktop·branding은 **일절 없다** (예외 = 사용자가 Ctrl+T 로 직접 여는 고급자용 터미널 · 2026-12-25 사용자 · DESIGN-INSTALL-LAYOUT §mgr-term).
> 커널/init 시간은 splash 뒤로 묻혀 보이지 않아야 한다.
>
> 이 불변이 패키징을 제약한다: 커널 콘솔 무출력(`quiet`, fbcon off / 우리가 프레임버퍼를
> 즉시 점유), **VMM = PID 1**이 부팅 최초 시점에 화면을 잡아 POST를 곧바로 그림,
> initramfs-only, 로그인/셸 없음.

## 2. 핵심 아키텍처

**형태**: thin Linux 커널 + custom PID 1(`appliance/appliance-init`) + 유저스페이스 VMM
(`build/kvm-vmm`, 진입 `src/vmm_main.c`).  SeaBIOS가 게스트 펌웨어다.

**게스트-측(호스트 무관, 우리 것):** 전 디바이스 에뮬레이션(VGA/VBE·SB16/OPL3·IDE/ATA/ATAPI·
FDC·PCI·DMA·PIC/PIT·RTC/CMOS·ne2k·SMM·fw_cfg·ACPI), 가상 CPU(JIT 엔진 + KVM 네이티브 실행 —
모델·엔진 구분은 CLAUDE.md §CPU Virtualization), UI(Setup/Hypervisor/snapshot/screenshot/
file dialog), snapshot 엔진, 입력 라우터, 전원관리(S3/S4/S5).

**호스트-측(Linux 서비스 위의 얇은 백엔드):** 각 에뮬 디바이스의 *게스트-측 모델은 그대로*,
*호스트 백엔드만* Linux API를 호출한다 (파일 지도 §5).
- VM 메커니즘 → `src/kvm.c` (vm_ops를 KVM ioctl로 구현)
- display → DRM-KMS (`src/host/drm.c`, dev-box는 SDL 창 `src/host/sdl_fb.c`)
- 입력 → evdev (`src/host/evdev.c`, dev-box는 `src/host/sdl_input.c`)
- 오디오 → ALSA (`src/host/alsa.c`)
- 디스크 → 커널.  패스스루는 커널 블록 디바이스를, 이미지 디스크는 커널이 마운트한 설치
  볼륨(디스크 풀) 위의 파일을 pread/pwrite 한다 (`host/disk_blockdev.c` — 둘 다 같은 길).  앱이 호스트
  파일시스템을 직접 파싱하지는 않는다.
- USB → Linux가 소유 (HID는 evdev, 스토리지는 블록으로 올라옴)
- 네트워크 → NE2000 게스트 모델 + 호스트 백엔드(`src/host/net_*.c`, 기본 libslirp NAT)
- 호스트 타이밍·인터럽트·스레드 → Linux (§2.4)

## 2.1 커널 소유권 · 부팅 핸드오프

**커널은 우리가 소유한다.** config·커맨드라인·빌트인/모듈 구성·initramfs·init·PID 1까지
전부 우리가 정한다 (`appliance/kernel/`, `appliance/build-initramfs.sh`, `appliance/appliance-init`).

**단 «커널 소유» ≠ «앱 본체가 커널 공간에서 실행».** 커널과 VMM(유저스페이스, PID 1)은 별도
바이너리·주소공간·링이다.  부팅은 3구간이다:

- **① 커널 코어 부팅** (압축해제 → initramfs → PID 1 exec): 앱 본체는 아직 없다.  화면은
  커널/initramfs 메커니즘으로만 그린다 — 빠르게·조용히(`quiet`, fbcon off).
- **② 디바이스 드라이버 init** (USB·디스크·GPU/DRM·오디오; 유저스페이스와 겹쳐 비동기):
  VMM(PID 1)이 **이미 화면을 그리는 동안** 나머지 드라이버가 올라온다.  앱은 필요한 장치
  readiness만 비동기로 기다린다.
- **③ 정상 런타임**.

§불변의 «splash 뒤로 묻힘» 은 ①을 앞지르는 게 아니라 **가리는 것**이다.  펌웨어 프레임버퍼
(efifb/simpledrm)는 GPU 드라이버 없이 즉시 그릴 수 있어, VMM이 PID 1 되는 순간 거기 그리고
실기 GPU의 DRM/KMS가 준비되면 갈아탄다 (host_drm의 2국면).

**부팅 splash = 2-tier:**
- **갭(펌웨어 → GRUB → 커널 → /init, VMM 전)**: 정적 커버만.  postfx·동적텍스트·설정연동 없음.
- **VMM 뜬 뒤**: 앱의 완전판 splash(postfx 포함)가 이어받는다.
- 부팅 순간 splash는 디스플레이 설정(postfx) 비연동 — postfx는 게스트 화면에 적용되는 것이다.
- 근거: 완전판을 갭에서 재현하려면 render/compositor/postfx/폰트/설정을 초기 유저스페이스로
  복제해야 한다.  plymouth 등 외부 splash도 쓰지 않는다 (§2.2).

**배포 모드 2종:**
- **어플라이언스 모드(주력)**: 우리 thin 커널을 싣는다.
- **기존 distro 위 앱 모드(부차)**: 사용자의 Linux 위 `/dev/kvm` 앱.  dev-box(`tools/prun.sh`)가 이 모드.

## 2.2 책임 경계 — 무엇을 만들고 무엇을 위임하나 (잠정)

> **잠정:** 아래 경계는 지금의 기본값이다.  커널 소유의 이점(링 0·하드웨어 폴트·페이지 표
> 직접 제어 등)을 쓰려고 라인 아래로 내려가는 안은 열려 있고, 넘을지는 사용자가 정한다.

**원칙: 정체성 = 책임.** 우리가 만드는 건 **«빈티지 PC + 그 어플라이언스 UX» 를 정의하는 것**
이다.  그 외 플랫폼 배관은 Linux 것을 **가져다 설정**한다.

**기술적 경계선 = Linux 시스템콜/유저스페이스 API 라인.** 그 위(우리 앱): 에뮬 머신 + 어플라이언스
UX + Linux API를 호출하는 얇은 백엔드.  그 아래(Linux): 드라이버·하드웨어·스케줄러·FS·네트워크
스택.  커널/이미지는 소유·설정하되 지금은 시스템콜 라인 아래 코드를 짜지 않는다.

**3-질문 테스트 (이걸 만들어야 하나?):**
1. 에뮬 머신이나 UX/정체성을 정의하나? → **우리 것.**
2. Linux가 이미 주는 범용 호스트 설비인가? → **위임**(설정만).
3. (1)을 (2)에 잇는 얇은 어댑터인가? → **우리 것, 단 얇게** (드라이버 재구현 금지).

**안 만든다:** 디스플레이 서버·컴포지터·윈도우 매니저(풀스크린 단일 서피스)·범용 init/서비스
매니저(PID 1은 VMM 띄우는 최소한만)·드라이버·장치 열거/핫플러그 데몬·패키지매니저.

## 2.3 HLT · 인터럽트 런루프 모델

**§split-irqchip (2026-12-10 사용자 결정)** — 로컬 APIC 이 있는 머신 (i845) 에선 `KVM_CAP_SPLIT_IRQCHIP` 으로 로컬 APIC 만 커널에 둔다
(노브 `SPLIT_IRQCHIP=0` = 아래 예전 길).  PIC · PIT · IOAPIC 은 우리 것 그대로다.
- 주인은 엔진을 따른다: HV = 커널 LAPIC · JIT = `lapic.c`.  넘김 = `apic_bus_set_kernel` (`vcpu_cpu_set` 안 · 엔진과 같은 자리) —
  `KVM_GET/SET_LAPIC` 1 KB 를 주고받고, 버스 주기는 `KVM_CAP_X86_APIC_BUS_CYCLES_NS` 로 우리 100 MHz 에 맞춘다 (KVM 은 TMCCT 에서 타이머를 잇는다).
  JIT 동안 커널 LAPIC 은 하드웨어 끔 (IA32_APIC_BASE bit 11) · 소프트웨어 끔 · 타이머 멈춤 · IRR 비움 — 리프 스텝의 FEE00000 접근이 우리에게 온다.
- 배달: IOAPIC → `KVM_SIGNAL_MSI` · 레벨 핀은 `KVM_SET_GSI_ROUTING` 으로 알려 EOI 가 `KVM_EXIT_IOAPIC_EOI` 로 온다 · 8259 는 `KVM_INTERRUPT`
  (`ready_for_interrupt_injection` 일 때) · TPR 패치 (kvmvapic) 는 `KVM_TPR_ACCESS_REPORTING` + `KVM_SET_VAPIC_ADDR`.
- 함정 (12-10 XP HYBRID 에서 겪음):
  ① `KVM_SET_SREGS` 는 cr8 로 커널 TPR 을 늘 쓴다 — 밀기 전에 커널 값으로 (§tlb-cross 가 낡은 f 로 덮어 IRQL_NOT_LESS_OR_EQUAL).
  TPR 아래 4 비트는 잃는다 (전달 판정은 위 4 비트).
  ② HLT 는 커널 안 — 커널이 HALTED 로 쥔 vCPU 는 JIT 으로 넘기지 않는다 (`kvm_backend_switch_blocked`) · 넘기면 돌아온 HV 에서 IF=0 인 채 잔다.
  ③ 커널이 배달 중인 이벤트 (`KVM_GET_VCPU_EVENTS` injected) 가 있으면 넘김을 미룬다.
- ★§vapic-event (12-26): `KVM_EXIT_TPR_ACCESS` 뒤에는 **늘 레지스터를 다시 싣는다** (`regs_dirty`).  KVM 은 TPR 기록을 `KVM_REQ_EVENT` 가 걸린 진입에서만 쓰고
  나올 때는 늘 읽어 APIC TPR 을 덮으므로, EVENT 없이 들어가면 방금의 TPR 쓰기가 옛 값으로 되돌아간다 (§sync-push 로 SET_REGS 를 아끼면서 생긴 틈 — QEMU 는 늘 싣는다).
  XP 부팅에서 IRQL 이 틀어져 가끔 STOP 0xC5 · 0x7B.  EVENT 를 반반으로 섞으면 42 번 중 29 번 실패 (0x7B 3 번) · 늘 걸면 14 번 중 0 번.
- §vapic-hc: 커널이 쥐는 동안 kvmvapic ROM 의 IRQ 폴 («mov eax,1; nop; out 7Eh») 을 하이퍼콜 (`KVM_HC_VAPIC_POLL_IRQ` — AMD 호스트는
  vmmcall) 로 바꿔 커널 안에서 끝낸다 (QEMU patch_hypercalls).  우리가 쥐면 (JIT · 스냅샷 저장 직전) 포트 꼴로 되돌린다 — ROM 바이트는 RAM 과 함께 저장된다.
- 스냅샷: 저장 전에 커널 LAPIC 을 `lapic.c` 로 가져오고 (`apic_bus_kernel_sync_out`) · 로드는 우리 쪽에서 시작한다.  커널의 HLT 는 저장하지 않는다 (가짜 깨어남).

**§kirq (2026-12-11 사용자 결정 «커널 irqchip 으로 옮기는 쪽으로»)** — 로컬 APIC 없는 머신 (8259 가 인터럽트 컨트롤러) 의 HV 엔진에선
`KVM_CREATE_IRQCHIP` + `KVM_CREATE_PIT2` 로 8259 쌍 · 8254 를 커널에 둔다 (노브 `KERNEL_IRQCHIP=0` = 아래 예전 길).  정본 주석 `src/guest/irq/kirq.h`.
- 왜: 호스트 커널의 VMSCAPE 완화 («IBPB before exit to userspace» · 현행 기본) 로 사용자 공간 exit 하나 ≈ IBPB 2 µs + 식은 분기 예측기.
  Win98 창 열기의 PIT · PIC exit (≈ 400+ / 창) 가 QEMU-KVM 과의 차 전부였다 — 메모장 13.4 → 9.8 ms (QEMU 9.4).
- 주인은 엔진을 따른다 (split 의 LAPIC 과 같은 자리 · `vcpu_cpu_set`): HV = 커널 · JIT = `pic.c` · `pit.c`.  넘김과 스냅샷은 우리 스냅샷
  페이로드 (pic 28 B · `pit_snap_v3_t`) 를 거친다.  61h (스피커 · 리프레시) 는 우리 것 — 카운터 2 는 61h 접근 · 오디오 때 커널에서 당겨 온다.
- 커널 모델의 차이 (QEMU-KVM 과 같음): 엣지 줄이 INTA 전에 내려가도 IRR 이 남는다 · `KVM_SET_PIT2` 는 카운터 0 의 주기를 «지금» 부터
  다시 센다 (넘길 때 위상 ≤ 한 주기) · `KVM_GET_PIT2` 는 카운터 0 의 위상을 안 준다 (hrtimer 에서 셈 — 넘긴 시각으로 센다).
- 대가: 커널 LAPIC 이 함께 생겨 (하드웨어 끔) exit 마다 CR8 ↔ TPR 동기 · MMIO 쓰기마다 LAPIC 범위 확인을 한다 — exit 가 초당 수십만인
  판 (Doom2 평면 VGA · HV 12 fps) 이 8 % 느려진다 (QEMU-KVM 9.7 fps 와 같은 구성).  그런 판은 HYBRID 가 JIT 으로 넘기는 대상.
- ★**§kirq-pit (12-11 사용자: 기본 = 8259 만 커널)** — 정품 KVM 의 PIT 는 카운터 2 의 GATE 를 무시한다 (`pit_set_gate` 의 «XXX: just
  disable/enable counting» · 모드 0/2/3/4 가 GATE 낮아도 센다).  실 Award 4.51PG POST 14h (8254 시험: GATE 낮춘 채 카운터 2 모드 0 에
  FFh → 래치해 FFh 를 기대) 가 F2h 를 읽고 `CLI; JMP $` 로 멈췄다.  0x40–0x43 은 한 장치라 카운터 2 만 떼어 올 수 없다.
  그래서 8254 는 **우리 번들 커널의 KVM 을 고친 경우에만** 커널 것이다 (1번 · 사용자 결정 · 표식 `/sys/module/kvm/parameters/osa_pit_gate`) ·
  정품 커널이면 8259 만 커널 (`KIRQ_PIT=1/0` = 강제).  Win98 메모장: 끔 13.4 · 8259 만 12.5 · 8259 + 8254 9.8 ms (QEMU-KVM 9.4).
- ★**§kpit-late (12-11 사용자 결정)** — 정품 커널에서도 **부트 섹터부터는 8254 가 커널** 이다.  POST 동안은 우리 것 (Award 14h 통과) ·
  선형 0x7C00 첫 실행에서 `KVM_CREATE_PIT2` + 우리 상태를 실어 넘긴다.  감지 = HV 의 DR0 실행 중단점 (KVM_SET_GUEST_DEBUG · 걸리면
  해제) + JIT 의 물리 0x7C00 블록 번역 (HYBRID 에서 부트 섹터가 JIT 에서 돌 때).  ★대가 (사용자가 받아들임): 그 뒤 «GATE 낮음 =
  카운터 2 멈춤» 에 기대는 게스트는 실기와 다른 값을 본다 — QEMU-KVM 과 같은 처지.  KVM PIT 는 못 없앤다: 전체 리셋은 VMM 을 다시
  띄우고, 실 Award 에서 8042 FEh (CPU 리셋) 는 Award 가 스스로 전체 리셋으로 넘겨 새 VM 에서 POST 가 돌았다 (12-11 확인).
  `KIRQ_PIT_LATE=0` = 예전 (8259 만).  Win98 w98v 메모장 HV 9.7 / 9.5 · HYBRID 9.5 / 9.7 ms (QEMU-KVM 9.4) · 실 Award DOS HV · HYBRID
  TopBench OK (틱 66.95 · 67.12 s).  §pit-fuse (DESIGN-HV-EXITS §3b) 는 POST 동안 · `KIRQ_PIT_LATE=0` 일 때의 몫.
- ★**§kpit-win (12-18)** — 정품 커널에서 **HYBRID 로 시작한 판**은 8254 를 부트 섹터가 아니라 **보호 모드 OS 가 뜰 때** 커널로 넘긴다
  (HV 에서 20 ms 마다: CR0 PE·PG 켜짐 + IDT 가 80000000h–EFFFFFFFh) · 부트 섹터 뒤에 실행 중 HV_ONLY 로 바꿔도 넘긴다.  까닭: 정품 PIT 는
  JIT → HV 넘김마다 카운터 0 을 처음부터 세서, 넘김이 주기 머리를 기다리거나 (§kirq-align) 게스트 시간을 잃는다 — DOS 게임은 우리 8254 로
  둘 다 없어지고, Win9x 는 커널 8254 로 창 속도를 지킨다.  윈도우가 뜬 뒤 (그 안의 DOS 게임 포함) 는 예전과 같다.  HV_ONLY 시작은 부트 섹터 그대로.
  이때만 전환 규칙도 번들 커널 것 (RT_NET 2 · OPENJ · EAGER 150) + 토막 창 수정 (`HYB_FX_JMIN_US=900`) 이 기본이다 — 8254 만 바꾸면 Cirrus Quake 가
  느려진다 (셋이 한 묶음).  `KPIT_WIN=0` = 셋 다 예전.  숫자 = [../cpu/BOX-RUNNER-CHECK.md](../cpu/BOX-RUNNER-CHECK.md) §6.
- **번들 커널 패치** `appliance/kernel/patches/0001-kvm-i8254-gate-and-phase.patch` (build.sh 가 적용): ① GATE 낮으면 카운터 1/2 가
  선다 (모드 0/4 = 멈췄다 이어 셈 · 모드 2/3 = 서고 OUT 높음 · 상승 에지에 다시 실음) ② `KVM_SET_PIT2` + `KVM_PIT_FLAGS_OSA_PHASE` =
  각 카운터의 count_load_time 그대로 (카운터 0 = 첫 만료를 그 위상에) · `KVM_GET_PIT2` 가 카운터 0 · 멈춘 카운터의 실효 load time 을 준다
  ③ `KVM_PIT_FLAGS_OSA_GATE2` = 카운터 2 GATE 만 (61h 는 우리 것 — 다른 카운터는 안 건드림) ④ 표식 `kvm.osa_pit_gate`.
  이 커널이면 §kirq-align 의 기다림이 없다 (넘김이 위상째).  어플라이언스 (qrun) 에서 실 Award HV_ONLY · HYBRID POST 통과 (12-11).
- **§dmx-nest** (12-17): 정품 커널의 PIT 는 밀린 틱을 ACK 마다 곧바로 다시 세워 IRQ0 이 겹친다 — DMX (Heretic) 가 네 겹째에 EOI 를 빠뜨려 멈췄다
  (바쁜 호스트).  카운터 0 주기 ≥ 3.5 ms 일 때만 다시 넣기를 끈다 (`kpit_rate_tick`) · `KPIT_REINJECT=1/0` = 늘 켬/끔.  번들 커널은 그대로 —
  간격을 둘 자리는 커널 패치 (안 함).  잰 값 = docs/cpu/BOX-RUNNER-CHECK.md §6.
- **§kirq-pause** (12-11): 커널 8254 는 호스트 시계로 돌아 게스트를 멈춘 동안 (콘솔 · Setup · 스냅샷) 의 틱을 재개 뒤 reinject 로 몰아
  넣었다 (DOS 30 s 멈춤: 게스트 시계 +2.8 / +18 s · 20 s 뒤에도 따라잡는 중).  멈춤 게이트에서 8259 · 8254 를 우리에게 가져오고
  (우리 PIT 는 게스트 시간과 함께 선다) 다음 HV 진입에서 커널로 돌려준다 → 대조군과 같음 (17.52 ↔ 17.63 s).
- 시작 모델 HV_ONLY · HYBRID 에서 만든다 (irqchip 은 vCPU 전에 만들어야 해서 JIT_ONLY 시작 판은 예전 길).
- **§kirq-align** (12-11 사용자 «1번으로»): JIT → HV 넘김은 우리 카운터 0 의 주기 머리 (틱 직후 · ≤ 1/16 주기) 까지 JIT 으로 기다린다 —
  `KVM_SET_PIT2` 의 «지금부터» 가 곧 맞는 위상이다.  틱은 늦지 않는다 (기다리는 동안 우리 PIT 가 낸다) · 늦는 것은 HV 로 가는 시점뿐
  (≤ 한 주기 — 8254 최대 54.9 ms · 상한 두 주기 + 1 ms 뒤엔 그냥 넘김 · 주기 모드가 아니면 안 기다림).  반대 방향은 넘긴 시각으로 위상을 센다.
  Win98 HYBRID 메모장 9–10 ms (kirq 끔 11–14) · 시계 0.997 · DOS TopBench HYBRID BIOS 틱 = 대조군 (67.28 ↔ 67.01 s).

**§kirq-pulse (2027-01-01)** — 커널이 IRQ0 (제 8254) · IRQ2 (연결선) 을 «올림 → 내림» 으로 움직이는 사이에 `KVM_GET_IRQCHIP` 이 읽으면 `last_irr` 가 1 로 나온다.  그것을 다음 JIT → HV 넘김에 되돌려 주면 첫 틱이 엣지로 안 잡히고, KVM 의 reinject 는 그 EOI 를 기다리며 틱을 영영 안 보낸다 (Super Tetris 가 멈추고 메뉴를 드나들면 풀림).  이 두 선의 상태는 어느 쪽으로도 옮기지 않는다.  실측: 5 kHz 에서 읽기 ~1400 번에 한 번 · 그 순간을 만난 왕복 4823 번 중 4821 번 끊김 → 고친 뒤 4777 번 중 0.

**§kpit-floor (2027-01-01)** — KVM 의 8254 는 주기 타이머를 `min_timer_period_us` (기본 200 µs = 5000 Hz) 아래로 못 가게 자른다.  IRQ0 처리기에서 소리를 한 점씩 내는 도스 게임은 더 빨리 건다 (삼국지 무장쟁패 = reload 149 · 8008 Hz) → 소리가 느리고 뭉개지며, 그 틱을 세어 이어 주는 BIOS 시계 (46Ch) 도 초당 13–17 번으로 느려져 게임이 느리다 (JIT 18.2).  번들 커널이면 VMM 이 켤 때 20 µs 로 낮춘다.  정품 커널 (리눅스 박스) 의 설정은 안 건드린다: 도스의 HYBRID 는 8254 가 우리 것이라 괜찮고 (§kpit-win), 커널이 쥔 구간은 Hybrid 가 JIT 으로 간다 (DESIGN-HYBRID §3.2).  남는 한계 = 정품 커널의 HV_ONLY.

예전 길 — LAPIC 없는 머신 · `SPLIT_IRQCHIP=0`: **in-kernel irqchip을 쓰지 않는다** (2026-11-29 사용자: 06-13 KVM 백엔드 1 증분 때 기존 PIC/PIT 를
그대로 이으려고 정한 구현 사정이지 따져 정한 원칙이 아님). PIC/PIT/APIC를 게스트-측에서 우리가 소유(정밀 에뮬·
스냅샷 직렬화·검증 라벨)하므로 게스트 IRQ 주입은 userspace(`KVM_INTERRUPT` / IRQ window)로
하고, HV 축에서 게스트 HLT는 `KVM_EXIT_HLT`로 userspace에 나온다.  irqchip을 켜면 PIC/APIC를
KVM 커널 모델에 양도해야 해 위와 충돌한다.

`KVM_EXIT_HLT`는 RIP를 HLT *다음* 명령으로 advance한 채 나오므로 «정지» 의미는 userspace 책임이다:
- **재진입(`KVM_RUN`) 기준 = 게스트 PIC의 deliverable IRQ**(`IRR & ~IMR`, IF).  deliverable이면
  주입 후 재진입.  없으면 **재진입 금지**(HLT 지속) — 그냥 재진입하면 advance된 RIP 때문에 HLT를
  건너뛴다.
- **깨우개는 종류를 가리지 않는다.** 모든 호스트 이벤트 fd를 한 `ppoll`로 기다리고, 깨어나면
  `vcpu_run` 루프 top이 평가한다 (`deliverable IRQ OR NMI OR SMI OR reset_pending OR UI-event`).
  signal은 깨우개일 뿐 게스트 인터럽트가 아니다 (spurious wake 대비 조건 재확인).

**호스트 I/O 백엔드의 역할 = «깨울 fd 소스 마련»** (timerfd = 타이머 휠, evdev = 입력, eventfd =
디스크 완료 등 → `vmm_register_host_sources()`, `src/host/event.h`).

## 2.4 타이머 · 스레딩 모델

**`bsp_only` = 동시성-안전 경계.** 타이머 콜백은 «도는 동안 게스트 명령어가 동시 실행되지
않는다» 는 가정의 유무로 갈린다.  `bsp_only=FALSE`(AP-eligible)는 동시성-안전이 증명된 콜백,
`bsp_only=TRUE`는 그 가드가 없는 콜백.  **이 플래그가 스레드화 가능 여부의 기준이다.**

**스레딩 = 커널 네이티브** (`src/host/timer_timerfd.c`).  AP-eligible 콜백은 per-(func,arg)
워커 스레드로 디스패치된다 — 커널 스케줄러가 선점하므로 한 콜백이 뒤 콜백을 직렬 지연시키지
않는다.  `bsp_only=TRUE` 콜백은 큐에 쌓였다가 **vCPU 스레드의 exit-사이 이벤트 단계**에서
`timer_bsp_drain()`으로 순서대로 돈다.

**타이머 = 커널 timerfd 위 우리 가상-시간 레이어.** 게스트 가상 TSC(`tsc_now`, pause 동결)와
실 TSC(`tsc_rdtsc`)가 분리돼 있으므로 커널 타이머를 직접 쓰지 않는다.  `src/tools/timer.c`의
GUEST/HOST 클럭-도메인 로직이 그 레이어다: 가상-TSC deadline을 현재 pause offset 반영해
최소-deadline `timerfd`로 무장하고, pause 시 GUEST-도메인 타이머를 동결(HOST-도메인은 계속 → UI 유지).

**락 범위 = render-invariant로 좁힌다.** **VGA 프레임버퍼 픽셀은 잠그지 않는다** — 렌더 쪽은
현재 VRAM을 그대로 샘플링하고 게스트의 동시 쓰기는 tearing으로 수용한다(실제 CRT 동작).  락은
**구조적 상태에만** — 모드/팔레트/디바이스 레지스터, PIC IRR, 오디오 링.  스레드는 순서 의존
버그를 없애지 않고 드러내므로, 순서가 중요한 곳의 동기화는 우리 몫이다.
`lock_acquire/release` 자리는 `src/host/shim/lock.h`의 프로세스 전역 재귀 mutex로 이어지지만
기본은 꺼져 있다(`kvm_lock_enabled = 0`) — 장치별 락이 그 자리를 맡는다 (`dev_lock.c`).

## 2.5 디스크 레이아웃 · 부트로더

우리 파티션은 없다 — ESP 의 GRUB + 설치 폴더 (호스트 볼륨의 폴더 · 또는 부팅 USB 의 exFAT 볼륨).  배치 정본
[DESIGN-INSTALL-LAYOUT.md](DESIGN-INSTALL-LAYOUT.md).  설치 폴더의 `boot/` = 커널 + initramfs(VMM+SeaBIOS+번들 FreeDOS) +
공유 자산(MESA · MIDI · OSAGPU.SQF), `machines/<이름>/` = 머신 폴더 (config · CMOS · 스냅샷 · 스크린샷), `disks/` = 게스트
디스크 이미지 풀.

게스트 디스크 = 이미지 파일 또는 패스스루 디스크 통째 — 정본 [DESIGN-GUEST-DISK.md](DESIGN-GUEST-DISK.md).

**원칙: 벌크는 설치 폴더, ESP는 최소 부트 스텁만.** 공유 ESP를 최소화해 타 OS와 공존한다.

**부트로더 = GRUB.**  설치 볼륨을 찾아 `boot/` 의 커널+initramfs를 읽는다 (`loader.cfg` → `machines.cfg`).
`/init`은 커맨드라인의 `osaenv.NAME=VALUE`를 VMM 환경변수 `NAME=VALUE`로 넘긴다.

**앱 거주 = initramfs(RAM).** 런타임에 `/init`(`appliance/appliance-init`)이 설치 볼륨을 마운트하고 머신 폴더를
`/meta`에 bind 해 VMM이 config/CMOS/스냅샷/스크린샷/로그를 POSIX로 다룬다 (DESIGN-META-KERNEL-FS.md).
마운트 실패 시 VMM은 degraded로 돈다.

**설치 형태:** 기본으로 뜨는 GRUB 의 주인 리눅스에서는 그 GRUB 에 항목 추가 · 윈도우만 있는 PC 는 우리 GRUB 을 ESP 에.
GRUB 자체 설정(대기 시간 · 기본 항목)은 건드리지 않는다 — DESIGN-INSTALL-LAYOUT.md §GRUB 연동 · §grub-mark.

## 2.6 GPU 드라이버·펌웨어 거주

**실기 GPU 드라이버(amdgpu/i915/nouveau/radeon)는 `=m`, 펌웨어와 함께 설치 폴더 `boot/`의 squashfs 한 장
(`OSAGPU.SQF`)으로 싣는다.**
- **빌드머신 비종속.** 펌웨어는 고정된 linux-firmware 릴리스(`appliance/firmware/VERSION`)에서 온다.
- **RAM이 아니라 디스크 비용.** initramfs는 세션 내내 RAM 상주인데 펌웨어는 그 기계 몫 하나만 쓰인다.
- **첫 픽셀 불변.** DRM core·simpledrm·bochs·virtio-gpu는 `=y`.  첫 픽셀 경로는 모듈을 타지 않아야
  한다 — 모듈은 설치 볼륨에 살고 그 볼륨은 부트 디스크를 찾은 뒤에야 마운트된다.

**파일이 아니라 squashfs인 이유:** 설치 볼륨은 FAT·exFAT·NTFS 일 수 있고 펌웨어/모듈 조회는 대소문자를 구분한다.
FAT 에서 8.3에 맞는 이름이 대문자 단문 엔트리로 저장되면 커널의 소문자 요청이 빗나가며, 그 실패는 실기에서만 드러난다.

**모듈 로드는 VMM과 병렬**이다.  `/init`이 modprobe를 동기로 기다리면 GPU 프로브 전체가 첫 픽셀
앞에 놓인다.  host_drm의 2국면이 «디스플레이를 이미 획득한 뒤 실기 GPU가 나타남» 을 처리한다.

**`OSA_NO_GPU=1`** (커맨드라인 `osaenv.OSA_NO_GPU=1`): 실기 GPU 드라이버를 건너뛰고 펌웨어
프레임버퍼만 쓴다.  드라이버가 *로드에 실패*하면 simpledrm이 살아남아 무해하지만, *로드 후 화면을
못 몰면* 커널이 이미 simpledrm을 제거해 폴백이 없다 — 설치 미디어 재작성 없이 빠져나올 노브다.

## 3. 게스트 메모리 = KVM 슬롯 모델

`remap_page`/`set_page_perm` 용처가 전부 **연속 영역**(BIOS shadow 0xC0000–0xFFFFF, VGA 창
0xA0000–0xBFFFF, SMRAM, VBE LFB, option ROM)이라 KVM 슬롯 수십 개로 충분하다.  매핑은 3패턴으로
환원된다:
- 정상 slot (RAM)
- `KVM_MEM_READONLY` (읽기 직접 · 쓰기 trap)
- no-slot (`KVM_EXIT_MMIO` 전트랩)
- + `KVM_MEM_LOG_DIRTY_PAGES` (스냅샷)

**동적 RAM↔트랩 전환**(예: VGA planar 모드만 트랩)은 모드 변경 시점의 `KVM_SET_USER_MEMORY_REGION`
한 번으로 표현한다.  슬롯 재구성은 PAM 쓰기·VGA 모드 변경·SMM 진입마다 일어난다.  디스크
바인딩·host-disk 숨김은 블록 I/O 레벨이라 메모리 모델과 무관하다.

★MMIO exit 비용은 **HV 축**(게스트 x86를 하드웨어로 실행)의 이야기다.  JIT 축은 링 0 런타임 VM
안에서 장치 접근이 함수 호출이다 (docs/cpu/DESIGN-JIT-RING0.md).

## 5. 호스트-측 파일 지도

### 5.1 src/ 처리 — Linux가 대체한 것 · 하단만 Linux인 것 · 그대로인 것

§2.2 경계의 구체 적용 (`src/guest` = 에뮬 머신은 전부 우리 것이라 생략).

**Linux가 대체 (우리 코드 없음):** 호스트 인터럽트/타이머 하드웨어, 호스트 PCI 열거, 입력 하드웨어
(→ evdev), HDA(→ ALSA), 디스크 컨트롤러(→ 블록 디바이스), NIC, 물리 메모리 관리(→ mmap).

**상단 유지 · 하단만 Linux:**
- `tools/host_disk.c` — read/write 추상화·디스크 식별(우리 부트 디스크 표시) 유지, 백엔드는 커널 블록 디바이스·파일
  (`host/disk_blockdev.c` path open + pread/pwrite), 열거도 커널에 위임(`host/disk_enum.c`).
- `fs/posix.c`·`fs/posix_host.c` — fs_volume의 FS-read 백엔드 (picker 등).
- `driver/kbd_dev.c`·`mouse_dev.c`·`input_router.c` — 상태추적·라우팅 유지, 소스 = evdev / SDL.
- `tools/timer.c` — 콜백 스케줄 서비스, 백엔드 = timerfd + 스레드 (§2.4, `host/timer_timerfd.c`).
- `tools/tsc.c` — tsc_pause 가상시계 유지.
- `tools/serial.c`·`tools/debug/debug_printf.c` — 진단 출력 → stderr/로그.
- `tools/debug/breakpoint.c` — 게스트 BP (지금 미링크 — DEBUG-INFRA.md §10).  HV 축 DR 은 TRAP `hwatch` 가 `KVM_SET_GUEST_DEBUG` 로.
- `tools/perf_counter.c` — exit 히스토그램, exit 소스 = KVM.
- `lock_acquire/release` — 임계영역 식별은 우리 것, 메커니즘은 shim (§2.4).

**그대로 우리 것:** `tools/` snapshot·screenshot·png·disasm(Zydis)·crc32·debug/codepatch_bp·
debug/test_snapshot, `driver/hotkey`.

### 5.3 진입 · 머신 bring-up

`src/vmm_main.c`(`main`) — 평범한 유저스페이스 프로세스.  KVM VM을 세우고, 게스트-측 장치를
초기화하고(`src/guest/machine.c`), 플랫폼 중립 게스트 세션(`vcpu_session → vcpu_run`)에 넘긴다.
두 이음매가 weak hook이다: `vmm_load_guest()`(펌웨어 배치 → 진입 IP; 제품 = SeaBIOS) ·
`vmm_register_host_sources()`(§2.3 호스트 이벤트 fd 등록).  선언은 `src/vmm.h`.

### 5.4 present(버퍼→화면) 경로 — 커널 책임 경계

present 경로 = **compositor 출력(guest_surface + 호스트 UI 합성) → 스캔아웃 가능 버퍼 → page-flip**.
두 책임으로 나뉜다:

- **버퍼→화면(스캔아웃·page-flip·vsync) = 커널 DRM/KMS.** 우리는 호출만 한다 (dev-box는 SDL이 대행).
  디스플레이 컨트롤러가 스캔아웃 DMA + vblank 플립을 하므로 **GPU별 코드는 0**이다 — 벤더 차이는
  커널 드라이버가 흡수.
- **확대/AA/CRT의 GPU offload = 우리 작업.** postfx를 GL 셰이더로 올린다(`src/render/gl_postfx.c`,
  `src/host/drm_gl.c`).  GL/EGL이 벤더무관 API라 셰이더는 한 번만 쓴다.

**계층**: dev = SDL 창 → 최종 = DRM-KMS(dumb-buffer 또는 GBM/EGL) + page-flip.  둘 다 같은
`fb_*` 이음매(`src/render/fb.h`) 뒤에 있다.

**폴백**: KMS 컨트롤러 없이 펌웨어 FB만 있는 경우(simpledrm) HW page-flip이 없지만, 분기는
커널 몫이고 우리 코드는 같다.

#### 5.4.1 표시 리듬 = 소비자 주도 (결정/불변)

**원칙.**
- **게스트 프레임 생산은 게스트 에뮬레이션의 일부다.** 에뮬레이트된 귀선 타이밍과 한 몸이고
  당대 하드웨어 기준으로만 작동한다.  호스트 사정으로 바꾸지 않는다.
- **호스트 화면 렌더는 게스트와 독립이다.** 호스트가 화면을 갱신할 때마다 «게스트의 최신 화면»
  만 받아서 표시한다.
- **버려지는 프레임은 결함이 아니라 그 원칙의 결과다.**

**두 vblank — 둘 다 지킨다.**

| | 무엇의 타이밍인가 | 무엇이 지키나 |
|---|---|---|
| **게스트 vblank** | 게스트 VRAM을 언제 «샘플링» 하나 | `§scanout-cadence` — 샘플 시각 = 프레임 앵커 = 게스트가 폴링하는 0x3DA 귀선 위상의 원점.  0x3DA에 맞춰 그리는 게스트는 정의상 샘플링 순간 VRAM을 쓰고 있지 않다 |
| **호스트 vblank** | 합성 결과를 언제 «제출» 하나 | DRM page-flip (vblank 스왑).  SDL은 vsync가 꺼져 있어 우리 쪽 보장이 없다 (dev-box 한정) |

**flip 경로에서 안전을 주는 것은 «타이밍» 이 아니라 «더블 버퍼» 다.** DRM 경로의 복사 대상은
`g_buf[g_front ^ 1]`, 플립이 떠 있으면 복사를 건너뛰고, `g_front`는 커널 완료 콜백에서만 갱신된다.
스캔아웃 주소 교체는 CRTC 하드웨어가 다음 vblank에 한다.  ∴ 호스트 타이머 위상이 vsync 대비
얼마나 밀리든 찢김에 닿지 않는다.

> ★그러므로 «안전을 위해» vblank를 폴링(`drmWaitVBlank`)하거나 플립을 기다리는 코드를 넣지 않는다.
> 이벤트가 주는 것은 **안전이 아니라 리듬**이다.

위상이 실제로 무는 곳은 flip이 없는 경로뿐이다 — flip 거부 → `drmModeSetCrtc` 폴백(진입 시
`drm.c` `flip_unsupported_once`가 경고 한 번), GPU 승격 전 펌웨어 FB 구간.  신호 없는 축(SDL 등)의
격자는 주기만 맞고 위상은 임의라 찢김 방지를 기대하지 않는다.

**규칙 (번호는 코드 주석이 인용).**
1. **스케줄의 주인은 소비자(호스트 디스플레이)다.** 생산자 사건(게스트 퍼블리시)은 스케줄을
   만들지 않는다.  `present.c`는 틱(슬롯)을 먼저 묻고, 콘텐츠(`present_have_new`)는 열린 슬롯
   «안에서» 묻는다 — 빈 슬롯은 비운 채 지나간다.
2. **소비자 신호 = DRM page-flip 완료 이벤트** (`DRM_MODE_PAGE_FLIP_EVENT`, `drm_fd`).
   `fb_present_sink_state()`가 `READY`/`BUSY`로 알린다.  `READY`면 `§late-pick`
   (`fb_present_slot_open`, 노브 `LATE_PICK=0`·`LATE_PICK_LEAD_US`)이 다음 vblank 직전에 합성을 연다.
3. **신호가 없는 축(`PRESENT_SINK_UNKNOWN`)은 호스트 주기 «격자» 로 대신한다** (`present_grid_due`).
   rate-limit이 아니다 — 기준점이 호스트 시계라 그리기 간격은 주기의 배수로만 나온다.  두 틱
   소스(이벤트 / 격자)는 **배타**다: READY 축에 격자를 겹치면 미세하게 어긋난 두 시계가 맞물려
   주기적으로 한 장씩 흘린다.
   - 주기는 디스플레이에 묻는다 (`fb_display_period_us`: DRM = `g_mode`, SDL = refresh_rate).
     불명이면 60 Hz, [30 Hz, 250 Hz] 클램프.
   - 빚은 쌓지 않는다: 한 주기 이상 밀리면 지금을 기준으로 다시 잡는다.
   - **§slot-grace — 규칙 1 의 예외 (2026-12-20 사용자)**: 이 축에서만, 빈 슬롯은 바로 지나가지 않고 3 ms (많아야 주기의 1/4) 열어 둔다.  격자는 그대로라 스케줄의
     주인은 여전히 호스트다.  까닭: 60.00 Hz 격자와 59.94 Hz 게스트가 ~16 초마다 겹칠 때 poke 의 ±1 ms 때문에 «빔 → 한 장 버림» 을 12~17 번 되풀이했다.
     노브 `PRESENT_GRACE_US=<us>` (0 = 바로 지나감).
   - 그리기 시각은 1 kHz poke 격자(`PRESENT_POKE_US`)로 ±1 ms 양자화된다.
   - A/B 노브: `PRESENT_PERIOD=<us>` (0 = 격자 없음 = 콘텐츠 도착 즉시 그리기).
   - 3-1. **워치독은 별개 값이다(~100 ms)** — «flip 이벤트가 와야 하는데 안 오는» 이상 전용
     (`drm.c` `flip_in_flight`).  페이서와 한 값으로 합치면 둘 다 나빠진다.
4. **블로킹 대기 금지.** vblank를 기다리며 present 스레드를 세우면 프레임 대부분을 논다.
   이벤트 구동이다.
5. **버릴 프레임은 합성 «전에» 버린다.** sink가 `BUSY`면 합성하지 않고 돌아간다.
6. **정지 화면은 비용 0.** 최신 프레임이 이미 화면에 있으면 아무것도 하지 않는다.  그러면 flip
   이벤트 체인도 끊기므로 1 kHz poke 타이머가 유휴 탈출용으로 남는다.
7. **«새 게 있나» 판정은 스케줄러가 아니라 최적화다.** 판정이 스케줄을 소유하면 그 오탐률이
   곧 가용성이 된다(오버레이 dirty 하나로 1 kHz 폭주).  소비자 주도에서는 같은 결함의 최대
   피해가 vblank당 헛그리기 한 번이다.

**비목표.** 게스트 vretrace를 호스트 리듬에 맞추지 않는다.  `present_set_vtotal()`이 영구 no-op인
이유다.

### 5.5 최종 티어 백엔드 (DRM-KMS · evdev)

display = `src/host/drm.c`(+ `drm_gl.c`), input = `src/host/evdev.c`.  어플라이언스에서는 PID 1 =
root라 권한 문제가 없다.  dev-box에서는 VT(Ctrl+Alt+F<n>)에서 root로 돌려 같은 백엔드를 시험한다.
오디오는 dev-box·어플라이언스 공통 ALSA.

## 7. 커널 소스 트리 · 이미지 빌드

thin 커널은 **SeaBIOS/FreeDOS와 같은 패턴**으로 다루되 소스는 커밋하지 않는다 (우리는 커널 코드가
아니라 config만 소유):
- **커널 소스 트리** = 버전 핀(`appliance/kernel/VERSION`) + fetch 스크립트(`fetch.sh`), 트리는 gitignore.
- **커밋하는 것** = `appliance/kernel/config-fragment` · `build.sh` · `appliance/build-initramfs.sh` ·
  `/init`(`appliance/appliance-init`) · 설치 페이로드 `tools/make-payload.sh` (GRUB 포함).
- **빌드 산출물**(bzImage 등) = `build/`.
- **BusyBox** (PID 1 의 셸 · 작은 명령 전부 · Manager 터미널) 도 같은 꼴이다 (2026-12-25 사용자): `appliance/busybox/` 의
  `VERSION` (버전 + sha256) · `fetch.sh` · `config-fragment` (defconfig 위에 얹음) · `build.sh` → `build/appliance-busybox` (정적).
  빌드 PC 의 우분투 패키지를 복사하지 않는다.  같은 소스 · 설정 · 컴파일러면 같은 바이트가 나온다.
  셸은 자기 명령을 같은 이름의 프로그램보다 먼저 쓴다 → 우리가 싣는 `lsblk` 을 가리지 않게 BusyBox 의 것은 껐다
  (`build.sh` 가 `lsblk` · `efibootmgr` 를 검사).  GPL-2.0 — 소스는 릴리스에 함께 나간다 (`tools/make-sources.py`).

**호스트 네트워킹(유선):** `config-fragment`가 E1000/E1000E/R8169/8139TOO/IGB를 켜고,
`appliance-init`이 **백그라운드 udhcpc**로 주소를 받는다 (커널 `ip=dhcp`는 부팅을 붙잡아 첫 픽셀을
늦추므로 쓰지 않는다).  게스트가 보는 NIC(NE2000)과 호스트 NIC은 독립이다 — 백엔드가 NAT(libslirp)라
상향 링크 종류에 무관하다.  무선은 미지원.
