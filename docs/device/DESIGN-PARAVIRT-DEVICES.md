# 반가상 장치 — VM 오픈소스 생태계의 표준 가상 장치

> **반가상 장치의 정본.**  §0 (결정 · 지금 상태 · 할 일) 이 맨 앞이다 — 일을 끝내면 그 커밋에서 할 일 줄을 **지우고** §7 · §8 의 장치 서술을
> 지금 사실로 고친다.  날짜별 진행 기록은 두지 않는다 (git log 에 있다).
> (확인) = 웹 · 코드로 확인한 것 · (확인 전) = 기억이나 한 출처뿐인 것.

관련: [DESIGN-MACHINE.md](DESIGN-MACHINE.md) (D4 세대 추상화 · D4-c 오라클) · [DESIGN-P4-CLASS.md](DESIGN-P4-CLASS.md) ·
[DESIGN-DEVICE-OPTIONS.md](DESIGN-DEVICE-OPTIONS.md) · [../cpu/DESIGN-HYBRID.md](../cpu/DESIGN-HYBRID.md) (§5.17 Voodoo3 가 HV 에서 비싼 까닭) ·
[../host/DESIGN-SETUP-LAYOUT.md](../host/DESIGN-SETUP-LAYOUT.md) (Machine 탭 → Devices 탭 의존) · [SPEC-GLIDE-PT.md](SPEC-GLIDE-PT.md) (X2 규약) ·
[../platform/DESIGN-WINDOWS-PORT.md](../platform/DESIGN-WINDOWS-PORT.md) (WHPX 쪽) · `tools/devspec.py` (CLASSES · Slot · Device).

---

## 0. 결정 · 지금 상태 · 할 일

### 0.1 결정 (사용자)

| 결정 | 내용 |
|---|---|
| R1 — 목적 (12-01) | 당장 XP 를 더 잘 돌리는 것보다 **VM 오픈소스 생태계에서 우리 앱이 소외되지 않는 것**이 크다.  지금 어떤 OS 에 드라이버가 없어도 장치가 널리 쓰이는 표준이면 드라이버는 나중에 생긴다 (AI 개발이 일상이 된 지금은 더). |
| R2 — 정체성 | 우리 앱은 OS Adapter 다 — 방점은 OS 다.  머신 에뮬레이터가 아니므로 **당대 칩셋 · 장치를 그대로 구현할 필요는 없다**. |
| R3 — 클래스 | 머신 클래스는 «92 년 BIOS 머신 · 97 년 BIOS 머신 · 02 년 BIOS 머신» 같은 추상이다.  지금은 클래스마다 당대 칩셋을 박아 두었지만 **세부 옵션을 둘 수 있다**. |
| R4 — 노출 | 반가상 장치는 **옵션**으로 준다.  Devices 탭은 Machine 탭 결정에 따라 나오므로 PCI 가 있는 클래스에만 보이게 하면 된다. |
| R5 — D5 유지 | HYBRID 판정의 D5 (폴링도 IO 비용으로) 는 그대로 둔다. |
| R6 — 시대 범위 | 목표 = 모든 시대 OS 의 멀티부팅 환경 — **위로도 아래로도** 열려 있다 (80 년대 OS 포함).  CLAUDE.md 에 반영. |
| R7 — WHPX 도 | 윈도우 박스 러너에도 준다 — WHPX 엔 coalesced MMIO 가 없어 상위 OS 가 더 느리므로 **오히려 더 필요하다**. |
| R8 — 클래스 · 드라이버는 비용으로 | O1 · O2 는 비용을 보고 내가 정한다 → 아래. |
| O1 | **P4 Class 와 PII Class 둘 다** · 486 Class 는 뺀다 (PCI 없음).  PII Class 엔 LAPIC 이 없어 **INTx 만** (MSI-X 는 LAPIC 있는 클래스만 — 드라이버는 INTx 로 물러선다). |
| O2 | **우리 게스트 드라이버를 연다 — 단계로.**  X1 (2D 디스플레이 드라이버) · X2 (3D API pass-through · §8). |
| 12-02 | **Setup 자리 — VirtIO 는 칩셋 단계의 최상위 선택사항** (Machine ▶ Board & BIOS · §virtio-opt).  NIC `virtio_net` · virtio-rng 도 같은 스위치. |
| 12-02 | **§stor-ctl** — 사용자 선택을 일부러 줄이지 않는다: Machine 에 **Storage Controllers** (Onboard IDE 채널 · VirtIO Block 칸 수 · VirtIO SCSI 타깃 수) · Devices ▶ Storage Configuration 은 컨트롤러별 하위 페이지.  VirtIO 스위치는 드라이브를 옮기지 않는다.  정본 = DESIGN-SETUP-LAYOUT §3.1. |
| 12-02 | IVSHMEM Setup = Machine ▶ Board & BIOS 소제목 «Paravirtual Devices» (VirtIO · IVSHMEM 스위치) · 세부는 Devices ▶ Host Connection (DESIGN-SETUP-LAYOUT §1 · §3.8.2). |
| 12-02 | Win10 은 지금 클래스에서 못 돈다 (32 비트도 NX 필수 · P4 = Northwood) → Win10 확인은 나중 머신 클래스 몫. |
| 12-03 | **H (Hyper-V enlightenment) 는 Win7/10 클래스 몫으로 미룸.** |
| 12-03 | X2 — §8.7.3 (Setup 자리 · 우리 사상 드라이버 · BAR 32 비트) · Glide 2.x 먼저 · 호스트 = qemu-xtra openglide. |
| 12-04 | X3 VMware SVGA II — «지금은 2D 만». |
| 12-04 | X2 Mesa GL PT = Glide PT 장치를 넓힌다 · wine9x 는 우리가 빌드해 CD `D3D\` 에 (third_party/wine9x). |
| 12-06 | std 카드 = 16 MB · DISPI 최대 2560×1600 (§std-16m). |
| 12-06 | X2 화면 — «장치 규격만 정하면 된다 · 다른 VMM 의 화면 방식엔 관여 안 함» → SPEC-GLIDE-PT §9. |

### 0.2 이 문서가 고친 오해

- **IVSHMEM 은 3D 장치가 아니다** — 호스트와 게스트가 나눠 쓰는 메모리 BAR (+ 초인종 인터럽트) 하나다.  Looking Glass 에서 3D 는
  패스스루한 실 GPU 가 하고 IVSHMEM 은 프레임을 «나를» 뿐이다.
- **반가상 축에는 «3D 애드온» 이 없다** — virtio-gpu 의 3D (virgl · Venus · …) 는 같은 장치의 기능 모드다.
  (Glide PT 는 addon3d 슬롯이지만 장치는 IVSHMEM 인스턴스 — §8.7.3 의 1.)

### 0.3 지금 상태 (2026-12-08)

| 단계 | 상태 (리눅스 KVM) | 윈도우 (WHPX) |
|---|---|---|
| V0 virtio-pci 뼈대 · virtio-rng · MSI-X | 됨 | 됨 |
| V1 virtio-blk · virtio-net · virtio-scsi · Setup | 됨 — Linux · XP (virtio-win 0.1.173: viostor 부팅 · NetKVM) | 됨 |
| V2 bochs-display · virtio-vga 2D | 됨 — Linux | 됨 |
| V3 virtio-gpu 3D — virgl · Venus · dma-buf 표시 | 됨 — Linux (Mesa) | virgl 됨 · **Venus 없음 (정함)** |
| V4 IVSHMEM plain · doorbell | 됨 | plain 됨 · **doorbell 없음 (정함)** |
| V5 vhost-user 프런트 | 됨 (blk · fs) · **Setup 자리 없음** | **없음 (정함)** — 유닉스 소켓 · memfd 없음 |
| H Hyper-V enlightenment | 미룸 (Win7/10 클래스) | — |
| X1 NT Bochs VBE 드라이버 · Win9x vmdisp9x | 됨 — XP · Win98 | 됨 |
| X2 Glide PT · Mesa GL PT (+ wine9x D3D) | 됨 — DOS · Win98 · XP · 다른 VMM 데몬 `osa-glided` | 됨 |
| X3 VMware SVGA II 2D | 됨 — Linux · Win98 | 됨 |

### 0.4 할 일

1. **V5 Setup 자리 — 사용자 결정 필요**: 제안 = Machine ▶ Board & BIOS «Paravirtual Devices» 에 스위치 · Devices ▶ Host Connection 에 형식 · 소켓.  지금은 ini 로만.
   같이: 백엔드를 우리가 띄울지 (지금은 바깥에서 먼저) · BACKEND_REQ (virtiofs DAX · 설정 바뀜 알림) · 어플라이언스에 백엔드 싣기.
2. **virtio 알림 exit**: KVM ioeventfd (§4 원칙 2) 를 아직 안 쓴다 — HV 에서 알림 쓰기마다 userspace exit.  vhost-user 킥도 같음.  WHPX 쪽은 DESIGN-WINDOWS-PORT.
3. **virtio-net RX 지연**: RX 는 BSP 타이머 틱 경계에서만 배달 (Debian 32 MB ~6 MB/s · 틱당 ~43 프레임 · TCP RTT ≈ 10 ms) — 손볼 거리 = 백엔드 알림에서 바로 배달 (NE2000 도 같은 구조).
4. **PCI 슬롯이 모자랄 것**: 90s 보드 5 · i845 6 칸을 NIC · Voodoo · 둘째 카드 · USB 2.0 이 나눠 쓴다 — virtio 장치가 늘면 버스 0 의 다른 장치 번호 (_PRT · PIRQ 배선 함께)
   나 PCI-PCI 브리지 하나 뒤로.
5. **X2 남은 것**: 다른 VMM (Proxmox 등) 데몬 확인 · Mesa GL 성능 줄 · GL 프로그램 여럿 동시 (프로세스마다 채널 · 필요해지면).
6. **V3 남은 것**: SET_SCANOUT_BLOB 실측 (쓰는 게스트를 아직 못 찾음) · 어플라이언스 이미지의 libvirglrenderer (`tools/stage-mesa.sh` 가 싣게 함) 실기 확인 ·
   §v3d-x11 어플라이언스 판.

---

## 1. 생태계 지도

### 1.1 VirtIO — 중심

- **표준**: OASIS 표준 (1.0 = 2016 · 1.1 · 1.2 · 1.3) — 특정 VMM 의 것이 아니다. (확인)
- **전송**: PCI (기본) · MMIO (경량 VMM — 장치를 DT/ACPI 로 알려야 해 BIOS OS 엔 안 맞는다) · 채널 I/O (s390).
- **장치**: net · blk · scsi · console · rng · balloon · input · gpu · sound · vsock · fs (virtiofs) · 9p · crypto · iommu · mem · pmem · video …
- **구현하는 VMM**: QEMU · crosvm · Firecracker · Cloud Hypervisor · kvmtool · bhyve · ACRN · VirtualBox (일부) · Apple Virtualization.framework. (확인 전 — 목록)
- **게스트 드라이버**: Linux 본선 (전 종류) · FreeBSD/OpenBSD/NetBSD · Windows = virtio-win (Red Hat 주도 · 오픈소스) · macOS · Haiku. (확인 전 — 목록)
- ★**legacy (0.9.5) ↔ modern (1.x) ↔ transitional** — 2016 년 전 드라이버는 legacy 다 (XP 용 옛 virtio-win 포함).  transitional 장치는 둘 다 받는다 →
  **우리는 transitional 로 만든다**.
- ★**vhost-user** — 장치 구현이 VMM 밖 프로세스로 돌고 VMM 은 공유 메모리 · 이벤트 fd 만 넘긴다.  virtiofsd · rust-vmm `vhost-device-*` 가 이 꼴이다.
  **R1 의 가장 큰 지렛대** — 남이 만든 백엔드를 그대로 꽂는다.

### 1.2 VirtIO-GPU

- 2D: scanout · 리소스 전송.  3D: **같은 장치의 기능 모드** — virgl (OpenGL · 호스트 `virglrenderer` · MIT) · Venus (Vulkan) · gfxstream · DRM native context.
- **virtio-vga** = virtio-gpu + 레거시 VGA · Bochs VBE.  BIOS 머신은 VGA 로 부팅하고 드라이버가 있는 OS 는 virtio-gpu 로 넘어간다 — 우리 «BIOS 머신» 모델에 그대로 맞는다.
- 게스트: Linux = DRM + Mesa (virgl · Venus).  Windows 공식 = virtio-win `viogpudo` (WDDM **화면 전용** · Win8+/10). (확인)
  Windows 3D 는 커뮤니티: **viogpu3d** (WDDM 3D · «그리기 결함 · 크래시 가능») · **Yttrium** (D3D9–11 · Vulkan · OpenGL) · GSoC 2017 OpenGL ICD 시도. (확인 — README 기준)

### 1.3 Bochs VBE 계열 — 사실상의 표준 «단순 화면»

- DISPI 레지스터 (포트 0x1CE/0x1CF).  변형: **QEMU std VGA** (PCI 1234:1111 + 레거시 VGA) · **bochs-display** (VGA 없음 · 레지스터 MMIO) · **ramfb**. (확인)
- 게스트: Linux `bochs-drm` · OVMF `QemuVideoDxe` · SeaVGABIOS `bochsvga` · 취미 OS 다수.  가속 없음 — 새 OS 가 가장 먼저 지원하는 화면.
- 우리 `std` = Bochs DISPI (`src/guest/vga/vbe.c` · Bochs `vga.cc` 이식).  LFB 가 RAM 이라 **HV 에서 2D 소프트웨어 그리기가 exit 없이 빠르다** — Voodoo3 와 반대.

### 1.4 IVSHMEM — 공유 메모리 통로

- QEMU `ivshmem-plain` / `ivshmem-doorbell` (PCI 1af4:1110 · 사양 = QEMU docs/specs/ivshmem-spec).  BAR2 = 공유 메모리 · doorbell 판은 BAR0 레지스터 + MSI-X.
- 쓰임: Looking Glass (KVMFR) · DPDK · VM 간 통신 · 게스트 도구 채널 · 우리 X2 운반 (§8.6).
- 드라이버: Windows = virtio-win 의 IVSHMEM 드라이버 (Win10) · Linux = Looking Glass `kvmfr` 등. (확인 전)

### 1.5 그 밖

| 무엇 | 메모 |
|---|---|
| **Hyper-V enlightenment** | KVM 이 Hyper-V 반가상 인터페이스를 흉내 (가상 타이머 · 참조 TSC 페이지 · APIC assist …).  Vista/7 이후는 **드라이버 없이** 쓴다.  장치가 아니라 CPUID · MSR.  XP 는 모른다. (확인 전) |
| USB 태블릿 (절대 좌표) | XP 포함 모든 OS 기본 드라이버 — PS/2 상대 좌표 exit 대신.  (없음) |
| QXL / SPICE | XP 용 XDDM 드라이버 있음 (SP3 필요).  장치 구현이 크다.  (없음) |
| VMware SVGA II · VirtualBox VMSVGA | 장치 규격 공개 · Linux `vmwgfx` 오픈소스.  Windows 드라이버는 독점.  → X3 (2D) |

### 1.6 XP 에서의 드라이버

| 장치 | XP |
|---|---|
| virtio-blk · virtio-net | **virtio-win 0.1.173 xp/x86 (viostor · NetKVM) 가 우리 장치에서 동작** (§7 V1d).  옛 판에만 — 마지막 판은 출처마다 다르다 (0.1.173 · 0.1.190 · 0.1.196 부터 제거) · 커뮤니티 `virtio-win-legacy` |
| virtio-scsi | 없음 — 0.1.173 의 vioscsi 는 2k8 · w7 이후만 (XP 는 VirtIO CD 를 못 본다) |
| virtio-gpu | 없음 |
| Bochs VBE | 우리 X1 드라이버 (`bochsvid.sys`) |
| IVSHMEM | Glide PT 용 우리 `osapt.sys` 만 |
| QXL | XDDM 있음 (SP3) |

### 1.7 우리 게스트 드라이버 (O2)

**X1 — Bochs VBE 2D 디스플레이 드라이버 (NT 계열)** — 출발점: Filip Navara 의 QEMU/Bochs 비디오 드라이버 (NT/2K/XP/2003 · 2004) · 같은 코드가 ReactOS
`win32ss/drivers/displays/framebuf` (디스플레이 DLL · **GPL**) 와 `miniport/vbe` 로 남아 있다.  ★ReactOS `framebuf_new` 는 NT4 DDK 샘플 라이선스라 2023 년
지워졌다 — **쓰지 않는다**.  Win9x 는 이미 있다: **vmdisp9x** (95/98/Me · QEMU std VGA · VirtualBox · VMware · MIT).  구현 = §7 X1.

**X2 — 3D API pass-through (래퍼 DLL)** — 게스트의 3D API DLL (Glide · `opengl32.dll` · `d3d*.dll`) 을 래퍼로 바꿔 넣고, 래퍼는 호출을 직렬화해 공유 메모리로
호스트에 넘기고 **호스트의 실 GPU** 가 그린다.  장치를 흉내 내지 않으므로 exit 가 호출 묶음 단위로만 난다.  사례: **qemu-3dfx** (GPL).  당대 Voodoo 에뮬 (정확도 축)
옆의 «빠른 3D» 축.  재평가 · 안 · 구현 = §8.

---

## 2. 우리 쪽에 이미 있는 것 · 오라클

- Bochs DISPI (`std`) · fw_cfg · ACPI 테이블 생성 · PCI 버스 · LAPIC / IOAPIC (P4 Class) · coalesced MMIO (§hv-coalesce · `kvm_backend_coalesce_zone`) ·
  링 0 JIT (장치 MMIO = 함수 호출) · MSI-X (`src/guest/pci/msix.c` · LAPIC 이 있는 클래스만).
- 오라클: **QEMU** 가 위 장치 전부의 참조 구현이다 → DESIGN-MACHINE D4-c (대응 오라클) 를 만족한다.  ★QEMU 코드를 옮기면 QEMU 와의 일치는 독립 증거가
  아니다 — 계보가 다른 축 = 실제 게스트 드라이버 (Linux 본선 · virtio-win) 동작.

---

## 3. 슬롯 모양

Devices 탭은 Machine 탭의 클래스에 따라 나온다 (R4) — 아래 반가상 항목은 PCI 클래스에만.

| 슬롯 (devspec) | 있는 것 | 없는 것 | 메모 |
|---|---|---|---|
| `video` | 당대 카드 · `std` · `bochs_display` · **`virtio_vga`** (하위 옵션 3D Acceleration = virgl / Venus) · `vmware_svga` | | `virtio_vga` 는 VirtIO 켰을 때만 |
| `addon3d` | Voodoo 1/2 · **`glide_pt`** («Glide pass-through» — 내부 IVSHMEM 인스턴스) | | §8.7.3 의 1 |
| 호스트 연결 | **`ivshmem`** (Host Connection) | virtio-vsock · virtio-console | 우리 게스트 도구 (클립보드 · 파일) 가 얹힐 자리 |
| 저장장치 컨트롤러 | IDE · **virtio-blk** · **virtio-scsi** (Storage Controllers) | | transitional |
| `nic1` | NE2000 등 · **`virtio_net`** | | VirtIO 켰을 때만 |
| 입력 | PS/2 · USB HID | virtio-input · USB 태블릿 | |
| 기타 | **virtio-rng** · vhost-user (blk · fs · scsi … — ini 만) | balloon · virtio-sound | |
| CPU 반가상 (클래스 옵션) | | Hyper-V enlightenment · kvmclock | 장치 아님 — Machine 탭 · H 미룸 |

---

## 4. 구현 원칙

1. **공통 뼈대 먼저** — virtio-pci (transitional: legacy I/O BAR + modern capability) · virtqueue (split · packed 없음) · 기능 협상 · 설정 공간 · MSI-X.
   장치는 그 위에 얹는다.
2. **알림만 exit** — 큐는 게스트 RAM 에 있다.  남는 exit 은 알림 쓰기 하나 — KVM 은 ioeventfd 로 커널에서 끝낼 수 있다 (아직 안 씀 · §0.4).
3. **엔진 무관** — 장치는 두 엔진 공통 입구 (`mmio.c` · `ioport.c`) 에 건다.  JIT 은 큐를 RAM 으로 그냥 읽는다.
4. **vhost-user 를 받는 자리** — 큐 처리를 «우리 장치» 와 «바깥 백엔드» 둘 다로 꽂는다 (§7 V5).
5. **스냅샷** — 장치 상태 + 큐 인덱스.  상태가 바깥 (호스트 GPU · vhost-user 백엔드) 에 있는 장치는 **저장 거절** (VM 은 계속).
6. **검증** — 정본 = 사양 + 실제 게스트 드라이버 (Linux 본선 · virtio-win).  QEMU 는 대조 축 (계보 주의 §2).

---

## 5. 단계

모든 단계는 KVM 과 WHPX 둘 다 (R7) — WHPX 는 알림 쓰기가 exit 하나씩이지만 큐 한 번에 여러 요청이 묶이므로 장치 에뮬 (요청마다 레지스터 여러 번) 보다 훨씬 적다.
상태는 §0.3.

| 단계 | 내용 | 확인 게스트 |
|---|---|---|
| V0 | virtio-pci transitional 뼈대 + virtqueue + **virtio-rng** · INTx → **MSI-X** | Linux (TinyCore · Debian) |
| V1 | **virtio-blk** · **virtio-net** · **virtio-scsi** · Setup | Linux · XP (옛 virtio-win) |
| V2 | **virtio-vga** 2D · `bochs_display` | Linux |
| V3 | virtio-gpu 3D — virgl → Venus · dma-buf 표시 | Linux (Mesa) |
| V4 | **IVSHMEM** (plain · doorbell) · Host Connection | Linux |
| V5 | **vhost-user** 프런트 — 바깥 백엔드 (virtiofsd · `qemu-storage-daemon` · `vhost-device-*`) | Linux |
| H | Hyper-V enlightenment (CPU 갈래) — 미룸 | Win7 · Win10 |
| X1 | NT 계열용 Bochs VBE 2D 드라이버 · Win9x vmdisp9x | XP · Win98 |
| X2 | 3D API pass-through — Glide · Mesa GL (§8) | DOS · Win9x · XP |
| X3 | **VMware SVGA II** 2D (`vmware_svga`) — SVGA3D 없음 | Linux `vmwgfx` · Win9x vmdisp9x · (XP = VMware Tools 독점) |

---

## 7. 구현 — 장치별

- **V0 — virtio-pci 뼈대 · virtio-rng · MSI-X** (`src/guest/virtio/` — `virtio.h` · `virtio_pci.c` · `virtio_rng.c`):
  - legacy: I/O BAR · INTx · split virtqueue (인터럽트 억제 플래그 존중 · 링이 RAM 밖이면 NEEDS_RESET).  modern: 벤더 capability (COMMON · ISR · DEVICE · NOTIFY) →
    BAR4 (32 비트 메모리 16 KB · 0000 common · 1000 ISR · 2000 device · 3000 notify) · `VIRTIO_F_VERSION_1` 은 modern 쪽에만 · BAR4 창은 Command.Memory · BAR 를 따라
    다시 건다 (`on_config_loaded`).  ★PCI_CFG capability (5) 없음 — 우리 PCI 층에 설정 읽기 훅이 없다 (Linux · virtio-win 은 안 씀).
  - MSI-X: capability 11h · 표 = BAR1 (4 KB · 항목 000h · PBA 800h) · 벡터 = 큐 + 1 · 메시지는 APIC 버스 (`apic_bus_deliver` · 엣지) · 가린 항목은 PBA ·
    MSI-X 켜지면 INTx 안 올림 · legacy 배치도 따라 바뀜 · **LAPIC 있는 클래스만**.  IVSHMEM 과 나눠 쓰려 `src/guest/pci/msix.c` 로 뗌.
  - 슬롯 = 끝에서 첫 빈 자리 (`machine_pci_free_slot` — USB 2.0 카드와 같은 규칙).  스냅샷 `virtio` 모듈 판 3.  진단 `VIRTIO_TRACE=1` (처음 400 접근 ·
    그 뒤 알림 65 536 번마다 `[virtio-st]` 계수 줄).
  - virtio-rng: `[ports] virtio_rng = on`.  확인: PII · JIT (INTx · NE2000 과 IRQ 공유) · P4 · HV (modern + MSI-X · `force_legacy=1` 판 · 스냅샷 왕복).
- **V1a — virtio-blk** (`virtio_blk.c`): 디스크 자리 = 토폴로지 위치 `virtio_blk1..4` (ini `virtio_blkN = hdd` + `virtio_blkN_target`) · 장치는 머신 초기화에 만든다
  (펌웨어 열거 전 — `virtio_blk_init` 이 TOPOLOGY.INI 를 먼저 읽음) · I/O = 디스크 층 (`disk_read/write_sectors` — 이미지 · 패스스루) · 큐 하나 · IN · OUT · FLUSH · GET_ID ·
  SEG_MAX · BLK_SIZE · 동기 완료 (읽기).  부팅 경로 = fw_cfg bootorder `/pci@i0cf8[/pci-bridge@1e]/*@<dev>`.
  - §blk-wb (12-10): 쓰기 = write-behind — 데이터를 슬롯 (8 개) 에 복사해 디스크 층 I/O 작업자 (FIFO) 에 넘기고 게스트엔 바로 완료.
    F_FLUSH 가 알리는 휘발성 쓰기 캐시 그대로: FLUSH · 읽기 · 리셋 · 스냅샷 저장이 작업자를 먼저 비운다.  `VIRTIO_BLK_WB=0` = 예전 (vCPU 에서 씀).
    확인: XP `scen/xp-integrity.txt` (복사 · 7-Zip a · 7-Zip t · fc /b — 모두 rc 0) HV · HYBRID · JIT_ONLY · HV 에서 압축 도중 스냅샷 저장 → 4 초 뒤 로드.
    Debian md5 확인 (아래) 은 §blk-wb 뒤로 다시 안 함.
  - §virtio-chain: 사슬 상한 = 큐 크기 (사양 §2.7.5.3.1) → `VIRTQ_CHAIN_MAX` 256 · blk seg_max = 126 · 32 이상이면 `[virtio] blk: longest chain so far = N`
    (XP viostor 는 광고한 seg_max 보다 긴 66 개 사슬을 보낸다 — 관측).
  - §smm-cpl (JIT): SeaBIOS 가 16 비트에서 virtio 코드를 `call32_smm` 으로 부르는데 JIT 의 소프트웨어 SMM 이 V86 의 SMI 를 CPL 3 · VM=1 그대로 들였다 → 진입 =
    EFLAGS 2 + CPL 0 · RSM = CPL 다시 계산.
  - 확인: Debian (HV · JIT) 장치 전체 md5 = 호스트 백킹 · O_DIRECT 쓰기 · SeaBIOS 가 virtio-blk 에서 FreeDOS 부팅 (HV · JIT).  ini `p4/v1-blk-debian.ini` · `p4/v1-blk-boot.ini`.
- **V1b — virtio-net** (`virtio_net.c`): Network Adapter 종류 `virtio_net` («VirtIO Net» · 옵션 = NE2000 과 같은 백엔드 · IPX · MAC) · 고르면 NE2000 은 숨는다
  (`devcfg_nic_virtio`) · 큐 0 RX · 1 TX (제어 큐 없음) · MAC · STATUS · 오프로드 없음 · 머리 12 B (VERSION_1) / 10 B (legacy) · RX = BSP 타이머 (§net-rx-wake) ·
  버퍼 없으면 한 프레임 보관.  확인: Debian HV · JIT (DHCP · 32 MB 내려받기 md5) · `p4/v1-net-debian.ini`.
- **V1c — Setup** (§virtio-opt): Machine ▶ Board & BIOS ▶ **VirtIO** (Enabled / Disabled / «None (no PCI)») = `[ports] virtio = on` · `setup_virtio_on` = 스위치 + PCI 보드.
  켜져야 virtio 장치가 생긴다 (꺼지면 VirtIO 자리 디스크는 토폴로지에 남되 안 보임) · 끄면 NIC 가 virtio_net 이면 슬롯 기본 카드로.  ini 에서 `virtio = on` 없이
  virtio 키를 쓰면 config.py 가 거절.  ★Setup 행 id 가 UINT8 로 다 차 `setup_item_t.dyn` · `popup_dyn` · `popup_chain` · Picker `trigger` 를 UINT16 으로 · 새 행은 256 부터
  (`DV_WIDE_FIRST`).
- **V1d — XP + virtio-win 0.1.173** — 미디어 `experiments/lib/vmdrivers/virtio-win-0.1.173.iso` (라이브러리 디스크 vmdrivers) · `p4/v1-xp-virtio.ini` (IDE 부팅 · 둘째 하드 virtio) →
  `p4/v1-xp-viostor.ini` (마스터 `XPPRO-SP3-KOR-i845-viostor` · **부팅 하드 = VirtIO Disk 1**).  NetKVM · viostor 둘 다 modern · DHCP · ping · 630 파일 509 MB 를 호스트에서 cmp 같음 ·
  `chkdsk` 통과 · HV · JIT_ONLY.
- **V1e — virtio-scsi** (§virtio-scsi · `virtio_scsi.c`) — CD 를 VirtIO 로 (virtio-blk 엔 갈아 끼우는 매체가 없다).  컨트롤러 하나 (1af4:1004 · 큐 셋) · 타깃 0–3 = 토폴로지
  `virtio_scsi1..4` · LUN 0 · 타깃마다 HDD (SBC) 또는 CD/DVD (MMC).  ★§mmc-shared — MMC 응답 (READ TOC · GET CONFIGURATION · READ DVD STRUCTURE · READ DISC INFORMATION) 은
  ATAPI 와 한 구현 `guest/disk/mmc.c`.  매체 교체 = UNIT ATTENTION 28/00.  부팅 경로 = PCI 경로 + `/*@0/*@<타깃>,0`.
  없음: CD 오디오 · MODE SELECT · LUN 여럿 · 핫플러그 이벤트 · 대기 중 UA 의 스냅샷.  확인: Debian sda · sr0 md5 · SeaBIOS 부팅 (하드 · El Torito) · `p4/v1-scsi-debian.ini` · `p4/v1-scsi-boot.ini`.
- **V1f — Storage Controllers** (§stor-ctl): 컨트롤러에 없는 자리의 드라이브는 붙이지 않음 (disk.c `pos_fitted` · «waits, unseen») · virtio-scsi 컨트롤러는 칸 수 안 타깃에
  드라이브가 있을 때만 (XP 에 빈 «알 수 없는 장치» 를 안 만들려고) · 꺼진 IDE 채널 = 포트 디코드 끔 + IDETIM bit 15 고정 0.  `tools/config.py` 키 `onboard_ide` · `virtio_blk` · `virtio_scsi`.
- **V2a — bochs-display** (§v2 · `video = bochs_display` · VirtIO 노브와 무관): QEMU `bochs-display.c` 꼴 — 1234:1111 클래스 0380h · BAR0 프레임버퍼 · BAR2 4 KB (0x000 EDID =
  ddc.c 모니터 · 0x400 VGA 미러 · 0x500 DISPI · 0x600 QEMU 확장) · 레거시 VGA 없음 · DISPI ID 리셋 = ID5.  VBIOS = SeaVGABIOS `CONFIG_DISPLAY_BOCHS` (`.config-vga-display`).
  - 같이 고친 것 (모든 DISPI 모드): DISPI ENABLE 쓰기도 블랭크 가장자리 (§blank-line) · §blank-active 는 DISPI 모드에서 CRTC 를 안 본다.
  - §std-lfb: 기본 카드 (QEMU std VGA) 는 메모리 디코드만 따라 BAR0 를 늘 VRAM 으로 (LFB_ENABLED 는 A0000 창 동작만 · QEMU 규칙) — GRUB `video_bochs` 가 LFB 비트 없이 BAR0 에 그렸다.
  - 확인: Debian SeaBIOS · GRUB · `bochs-drm` · EDID (`p4/v2-bdisp-debian.ini`).
- **V2b — virtio-vga** (§v2 · `virtio_gpu.c` · `video = virtio_vga` · VirtIO 켰을 때만): 기본 카드 (VGA + DISPI · VBIOS `CONFIG_VGA_BOCHS_VIRTIO`) 의 PCI 함수가 그대로
  **modern-only** virtio-gpu — 1AF4:1050 · 클래스 0300h · BAR0 프레임버퍼 · BAR2 16 KB (앞 4 KB VGA MMIO + virtio 영역 0x1000…) · BAR4 MSI-X.
  - 전송 `virtio_pci_attach` = 다른 모델이 가진 PCI 함수에 붙는 판.
  - GPU 2D: 큐 둘 · EDID · 리소스 = 호스트 사본 · 백킹 = 게스트 scatter (TRANSFER_TO_HOST_2D 때만 읽음) · 펜스 즉시 · 커서 64×64 알파 합성 (§cur-raw: 커서 데이터는 리소스 형식과
    상관없이 ARGB32 원본).  스캔아웃 0 에 리소스가 있는 동안 화면 = GPU · 0 이면 VGA (그래서 POST · GRUB 은 VGA).  스냅샷 `virtio-gpu` 모듈.
  - 확인: Debian fbcon · Xorg modesetting (커서 평면 · `xrandr` 크기 바꿈) · HV · JIT · 스냅샷 (`p4/v2-vvga-debian.ini`).
- **V3 — virtio-gpu 3D** (§v3 · `src/host/virgl.c`): `virtio_vga` 하위 옵션 **3D Acceleration** (`OPT_VGPU_3D` · `video_3d = off | virgl`).
  - 라이브러리: 호스트 **virglrenderer** 를 `dlopen("libvirglrenderer.so.1")` (없으면 로그 남기고 2D) · 헤더 `third_party/virglrenderer/include` · `USE_EGL | THREAD_SYNC`
    (창 없이 렌더 노드).  윈도우 = virglrenderer DLL (`tools/virgl-win/build.sh` · WGL).
  - 스레드: virgl 호출은 전부 전용 호스트 스레드 (`osa-virgl`) · vCPU 는 기다리지 않음 — 펜스 없는 것은 바로 완료 · 펜스는 `write_fence` 까지 보류 · BSP 타이머가 답을
    게스트에 (JIT 이 지켜보는 게스트 RAM 쓰기는 vCPU 에 남는다).  명령 = QEMU `virtio-gpu-virgl.c` 꼴.
  - 화면: §v3d — SET_SCANOUT 때 리소스 텍스처를 dma-buf 로 내보내 (`MESA_image_dma_buf_export` · 리소스마다 한 번 · 캐시 8) `render/ext_scanout` 게시판 → present 가
    `host/gl_dmabuf` 로 가져와 postfx 로 그림.  읽어 오기 (§v3-rb — 배치의 답 뒤 · 플러시된 사각형만) 는 스크린샷 · 오버레이 · CPU 표시용으로 100 ms 에 한 번 ·
    CPU 면으로 돌아가면 매번 · 녹화 · `POSTFX_VERIFY` 중엔 늘.  `VIRGL_NO_DMABUF=1` = 읽어 오기만.  방향: Y_0_TOP 리소스는 뒤집어 읽음 · 게스트 Mesa 것은 그대로.
    §v3d-x11 — X11 에서 SDL 은 GLX 로 만들어 dma-buf 길이 꺼진다 → **3D 옵션 머신에서만** `SDL_VIDEO_X11_FORCE_EGL=1` (실패면 GLX).  SET_SCANOUT_BLOB 길은 있으나 돌려 본 적 없음.
  - Venus (§v3c): virglrenderer 를 `VENUS · RENDER_SERVER · USE_EXTERNAL_BLOB` 로 먼저 (실패면 virgl 만) · capset venus (4) · `write_context_fence` · `RESOURCE_BLOB ·
    CONTEXT_INIT` + host-visible 공유 메모리 (SHARED_MEMORY_CFG · BAR4/5 256 MB · MSI-X 는 BAR1 · KVM `VM_REGION_VGPU_HOSTMEM` + JIT `guest_himap_replace` · MAP_BLOB =
    `mmap MAP_FIXED`).  ★§v3c-ring: 링 깨우기는 «게스트 시계 1 ms» · 서버 링은 «호스트 시계 1 ms 명령 없으면 IDLE» — JIT_ONLY 에서 어긋나 멈췄다 → SUBMIT_3D 의
    vkCreateRingMESA idleTimeout 을 2^62 ns 로 바꿔 링 스레드가 잠들지 않음.  CTX_DESTROY 때 그 타임라인의 답을 모두 냄.  `VIRGL_NO_VENUS=1` = virgl 만.
  - 리셋 = `host_virgl_reset` (세대 번호로 늦은 답 버림).  스냅샷 = 3D 모드면 저장 거절.
  - 확인 (`p4/v3-virgl-debian.ini`): kmscube · Xorg + glxgears (OpenGL 4.3 Compat) · 커서 평면 · openbox · 드라이버 unbind/bind · Venus vulkaninfo «Virtio-GPU Venus (… RADV)» ·
    vkcube — HV · JIT_ONLY.  ★vkcube 찢김 (프레임 몇 장에 한 줄) = **게스트 Mesa Venus (25.0.7) X11 DRI3 경로에 acquire 동기가 없는 탓** (`MESA_VK_WSI_DEBUG=sw` 면 0) —
    우리 장치 결함 아님.  ★함정: 루트 셸에서 `xinit` 을 vt 인자 없이 띄우면 getty 가 그 VT 를 가져가 X 가 활성이 안 됨 → `xinit … -- :0 vt1 -keeptty`.
  - ★§v3-sync-thread (12-16): `virgl_renderer_reset()` 은 라이브러리의 펜스 스레드를 끝내고 되살리지 않는다 (본선도 `ASYNC_FENCE_CB` 일 때만 되살림 ·
    [UPSTREAM-DEFECTS](../oracle/UPSTREAM-DEFECTS.md) §4.1) — 게스트 드라이버가 뜰 때 장치를 리셋하므로 늘 그 상태였고, 펜스가 우리 루프의 100 ms 제한까지
    기다렸다.  아무 일도 안 시킨 렌더러는 리셋하지 않는다 (스레드가 산다) · 쓴 뒤의 리셋 (게스트 재부팅 · 드라이버 다시 붙임) 뒤로는 2 ms 확인.
    Debian HV · glmark2-es2-drm `--off-screen` 320×240 build (3 번씩): 11 fps → 스레드 788 → §fire-now 까지 **1521** · 두 번째 리셋 뒤 369.  kmscube 는 ~300 그대로.
- **V4 — IVSHMEM** (§v4 · `src/guest/ivshmem/ivshmem.c` · 호스트 `src/host/shmem.c`): `[ports] ivshmem = on` · `ivshmem_mode = plain | doorbell` (PCI 보드만 · VirtIO 와 무관) ·
  `ivshmem_size` (MB · 기본 16) · `ivshmem_name` (기본 `osa-ivshmem`) · `ivshmem_server` (기본 `/tmp/ivshmem_socket`) · `ivshmem_vectors` (기본 1).
  QEMU `ivshmem-pci.c` 꼴: 1AF4:1110 · 클래스 0500h · 서브시스템 1AF4:1100 · INTx 없음 · BAR0 256 B (IntrMask · IntrStatus · IVPosition · Doorbell · dword 만) · BAR1 MSI-X
  (doorbell 만) · BAR2 공유 메모리 (prefetchable · 폭 = §bar32).  공유 메모리 HV = 메모리 슬롯 (`VM_REGION_IVSHMEM`) · JIT = `guest_himap_replace`.
  - plain: `shm_open` (윈도우 = 이름 있는 섹션 `Local\<name>`) — 다른 프로세스가 `/dev/shm/<이름>` 으로 같은 메모리를 본다.
  - doorbell: QEMU ivshmem 서버 규약 (공유 메모리까지 동기 · 나머지 호스트 스레드) · 우리 eventfd 가 울리면 BSP 타이머가 `msix_notify` (§fire-now — 받은 즉시 · 받음 → 주입 평균 HV 320 → 54 µs · JIT 500 → 240 µs · 12-16).  시험 키트 `tools/ivshmem-test.py`
    (server · peer — QEMU 규약 그대로).
  - 내부 소비자 (§ivsh-share · `ivshmem_create`) — Glide PT 가 자기 인스턴스를 받는다 (§8.7.3 의 1).
  - 스냅샷 `IVSH` v1 = 마스크 · 상태 · MSI-X 표/PBA (공유 메모리 내용은 안 넣음 — 바깥 것).
  - 확인: Debian HV · JIT plain 양방향 · doorbell (HV) 양방향 인터럽트 (`p4/v4-ivshmem-debian.ini` · `p4/v4-ivshmem-db-debian.ini`) · Setup 두 페이지.
- **V5 — vhost-user 프런트** (§v5 · `src/host/vhost_user.c` + `src/guest/virtio/virtio_vhost.c`): PCI 함수 · 레지스터 · MSI-X · 기능 협상은 공통 전송 그대로 · 큐만 바깥 백엔드.
  ini `[ports] vhost_user1/2 = blk | fs | scsi | rng | vsock | sound | input | gpio | i2c | <장치 ID>` · `vhost_userN_socket` · `vhost_userN_tag` (fs) — `virtio = on` 필요 · Setup 자리 없음 (§0.4).
  - 프로토콜 = QEMU `docs/interop/vhost-user.rst` (MQ · REPLY_ACK · CONFIG · RESET_DEVICE 만 받음 · BACKEND_REQ 안 받음).  **게스트 RAM = memfd** (`vmm_main.c` · 12-16 §ram-huge 부터 `vhost_userN` 이 있는 머신만 — 없으면 사적 메모리 + 큰 페이지).
  - ★**링은 둘 다 그림자** — 큐마다 avail · used 그림자를 둘째 공유 영역 (memfd · GPA 1 TB 자리) 에 · 킥 = vCPU 가 새 avail 을 그림자로 복사 후 kick eventfd · call = 호출 스레드가
    BSP 타이머를 깨우고 → 새 used 마다 **쓰기 가능 버퍼를 `dc_note_write`** (JIT §smc-guard 장부) → 게스트 used 링에 `virtq_push`.  까닭: ① 디스크로 다시 채워진 코드
    페이지를 JIT 이 옛 번역으로 돌리지 않는다 ② 백엔드가 게스트 avail 의 NO_INTERRUPT 를 읽고 call 을 건너뛰면 게스트가 영원히 폴링한다.  EVENT_IDX 끔.
  - 설정 = GET_CONFIG · 없으면 우리가 만듦 (fs: tag + num_request_queues).  스냅샷 = 장치가 있으면 저장 거절.
  - 확인 (HV · JIT_ONLY): vhost-user-blk (`qemu-storage-daemon` 8.2 · `p4/v5-vhost-blk-debian.ini`) md5 · 실행 반복 12/12 · virtiofs (virtiofsd 1.13.3 · `--sandbox=none` ·
    `p4/v5-vhost-fs-debian.ini`) 양방향 md5 · 실행 반복 12/12.  virtiofsd 는 클라이언트가 끊기면 끝난다 (판마다 다시 띄움).
  - 곁에서 고친 JIT 결함 §rmw-fault-order: 메모리 CMPXCHG (실패 팔) · XADD · CMPXCHG8B 가 레지스터를 먼저 바꾸고 썼다 → CoW #PF 뒤 다시 돌아 실패했어야 할 CMPXCHG 가
    성공 (Debian bash 가 디렉터리를 명령으로 치면 멈추던 것) → 쓰기 먼저 · 레지스터 뒤.
- **X1 — NT 계열 Bochs VBE 2D 드라이버** · `tools/guestdrv/nt-bochs/` (미니포트 `bochsvid.sys` 우리 것 · 디스플레이 DLL `bochsdsp.dll` = `third_party/reactos-framebuf/`
  GPL-2.0+ · INF `bochsvbe.inf` · `build.sh` = llvm-mingw i686 → ISO `osa-bochsvbe.iso` · 라이브러리 vmdrivers).
  - 미니포트: 640×480 … 2560×1600 × 8 · 16 · 32 bpp (카드 메모리 · DISPI GETCAPS 최대 안) · 모드 설정 · LFB · 팔레트.  ★**I/O 포트를 안 쓴다 — 레지스터는 BAR2 MMIO**
    (0x400 = VGA 3C0h+ · 0x500 = DISPI): i845 의 std 카드는 AGP 브리지 뒤라 1CEh 가 브리지 I/O 창 밖 (XP 코드 12) → **std 카드에 BAR2** (`vga_device.c vga_bar2_regs` ·
    virtio-vga 는 BAR2 가 virtio 몫이라 제외).  HwInitDataSize = XP 크기 · HwGetVideoChildDescriptor 를 둠 (없으면 코드 37) · 포트 0x402 (debugcon) 에 `[bochsvid] …` 추적.
  - §mon-model: 미니포트가 BAR2 + 0 의 EDID 첫 상세 타이밍을 기본 키 `OSA.EdidXResolution/YResolution` 에 남기고 없는 크기면 모드로 더함.
  - **`bochsreg.exe`** (INF 가 system32 + `HKLM\…\Run`): XP 의 `EnumDisplaySettings(ENUM_REGISTRY_SETTINGS)` 는 하드웨어 프로필 키를 읽는데 «적용» 전엔 비어
    (다시 시작 뒤 0×0×0) 임시 모드 프로그램 (`CDS_FULLSCREEN` — D3D 게임) 이 끝나면 XP 가 640×480 으로 «되돌린다» → 로그온마다 주 화면이 bochsvid 이고 저장된 모드가
    비었으면 EDID 크기 (없으면 INF `DefaultSettings` 1024×768×32) 를 INF 깊이 → 카드에 드는 가장 깊은 것으로 `CDS_UPDATEREGISTRY | CDS_GLOBAL`.  현재 모드가 아닌 까닭:
    드라이버 업데이트 뒤 XP 가 640×480 으로 부팅한다.  RunOnce 가 아닌 까닭: 설치 끝에 바로 돌아 «저장됨» 으로 읽힌다.  `/v` = 본 것 보임.  지금 DriverVer 1.0.0.3.
    ★이미 설치된 디스크는 새 INF 로 드라이버를 업데이트하거나 화면 등록 정보에서 한 번 «적용».
  - §std-16m: `video = std` = VRAM 16 MB · DISPI 최대 2560×1600 (`vga_dispi_max_x/y` · `vga_dispi_vram_kb`) · 다른 DISPI 카드는 1600×1200 · 4 MB 그대로 · 게스트 surface 는
    2560×1600.  ★예전 std 스냅샷은 안 실린다.
  - ★곁 결함 (고침): std 카드 32 bpp 렌더가 빨강·파랑을 바꿔 그렸다 (`vbe_render.c` · 바이트 0 = B).
  - **§x1-dd DirectDraw HAL** (12-15 · `tools/guestdrv/nt-bochs/ddraw.c`): 예전 bochsdsp.dll 은 DirectDraw 를 하나도 알리지 않아 (framebuf 의 빈
    `DrvEnableDirectDraw` · ReactOS 의 dd.c / ddenable.c 는 블리터를 구현 없이 «있다» 고만 하는 미완성이라 안 가져옴) 모든 표면이 HEL 시스템 메모리였다 →
    `DDSCAPS_VIDEOMEMORY` 플립 체인을 요구하는 게임은 표면 생성 실패 (18M «Primary 표면생성오류») · WaitForVerticalBlank 가 안 기다림 (BM98 곡 넘김이 한순간).
    지금: 화면 뒤 VRAM 을 선형 힙 하나로 · 사용자 모드 보기 = 미니포트 `IOCTL_VIDEO_SHARE_VIDEO_MEMORY` (DdMapMemory) · 플립 = DISPI X/Y_OFFSET 을 귀선 시작에
    (`DDFLIP_NOVSYNC` 면 바로) · 귀선 = BAR2 0x41A (3DAh bit 3) · 주 표면이 사라지면 / FlipToGDISurface 면 시작 주소 0.  블리터는 없다 (HEL 이 같은 보기로 Lock).
    ★8 bpp 에서 팔레트 caps (`DDSCAPS_PALETTE` · `DDPCAPS_PRIMARYSURFACE`) 를 알리면 XP ddraw 가 그 모드의 HAL 을 통째로 버린다 (팔레트 콜백이 없어서로 보임) —
    안 알리면 팔레트는 GDI 길 (DrvSetPalette) 로 간다.  확인 (xp-pv · HYBRID · 시험 도구 ddtest): 8 · 16 · 32 bpp 플립 체인 · 60 플립 ≈ 1 000 ms · GetDC · Lock ·
    18M LostTemple 게임 진입 · BM98 (8 bpp · 게임 FPS 60) · DX-Ball «HARDWARE ACCELERATION FOUND».  DriverVer 1.0.0.4.
  - **§x1-lowres** (12-15): 모드 표가 640×480 부터라 옛 DirectDraw 게임의 저해상도 요청이 실패했다 (EFZ «320*240の解像度の設定に失敗») →
    320×200 · 320×240 · 400×300 · 512×384 · 640×400 을 8 · 16 · 32 bpp 로 더함 (XP 는 640×480 아래를 화면 등록 정보에 안 보일 뿐 전체 화면 프로그램엔 준다).
    확인: ddtest 320×240×8 · 320×200×16 · 400×300×32 · 512×384×16 플립 체인 · 60 플립 ≈ 1 s · EFZ 320×240×8 대전.  DriverVer 1.0.0.5.
  - 확인 (한글 XP SP3 · `p4/x1-xp-bochsvbe.ini` · HV_ONLY): 마법사 설치 · 1024×768 32 · 16 bpp · VBE BIOS 호출 0 · EDID 첫 해상도 (17" → 1280×1024 · 20" → 1680×1050×32) ·
    2560×1600×32.
  - Win9x: vmdisp9x 2D (JHRobotics · MIT · `qemumini.drv`) · `win98/x1-w98-vmdisp9x.ini` — HV · JIT 1024×768 · 32 비트 재시작 없이.  ★드라이버가 DISPI 를 끈 채 VIRT_WIDTH 를
    써서 `vbe.c` 가 0 으로 나누던 것 (SIGFPE) 고침.
- **X3 — VMware SVGA II 2D** (`src/guest/vga/vmsvga.c` · `vmware_svga` · 카드 0 · PCI 보드만): QEMU `vmware-svga` 꼴 — 기본 카드에 15AD:0405 정체 · BAR0 I/O 16 포트 ·
  BAR1 VRAM 16 MB · BAR2 명령 FIFO 256 KB (RAM · `VM_REGION_VMSVGA`) · VBIOS `CONFIG_VGA_BOCHS_VMWARE`.
  - SVGA 모드 레지스터 → DISPI (그림 · LFB · 스냅샷 · 팔레트가 기본 카드 것 그대로).  FIFO 는 SYNC 쓰기 · BUSY 읽기 · 10 ms BSP 타이머 · RECT_FILL/COPY · DEFINE_(ALPHA_)CURSOR →
    `vbe_render.c` HW 커서 · FENCE.  CAPABILITIES 에 **PITCHLOCK** (QEMU 엔 없음 — Debian 12 `vmwgfx` 가 요구) · bpp 8/15/16/32.  스냅샷 'VMSV'.  진단 `VMSVGA_TRACE=1`.
  - 확인 (HV · JIT): Debian `vmwgfx` 1280×800 (`p4/x3-vmsvga-debian.ini`) · RECT·커서 직접 시험 `tools/guesttest/vmsvga2d/` PASS · 한글 Win98 vmdisp9x «VMWare SVGA-II»
    (`win98/x3-w98-vmsvga.ini` — VGA 때 저장된 16 색 설정이면 640×480 으로 떨어짐: 화면 등록 정보에서 16 비트로 바꾸고 다시 시작) · 스냅샷.

---

## 8. X2 — 3D API pass-through (Glide · Mesa GL)

### 8.1 왜

- **V 단계는 X2 를 대신하지 못한다.**  virgl · Venus 의 게스트 드라이버는 Linux Mesa 와 Win10 WDDM (커뮤니티) 뿐 — DOS · Win9x · XP 에게 «호스트 GPU 로 3D» 를 주는 길은
  X2 하나다.  그 게스트들의 다른 3D 는 당대 카드 에뮬 (Voodoo 1/2/3 · S3 · Cirrus) 뿐이다 — 정확도 축이고 속도는 호스트 CPU 래스터라이저 몫.
- V3 와 겹치는 것은 «배관» (고정 RAM 구역 사상 · GL 컨텍스트 스레드 · 표시 게시판 · 저장 거절 규칙) 이고 핵심 일 (API 직렬화 규약 · 함수 표) 은 새것이었다.

### 8.2 qemu-3dfx 의 원래 모양 (kjliew/qemu-3dfx master · 원문 확인)

- **장치 = PCI 가 아니다.**  QEMU sysbus 장치 둘 (Glide `glidept` · Mesa GL `mesapt`) — 고정 물리 주소의 4 KB MMIO 창 + 고정 주소 RAM 구역 (FIFO · 공유 LFB).
- **호출 규약:** 래퍼가 FIFO 에 «개수 + (FEnum · 인자…)» 를 쌓고, MMIO 0xfc0 에 FEnum 쓰기 = 초인종 (쌓인 것 먼저 실행 → 그 호출 → 반환값) — **호스트 실행은 동기**.
- **판 확인:** 래퍼와 호스트는 **같은 커밋 도장으로 묶인다** (`rev_` · 규약 문서 없음 — 코드가 정본).
- **호스트:** Glide 는 호스트의 Glide 라이브러리를 이름으로 적재 · Mesa GL 은 호스트 GL 로 · 화면은 QEMU 자신의 SDL2 창 (VGA ↔ 3D 전환).
- **게스트:** Win9x (래퍼 DLL + `FXMEMMAP.VXD`) · Win2k/XP (`FXPTL.SYS`) · DOS (Watcom `GLIDE2X.OVL` · DJGPP DXE) · Windows Mesa GL 래퍼.
- 스냅샷 없음 · **라이선스 GPLv2 or later** (우리와 맞음).
- 출처: [README](https://github.com/kjliew/qemu-3dfx) · `qemu-0/hw/3dfx/glidept_mm.c` · `glide2x_impl.h` · `qemu-1/hw/mesa/mesapt_mm.c` · `mesagl_impl.h` ·
  [JHRobotics 포크](https://github.com/JHRobotics/qemu-3dfx).
- ★위험 (남음): GL pass-through 는 게스트가 고른 인자를 호스트 GL 드라이버에 그대로 넘긴다 — 잘못된 호출이 VMM 을 죽일 수 있다 (qemu-3dfx 는 게스트를 믿는다) ·
  베어메탈 본체에선 VMM 이 곧 기계.  Glide 는 함수가 적고 인자가 단순해 검사 층을 둘 만하다 · 데몬 (G5) 이면 충돌이 격리된다.

### 8.6 안 — 표준 장치 (IVSHMEM) 에 얹기 + 래퍼 포크 (12-03)

사용자: «우리 앱을 위한 방식을 직접 구현하되 표준화된 반가상 장치를 거치게 해 다른 VM 에서도 쓸 수 있게».
→ **래퍼 · 호스트 코드는 qemu-3dfx 를 포크 (GPL) 하고 운반 수단만 IVSHMEM (1AF4:1110) 으로.**  virtio-gpu context type 은 9x/XP 용 virtio-gpu 커널 드라이버부터 필요해 탈락.
규약 정본 = [SPEC-GLIDE-PT.md](SPEC-GLIDE-PT.md).

qemu-3dfx 의 고정 주소 (`kjliew/qemu-3dfx` 4776869) — 우리 규약과 호환되지 않는 까닭:

| 구역 | Glide (`g2xfuncs.h`) | Mesa (`mglfuncs.h`) |
|---|---|---|
| 초인종 · 레지스터 창 4 KB | 0xFBDFF000 | `MESAPT_MM_BASE` |
| FIFO + 데이터 | 0xFB500000 · 3 MB | 0xEC000000 · ~64 MB |
| LFB · 공유 LFB | 0xFB000000 · 2 MB + 3 MB | FBTM 0xEA000000 · 32 MB |
| 호스트 버퍼 사상 창 (MBUFO) | 0xE8000000 · 32 MB | **0xE0000000 · 128 MB** (★우리 std LFB · V3c hostmem 자리와 겹침) |

바꾼 셋: ① 주소 찾기 — 사상은 래퍼마다 한 함수 (`InitGlidePTMMBase` · Mesa 도 같은 `MAPMEM`) → IVSHMEM BAR2 + 오프셋 (DOS = PCI BIOS / CF8h · 9x = 링 3 CF8h/CFCh ·
XP = 우리 드라이버) ② 동기 호출 — `*pt0 = F; ret = *pt0;` (MMIO 트랩) → 공유 메모리 우편함 + 초인종 + 완료 회전 (IVSHMEM 초인종은 비동기 · 생성된 꼴이라 기계 치환) ·
③ LFB — 다른 VMM 에서 못 하는 «Zero-copy» · «MMIO Handlers» 대신 **«Shared Memory · One-copy»** 만.
두 수준: **다른 VM** (QEMU 본선 ivshmem-doorbell 등) = 데몬 `osa-glided` + 우리 래퍼 · **우리 VMM** = 같은 규약 · 프로세스 안 · 화면 통합.
기존 qemu-3dfx 래퍼 배포판은 우리 장치에서 안 돈다 (반대도).

### 8.7 X2 구현

#### 8.7.1 확인한 사실 (12-03 · 근거 = 실측 · 소스)

| 물음 | 답 | 근거 |
|---|---|---|
| 32 비트 게스트가 IVSHMEM BAR2 를 4 GB 아래에서 보나 | **본다** — SeaBIOS 가 0xE0000000 에 둠 | prun 로그 `PCI: map device … bar 2, addr e0000000` |
| SeaBIOS 가 64 비트 BAR 를 4 GB 위로 올리는 길 | 둘 (`pci_bios_map_devices`): ① `pci_pad_mem64` — **CPUID 에 long mode 가 없으면 강제 0** · ② **32 비트 창에 다 안 들어가면 CPU 와 무관하게** | `third_party/seabios/src/fw/pciinit.c` |
| ① 은 우리에게 | **안 된다** — CPUID 는 클래스별 고정 표 · 넷 다 long mode 없음 · fw_cfg `pci64` 안 줌 | `src/guest/cpuid/cpuid.c` |
| ② 는 | **될 수 있다** — 우리 SeaBIOS 포크는 32 비트 창을 0xE0000000–0xFEC00000 (~492 MB) 으로 고정 (Win 3.1 LFB 때문) → §bar32 | `pciinit.c` |
| XP · Win98 이 드라이버 없이 장치를 받나 | XP = «표준 시스템 장치» (NO_DRV) · Win98 = «PCI 표준 RAM 컨트롤러» (MACHINE2.INF) — ★Win98 은 드라이버가 맡지 않은 PCI 함수를 꺼 BAR 를 0 으로 쓴다 → INF 필수 | 화면 |
| 호스트 Glide 라이브러리 | **kjliew/qemu-xtra `openglide`** (LGPL-2.1) — qemu-3dfx 호스트가 쓰는 확장 (`setConfig` · `wrap3x_*` · `*Ext`) 을 낸다 · 표준 Glide · 옛 OpenGLide 로는 안 됨 · 한 원본이 2x/3x 를 낸다 | 조사 |
| 게스트 커널 조각 | `FXMEMMAP.VXD` · `FXPTL.SYS` = 3Dfx 시절 바이너리 · 소스 · 라이선스 없음 → **재배포 근거 없음** → 우리 것 (§8.7.3 의 2) | 조사 |
| 툴체인 | 9x VxD = `tools/watcom` (Open Watcom 2.0) + vmdisp9x 의 MIT VMM 헤더 + `fixlink` · Win98 에서 도는 Win32 DLL = mingw-w64 i686 (msvcrt) · NT 드라이버 = llvm-mingw · DOS OVL = Open Watcom | 빌드 |

#### 8.7.2 단계 (G0–G6) — 지금 사실

- **G0 기준선 · 측정** — 재현 `tools/guestdrv/glide-pt/baseline/` (`setup.sh <작업폴더>` · `run.sh <작업폴더> <win98.img>` · 패치 둘): QEMU 9.2.2 + qemu-3dfx 4776869 +
  qemu-xtra openglide f8d67d0 + 원본 래퍼 + 3Dfx `FXMEMMAP.VXD` (기준선 판 안에서만) · Win98 SE · Xvfb (llvmpipe).  ★우리 PT 와 계보가 같다 — 포팅 충실도만 말함.
  - 걸린 사실 (G3 에 옮김): QEMU 동봉 SeaBIOS 로는 우리가 깐 Win98 이 PnP BIOS 를 못 찾음 → **우리 SeaBIOS 포크를 `-bios`** · ★**3dfxgl (Q2 MiniGL) 은 `fbRam` 이 2 면
    640×480 · 4 면 1024×768 이 최대고 그 밖이면 포기** (openglide 기본 8 → `OpenGLid.ini` `FrameBufferMemorySize=4`) · 래퍼는 `-march=pentium2` 급 (클래스 CPUID).
  - G0b (Q2 데모 · Glide 2): 동기 호출 ~105 /s = 프레임당 2 회 (`grBufferNumPending` · `grBufferSwap`) · FIFO 호출 13–24 만 /s (`grDrawTriangle` 95 %+) · 초인종당 FIFO
    엔트리 평균 1 240–2 290 · FIFO 데이터 25–44 MB/s · LFB 트랩 0.  → **다른 VMM 의 데몬은 eventfd 왕복으로 충분** (프레임 시간의 1 % 아래) · 비용의 본체는 데이터 복사.
- **G1 규약** — [SPEC-GLIDE-PT.md](SPEC-GLIDE-PT.md): BAR2 머리 (마법수 · 규약 판 · 우편함 {seq · FEnum · 반환값 · 완료 seq}) / FIFO / LFB · 초인종 = BAR0 Doorbell ·
  완료 = 게스트가 `완료 seq == seq` 회전 (짧게 뒤 `Sleep(0)`) · 판 확인 = 규약 판 (커밋 도장 대신).  FEnum · 인자 꼴은 qemu-3dfx 그대로.
- **G2 게스트 래퍼** (`tools/guestdrv/glide-pt/` · GPL · 출처 커밋 4776869): `GLIDE2X.DLL` (내보내기 144) · `GLIDE.DLL` (2.1.1 · `wrapper/gl211dll.c` · 131) · `GLIDE3X.DLL`
  (gl301dll · 94) · `OPENGL32.DLL` (fork.py 생성) · DOS `GLIDE2X.OVL` · 커널 = `OSAPT.VXD` (9x · Open Watcom) · `osapt.sys` (XP · WDM — PhysicalMemory 뷰를 부른 프로세스에) ·
  한 `OSAPT.INF` (`$CHICAGO$` + `.NT` · 우리 장치 + `PCI\VEN_1AF4&DEV_1110` (다른 VMM — 서브시스템 1AF4:1100)) · `OSASETUP.EXE` (XP 는 IVSHMEM 을 machine.inf NO_DRV 에
  먼저 묶어 마법사가 안 뜸 · 우리 ID 없으면 QEMU ID 로) · 래퍼 파일 판 2.99 · CD `osaglide.iso`.
  - §glide-gamma: 열 때 기본 감마 (GLIDE2X · GLIDE.DLL = SST1 1.7 · GLIDE3X = H3 1.3) · `SST_GAMMA` · `SSTV2_GAMMA` 를 `GetEnvironmentVariable` 로 그때 읽음 (OpenGLide 는 1.0 ·
    환경을 안 읽어 모든 PT 그림이 실기보다 어두웠다).  R/G/B 따로 주는 `SST_RGAMMA` 류는 안 함.
  - 세 래퍼가 grGlideInit 에서 0xFBC 로 자기 API 를 다시 고름 · 호스트는 열린 창이 없을 때만 바꿈 (두 Glide DLL 이 함께 붙으면 — Voodoo 2 속성 페이지가 GLIDE3X 를 띄움 —
    VMM 이 널 호출로 죽던 것).
- **G3 우리 VMM 호스트** (`src/guest/glidept/` · addon3d `glide_pt`): qemu-3dfx 실행부 이식 · 호스트 = `dlopen("libglide2x.so")` (Glide 2 · 3 둘 다 · 없으면 로그) · IVSHMEM 인스턴스
  (§ivsh-share · 1af4:4750 · 64 MB / Mesa 까지 256 MB) · 초인종 → 전용 스레드 동기 (우리 VMM 에선 BAR0 쓰기가 원래 트랩 → 바로 실행하고 완료 seq · 게스트는 회전 없이 통과).
  - 화면: 스왑마다 앞 버퍼를 VGA 자리에 (`glidept_scanout` · openglide 에 창 없는 EGL 플랫폼) · §glpt-rb — 읽어 오기는 표시 주기로 (VGA 프레임 끝이 요청) ·
    §passthru-owns — 패스스루 카드 (Voodoo · Glide PT) 가 모니터 1 을 쥔 동안 래스터는 VGA 그림을 안 그린다 (실기의 패스스루 릴레이 꼴 · 3D 그림 속 데스크톱 줄 고침) ·
    §pt-hold (첫 프레임 전 VGA 쓰레기) · 창 모드 §win (SPEC-GLIDE-PT §8 · §9).
  - `grSstWinOpen` 이 호스트에서 실패하면 0 · 2.1.1 은 grGlideShutdown 이 창을 끝냄 (호스트 emu211 = qemu-3dfx 0xa0211 분기).  호스트 OpenGLid.ini 에 openglide 자신의
    `Version=` 이 있어야 fbRam 4 가 먹는다.  `OSA_GLIDE_TRACE=1|2` · `OSA_GLIDE_VSYNCOFF=1` · 로그 `[glidept] N swaps/s`.
  - §glide-yedge (12-16): Voodoo 는 삼각형을 `(y·16 + 7) >> 4` 줄부터 — 화소 중심에 걸친 위쪽 (작은 y) 변은 그 줄을 넣고 아래쪽 변은 뺀다.  GL 의 변 규칙은 Y 를 뒤집으면 반대라
    UT (화면을 0.5 … H + 0.5 로 자름) 의 첫 줄이 한 번도 안 그려져 묵은 화소가 남았다 → openglide 의 glOrtho 일곱 곳이 Y 를 1/128 화소 옮김 (`OSA_GLIDE_YBIAS` · 두 원점 모두).
    시험 `tools/glide-host/build.sh --test` 의 edge (온 화면 사각형의 모든 줄·열).  다른 그림은 보간 1 단계 차이뿐 (tri 364 화소 · 덮임 변화 0).
  - 스냅샷: Glide 장면 (§sg-snap · SPEC-GLIDE-PT).  어플라이언스 = `tools/stage-glide.sh` → `boot/GLIDE`.
- **G4 확인** (Win98 SE · HV_ONLY · JIT_ONLY): Q2V1 (3dfxgl) · UT 436 (`GlideDrv` = **glide2x** · CD 1 필요) · Pandemonium `PANDY3.EXE` (Glide 2.1.1 · 게임 폴더의 Voodoo 1
  `glide.dll` 은 치움) · G3TRI (`test/g3tri.c`).  timedemo Q2 (cl_maxfps 1000) HV ~420–480 · JIT ~150–170 swaps/s (기본 설정은 Q2 `cl_maxfps 90` 한도 ~83).
  - **그림 대조** — Q2V1 demo1 · 세 축: 우리 PT (HV) · **86Box Voodoo 1** · 우리 Voodoo 1 에뮬: 86Box = 우리 Voodoo 1 (99.8 %) · PT ↔ 86Box 8×8 블록 평균 차 2.9 (16 비트 디더 vs 32 비트) ·
    기하 · 텍스처 · 안개 차이 없음 · HYBRID 도 같은 그림.  곁에서 고친 것: §simd-cpl3 (KVM 은 CPL>0 의 에뮬 실패에 #UD 를 넣는다 → `KVM_CAP_EXIT_ON_EMULATION_FAILURE` ·
    우리가 못 하는 CPL>0 명령은 우리가 #UD) · HYBRID 실 Award POST 멈춤 (§leaf-msr · §nogap-leaf — DESIGN-HYBRID §5.22).
  - ★게임 폴더의 원본 3dfx `GLIDE2X.DLL` 은 SYSTEM 의 우리 것보다 먼저 불린다 — 치우거나 바꿔 둔다 (Voodoo 1 전용 SST-1 빌드라 Voodoo 2 에뮬에선 회색 화면).
- **G5 다른 VM** — `osa-glided` (`tools/glided/osa-glided.c` · `make glided` → `build/osa-glided`): 같은 실행부 (Glide · Mesa) 를 ivshmem 서버 규약 피어로 · 자기 eventfd
  (벡터 0 Glide · 벡터 1 OpenGL) · 자기 SDL 창 (`SDL_HINT_FRAMEBUFFER_ACCELERATION=0`) · OpenGL 은 `osa-mesa` 스레드 · 화면 규칙 = SPEC-GLIDE-PT §9 (창 모드 프로그램은 게스트가
  GDI 로 VMM 화면 안에 · 데몬 창은 전체 화면 프로그램만).  실행 `tools/glided/qemu-run.sh <img>` (`--xp` = virtio-blk-pci · `-vga std` · QEMU 자체 BIOS) · 서버 `$IVSHMEM_SERVER` 또는
  `tools/ivshmem-test.py server` (`-l 256M -n 2` · `vectors=2` — 64 MB · 1 벡터면 Glide 만).
  - 확인 (업스트림 QEMU 8.2.2): Win98 SE · XP SP3 — Q2V1 Glide · OpenGL · GLFRONT · 우리 VMM PT 와 픽셀 100 % 같음 · 데몬만 다시 띄워도 이어 씀.
- **G6 넓히기** — XP (Glide 2/3 · Mesa GL · D3D8/9 — HV · JIT_ONLY · timedemo HV ~800 · JIT ~110) · Glide 3.x (Q2 + Voodoo 2 OpenGL ICD `3dfxVGL.dll` · ★Voodoo 3 ICD
  `3dfxOGL.dll` 은 3D 카드가 곧 화면 카드인 기계를 기대해 스스로 내린다 — 우리 패스스루의 대상 아님) · DOS (`GLIDE2X.OVL` · DPMI 0800h 구역마다 사상 · GTA 3dfx 데모 doskit
  `GAMES\GTA3DFX` · HUD 555 LFB 는 openglide-osa.patch) · **Mesa GL PT** (규약 SPEC-GLIDE-PT §8 · BAR2 256 MB · 우편함 0x180 · 벡터 1 · 호스트 `mesapt_exec.c` + EGL pbuffer
  `mesapt_cntx.c` · OpenGL 프로그램은 한 번에 하나 · 앞 버퍼 프로그램의 `glFlush` 를 내보내기로 · 평평한 감마 램프 거절).
  - D3D = **wine9x** (JHRobotics · LGPL — qemu-3dfx 의 WineD3D 는 후원자 전용) — 공개 바이너리는 SSE2 라 **pentium2 로 소스 빌드** (third_party/wine9x) · 앱 폴더에 스위처
    (`ddraw_98.dll` → DDRAW.DLL · XP 는 `*_xp` · CD `D3D\` · `D3D\XP\`) · ★게스트에 **DX9 런타임** 필요 (DX6.1 이면 3DMark 가 조용히 사라짐).  옛 엔진은 GL_EXTENSIONS 가
    길면 버퍼가 넘친다 → 호스트 `mesagl.cfg` `ExtensionsYear,2000`.  확인: 3DMark2000 (D3D7) · 2001 SE (D3D8) · 03 (D3D9) · Q2 OpenGL — Win98 · XP.
  - XP 반가상 (`p4/xp-pv-gl.ini` · std + Bochs VBE · VirtIO · HYBRID · 12-16): OSASETUP 설치 · Q2V1 3dfxgl (Glide) · Q2 OpenGL (`wrapgl32.ext`) · UT GlideDrv · UT D3D (`D3D\` + `D3D\XP\` 를 `System\` 에) — 넷 다 그려짐.

#### 8.7.3 사용자 결정 (12-03)

1. **Setup 자리 = `addon3d` 슬롯의 새 종류** («Glide pass-through»).  사용자의 그림: IVSHMEM 은 반가상 장치지만 실기에 대면 **DMA 처럼 칩셋에 달린 장치 간 공유 자원**이고,
   VGA 에 붙는 가상 3D 애드온은 그 자원을 쓰는 **소비자 중 하나**다 — 소비자마다 자기 몫: Host Connection (사용자 · 바깥 프로그램과 이름으로 공유) 이 한 몫 · Glide PT 가 한 몫
   (자기 IVSHMEM 인스턴스 · 서브시스템 ID 로 구분).  창 검사 (§bar32) 는 몫들의 합으로.
2. **게스트 커널 조각 = 우리 사상 드라이버** — NT = llvm-mingw · 9x = VxD · DOS 는 DPMI 0800h 라 드라이버 없음.  3Dfx 바이너리는 배포물에 넣지 않는다 (배포 근거가 없는 바이너리를
   «설치 시 FreeDOS 처럼» 번들할 수 없다).
3. **32 비트 게스트의 BAR 위치 = (a) + (b)**: (a) 32 비트 클래스에선 반가상 장치 BAR 를 **32 비트** 로 (넘치면 4 GB 위가 아니라 배정 실패) · (b) Setup 이 BAR 합계를 창 크기로 막는다.
   까닭: 4 GB 위 장치 공간은 2002 년 이하 어느 클래스에도 시대에 틀리다 (데스크톱 «Above 4G Decoding» 은 2010 년대 — 배경지식 · 데이터시트 미확인).
   **구현 §bar32**: BAR 폭 = `cpuid_long_mode()` (클래스 CPUID 80000001h EDX 29) — 없으면 IVSHMEM BAR2 · virtio-gpu hostmem BAR4 를 32 비트 prefetchable (64 비트 CPU 클래스가 생기면
   저절로 갈린다) · 창 계산 `pci_mem32_window` · `pci_mem32_demand` (`src/guest/pci/pci_emu.c` — SeaBIOS 배정 규칙 그대로 · 콜백 BAR 는 `bar_probe` · i845 APBASE = 64 MB) ·
   부팅 때 넘치면 IVSHMEM 을 버스에서 뺀다 (`ivshmem_fit_window` · ★not fitted) · 그래도 넘치면 `[pci] ★` 경고 · Setup ▶ Host Connection ▶ Size 는 남은 창보다 큰 크기를 회색으로.
   대조: i845 + std + Debian 계산 98 MB = SeaBIOS 실제 배정.
   ★사용자: «92 · 97 · 02 년 머신의 BIOS 가 같을 이유는 없다 · 같아서는 안 된다» — 지금은 SeaBIOS 포크 하나가 클래스를 칩셋 ID 로 가른다 · 이 BAR 정책도 그 클래스별 갈래의 하나.

---

## 9. 열린 관측 (확인 못 한 것 · 원인 미확인)

- V0: legacy 경로 다시 (MSI-X 판 뒤 `force_legacy` 판).
- V1: Windows vioscsi (Win7 32 비트 미디어 없음) · Win10 드라이버 (나중 클래스) · XP vioserial / balloon (장치 없음) · Setup 에서 VirtIO 를 끄면 NIC 목록에서 VirtIO 가 빠지는 화면.
- V2: 웨이랜드 · Windows viogpudo (Win10).
- V3: JIT_ONLY vkcube 멈춤 두 번 (X Present 이벤트 무한 대기 — 임시 계측 빌드에서 · 이후 재현 안 됨 · 조사 접음 (사용자) — 다시 보이면).
- V4: 스냅샷 저장 → 복원 · doorbell 을 JIT 로 · 벡터 2 개 이상 · Windows 게스트 드라이버 (virtio-win ivshmem = Win10) · POST 요약 표 (6 줄 한도라 버스 2 장치는 잘릴 것).
- X1: 8 bpp (XP 화면 등록 정보가 256 색을 안 보임) · JIT_ONLY · 2000 / 2003.
- X3: X 데스크톱 · 8 bpp 하드웨어 모드 게스트 · XP (드라이버가 VMware Tools 뿐).
- X2: UT 를 띄우는 배치가 JIT_ONLY 판 하나에서 `start` 앞에서 멈춤 (6 판 중 1 · 다시 안 남) · Pandemonium 오프닝 대사 소리 지연·반복 (2D 판과 같음 — 미측정) ·
  게임 끈 뒤 데스크톱 배경이 검게 남음 (2D 판에서도 — 86Box 대조 안 함) · Voodoo 1 에뮬 HV 는 x87 MMIO 쓰기마다 VM exit (구조) ·
  우리 마스터 Win98 을 QEMU 에 처음 띄우면 «치명적 오류 0D» (한 번 죽은 뒤 정상 · IVSHMEM 무관) · 우리 SeaBIOS 포크로 띄운 QEMU XP 는 NTLDR 카운트다운이 느림 (원인 안 봄) ·
  AUTOEXEC.CFG «couldn't exec» (QEMU 기준선도 같음 — 우리 탓 아님).

---

## 6. 출처 (12-01 확인)

- virtio-win XP: [AUR virtio-win](https://aur.archlinux.org/packages/virtio-win) · [Proxmox 포럼 — XP SP3](https://forum.proxmox.com/threads/virtio-drivers-for-xp-sp3-x86.14510/) ·
  [virtio-win #808 «XP unsupported»](https://github.com/virtio-win/kvm-guest-drivers-windows/issues/808) · [arfshl/virtio-win-legacy](https://github.com/arfshl/virtio-win-legacy) ·
  [Proxmox — Windows VirtIO Drivers](https://pve.proxmox.com/wiki/Windows_VirtIO_Drivers) · [Oracle VirtIO — 중단 플랫폼](https://docs.oracle.com/en/operating-systems/oracle-linux/kvm-virtio/kvm-virtio-WhatsNew.html)
- virtio-gpu Windows: [virtio-win #841](https://github.com/virtio-win/kvm-guest-drivers-windows/issues/841) · [viogpu3d (osy)](https://github.com/osy/kvm-guest-drivers-windows/blob/neptune/viogpu/viogpu3d/BUILDING.md) ·
  [milesbuckton fork](https://github.com/milesbuckton/kvm-guest-drivers-windows) · [Yttrium](https://github.com/milesbuckton/yttrium-virtio-gpu) · [GSoC 2017](https://gist.github.com/Keenuts/199184f9a6d7a68d9a62cf0011147c0b)
- Bochs VBE: [QEMU standard-vga](https://qemu.googlesource.com/qemu/+/refs/heads/master/docs/specs/standard-vga.rst) · [OSDev BGA](https://wiki.osdev.org/Bochs_VBE_Extensions) ·
  [SeaVGABIOS bochsvga.c](https://qemu.googlesource.com/seabios/+/refs/heads/1.12-stable/vgasrc/bochsvga.c)
- 우리 드라이버 (§1.7): [QEMU/Bochs 비디오 드라이버 NT/2K/XP (2004)](https://lists.nongnu.org/archive/html/qemu-devel/2004-05/msg00218.html) ·
  [ReactOS framebuf](https://grok.dragonflybsd.org/xref/reactos/win32ss/drivers/displays/framebuf/screen.c?r=b09b5584) · [ReactOS VBE 미니포트](https://grok.dragonflybsd.org/xref/reactos/win32ss/drivers/miniport/vbe/vbemp.c?r=9d3c3a75) ·
  [framebuf_new 라이선스 논란](https://reactos.org/archives/public/ros-dev/2010-March/012960.html) · [vmdisp9x](https://github.com/jhrobotics/vmdisp9x) ·
  [qemu-3dfx](https://www.github.com/kjliew/qemu-3dfx) · [qemu-3dfx — 3D API pass-through](https://github.com/kjliew/qemu-3dfx/wiki/QEMU-3D-APIs-Pass-Through)
- QXL XP: [spice qxl #1](https://gitlab.freedesktop.org/spice/win32/qxl/issues/1) · [freedesktop 59677 (SP3)](https://bugs.freedesktop.org/show_bug.cgi?id=59677)
