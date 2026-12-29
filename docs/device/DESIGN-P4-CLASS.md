# P4 Class — 2000 년대 초 머신 (Pentium 4 · i845 · ICH2 · 2002)

> **이 클래스의 정본.**  §0 (지금 상태 · 결정 · 할 일) 이 맨 앞이다 — 일을 끝내면 그 커밋에서 할 일 줄을 **지우고** 아래 갈래 절의
> 서술을 지금 사실로 고친다.  날짜별 진행 기록은 두지 않는다 (git log 에 있다).
> 갈래 = **U** (USB) · **V** (Voodoo3) · **C** (CPU) · **P** (PCI·칩셋) · **A** (APIC) · **E** (USB 2.0 카드) · **S** (온보드 소리) · **M** (클래스·XP).
> 단계 이름 (U2 · P0 …) 은 커밋 메시지 · 코드 주석에서 그대로 쓴다.  (확인 전) = 코드·문서로 못 박은 것.

관련: [DESIGN-MACHINE.md](DESIGN-MACHINE.md) (머신 = 원자 · 제품/계측 D4-b) · [DESIGN-486-CLASS.md](DESIGN-486-CLASS.md) (클래스 추가의 앞선 예) ·
[DESIGN-HYBRID.md](../cpu/DESIGN-HYBRID.md) · [DESIGN-HV-EXITS.md](../cpu/DESIGN-HV-EXITS.md) · [DESIGN-SMM.md](../cpu/DESIGN-SMM.md) ·
[DESIGN-POWER-MANAGEMENT.md](DESIGN-POWER-MANAGEMENT.md) · [DESIGN-DEVICE-OPTIONS.md](DESIGN-DEVICE-OPTIONS.md) ·
[DESIGN-SETUP-LAYOUT.md](../host/DESIGN-SETUP-LAYOUT.md) (호스트 USB 항목 · 머신별) · [DESIGN-PARAVIRT-DEVICES.md](DESIGN-PARAVIRT-DEVICES.md) (이 클래스의 반가상 옵션) ·
`tools/devspec.py` CLASSES.

---

## 0. 지금 상태 · 결정 · 할 일

### 0.0 지금 상태 (2026-12-08)

| 갈래 | 상태 |
|---|---|
| M 클래스 | **켜짐** — devspec CLASSES «Pentium 4 Class» (보드 `i845` · `pentium4` · 512 MB · 80 GB · Voodoo3 2000 PCI · 온보드 CT5880 · NE2000).  Execution Engine (auto) = HYBRID (하이퍼바이저 없으면 JIT).  XP Pro SP3 한국어 설치본 마스터 있음 |
| U USB 1.1 | UHCI · USB 코어 · HID 키보드/마우스 · 대용량 저장소 · 스냅샷 · Setup «USB Configuration» — 90s (PIIX3 2 포트) · i845 (ICH2 UHCI 둘 · 4 포트) |
| V Voodoo3 | 2D · 3D · 오버레이 · CMDFIFO · 스냅샷 · AGP 캡 · 우리 공개 VBIOS (기본) — Win98 · XP 드라이버 바탕화면 · Glide · D3D |
| C CPU | Northwood B0 2.4 GHz CPUID · P4 MSR 표 · SSE/SSE2 게이트 · XMM 상주 · SYSENTER · JIT PAE 걷기.  타이밍은 P6 모델 대역 (근거 축 없음) |
| P 칩셋 | PCI 브리지 · 82845 MCH + AGP 브리지 · ICH2 (LPC · IDE · SMBus · ACPI/PM · UHCI) · 보드 배선 (허브 버스 = GA-8IRX 실물) · `$PIR` · DSDT · POST 표 Award 6.00PG 꼴.  **P5 (실 ROM 계측 보드) 없음** |
| A APIC | GSI 층 · IOAPIC · LAPIC · intc · MADT/`_PRT` · 하이브리드 계측 넷 · kvmvapic (§vapic) · 스냅샷.  **NMI 길 없음** |
| E USB 2.0 | VIA VT6212 카드 (EHCI + 보조 UHCI 둘) · 고속 MSC · 고속 등시 (iTD · §usb-iso) · 스냅샷 · Setup — XP SP3 기본 드라이버.  siTD 없음 (게스트의 고속 허브가 없다) |
| S 소리 | CT5880 + STAC9708T — 재생 · 녹음 · UART · 스냅샷 · Setup «Onboard Audio» (XP `es1371mp`).  DOS legacy 트랩 없음 |

### 0.1 결정 (사용자)

| 날짜 | 결정 |
|---|---|
| 11-27 | 셋째 클래스 = 2002 BIOS 머신 (1992 · 1997 짝).  동기 = XP 처럼 virtio 를 모르는 OS · **하이브리드가 강점을 내는 장면** |
| 11-27 | 플랫폼 = **Pentium 4 (SSE2) + i845 + ICH2**.  기각: Athlon XP + KT266A/KT333 (3DNow! 를 호스트가 못 돌려 HV 축이 같은 CPU 를 못 냄) · Tualatin PIII + VIA 133A/686B (SSE2 없음 · 2001) |
| 11-27 | 큰 작업 = 칩셋+CPU · Voodoo3 (Nvidia 전 소스 공개 마지막 카드) · 게스트 USB (UHCI) · **LAPIC + IOAPIC** (실 i845 는 IOAPIC · XP 는 «ACPI Uniprocessor PC» HAL) |
| 11-27 | **USB 는 두 층**: Machine 탭 «Onboard USB» (컨트롤러를 달지) — 달려 있을 때만 Devices 탭 «USB Configuration» 에서 호스트 장치를 잇는다.  기존 ini (키 없음) = 끔 · New Machine = 켬 |
| 11-27 | Q4 — 호스트 키보드·마우스 기본: «그 시대에 USB 가 대세였으면 USB, 아직 PS/2 가 대세였으면 USB 는 경로만» (판단 위임) → **2002 클래스 = PS/2 에 연결 · USB 포트는 비움 (Onboard USB 는 켬)**.  근거 (내 판단 · 출처 대조 전): 2002 i845 보드·OEM PC 는 PS/2 단자 기본 · Award 계측 보드에서 USB 키보드로 DOS 를 쓰려면 SMI 레거시 에뮬이 필요 (2 차) |
| 11-27 | U7 §in-sink — «PS/2 가 포트마다 호스트 장치를 고르듯 USB 도 포트마다 고르고 중복만 배제» |
| 11-28 | Q6 — CPU = **2.40 GHz / 400 FSB Northwood B0 (SL65R · 0F24h · 24×100)**.  i845 (DDR · 1A30) 데이터시트 298604-001 은 400 MHz 버스만 (533 은 845E · ICH4).  같은 B0 의 1.80/2.00/2.20 도 클럭 표에 |
| 11-28 | Q7 — PII/PPro 의 FXSR·SSE 는 **실기대로 막는다** (`CPUF_P6` = MMX 까지 · 이후 JIT #UD).  PPro 의 MMX (실기엔 없음) 는 안 물었으므로 그대로 |
| 11-28 | 순서 P1 → P2 → P4 → V7 · C2 → 측정 → XMM 상주 (드물고 큰 C 길 = 저장/복구 · 잦고 작은 C 스텁 = XMM 안 쓰는 코드) |
| 11-29 | BULK_COPY_RAW (REP MOVS — libc 복사가 XMM 을 씀) 는 «큰 덩어리 C 길 = 저장/복구» 그대로 |
| 11-29 | §x87-always — «계약이 확실하면 검사도 없앤다» · §pse-split «4 MB 를 4 KB 조각으로» |
| 11-30 | Q1 — XP APIC HAL 의 TPR 비용: **(a) kvmvapic 을 한다** ((f) split irqchip 은 하드웨어 가속 없는 PC 에선 이득이 불확실 → (a) 가 늘 폴백).  (f) 는 나중 · 가속 있는 PC 에서 잰 뒤 |
| 11-30 | **USB 2.0 (EHCI) = PCI 확장 카드** (ICH2 엔 EHCI 없음 · 인텔 첫 EHCI = ICH4) — 보드는 845 + ICH2 그대로.  기각: 남쪽을 ICH4 로 · 안 넣음.  E · S 는 XP 단계와 같이 |
| 11-30 | 온보드 소리 = **계측 보드 GA-8IRX 의 실제 부품 Creative CT5880 (PCI) + SigmaTel STAC9708T** (Q11).  온보드 소리는 보드에 달린 것 — 칩셋과 따로 고르는 선택지는 머신 추상화를 하지 않는 한 없다.  ICH2 AC'97 (1F.5) 은 숨긴 그대로 (Q5 · MC'97 1F.6 도 범위 밖) |
| 11-30 | Q9 — 2002 머신 기본 소리 = 온보드 CT5880 · Sound Card 1 기본 (none) · SB 카드 슬롯은 그대로 고를 수 있음 |
| 11-30 | i845 허브 버스 = GA-8IRX **실물 배선** (§ga8irx-wire) |
| 11-30 | 스냅샷은 디스크를 안 싣는다 |
| 12-02 | C4 — PAE 를 JIT 안에서도 걷는다 («빈칸은 메우는 게 맞다») |
| 12-05 | **M0 기본값**: RAM 512 MB · 디스크 80 GB · 비디오 Voodoo3 2000 PCI (Q2 — AGP 판은 기본 아님) · 소리 = 온보드 CT5880 · NIC NE2000 |
| 12-05 | **New Machine «Paravirtual Devices» 페이지** (§nm-pv) — 클래스 바로 뒤 · PCI 클래스 (P4 · PII) 만.  Yes = Board & BIOS ▶ VirtIO 켬 + 반가상 기본 (비디오 std · 3D 애드온 glide_pt · P4 는 NIC virtio_net — Win98 엔 드라이버가 없어 PII 는 NE2000) · C: 는 IDE 그대로.  No = 반가상 카드를 마법사 목록에 안 냄.  Setup 구조는 그대로 |
| 12-05 | **디스크 크기 = 클래스별 목록 + «Other size...» 입력** (§disk-sizes) — devspec CLASSES `disk_sizes` · New Machine 과 Setup ▶ New Disk Image 가 같은 표 · 입력은 MB/GB 필수 (16 MB ~ 2 TB).  486 40 MB~2 GB · PII 512 MB~32 GB · P4 4~120 GB.  FAT 주석은 FAT 클래스만 |
| 12-05 | 클래스 목록 = 연대순 486 · PII · P4 · 기본 클래스는 이름으로 (`DEFAULT_CLASS = "pentium2"`) |
| 12-05 | V8 — Voodoo3 공개 VBIOS 를 만든다 (실 ROM 은 배포 못 하니 기본값이 못 된다) |
| 12-06 | P4 (i845) Execution Engine (auto) = Hybrid |

### 0.2 열린 결정

| # | 질문 | 지금 |
|---|---|---|
| Q1 (f) | split irqchip (`KVM_CAP_SPLIT_IRQCHIP` — LAPIC 만 커널) 을 (a) 위에 더하나 | **닫힘 12-10 — 한다** (사용자 · 대조 벤치 H1 · DESIGN-LINUX-KVM-PIVOT §2.3).  예전 메모: 가속 (AVIC/APICv) 있는 PC 에서 잰 뒤.  이 dev PC (Ryzen 3 2200G) 는 `kvm_amd avic = N`.  대가 = 엔진 전환마다 `KVM_GET/SET_LAPIC` · 스냅샷 · WHPX 같은 처리.  ★HV 포트 읽기 비용 (Linux PIT 보정 실패 · §10) 도 이때 같이 본다 (사용자 11-30) |
| Q3 | 계측 보드 ROM | **후보 GA-8IRX (rev 2.x)** «P4 Titan DDR» (845D + ICH2 · Award) · BIOS F9 (2002-05-31) `8irx.f9` 512 KB — 출처 infania moboarchive `Gigabyte/New Backup/Bios/SOCKET_478/845/ga-8irx/8irx_f9.zip` · 로컬 `~/다운로드/ga-8irx/8irx_f9/8irx.f9`.  ★GA-8IDX · GA-8IDML 은 845 SDR (아님) · DualBIOS 보드 (두 번째 칩 기대 여부 확인 전) |
| V8 ① | Voodoo3 공개 VBIOS 를 32 KB 로 줄이나 | 지금 40–41 KB → ROM BAR 64 KB 디코드 · UMB 8 KB 적음 (§4 V8).  줄이려면 기능을 덜어야 함 |

### 0.3 할 일

1. **P5 계측 보드** (Q3 · 실 ROM `8irx.f9`): 머신 속성 (nvram_seed · rom_flash · Award 6.00PG 관례) · 실 ROM POST 코드열 · 칩셋 레지스터 접근 로그를
   데이터시트와 대조 (86Box 축 없음) · §sysconfig-600pg 의 추정 칸 확인.
2. **NMI 길** (⏸ 미룸 · 11-29 내 판단 — 이 머신들에 NMI 를 내는 장치가 없다): 설계 = LAPIC pend_nmi → HV `KVM_NMI` · JIT 은 벡터 2 를 자기 안에서 전달하고
   «NMI 막힘 (IRET 까지)» 비트를 jit_cpu 에 · 엔진 넘김에서 `KVM_GET/SET_VCPU_EVENTS` 의 `nmi.masked/pending` 과 맞바꿈 · 스냅샷.  까닭: KVM 은 자기
   `nmi.masked` 를 들고, JIT 이 처리기의 IRET 을 실행하면 KVM 은 모른 채 막힌 채로 남는다.  시험 = lapic.c 의 self NMI IPI (ICR 모드 100b) · 처리기 안의
   두 번째 NMI 가 IRET 뒤로 미뤄지는지.  CT5880 의 DOS legacy (SERR# = NMI) 도 이 길이 있어야 한다.
3. **S5 사용자 귀 확인** (CT5880 재생·녹음) · Win98 SE 위 CT5880 (i845 Win98 설치본 없음 — 깔 때 같이).
4. **U 2 차**: Host USB 의 «변환 · USB 그대로 · 안 줌» 세 갈래 정리 (지금 «USB 그대로» = USB Configuration 의 포트 선택 · Host USB 의 «as PS/2» 는 그대로) ·
   호스트 USB 장치 통째 패스스루 (usbfs · Linux API 선 위) · 허브 · Award 계측 보드의 SMI 레거시 (ICH2 USB_LEGKEY §11.1.15).
5. **E 남은 것**: siTD · 1 ms 보다 촘촘한 고속 인터럽트 끝점 · Win98 드라이버 (VIA 판 유무) · Q10 리비전 (VT6202 실물 EHCI rev 51h vs 우리 VT6212 값).
6. **C 남은 VM 잎**: MOVNTI (0F C3) · MASKMOVQ/MASKMOVDQU (암묵 DS:EDI 저장 · 드묾) — 측정에 보이면.

---

## 1. 전체 그림

| 갈래 | 내용 | 86Box 오라클 | 독립 축 |
|---|---|---|---|
| U | UHCI 프레임 처리 · USB 코어 · HID · MSC | 없음 (`usb.c` 레지스터뿐) | QEMU `hcd-uhci` (MIT) · Bochs `uhci_core` (LGPL) · 스펙 |
| V | Banshee/Voodoo3 2D+3D 주 비디오 | 있음 (포팅 원본 → 독립 증거 아님) | Bochs `banshee.cc` (MAME/DOSBox 계보) · 3dfx 스펙 |
| C | P4 CPUID · MSR · JIT SSE2 · SYSENTER · PAE | 없음 (SSE 없음) | HV(호스트) 대조 · Bochs `p4_willamette` |
| P | PCI 브리지 · i845 MCH · ICH2 · SeaBIOS · ACPI 표 | 없음 | Intel 데이터시트 · 실 ROM · SeaBIOS Q35 코드 |
| A | GSI 층 · IOAPIC · LAPIC · 배달 · 하이브리드 계측 | 없음 | QEMU `apic.c`/`ioapic.c` · Bochs `apic.cc`/`ioapic.cc` · SDM · 82093AA |
| E | USB 2.0 PCI 카드 (VT6212 · EHCI + 보조 UHCI) · 고속 MSC | 없음 | QEMU `hcd-ehci` · EHCI 1.0 스펙 — ★Bochs `usb_ehci.cc` 는 «partly ported from Qemu» = 같은 계보 |
| S | 온보드 CT5880 (보드 장치) + STAC9708T 코덱 | 있음 — `snd_audiopci.c` `AUDIOPCI_CT5880` (포팅이면 독립 증거 아님) | ES1371/ES1373 데이터시트 · Linux `ens1370.c` · STAC9708 데이터시트 · AC'97 2.2 |
| M | 클래스 활성화 · XP 설치 · 하이브리드 측정 | — | — |

---

## 2. 데이터시트 · 참고 (로컬)

`docs/ref/datasheets/` (pdf + `pdftotext -layout` txt · 목록 README.md).  txt 의 줄 번호로 인용한다.

| 문서 | 파일 (확장자 뺌) | 쓰는 곳 |
|---|---|---|
| 82845 MCH (SDR) 290725-002 · DDR 298604-001 · 845E 290742-001 | `Intel-82845-MCH-*` | P1 — Device 0 §3.5 (요약 p43) · PAM §3.5.21 p59 · SMRAM 9Dh §3.5.23 p63 · ESMRAMC 9Eh §3.5.24 |
| 82801BA ICH2 290687-002 (498 쪽) | `Intel-82801BA-ICH2-290687-002` | P2·P3 — LPC D31:F0 §9.1 (PMBASE 40h §9.1.10 · ACPI_CNTL 44h · PIRQ[A-D] 60h §9.1.16 · [E-H] 68h §9.1.18 · GEN_CNTL D0h §9.1.22) · PM §9.8 · USB D31:F2/F4 §11 · IOAPIC (txt 16665–16760) |
| 82093AA IOAPIC 290566 + spec update 290710 | `Intel-82093AA-IOAPIC-*` | A1 |
| UHCI Design Guide r1.1 | `Intel-UHCI-Design-Guide-r1.1-1996-03` | U0–U2 |
| USB 1.1 · HID 1.11 · MSC BOT 1.0 | `USB-1.1-Spec-1998-09` · `USB-HID-1.11` · `USB-MSC-BulkOnly-1.0` | U3–U5 |
| Banshee 2D databook · Banshee spec r1.1 · Voodoo3 spec r1.0 («Avenger») · V3 data book · V3 programming guide | `3dfx-*` («Confidential» 워터마크가 txt 에 섞임 — grep 잡음) | V |
| P4 512KB 130nm (Northwood) datasheet 298643 · P4 spec update 249199-071 | `Intel-Pentium4-*` | C0 |
| EHCI Rev 1.0 · USB 2.0 · VIA VT6212 r1.06 (★VT6202 데이터시트는 못 찾음 — 후속 칩) | `Intel-EHCI-Spec-r1.0-2002-03` · `USB-2.0-Spec-2000-04` · `VIA-VT6212-USB2-PCI-Datasheet-r1.06-2005-12` | E |
| AC'97 Rev 2.2 · SigmaTel STAC9708/11 (예비 1998-10) · GA-8IRX 매뉴얼 Rev 2.0 | `Intel-AC97-Spec-r2.2-2000-09` · `SigmaTel-STAC9708-11-*` · `Gigabyte-GA-8IRX-Manual-*` | S · Q11 |
| (없음) ICH2 spec update · VT6202 · Creative CT5880 데이터시트 | — | — |

소스: QEMU `docs/ref/qemu-master/` · Bochs `tools/bochs/` (`tools/brun.sh` 에 `BOCHS_CPU=p4_willamette`) ·
86Box `tools/86box/src/` · SeaBIOS `third_party/seabios/` · ROM `tools/86box/roms/` = `~/다운로드/roms-master/`.

---

## 3. U — 게스트 USB (UHCI)

### 3.2 오라클 · 포팅 원본

| 몫 | 원본 | 까닭 |
|---|---|---|
| UHCI 프레임 처리기 | **QEMU `hw/usb/hcd-uhci.c`** (MIT) | 더 정밀 (QH 루프 감지 · 오류 처리) |
| USB 코어 | QEMU `core.c` · `desc.c` | EP0 상태기 · 표준 요청 |
| HID | QEMU `dev-hid.c` + `hw/input/hid.c` (`hid_usage_keys` 가 Set 1 \| E0 로 색인 → `kbd_dev` 에 바로 맞음) | ★부트 프로토콜은 Bochs `usb_hid.cc` 처럼 (QEMU 는 SET_PROTOCOL 을 저장만) |
| MSC | **우리가 짰다** (Bochs scsi_device 는 CD·시크 타이머에 묶임 · QEMU 는 SCSI 버스+블록 층) | |

### 3.3 구현

- **U0 레지스터** (§uhci-reset · §uhci-frnum · §uhci-port-en · §uhci-legsup · §usb-ctl): HCRESET (곧바로 끝나 늘 0) · GRESET (0→1 에서 리셋) · 리셋 상태
  HCHalted 1 · FRNUM 쓰기는 정지 중에만 · **FRNUM 이 G 시계로 1 ms 마다 감** (게으르게) · 장치 없는 포트의 EN 막음 · LEGSUP 쓰기 마스크 0x20BF + W1C 0x8F00.
  - **Onboard USB** = Setup Machine ▶ Integrated Peripherals · ini `[ports] usb_controller` · fw_cfg `opt/osa/usb` · SeaBIOS `osa_usb_enable()` 이 버스를 훑기 전에
    PIIX3 CR6A bit4 / ICH2 FUNC_DIS.  USB BAR 상위 16 비트가 0 이라 SeaBIOS 가 크기를 ~4 GB 로 재던 것 → 머신 속성 `ide_bmiba_decodes_16bit` (제품 1 · 실 Award 0).
- **U1 인스턴스** (§irq-func): `src/guest/usb/uhci.{c,h}` = 컨트롤러 (`uhci_t`) · `pci/piix3_usb.c` = PCI 함수 껍데기.  BAR 처리기에 ctx 를 더하지 않고 포트가
  어느 인스턴스의 BAR4 창에 드는지로 찾는다.  `pci_irq` 어서트 장부 = (dev, func) 키.
- **U2 프레임 처리기** (§uhci-sched): QEMU 꼴 — 프레임 리스트 → QH/TD · QH 루프 감지 (128) · 프레임당 1280 B · 깊이 우선 · NAK/STALL/BABBLE/TIMEOUT · SPD ·
  IOC · HCPERR · IRQ = QEMU uhci_update_irq 조건 + PIIX LEGSUP.13 문.  **비동기 큐 없음** — 장치는 토큰에 그 자리에서 답한다 (`usb.h`) · 호스트 패스스루 때 붙인다.
  프레임 타이머 = `timer_register_bsp` 1 ms · RS 따라 걸고 품 · 밀린 프레임을 걷는다 (한 틱 16 · 128 넘게 밀리면 건너뜀) · **포트에 장치가 없으면 lazy**.
- **U3 + U4 코어 · HID** (§usb-hid): `usb_core.{c,h}` = EP0 상태기 + USB 1.1 §9.4 표준 요청 · `usb_hid.{c,h}` = 부트 인터페이스 키보드 (kbd_dev Set 1 → QEMU
  hid.c 상태기) · 마우스 (부트면 3 바이트) · SET_IDLE (기본 500 ms) 은 G 시계 마감 · LED 저장.  VID:PID = QEMU 0627:0001 · ★시리얼은 종류·포트마다 다르게
  (하나로 두면 Win98 이 둘째 장치를 같은 장치로 보고 열거 안 함).
  - ★SeaBIOS `reset_uhci` 가 LEGSUP 에 0x8F00 을 써 bit 13 (USBPIRQDEN) 을 끄던 것 → RWC | 0x2000 (Win98 uhcd 는 LEGSUP 을 안 건드려 IRQ 0 이었다).
  - 진단 `DBG_CLASSES=usb` (SETUP 요청 · TD 오류 · IRQ 엣지 · USBCMD/PORTSC 쓰기 · HID 보고).
  - §hid-release: 호스트 UI 에서 돌아올 때 USB 키보드는 큐 비우고 «안 눌림» 보고 · 마우스는 눌린 버튼 뗌 (`input_router_set_guest_release_held` — 콘솔을 연
    Ctrl+Alt 의 break 가 UI 로 가서 장치가 Ctrl+Alt 를 쥔 채 남던 것).
- **U5 대용량 저장소** (§usb-msc): `usb_msc.{c,h}` — BOT (CBW/CSW · Reset · Get Max LUN · 잘못된 CBW 면 두 파이프 STALL) + SCSI 디스크 최소 집합 (TEST UNIT READY ·
  REQUEST SENSE · INQUIRY (+VPD 00/80) · MODE SENSE 6/10 · READ FORMAT CAPACITIES · READ CAPACITY 10/16 · READ/WRITE 6/10/12/16 · VERIFY · SYNC CACHE ·
  PREVENT/ALLOW · START/STOP · REPORT LUNS).  0627:0002 · 포트별 시리얼 · 이동식.
  디스크 = **토폴로지 HDD 슬롯, 위치가 USB 포트** (`TOPO_POS_USB_PORTn` · TOPOLOGY.INI `ide = usb_portN`) — 이미지 풀 · 잠금 · 패스스루를 IDE 와 똑같이 탄다 ·
  CMOS 드라이브 형식 없음 · 부트 경로 = 칩셋의 USB 함수 경로 + `storage@N/*@0/*@0,0`.  I/O 는 동기 (64 섹터 = 32 KB 덩어리).
- **U6 스냅샷** (§usb-snap): 장치가 모두 동기라 «정착» 할 일이 없다 — 대신 **전송 사이** 의 상태를 통째로.  UHCI 40 B (+ 프레임 안 위상 ns — 로드가 프레임
  경계를 맞춤) · 코어 EP0 상태기 + data_buf · HID (`USBK`/`USBM` …) 이벤트 큐 · idle 남은 µs · E0/E1 접두 상태 · MSC (`UMS1`…) 전송 상태기 + 32 KB 버퍼.
  옛 크기 payload 는 모듈마다 크기로 갈라 받는다 (버전 1 그대로).
- **U7 Setup** (§usb-cfg · §in-sink · §usb-two): Devices ▶ **USB Configuration** (USB 포트가 있을 때만 · `DV_USB_CFG_MENU`) — **두 층** (2026-12-27 사용자:
  «포트의 대상이 패스스루일 수도 에뮬레이션일 수도 있는데 한 목록에 보이는 것이 혼란의 근원» — IDE 슬롯과 같은 모양):

  | 포트 (게스트에 무엇이 꽂히나) | `Source` (어디서 오나) | 처음 고르면 |
  |---|---|---|
  | (none) | 행 없음 | |
  | Keyboard · Mouse (가상 장치) | (auto) · 이 컴퓨터의 키보드 / 마우스 | (auto) — 다른 포트가 이미 (auto) 면 아직 아무도 안 고른 첫 장치 |
  | Storage (가상 장치) | IDE 하드 디스크와 같은 코드 · 디스크 없이 끝나면 이전 값으로 | 고르는 창 |
  | Host USB Device (이 컴퓨터의 실물) | (auto) (U8a) · 이 컴퓨터의 USB 장치 (U9) — **키보드 · 마우스는 없다** | (auto) |

  기본값 = 모든 포트 Host USB Device / (auto) (2026-12-27 사용자).  ini `[ports] usb_portN = none|keyboard|mouse|storage|device` · `usb_portN_device` (없으면 (auto)) ·
  `usb_portN_target`.  옛 `storage_auto` = `device` 로 읽는다 · 파일에 행이 없는 포트 = none (그때는 none 을 안 적었다) · 옛 `usb_keyboard_usb / usb_mouse_usb = off` 면
  그 역할의 포트는 none (스위치 Keyboard / Mouse as USB 는 없앰).
  - 포트의 Keyboard (Mouse) / (auto) 는 PS/2 의 (auto) 를 가져간다 — 그때 토스트로 말하고 PS/2 행에 `(USB Port 1)` 로 보인다.  «USB Keyboard (Mouse) as PS/2» 를 No 로
    바꿔 게스트에 키보드 (마우스) 가 없어지면 (이 컴퓨터에 USB 것뿐 · 받는 포트 없음) 빈 포트를 Keyboard / (auto) 로 바꿀지 묻는다 (`usb_role_ask`).
  - 목록은 꽂힌 물건마다 한 줄 (`host/input_enum.c` — evdev phys 로 묶음): 마우스 = X · Y 와 왼쪽 버튼이 있는 것만 · 마우스 뒤에 딸린 키보드 (매크로 키) 는 마우스에만 ·
    키보드가 먼저인 수신기 · KVM 은 양쪽.  이름으로 고르면 같은 VID:PID 의 노드 전부가 따라간다 (`same_input`).
  - 경로 규칙 `setup_input_sink` (setup_cfg.c): 이름으로 고른 곳이 먼저 (USB 포트 → PS/2) · 나머지는 그 역할의 첫 (auto) USB 포트 · 없으면 PS/2 가 (auto)
    일 때 PS/2 · 아니면 호스트 UI 만.  **중복 배제** — PS/2 · 다른 포트가 고른 장치 · 한 역할의 (auto) 는 한 곳만.
  - 구현: `driver/input_sink.h` (PS2 · USB1–4 · HOST) · kbd_dev / mouse_dev 가 행선지별 큐 · evdev 가 장치마다 행선지 · USB HID 는 포트마다 인스턴스.
  - 포트 수 = 보드 속성 `setup_usb_ports` (ISA 0 · PIIX3 2 · ICH2 4 · + USB 2.0 카드 포트 5-8 — §7A).
- **U8 라이브** (§usb-live · 2026-12-26 사용자: «USB 는 원래 라이브로 넣고 빼는 물건») — 포트에 꽂는 것은 게스트가 도는 중에 꽂히고 빠진다.
  - `guest/usb/usb_ports.c` 한 규칙: 설정이 원하는 것과 꽂힌 것을 견줘 다르면 빼고 (1 초 빈 포트) 꽂는다.  vCPU 위 0.1 초 타이머 · 바뀌었다는 신호
    (`usb_ports_kick`) 가 있을 때만 일한다.  **디스크가 없는 저장소 포트 = 빈 포트** (예전: 매체 없는 드라이브).
  - Setup: 포트 · Source 가 라이브 항목 — Setup 을 나가면 (게스트가 다시 돌면) 적용.  PS/2 행과 컨트롤러는 재부팅 항목 그대로.
  - **패스스루 디스크는 실물을 따라간다**: `host/disk_hotplug.c` 가 uevent 를 듣고 `/sys/block` 을 다시 읽어 (이름 · diskseq · 크기) 견줌 → 뽑으면 게스트
    포트에서 빠지고 다시 꽂으면 돌아온다.  식별 = GPT GUID · MBR 서명 · 볼륨 시리얼 (파티션 표 없는 막대도 — FAT · exFAT · NTFS).  우리 부팅 디스크는 계속 숨김.
  - 게스트가 쓴 것은 마지막 쓰기 0.1 초 뒤 (길게 쓰면 1 초마다) 막대로 밀어낸다 · SYNC CACHE / START STOP 은 다 쓴 뒤 답한다 — 안 그러면 마운트를 푼 직후
    뽑을 때 호스트 페이지 캐시에 남은 것이 사라진다 (실제로 겪음).
  - 스냅샷: 모듈 `UPRT` 가 포트마다 «무엇이었나» (종류 · 크기 · 정체 · 이미지의 쓰기 이력) 를 담고, 로드 뒤 지금 꽂힌 것과 다르면 뺐다 다시 꽂는다.  토폴로지 해시는
    USB 디스크를 세지 않는다 (옛 해시도 받음).
  - 한계: 박스 러너는 리눅스에서 뽑힘만 따라간다 (다시 여는 데 root 가 필요 — 머신을 다시 시작해야 돌아옴) · 윈도우 박스 러너의 물리 디스크는 따라가지 않는다.
  - 확인 (어플라이언스를 QEMU 로 · 가상 막대를 QMP 로 꽂고 뺌): TinyCore (UHCI) · XP SP3 (USB 2.0 카드 · EHCI) — 꽂기 · 8 MB 복사 대조 · 뽑기 · 다시 꽂기 · 복사 중 뽑기 ·
    키보드/마우스 포트 전환 · 스냅샷 왕복.  실물 막대는 아직.
- **U8a Host USB Device / (auto)** (§usb-auto · 2026-12-26 사용자: «게스트를 쓰다가 USB 를 꽂거나 빼면 설정 없이 바로 반응» · 12-27: 저장장치만이 아니라 모든 USB 장치) —
  이름으로 고르지 않고 «이 컴퓨터에 꽂히는 것» 을 받는다.  `guest/usb/usb_auto.c` · 호스트의 어느 포트인지는 안 따진다.
  - **키보드 · 마우스는 안 받는다** (2026-12-27 사용자 — 부트 키보드 / 마우스 인터페이스가 하나라도 있으면 · `usbdev_info_t.input`): 그것은 PS/2 나 Keyboard · Mouse 포트의 것.
    메뉴 · USB Device Defaults · Source 의 실물 목록에도 없다 (전에 이름으로 정해 둔 것은 그대로).
  - 저장장치는 아래 표 · 가상 저장장치가 이어 준다.  **그 밖의 장치는 처음엔 늘 Hidden**, 메뉴나 Defaults 에서 한 번 주면 Shown 으로 기억 · 통째 패스스루 (U9 와 같은 길).
    실행 중 처음 꽂으면 «남아 있다» 고 토스트.  저장장치가 딸린 복합 장치는 디스크 쪽만 목록에 있다.
  - ★**§usb-place — 표준 자리가 먼저, USB 는 그다음** (2026-12-27 사용자 «추천대로»): USB 는 요즘 PC 와 이어지는 방식일 뿐이고 게스트에 필요한 것은 기능이다.
    게스트에 그 기능의 표준 자리가 있으면 그 자리로, 없으면 USB 로 넘긴다 (키보드 → PS/2 · 프린터 → LPT 와 같은 규칙).  이름으로 정한 것은 늘 맨 앞.

    | 장치 | 자리 | USB 로 가는 때 |
    |---|---|---|
    | CD/DVD 드라이브 | 빈 IDE CD (§cd-live · [DESIGN-DEVICE-OPTIONS.md](DESIGN-DEVICE-OPTIONS.md) §1.4) | 머신에 CD 드라이브가 없을 때 · 이름으로 골랐을 때 |
    | 직렬 변환기 | COM (auto) — 기본 COM1 = (auto) · COM2 = 비움.  **변환기 칩으로 확인된 것만** (휴대폰 · 개발 보드의 ttyACM 은 Hidden 으로 시작) · §com-auto ([DESIGN-SERIAL-LPT.md](DESIGN-SERIAL-LPT.md) §9.1) | 이름으로 골랐을 때 |
    | 허브 | 게스트에 안 보인다 — 달린 장치를 하나씩 (지금 동작 · `usbdev_list` 가 허브를 건너뜀) | 없음.  포트가 모자라면 실물과 무관한 가상 허브 (구현 전) |

    CD 자리에 이미지가 들어 있으면 이미지가 이기고, 실물은 USB 로 새지 않고 기다린다 (꺼내면 들어간다) — 같은 드라이브가 때에 따라 다른 자리에 나타나지 않게.
    켤 때 이미 꽂혀 있던 CD 드라이브도 넘긴다 (USB 디스크와 다름: 내장 드라이브는 늘 꽂혀 있고 지금은 읽기만 한다).
  - 우선순위: Setup 이 이름으로 정한 곳 > Shown / Hidden 으로 직접 정한 것 > 변환 (PS/2 · 플로피 · CD · 프린터) > (auto).  포트가 다 찼으면 밀어내지 않고 토스트.
  - 펌웨어를 받고 다른 제품으로 돌아오는 장치 (스캐너) 는 같은 자리 · 같은 제조사면 따라가고, 새 이름도 Shown 으로 기억한다.
  - 창 안 (`OSA_REMOTE` · 윈도우) 에서는 아무것도 안 한다 — 거기 꽂힌 것은 그 OS 의 것.

  ★**규칙 = 이 머신이 그 디스크를 처음 본 때** (2026-12-27 사용자 — 막대 · 외장 하드 구분 없음 · 12-26 의 «막대는 늘 게스트로» 를 바꿈):

  | 처음 본 때 | 기억 | 그 뒤 |
  |---|---|---|
  | 머신이 시작할 때 이미 꽂혀 있음 | Hidden · 한 번 알림 | 끊겼다 다시 붙어도 안 넘김 |
  | 실행 중 꽂음 | Shown | 넘김 — 다음에 켤 때 꽂혀 있어도 |
  | 사용자가 고름 (Setup · 메뉴) | 고른 대로 | 고른 대로 |

  이유: 접촉 불량 · 재접속이 «꽂음» 으로 보여 게스트가 가져가고 그 뒤 계속 가져갔다.  처음 본 것은 BIOS 가 도는 동안에도 적는다 (`usb_auto_meet`).
  - 기억은 머신 폴더 `USBDISKS.INI` (머신 내보내기에는 안 실림).  키 = 저장장치 아닌 것은 `dev:VID:PID[:시리얼]` · 저장장치는 VID:PID:시리얼:LUN:크기, 시리얼이 없으면 GPT GUID · MBR 서명 + 볼륨 시리얼.
    게스트 재부팅 (VMM re-exec) · 컴퓨터 재시작에도 그대로고, 비어 있으면 지난번 포트로 간다.
  - 외장 하드 실물 (2026-12-27 · 베어메탈 · BUFFALO HD-PEU2 320 GB · FreeDOS 머신): 시작 때 꽂혀 있음 = 이 PC 에 남음 · 메뉴로 넘기기 / 되찾기 ·
    게스트 재시작 뒤 같은 포트 · 실행 중 뽑기 / 꽂기 (토스트 둘 · 같은 포트) 통과.  게스트에서 파일 읽기는 안 함 (DOS 는 (auto) 디스크를 못 본다 · 자료 든 디스크).
    크기 경고는 USB 에 필요 없다 (DESIGN-GUEST-DISK §pass-warn).
  - MP3 플레이어 실물 통과 (2026-12-27 · 부팅 USB · XP SP3 · 사용자): Actions 칩 `10d6:1101` · 1 GB · 파티션 없이 통째 FAT16 — 켜진 채 꽂으니 이동식 디스크로 열리고, 안의 MP3 재생이 끊김 없음 (귀로 확인).
  - **§msc-async — 느린 저장장치가 게스트를 세우지 않는다** (2026-12-27 · 실물 삼성 옙 YP-T5 `04e8:501b` · USB 1.1 · 사용자: 목록을 읽을 때 소리와 마우스가 같이 끊긴다):
    가상 저장장치 (`usb_msc.c`) 가 실물을 vCPU 에서 동기로 읽어, 읽기 한 번 (32 KB) 만큼 게스트가 통째로 멈췄다.  이제 포트마다 스레드 하나가 읽고 쓰고, 그동안 장치는
    NAK 로 답한다 (느린 실물이 하는 대로).  읽기는 한 조각 앞서가고, 쓰기는 CSW 전에 디스크에 간다 (실패가 그 명령의 오류로 나간다).  C: 의 I/O 줄 (§disk-async) 과 따로다 —
    `host_disk_*_own` 은 디스크마다 잠근다.
    재현 = 어플라이언스 + QEMU `piix3-usb-uhci` 의 `usb-storage` 를 `throttle` 로 0.9 MB/s: 프레임 처리가 vCPU 를 쥔 시간 최대 119 ms · 1 초에 587 ms → 0.08 ms · 2.7 ms.
    읽는 중 뽑기 · 읽는 중 스냅샷 왕복 · 쓰기 대조 (전속 · 고속) 통과 · 고속 포트의 쓰기 속도 같음.  실물 통과 (옙 · 사용자: 끊김 없음).
  - **§usb-warm · §usb-list-async — 꽂는 순간에도 UI 스레드가 장치를 기다리지 않는다** (2026-12-27 · 같은 옙 · 사용자: 꽂으면 2 초쯤 컴퓨터 전체가 멈춘다):
    볼륨 목록에 넣으려고 UI 스레드가 libblkid 로 디스크 곳곳을 수십 번 읽었다.  이제 핫플러그 스레드가 디스크를 내보이기 전에 같은 것을 먼저 읽어 페이지 캐시에 둔다
    (`disk_hotplug.c warm`) — 게스트의 첫 읽기와 겹치지도 않는다.  USB 장치 목록 (sysfs 는 자리 잡는 중인 장치의 잠금을 기다린다) 은 제 스레드가 읽는다 (`usb_auto.c list_thread`).
    가짜 USB 1.1 막대: UI 스레드가 멈춘 시간 1.25 초 (120 IOPS) · 3.1 초 (25 IOPS) → 0.03 초.  살펴보는 중 뽑기 통과.  실물 통과 (옙 · 앞면 포트 · 사용자: 멈춤 없음 · XP 자동 실행도 뜬다 — 전에는
    이 조합에서만 안 떴다; 우리 읽기가 XP 의 첫 읽기와 겹친 탓으로 보이나 따로 가려 보지는 않음).
    꽂힌 채 XP 가 켜지면 그 디스크의 우클릭 메뉴에 «자동 실행» 이 없고 다시 꽂으면 있다 = **XP 의 동작 · 고칠 것 없음**.
    대조: 순수 QEMU (pc · piix3 UHCI · usb-storage) 의 XP SP3 도 같다 — 꽂은 채 재부팅 9 번 중 처음 3 번만 있고 뒤 6 번은 내리 없음;
    우리는 재부팅 10 번 모두 없음 (고정 포트 USB 1.1 · 2.0) — 디스크를 처음 본 부팅에만 있다.  (auto) 포트의 꽂는 시점과는 무관.
  - 안 넘기는 것: 우리 부팅 디스크 · 이 컴퓨터가 쓰는 중인 디스크 (마운트 · holder · swap · **우리 파일이 열려 있음** = 드라이브에 넣은 이미지 등,
    `host_disk_files_open`) · Setup 이 이름으로 정한 디스크 · 플로피/CD 로 자동 마운트된 USB.  쓰는 중이라 남긴 것은 다시 꽂거나 메뉴로 넘길 때까지 남는다 —
    CD 를 꺼냈다고 막대가 게스트로 넘어가면 다음 이미지를 고를 수 없다.
  - Setup · 파일 선택 창이 열려 있을 때 꽂은 것은 게스트가 다시 돌 때 위 규칙으로 정한다.
  - **USB Device Defaults** (§usb-list · `ui/ui_usbdisks.c` · Setup ▶ Main ▶ Host USB 에서 여는 전체 화면 앱 · 2026-12-27 사용자: 접촉 불량으로 끊겼다
    붙으면 게스트가 가져가고 그 뒤 계속 가져간다 — 풀고 관리할 수단) — 이 머신이 기본값을 기억하는 USB 장치 **전부** (꽂혀 있든 아니든 · 개수 제한 없음 ·
    스크롤): 이름 · 크기 · Default `Shown` (꽂히면 넘김) / `Hidden` (안 넘김) · Now (게스트의 어느 포트 / 이 컴퓨터 / 안 꽂힘).  Enter = Shown ↔ Hidden · Del = 목록에서 뺌.
    직접 Hidden 을 고르면 플로피 / CD 자동 변환도 안 한다 (이미 드라이브에 들어 있으면 다음 리셋부터) — 규칙이 Hidden 으로 둔 것은 자동 변환을 막지 않는다.
    꽂혀 있는 것도 뺄 수 있다: 지금 연결은 그대로 두고 (`auto_removed`), 다음에 볼 때 처음 보는 디스크로 친다.  고치는 즉시 `USBDISKS.INI` 에
    (이름은 `name 0 = …` 줄).  머신이 돌기 전에 연 화면은 아직 만나지 않은 디스크를 넣지 않는다 (규칙이 정하는 때는 머신 시작).  박스 러너에는 없다.
  - Ctrl+Alt+Pause ▶ **Media & USB...** — 지금 꽂혀 있는 것을 넘기기 / 되찾기 (기본값으로도 기억된다).  게스트에 있던 것 (패스스루 장치 포함) 을 손으로 뽑아도 토스트로 말한다 (2026-12-27 사용자).  결과는 토스트로 (exFAT · GPT 는 못 읽는 윈도우도 함께).
  - **OS 가 뜨기 시작할 때 꽂는다** (2026-12-26 사용자 · 두 클래스 모두): 부트 섹터가 시작될 때까지 (SeaBIOS 의 말 · 다른 BIOS 는 JIT 이 0x7C00 을 볼 때 ·
    둘 다 없으면 60 초) (auto) 포트는 비어 있다 — BIOS 가 막대를 하드 디스크로 잡지 않는다.  이유: Win98 SE 는 `uhcd` 가 컨트롤러를 가져간 뒤에도 BIOS 의
    그 디스크를 INT 13h 로 읽어 한 번에 5 초씩 시간 초과 — 로그인 창까지 ~4 분 · 탐색기를 열면 1 분 넘게 멈춤 (실제로 봄).  실기도 2002 년급 일부 보드에서 비슷한
    기록이 있고 (VOGONS), 1997 년급 BIOS 는 USB 디스크를 하드로 잡지 않았다 (내 지식 · 출처 못 찾음).
    막대로 부팅하지 않는 것 (2026-11-18 «USB 가 C: 가 되지 않게») 도 이것으로 된다.  대가 = DOS 는 (auto) 막대를 못 본다 — DOS 에서 쓰려면 `Storage` 로
    그 디스크를 고른다 (전원 켤 때부터 꽂혀 있어 D: 가 된다 · Win98 SE 에서는 위 문제가 그대로).
  - 새 머신은 모든 포트가 (auto) (`manager_create.c`).  있던 머신은 안 바뀐다.  다른 OS 위에서는 그 OS 가 USB 를 먼저 가져가므로 (auto) 는 비어 있고 메뉴 행도 없다.
  - 켜진 지 20 초 안에 커널이 찾은 USB 는 «켤 때 이미 꽂혀 있음» 으로 친다 (USB 는 우리가 뜬 뒤에야 다 찾아진다).
  - 한계: 시리얼 없는 막대는 새로 포맷하면 기억이 풀린다.
  - 확인 (어플라이언스를 QEMU 로 · 가상 USB): TinyCore 에서 위 표 · 되찾기 / 넘기기 · 자리 없음 · 게스트 재부팅 · 컴퓨터 재시작 · Setup 이 열린 중 꽂기 · 막대의 ISO 를 CD 로 ·
    스냅샷 왕복 · 막대를 꽂은 채 켠 Win98 SE (SeaBIOS · 실 Award BIOS) · XP SP3 · FreeDOS (D: = CD).  Win98 SE 는 USB 저장장치 드라이버가 없어 마법사만 뜬다.  실물 막대는 아직.
- 확인: SeaBIOS (UHCI · HID · MSC 부팅) · FreeDOS (USB 키보드 · USB 디스크 부팅 · 64 섹터 넘는 쓰기 · xcopy 중 저장/로드 → 호스트 mtools `diff -r` 같음) —
  JIT · HV · Win98 SE (uhcd · HID 마우스·키보드 · 콤보 상자 · 휠 · 스냅샷 왕복) · Linux (TinyCore `uhci_hcd` · HID · sdb) · 옛 꼴 (U5) 스냅샷 로드.
  ★Win98 SE 에는 USB 대용량 저장소 클래스 드라이버가 없다 (화면 확인).

---

- **U9 장치 패스스루** (§usb-pass · 2026-12-26 사용자: «XP 시절 인식되던 비-스토리지 USB 는 패스스루가 맞지 않나») — 이 컴퓨터의 USB 장치 하나를 게스트
  포트에 통째로 넘긴다 (스캐너 · 동글 · 게임패드 · 프린터 · 시리얼 …).  드라이버는 게스트의 것.  ini `usb_portN = device` + `usb_portN_device = VID:PID[:시리얼] 이름`.
  - Setup 의 포트 목록에 `Device: <이름>`.  자동으로 넘기지 않는다 — 한 번 고르면 기억해 다음부터 꽂힐 때마다 붙는다 (U8 라이브 그대로).  허브는 목록에 없고
    순수 저장장치는 `Storage` 쪽이다.  회색 (고르면 이유를 말함) = 이 컴퓨터의 유일한 키보드 · Host Audio 의 Output Device 로 지정한 소리 장치 ·
    이 포트로는 안 되는 웹캠 (U9a) · 쓰는 중인 디스크가 든 장치.
  - `host/usbdev.c` = 목록 · 식별 · 거절 사유, `guest/usb/usb_host.c` = 장치 모델.  실물과는 usbfs 로 (포트마다 스레드 · vCPU 는 막히는 호출을 안 한다), 답이 아직이면 NAK.
  - 패킷마다 왕복하면 프레임당 64 바이트다 → 컨트롤러가 «게스트가 이 전송에서 아직 원하는 양» (`usb_packet_t.want`) 을 알려 주고 URB 하나로 한다.
    IN 은 원하는 양을 넘겨 요청하지 않는다 (장치가 더 줄 것이 없으면 안 끝난다).  OUT 은 모았다가 마지막 패킷이 실물의 답을 받는다.
    받은 OUT 패킷은 버리지 않는다 — `want` 는 게스트가 뒤에 더 이으면 늘고 16 KB 에서 잘리므로 «예상과 다르면 새 전송» 으로 보면 안 된다 (큰 쓰기가 실패했다).
  - 속도: 실물이 게스트 포트보다 빠르면 서술자의 패킷 크기 · 간격을 게스트 속도로 고쳐 준다 (SuperSpeed 항목은 뺌).
  - 게스트가 설정한 뒤의 포트 리셋만 실물 리셋이 된다.  펌웨어를 받고 다른 제품 번호로 다시 나타나는 장치는 5 초 안 · 같은 자리 · 같은 제조사면 이어받는다 (실물 미확인).
  - 끝낼 때 · 포트에서 뺄 때 이 컴퓨터의 드라이버로 돌려준다.  비정상 종료로 남은 것은 다음 머신이나 Manager 가 시작할 때 되돌린다.
  - 스냅샷: 실물의 상태는 되돌릴 수 없다 → 불러온 뒤 늘 뺐다 다시 꽂는다.
  - **리눅스 박스 러너 = 장치별 허용** (§usb-allow · 2026-12-26 사용자): 보통 사용자는 `/dev/bus/usb` 를 못 쓴다 → 그런 장치를 고르면 «Allow · Not Now ·
    Cancel» 을 묻고, Allow 면 관리자 암호 한 번으로 그 장치만 연다 (다시 꽂아도 · 다른 구멍에 꽂아도 · 다시 켜도 안 묻는다).  Not Now = 포트만 설정 (베어메탈로
    켤 때는 그대로 된다).  정본 [DESIGN-INSTALL-LAYOUT.md](../platform/DESIGN-INSTALL-LAYOUT.md) §박스 실행기.
  - **윈도우 박스 러너 = UsbDk 드라이버 한 번** (2026-12-26): 윈도우는 드라이버 없이 USB 장치를 프로그램에 안 내준다 → 드라이버가 없을 때 장치를 고르면
    «Install · Not Now · Cancel».  장치 모델은 같은 `usb_host.c` 이고 usbfs 자리만 `host/win/usbfs_win.c`.  정본
    [DESIGN-WINDOWS-PORT.md](../platform/DESIGN-WINDOWS-PORT.md) §usb-pass.
  - 확인 (2026-12-26 · 어플라이언스를 QEMU 로 · 가상 장치): Debian 12 — FTDI 시리얼 8 KB 왕복 · 네트워크 (DHCP · ping) · 태블릿 · 스마트카드 리더 인식 ·
    저장장치로 데이터 대조 (읽기 48 MB: 카드 포트 ~7 MB/s · 보드 포트 ~1.1 MB/s · 쓰기 8 MB) · 전송 중 뽑기/다시 꽂기 · 스냅샷 · 게스트 재부팅.  XP SP3 — 태블릿 · 저장장치
    인식 · 실행 중 다시 꽂기 · 20 MB 복사 대조 (보드 속도).  소리 장치 거절.  **실물 장치는 아직.**
- **U9a 소리 · 웹캠** (§usb-iso · 2026-12-26 사용자: «2 단계 웹캠이랑 사운드 장치도») — 등시 전송.  게스트 컨트롤러는 (마이크로)프레임마다 묻고 그 자리에 있는 만큼만 가져간다.
  - 끝점마다 URB 를 여러 개 걸어 두고 사이에 링 하나 (`usb_host.c` iso_t).  실물과 게스트는 시계가 다르다 → PCM 은 바이트 흐름으로 두고 링이 몇 ms 에 머물도록 패킷을 가끔
    한 샘플 길거나 짧게 한다 (비동기 장치가 원래 하는 일 — 버리거나 되풀이하지 않는다).  영상은 패킷 그대로 · 빈 패킷은 뺀다.  피드백 끝점은 마지막 값.
  - 게스트가 300 ms 묻지 않으면 (멈춤 화면 등) IN 흐름을 끄고, 다시 물으면 켠다.  SET_INTERFACE 는 그 인터페이스의 끝점만 건드린다 (마이크를 켤 때 스피커가 안 끊기게).
  - ★**프레임의 일은 그 프레임이 시작할 때 한다** (UHCI · EHCI).  프레임 번호는 시계라서, 프레임이 끝난 뒤에 하면 그 사이에 들여다본 드라이버가 «지나갔는데 안 된 패킷» 으로 버린다 —
    Linux 웹캠은 프레임이 빠졌고 XP 는 웹캠을 켠 채 녹음하면 1 ms 가 10 초에 9 번 빠졌다.
    틱은 늦을 수 있으므로 프레임 번호 (FRNUM · FRINDEX) 를 읽을 때도 밀린 프레임을 먼저 한다.
  - ★USBCMD 의 Frame List Size (1024 · 512 · 256) 를 따른다 — 우리 카드가 «바꿀 수 있음» 이라 하고 1024 로만 걸어서, 512 를 쓰는 Linux 의 등시가 반 바퀴마다 멈췄다.
  - 포트: 고속 (480) 장치의 등시는 **USB 2.0 카드 포트에서만**.  SuperSpeed 로 붙은 웹캠은 거절하고 이 컴퓨터의 USB 2.0 소켓에 꽂으라고 말한다 (그 서술자로는 고속일 때의 흐름을 모른다).
  - 이 컴퓨터의 소리: (auto) 출력 · 입력은 게스트 몫인 카드를 건너뛴다.  쓰던 카드를 넘기면 먼저 놓고 다른 카드로 옮기며, 돌려받으면 다시 연다.
  - 확인 (2026-12-26 · 가상 장치 = QEMU usb-audio · `tools/usb-fake.py cam|mic`): Debian 12 — 영상 640x480 15 fps · 재생 · 녹음 동시 80 초, 빠지거나 깨진 프레임 0 · 끊김 0 · 시계 300 ppm 차이
    녹음 30 초 유실 0 · 도는 중 재부팅.  XP SP3 (HYBRID · 기본 드라이버) — 탐색기 웹캠 미리보기 · 재생 · 웹캠을 켠 채 녹음 20 초 유실 0 · 쓰는 중 뽑기/꽂기 · 스냅샷.  **실물 헤드셋 · UAC2 미확인.**
    실물 웹캠 (0387:5196 · 마이크 겸함) + 스캐너 (LiDE 300) — 베어메탈 (부팅 USB · 옛 PC · Debian 12 · 12-27): 메뉴로 준 것이 USB 2.0 Port 1 · USB Port 1 로 들어가 75 dpi 스캔 · YUYV 640x480 150 장 · MJPEG 1280x720 400 장 29.9 fps (빠진 번호 1) · 마이크 10 초 유실 0, 게스트를 다시 켜도 둘 다 돌아와 작동.
    MJPEG 의 약 8 % (400 장 중 31) 는 끝 표시 (FFD9) 가 없다 — 재시작 표지 89 개는 모두 있고 순서도 맞다.  카메라의 특성이다: 같은 PC 의 우분투에서 우리 없이 재도 800 장 중 60 (7.5 %) · 끝 바이트 꼴도 같음 (12-27).
## 4. V — Voodoo3 / Banshee

### 4.2 86Box 원본 (사실)

- `vid_voodoo_banshee.c` · `_blitter.c` · `banshee_t` (`svga_t` 내장 · BAR 그림자 · init/vid*/hwCur*/overlay · `voodoo_t *voodoo`).
- PCI: 121A:0003 (Banshee) / 0005 (V3) · BAR0/1 32 MB · BAR2 I/O 256 B · ROM BAR · 캡 0x54 (AGP) / 0x60 (PM).
- 레지스터 디코드: 0x0000000 I/O 리맵 · 0x0100000 2D · 0x0200000-05FFFFF 3D · 0x0600000-07FFFFF 텍스처 · 0x1000000+ 3D LFB.
- 3D 코어 재사용: vram · fb_mem · tex_mem 이 모두 `svga.vram` 별칭 · V3 = TMU 둘.
- 장치 / ROM (`tools/86box/roms/video/voodoo/`): Voodoo3 2000 PCI/AGP `2k11sd.rom` (32 KB) · 3000 `3k12sd.rom` (64 KB) · 1000 · 3500 · Velocity · Banshee.
- 독립 축: Bochs `iodev/display/banshee.cc` + `voodoo*` (MAME · DOSBox 계보) · Bochs LGPL `VGABIOS-lgpl-latest-banshee.bin`.
- 오라클 판: `tools/86run.sh` 의 `voodoo3_2k_pci` 갈래.  86Box 는 주 카드가 3dfx 면 3D 애드온을 끈다 (우리도 같음).

### 4.3 결정 — Banshee 의 VGA/SVGA 를 우리 VGA 코어 위에 (V0 · 11-27)

화면 경로 (frame_dispatch · 렌더 워커 · DRM/SDL · 녹화 · 듀얼 헤드) 는 하나여야 한다 → 86Box `svga_t` 심을 세우지 않고 **우리 VGA 코어에 Banshee 확장을 얹는다**.
근거: banshee 가 `svga_t` 에서 쓰는 것은 두 덩어리 — ① 표준 VGA (텍스트 · 13h · 평면 · 은행) 는 svga 그대로 → 우리 vga_regs · vga_mem ② SVGA 는 `vgaInit0` b12 +
`vidProcCfg` b0 일 때 VRAM 의 선형/타일 데스크톱을 훑는 것 + 커서 + 오버레이 → `vga_frame_dispatch` 의 **Banshee 갈래 하나** (S3 갈래와 같은 꼴).  블리터는
`svga_t` 를 안 쓴다.

### 4.4 구현 (`src/guest/vga/banshee.{c,h}` · `voodoo/vid_voodoo_banshee_core.c` · `_blitter.c`)

- **V0 VRAM** (§vram-alloc): 할당 = 카드가 정함 (`vga_vram_size_set` · max(카드, 4 MB)) · 마스크 `g_vga_vram_mask` · 4 MB 이하 카드는 바이트 그대로 (옛 스냅샷 열림).
  devspec `Device.hidden` (ini 로는 고르나 목록에 안 나옴 · 기본값 불가).
- **V1 PCI** (§banshee-pci): 121A:0005 · 서브시스템 121A:0030 · BAR0 레지스터 32 MB · BAR1 LFB 32 MB · BAR2 I/O 256 B · ROM BAR · PM 캡.
  **사양서 (V3 spec r1.0 §15) 를 따른 행 — 86Box 와 다름**: Status b4 = 1 · BAR1 prefetchable · Min_gnt/Max_lat 0 · Interrupt_line 5 · fabID · cfgScratch ·
  ROM BAR 32 KB.  86Box 를 따른 행: dramInit0/1 리셋값 · PM 캡 쓰기 마스크.  레지스터 파일 · status (FIFO · 귀선 b6) · DDC · I/O BAR 0xB0-0xDF → 3B0-3DF.
  창은 RAM 위 · FEC00000 아래일 때만.  LFB: tile base 아래는 VRAM 직결 · 위는 덫 (86Box 타일 리맵).  VGA 쪽: CRTC 인덱스 6 비트 · CR19-CR3F · 귀선 IRQ 문 = pciInit0 b18.
- **V2 데스크톱** (§banshee-desk): CR1A/CR1B 를 공용 디코드의 S3 CR5D/CR5E 꼴로 · 클럭 3 = pllCtrl0 (`14.318 MHz·(N+2)/((M+2)·2^K)`) · 렌더 `vga_render_banshee`
  (vbe_render.c) — 8/16/24/32 선형 · 16 bpp 타일 · CLUT/우회 · 커서 64×64 (X11/Windows) · 2X · HALF.  은행 = vgaInit1 쓰기 은행 → `vbe_remap_window_to_offset`.
  ★5/6 → 8 비트 확장은 우리 규칙 (하위 0 채움 · S3 데이터북 · UPSTREAM-DEFECTS §1.10) — 86Box (/31×255) 와 다름 · **보류 행**.
- **V3 2D · CMDFIFO** (§banshee-2d · §banshee-clut): 86Box 블리터 그대로 · `_core.c` = 86Box `banshee_status` · cmd read/write · reg read/write · CMDFIFO 반 · 스왑 ·
  overlay 주소.  ★Banshee 는 **24 비트 CLUT 512 칸이 주 저장소** (dacData 읽기·쓰기 그대로 · 3C9 쓰기도 갱신) — VGA DAC 6 비트에 넣으면 드라이버의 쓰고-되읽기가
  끝나지 않았다.  vidProc 켜짐이면 표시 안을 블랭크하지 않음 (86Box `vblankstart = dispend`).
  - LFB 와 CMDFIFO (§lfb-cmdfifo): LFB 직결은 tile base 까지 통째, **CMDFIFO 페이지만 파냄** (KVM 영역 구멍 = 페이지 구간 · `kvm.c` §region-hole) · §lfb-pace
    영역이 파낸 구간을 피해 조각으로 등록 (`banshee_lfb_carves`).  ★HV 기본은 이제 **§whpx-ramfifo** (리눅스 KVM · WHPX — CMDFIFO 도 RAM, 동기화 지점에서
    새 워드를 엔진에 · 정본 DESIGN-WINDOWS-PORT) · `OSA_RAMFIFO=0` 이면 파냄 + §bns-coalesce.
  - 추적: `BANSHEE_TRACE=1` (2 = status 읽기까지) 과 86Box `OSA86_BNSTRACE` (`tools/86box-patches/osa-banshee-trace.patch`) 가 같은 줄 형식
    `[bns-trc] <mr|mw|ir|iw> <offset> = <value> (<size>)`.  `BNS_POLL_STATS` = 폴링 한 번의 길이·읽기 수.
  - ★시험 요령: 드라이버 첫 부팅의 하드웨어 시험 (2D colorBack 쓰고 되읽기) 이 실패하면 Win98 이 `*DisplayFallback` + 640×480 을 레지스트리에 굳힌다 —
    그 디스크로는 다시 시험하지 않으니 **새 마스터에서 다시 교체 설치**.
- **V4 3D · 오버레이** (§banshee-ovl): 귀선 훅 = §virge-irq 귀선 tick 의 Banshee 갈래 → `bcore_vsync(n)` (지난 귀선 수 n — 스왑 장부는 귀선마다) · status 읽기가 먼저
  따라잡음.  오버레이 `bns_draw_overlay` — 565 (dither) · YUYV · UYVY · 선형/타일 · 확대 (점 · 쌍선형) · CLUT · 크로마 키.  **사양서 (V3 Spec §11.1) 를 따른 행 —
  86Box 와 다름**: 크로마 키 같은 성분끼리 · YUV 출력 0x00RRGGBB · 끝 좌표 포함 · 초기 오프셋 사용 · 전체 화면 오버레이 아래 데스크톱도 그림.  86Box 를 따른 행:
  필터 01/10 = 점 샘플 (**실기와 다름** — 실기는 16 비트 디더를 상자 필터로 지움) · YUV411 안 그림.
  - §qword-bytes (Voodoo3 판): x87 8 바이트 저장이 바이트로 오는 것을 dword 로 다시 묶음 (LFB 덫 · 레지스터 공간) — 안 그러면 CMDFIFO 구멍이 영영 안 메워짐.
- **V5 비용**: §bns-fast — 렌더 채널별 표 · 타일 줄 64 화소씩 · 키 꺼진 전체 화면 오버레이면 데스크톱 생략 → 960×720 16 bpp 타일 데스크톱 5.3 → 1.35 ms/프레임 ·
  Q2 0.65 ms · JIT Q2 스왑 +15 %.  §bns-coalesce — `OSA_RAMFIFO=0` 의 HV 에서 파낸 CMDFIFO 를 §hv-coalesce 링 구역으로 (게스트가 진행을 읽는 자리는 exit 라
  그 전에 링이 비워진다).  버린 것: §cmdfifo-kick (FIFO 스레드를 바로 깨움 — 효과 없음 · 지연 가설 기각).  76 스왑/2 초 = 75 Hz 의 절반 (스왑이 귀선을 기다림 ·
  실기와 같은 동작).  `voodoo_2d3d_card_init` 의 V1/V2 표시 타이머는 Voodoo3 에서 깨기만 하고 무해 (86Box 같음).
- **V6 스냅샷** (§bns-snap): VGA 모듈 페이로드의 [5] 블록 'BNSH' (Voodoo3 일 때만 · 다른 카드 바이트 그대로) — 따로 모듈이 아닌 까닭: 늦게 등록돼 PCI 보다 먼저
  로드되므로 VGA 로드 끝의 `banshee_snap_post_load` 가 매핑을 다시 짠다.  내용 = 레지스터 파일 (CLUT 포함) + 엔진 (쉬게 한 voodoo_t + banshee_t) · 반쯤 읽힌
  패킷은 시작으로 되감음.  RAM FIFO 판의 소비된 워드 되살리기 = §whpx-ramfifo.
  - 곁에서 고친 것 §edge-forget: 스냅샷 로드 · 상태 초기화가 §edge-latch 기록 고리를 비운다 (새 프로세스의 부팅 중 쓰기를 «T 이전 마지막 쓰기» 로 고르던 것).
- **V7 AGP** (§v3-agp): AGP 캡 (845 AGP 브리지 뒤일 때만 · 5Fh RQ_DEPTH 는 스펙대로) · AGP 마스터 읽기 (`mem_readl_phys` · `dma_bm_read`) = 어퍼처면 `i845_agp_translate`
  (GTT) · `cmdBump0/1` · SeaBIOS 가 PCI 배치 끝에 AGPM APEN.  진단 줄 `[V3-AGP] first …` · `[i845] ATTBASE/AGPCMD/AGPCTRL` · `[banshee] AGP_Cmd`.
  ★**3dfx 1.07 Win9x 드라이버는 Voodoo3 에서 AGP 메모리를 절대 안 쓴다** (드라이버 코드로 확인 — `_tweakFromRegistry` 가 장치 ID 0006-000F + 서브시스템 121A:0004
  일 때만 `_doAgp` 를 남김 · Voodoo3 = 0005 → 늘 0 · 켜는 설정 없음).  실기도 같은 코드 → 우리 결함 아님 · AGP 경로 셋은 게스트로 탄 적 없다.
- **V8 공개 VBIOS** (`vgasrc/banshee.c` · `CONFIG_VGA_BANSHEE` · `.config-vga-banshee` → `build/bnsvbios.inc`): `video = voodoo3_2k_pci` 는 우리 VBIOS ·
  `video_bios = real` 일 때만 실 ROM (내장 dev-box 본 `build/v3real.inc` 또는 Setup ROM File).  `our_vbios_follows_the_card_rom`.
  - 실 ROM 사실 (2k11sd · Elpin 2.15.11-SD): VBE 3.0 · 모드 33 (VESA + OEM 120 · 123-12D · 4 bpp 큰 것 · 15 bpp 없음) · 24 bpp = 3 바이트 묶음 · 줄 길이 2 의 거듭제곱 ·
    4Fxx 분기표 C000:2A5A · PMID.  덤프 `docs/ref/vbios/voodoo3-2k11sd-vbeinfo.log` · `voodoo3-vbios-regdump.log`.
  - 도구: `tools/tests/device/v3vdump.c` (V3VDUMP.COM — 모드마다 VGA·I/O BAR 레지스터 · 4Fxx · 4F0B · 4F0A · DPMS · §crtcinfo) · **실 모드 픽스처**
    `build/fixtures/v3vdump-rm.img` (V86 이면 skip) · ini `experiments/ini/video/v3vdump.ini` (실 ROM) · `v3vdump-open.ini` (우리) · 대조 `tools/v3vdump-diff.py` ·
    `tools/vbeinfo-diff.py --card=voodoo3` · 생성기 `tools/gen-banshee-modes.py` → `vgasrc/bansheemodes.inc` · 4F0A 실행 하니스 `tools/tests/device/v3vpm.S`.
  - 구현: POST 는 ROM 값 · CR1C = I/O BAR 상위 바이트 · 모드 = ROM 레지스터 파일 + 확장 레지스터 · 창 = vgaInit1 (32 KB 단위) · 4F0A = 우리 32 비트 코드
    (`bns_pm_table` · 창은 **DL 만**) · 4F0B = ROM 의 PLL 탐색 그대로 · 4F02 b11 CRTCInfoBlock = ROM C000:3A1B 꼴 (`banshee_set_crtcinfo`).
    stdvga 고침 둘 (모든 카드): 흑백 모드의 속성 플립플롭 리셋을 3BA 로 · 1C02 는 MISC 전체.
  - 대조 (JIT): VBE 포인터 밖 차이 0 · 레지스터 블록 차이 0 (남는 1 줄 = 1C00 저장 버퍼 크기 BX 0E vs 0F — 넉넉) · 4F0A 실행 8 결과 같음 · CRTCInfo 블록 12 개 차이 0 ·
    화면 FreeDOS · XP · Win98 = 실 ROM 과 같음.
  - ★실 ROM 결함 — 따라 하지 않음: 2 배 모드 + 표시 끝 < 512 에서 b11 이 CR07 b6 을 영원히 기다림 · 4F0A 팔레트 CX = 0 이면 `loop` 2^32 번 → 리셋.
  - ★실 ROM 과 다른 것 (보게 될 것): 이미지 ~41 KB → ROM BAR 64 KB · **UMB 8 KB 적음** (FreeDOS `mem` 상위 98K vs 106K — 우리 다른 공개 VBIOS 도 같음 · §0.2) ·
    POST 배너 없음.
- 확인 (계보 주의 — 3D 코어는 86Box 포팅): Win98 SE 3dfx 1.07 바탕화면 = 86Box 와 시계·커서 밖 0 px (32 · 16 bpp 타일 · 창 그리기·옮기기) · Glide (Q2 3dfxgl) ·
  Direct3D (dxdiag HAL 정육면체 끝까지) · Q2 HUD 안쪽 86Box 0 px · XP 내장 3dfx 드라이버 1024×768 · 스냅샷 왕복 (같은/새 프로세스 · JIT · HV) · 브리지 뒤 (P0 · P1).

---

## 5. C — Pentium 4 CPU

### 5.2 구현

- **C0 P4 프로필** (§p4-cpuid · §cpu-simd · §p4-kvmscan): `cpu_model = pentium4` (devspec CPUS · i845 의 cpus) · 클럭 1800/2000/2200/2400 (100 MHz 버스) · 리셋 EDX 0F24h ·
  sysconfig 계열 F.  CPUID 표 `cpuid.c g_cpuid_table_p4`: 리프 0 max 2 · 리프 1 EAX 0F24h · EBX 00010809h · EDX = Bochs p4_willamette 에서 **DS · ACPI · HTT · TM 뺌**
  (APIC 비트는 A2 이후 IA32_APIC_BASE enable 을 따름) · 리프 2 L2 512 KB (+ NetBurst 기술자 0x66 · 0x79-0x7C — POST «Cache Memory» 512K) · 확장 max 80000004h
  (80000008h 없음 → 물리 36 비트) · 브랜드 문자열 (`cpuid_bind_clock`).
  - §cpu-simd: CPUF 비트 MMX · FXSR · SSE · SSE2 · CLFSH · SSE3 · SSSE3P · `jf_simd_need` → `jf_cpu_absent` 가 #UD.  P4 = `CPUF_P6 | FXSR | SSE | SSE2 | CLFSH` ·
    486 은 MMX 도 #UD.  판정 안 함: 0F 18-1F 힌트 NOP · 정의 없는 F2/F3 MMX · POPCNT/TZCNT/LZCNT (옛 부품에선 BSF/BSR 의미 — 별건).
    ★HV 축은 못 막는다 (호스트 실리콘).
  - §p4-kvmscan: SeaBIOS `kvm_detect` 의 4000xxxxh 훑기를 CPUID.1 ECX b31 (하이퍼바이저) 일 때만 (P4 리프 2 EAX 가 훑기를 250 만 번 미뤘다 · 실 P4 + SeaBIOS 도 같을 결함).
  - 시험 ini 는 `machine = i845` + pentium4 (config 검사가 90s+pentium4 를 거절) · `OSA_CPU_ANY=1` = 보드 CPU 목록 검사만 건너뜀 (실험 전용).
- **C1 SIMD 게이트** (§c1-gate · §c1-fxsr · §c1-simd-guard): 정본 = Bochs + 실리콘 대조 (SEM 클래스 `simdsem` — HV 와 Bochs 규칙이 줄마다 같았다).
  MMX — EM → #UD, 그다음 TS → #NM · SSE — EM 또는 ¬OSFXSR → #UD, 그다음 TS → #NM · FXSAVE/FXRSTOR — EM 또는 TS → #NM.  블록 가드: SIMD 조각은 `jed_fp_bridge_simd`
  (게이트 있는 조각은 자기 게이트 · 게이트 없는 MMX 폼 §mmx-nogate 는 `jit_fpu_block_mmx`).  FXSAVE 는 0-159 (+ OSFXSR 이면 XMM0-7) 만 · MXCSR_MASK =
  `cpuid_mxcsr_mask()` (SSE2 0xFFFF · 아니면 0xFFBF) · FXRSTOR 부품 마스크 밖 MXCSR → #GP(0).  #XM 은 JIT 가 직접 안 낸다 (언마스크면 BAIL → VM · Win9x/XP 는 다 마스크).
- **C2 SSE2 빈 곳** (§c2-fill · §c2-gpr · §c2-flags · §c2-mxcsr · §c2-nop): MOVDQA/U · MOVNT* · MOVD · PINSRW/PEXTRW · CVT* · MOVQ2DQ/MOVDQ2Q · MOVMSK* · (U)COMIS* ·
  LDMXCSR/STMXCSR (부품 마스크로 #GP) · PREFETCHh · 펜스 (아무것도 안 냄).  GPR/EFLAGS 꼴 `jfg_simdxg` (EFLAGS = ZF PF CF 만 · OF SF AF 0).
  남은 VM 잎 = MOVNTI · MASKMOV* (§0.3).  CLFLUSH = §clflush (아래).
- **XMM 상주** (§simd-meter · §xmm-r0 · §xmm-res · §xmm-r2 · §xmm-r3 · §simd-cost · §sse-fast · §sse-mem · §guard-sse) — 사실은 §10.2.
- **C3 SYSENTER/SYSEXIT** (§sysenter): RSM 의 겹 하나 (`flow_rsm` · 종류 즉치 0 RSM · 1 SYSENTER · 2 SYSEXIT) · 정본 `ih_sysenter` (handlers.c) · SDM 2B Operation 그대로
  (평면 숨은 캐시 · #GP = PE 0 · CS[15:2] 0 · SYSEXIT CPL ≠ 0 / V86).  시험 `tcpusys` CKSUM · SWEEP PASS (결함 주입으로 판별 확인).
- **C4 PAE** (§pae-jit): JIT MMU 가 PAE 표를 직접 걷는다 (`pae_walk` · mmu.c — PDPTE → PDE → PTE · 2 MB 페이지는 4 KB 조각 `tlb_fill_large_f`) · `xlate` ·
  `xlate_data` · `guest_lin_to_phys` 셋 다.  지원 밖 (→ VM): 4 GB 위 프레임 · 예약 비트 (NX 없는 부품의 비트 63 포함).  ★PDPTE 를 CR3 적재 때 캐시하지 않고
  걷기마다 읽는다 (아키텍처와 다름).  PAE 동안 §ptw 는 §ptw-pae (docs/cpu/DESIGN-SHADOW-PT.md §10).  §pae-hv (PAE 면 VM 으로 물러남) 는 걷음.
  시험 `paehv` JIT · HV · Debian 12 `686-pae` JIT_ONLY 콜드 부팅 → 로그인.
  - §clflush — `0F AE /7` 을 «메모리 피연산자 → 포인터» 길로 (`X87_LEN_CLFLUSH` = 1 B 표지) · 1 B 읽기와 같은 세그먼트·페이징 검사만 (데이터 안 옮김).
    ★없는 페이지의 #PF 는 시험 전.
- **C5 P4 MSR** (§p4-msr): msr_emu 가 부품으로 갈림 (P6 표 · `g_stored_p4`) — 근거 SDM 3C Table 35-41.  P6 L2 MSR · 33h → #GP · 2Ah = 0 · 2Bh R/W · 2Ch = 배수 << 24 ·
  17h = 0 · 1A0h = 1801h (★bit 7 성능 감시 = 0 — ESCR/CCCR 없음) · 열 · ESCR/CCCR · MCG 손 안 댐.  `kvm_backend_msr_filter_refresh` 를 `cpuid_select_profile` 뒤에 다시.
  시험 `p4msr.c` JIT · HV 실패 0.
- **C6 타이밍**: 근거 축 없음 (86Box 에 P4 없음) → P6 모델 대역 + 클럭 · CPU Speed (auto) = Max.  더 나은 근거가 생기면 다시.
- **C7 시험**: tcpusse (181 폼) · tcpummx · simdsem · simdcsem · tcpusys · paehv · p4msr — JIT ↔ HV.

---

## 6. A — LAPIC · IOAPIC

### 6.2 구현

- **A0 GSI 층** (§gsi · `src/guest/irq/gsi.{c,h}`): 장치는 «줄» 을 몰고 이 층이 8259 · IOAPIC 으로 펼친다.  동사 다섯 = 8259 모델의 줄 다루기 1:1 (`gsi_raise/lower` ·
  `gsi_spark` · `gsi_spark_coalesce` · `gsi_spark_restore` · `gsi_revoke`) — 엣지/레벨/병합/복원/철회 차이를 싣기 위해.  `pci_irq.c` 조향 (PIRQx_ROUT = 8259 입력)
  · 디버그 주입은 안 옮김.  IRQ0 원천 엣지 = `pit.c` 의 spark 넷.
- **A1 IOAPIC** (§ioapic · `ioapic.{c,h}` + `apic_bus.{c,h}`): 290687 §9.5 — 색인 · 데이터 · IRQ 핀 어서트 · EOI · ID · VER 00170002h · 재지정 24 (리셋 마스크) ·
  디코드 = LPC GEN_CNTL APIC_EN → `mmio_register(FEC00000)`.  GSI n → 핀 n (IRQ0 → 핀 2) · PIRQ A-H → 핀 16-23 (`gsi_pirq_level` · `pci_irq.c` `pirq_src`).
  배달 의미 = 데이터시트 · QEMU 꼴 (레벨 RIRR · 맞는 벡터 EOI · 줄이 높으면 다시 · 마스크된 엣지 버림 · 극성 비트 안 씀).  메시지는 잠금을 놓고
  `apic_bus_deliver` 로.  스냅샷 'IOAP' v1.  시험 `tools/tests/device/ioapic.c` (`p4/a1-ioapic.ini` · `make build/fixtures/ioapic-rm.img`).
- **A2 LAPIC** (§lapic · `lapic.{c,h}` · 머신 속성 `has_lapic` = i845 만): IA32_APIC_BASE (1Bh) 는 **msr_emu 가 모든 머신에서 소유** (JIT · HV 가 한 값 · §msr-handoff
  집합에서 빠짐) — LAPIC 없는 머신 = FEE00100h · 쓰기 버림 · LAPIC 머신 = FEE00900h · 끄면 전원 투입 상태.  CPUID.1:EDX.APIC = enable 을 따름 (HV 는
  `kvm_model_apic_base` · WHPX 는 §whpx-apic-cpuid).  레지스터 (SDM 10 · VER 00050014h · DFR FFFFFFFF · SVR FFh …) · 타이머 = 버스 100 MHz / TDCR · G 시계 ·
  타이머 휠 · 스냅샷은 TMCCT.  받기 `lapic_matches` / `lapic_accept` · EOI 가 TMR 이면 잠금 밖에서 `ioapic_eoi`.  스냅샷 'LAPC' v1.
  시험 `tools/tests/device/lapic.c` (`p4/a2-lapic.ini` · `make build/fixtures/lapic-rm.img`).
  - §cpu-local: LAPIC 창이 버스의 어떤 MMIO 영역과 겹쳐도 이긴다 (AGP 어퍼처 BAR 크기 재기 중 APBASE 가 FEE00000 을 덮어 Debian HV 부팅이 가끔 멈추던 것).
- **A3 배달** (§intc · `intc.{c,h}`): 엔진이 부르던 `pic_*` 를 `intc_*` 로 — LAPIC 없음 / 꺼짐 = pic_* 그대로 · 켜짐 = 8259 (LINT0 ExtINT 이고 안 가려졌거나 IOAPIC
  ExtINT 메시지) 먼저, 없으면 IRR 중 PPR 보다 높은 벡터.  내준 벡터의 출처를 기억해 지연 ACK · JIT unget 이 준 쪽으로.  LAPIC 타이머 만료 = 8259 와 같은 초인종.
  ★BSP LINT0 리셋값 = 700h (ExtINT · 안 가림 — QEMU 편의 · SDM 전원 투입값은 «가림» 이나 그러면 SeaBIOS 가 smp_scan 전에 PIT 를 못 받는다).
  안 한 것: NMI (§0.3) · INIT/SIPI 자기에게 · LVT 오류/열/성능 인터럽트.
- **A-표** (§apic-tables): MADT (`has_lapic` 만 — I/O APIC ID 1 · ISO IRQ0 → GSI 2 · ISO SCI 9 레벨 · LAPIC NMI LINT1) · SeaBIOS 가 APIC_EN · I/O APIC ID 1 ·
  DSDT `\PICF` + `_PIC` · 버스마다 `PRTP` (LNKx) / `PRTA` (GSI 16+n · 같은 board_i845.inc) · `Method(_PRT)`.
- **A4 하이브리드 계측** (§lapic-a4): §irq-relatch (HV 배달 중 벡터의 IRR 재래치) · §pit-reinject (타이머 엣지가 못 받는 벡터에 오면 벡터별 백로그 최대 8 —
  `pit_reinject_on()` · `HV_PIT_REINJECT=0` 끔 · JIT_ONLY 는 칩 그대로) · §time-fidelity · §irq-keepup (`lapic_tick_fidelity` · hyb_meter 는 8259 가 CPU 에
  안 닿으면 APIC 값).  relatch · 백로그는 스냅샷 안 함.  §pit-reinject-space — 백로그는 ACK 자리에서 곧바로가 아니라 원천 반 주기 뒤 한 발 타이머로 하나씩 (8259 와 같은 규칙).
  노브 `LAPIC_STATS=<초>` — LAPIC 레지스터 접근 (HV 에선 각각 exit) 과 타이머 엣지 /s.
- **A5 TPR 비용 (Q1)** — XP APIC HAL 은 부팅 내내 TPR 접근 초당 6–7 만 (HV 에선 각각 exit · TPR 읽기 ~10 µs · 쓰기 ~17 µs).  선택지 중 (b) `KVM_SET_VAPIC_ADDR`
  (in-kernel LAPIC 필요) · (c) CR8 (롱 모드만) · (d) 하이브리드로 JIT (근본 아님) · (g) 8259 HAL (실기와 다름) 은 탈락 → **(a) 구현 · (f) 열림** (§0.2).
  - **§vapic (a)** — `src/guest/irq/vapic.{c,h}` (QEMU vapic.c 포팅) · `vapic/kvmvapic.S` (QEMU 옵션 ROM · 바꾼 셋: 하이퍼콜 «nop; outl 7Eh» · TPR 기록을 4 KB 경계로 ·
    매크로 펼침) → `build/kvmvapic.inc` → fw_cfg `genroms/kvmvapic.bin` (has_lapic 보드만 · `VAPIC=0` 이면 없음).  §vapic-sync: TPR 쓰는 자리마다 기록에서 읽고
    IRR/ISR 바뀔 때 써 넣음.  §vapic-ram: ROM 의 TPR 기록 영역만 PAM 과 무관하게 DRAM (JIT 도 평 RAM).  패치는 **HV 엔진에서만** (JIT 은 TPR 이 함수 호출) ·
    RIP «자리» 와 «앞» 둘 다 찾고 피연산자가 FEE00080 에 닿는지 확인.  스냅샷 'VAPC' v1.  S3 깨움에 vapic 상태 넘김 (§s3-carry).
    결과 (`p4/xp-hd.ini`): HV_ONLY 바탕화면 ~180 → **~30 s** (패치 44 자리 · TPR MMIO → 0) · JIT_ONLY ~60 s 그대로.  Linux 의 TPR 자리는 «패치할 꼴 아님» 으로 건너뜀.
  - WHPX 도 같은 문제 (QEMU vapic 에 whpx 분기) — 윈도우는 DESIGN-WINDOWS-PORT.
- **A6 스냅샷** (§intc-snap): 'INTC' v1 = intc 가 기억한 «마지막 벡터 · 출처 (8259 / LAPIC)» (지연 ACK 사이 저장이 끼면 틀린 칩을 ACK 했다) · APIC 머신만 등록.
- 확인: ioapic · lapic 시험 JIT · HV 실패 0 · TinyCore · Debian (인터럽트 전부 IO-APIC + LOC · MSI-X) · XP (ACPI Uniprocessor PC HAL · 스냅샷 왕복 JIT · HV) · i845 Win98 (PIC 모드 `_PRT`).

---

## 7. P — PCI · i845 MCH · ICH2 · 펌웨어

### 7.2 구현

- **P0 PCI 코어** (§pci-bridge): `pci_device_t.parent` · 버스 번호 = 부모의 Secondary Bus (`pci_dev_bus()`) · `pci_add_bridge` = 헤더 타입 1 일반 모델 (창은 저장만 ·
  **강제하지 않음** — 뒤 장치가 자기 BAR 를 바로 디코드) · `PCI_MAX_DEVICES` 32.  IRQ: 원천 = 함수의 등록 번호 · 브리지마다 표준 스위즐 · PIRQ 8 칸 · 라우터 = 훅
  (`pci_irq_set_router`).  스냅샷 'PCI ' 레코드 수 = max(16, 장치 수) (16 이하 머신은 바이트 그대로) · 'PIRQ' v4.  시험 노브 `PCI_BRIDGE_TEST=1` (주 카드를 DEC 21152 뒤로).
  - §pci-loaded: `pci_device_t.on_config_loaded` (PCI 모듈 로드 끝) — BAR 를 따르는 창 (Voodoo3 · EHCI · VGA · virtio …) 을 거기서 다시 건다 (모듈 로드 순서상
    카드 모듈이 PCI 보다 먼저 로드되므로).
- **P1 82845 MCH + AGP 브리지** (§i845 · `src/guest/pci/i845.{c,h}`): 1A30h — PAM 90-96 → shadow 엔진 · SMRAM 9Dh → `smm_update_overlay` · ESMRAMC 9Eh 저장 (TSEG 은
  안 함 — 켜지면 한 번 알림) · DRB/DRA/DRT/DRC · TOM · APBASE + APSIZE · AGPM · AGP 캡 · ATTBASE · CAPID.  **GART**: 어퍼처 = MMIO 영역 · GTT 로 게스트 RAM ·
  장치 DMA = `i845_agp_translate()`.  AGP 브리지 1A31h (00:01.0 · 표 10 기본값).  SeaBIOS: `PCI_DEVICE_ID_INTEL_82845_MCH` · shadow = Q35 PAM 길 · SMM = APMC + MCH 9Dh ·
  APSIZE 30h (64 MB) 를 BAR 크기 재기 전에.
- **P2 ICH2** (§ich2 · 머신 `i845`): LPC 2440h (`piix3.c` 의 `ich2_lpc_init` — ELCR · APM B2/B3 · CF9 · 92 · PIRQ A-H · PMBASE/ACPI_CNTL · GEN_CNTL · 디코드 · FUNC_DIS …) ·
  ACPI/PM (`piix4_acpi_init_ich2` — PM1 은 PIIX4 엔진 · 128 B 블록 · SMI_EN/STS) · SMBus 1F.3 2443h · IDE 1F.1 244Bh (`ich2_ide_init`) · 허브-PCI 브리지 1E.0 244Eh
  (**증설 PCI 카드는 그 뒤** · `machine_pci_slot_parent()`).  SeaBIOS `ich2_isa_bridge_setup` (ICH9 루틴에서 RCBA 빼고 ACPI_EN = 44h b4).
  - 고친 것: SMBus BAR 31:16 쓰기 가능 (SeaBIOS 크기 재기) · §ich2-ide-irq (둘째 채널 IRQ 를 PIIX3 MBIRQ0 에서 읽던 것 — PIIX3 일 때만) · §bootorder-ich2 (fw_cfg OFW
    경로를 칩셋에서 — IDE 1F.1 · LPC 1F.0) · §acpi-dsdt-len (i845 DSDT 체크섬 명령 길이).
  - ★Win98 SE 는 ICH2 IDE (244Bh) 를 모른다 (MSHDC.INF 는 ICH 2411 · ICH0 2421 까지) → «표준 이중 PCI IDE» 로 깔리고 «이중 IDE 채널 설정 = 기본값» 에서 **기본
    채널만** 열거 — «두 IDE 채널 모두 사용» 이나 Intel INF 3.20 (`ich2ide.inf` · winkit `SETUP\INTELINF`) 뒤 둘째 채널 (실기 경로).  `p4/p2-win98.ini` 는 winkit 을 첫째 채널 슬레이브로.
  - Win98 «기타 장치» 로 남는 PCI ISA Bridge (2440) · SMBus (2443) 는 INF 3.20 의 대상.  NE2000 (허브 뒤) 은 장치 관리자 «드라이버 재설치» 로 정상
    (마법사를 Enter 로 몰면 «파일 복사» 창의 «취소» 를 눌러 137 · 12D 가 난다 — 시험 방법 함정).
- **P3 ICH2 UHCI 둘** (§ich2-usb · `ich2_usb_init`): 1F.2 2442h «USB #1» (포트 1-2) · 1F.4 2444h «USB #2» (포트 3-4) · RID 05h · LEGSUP = USB_LEGKEY · SB_RELNUM 60h ·
  USB_RES C4h · 스냅샷 'USB1'/'USB2' · 리셋 때 켜짐 · 끄기 = LPC FUNC_DIS (F2h b2 / b4).
  ★인터럽트 핀: 290687 표 11-1 (둘 다 INTC) 과 §11.1.13 이 자기모순 · `$PIR`/`_PRT` 는 함수를 못 가름 → **F2 = INTD → PIRQD · F4 = INTC → PIRQH** (표 5-49).  실기 lspci 대조 없음.
  - **P3b** (§usb-ports4): Setup · 설정 · 장치를 루트 포트 넷으로 (`[ports] usb_port3/4` · 토폴로지 TOPO_POS 6/7 · 싱크 USB3/4 · HID 'USK3'… · MSC 'UMS3'…) ·
    부팅 경로 `usb@1f,2` / `usb@1f,4`.
- **P4 보드 배선 · 표** (§i845-tables): `src/guest/pci/board_i845.inc` = i845 IRQ 배선의 **하나뿐인** 기술 — 읽는 곳 넷: 에뮬 선 (`pci_irq_use_i845_wiring`) · SeaBIOS
  INTERRUPT_LINE · `$PIR` (`pirtable.c` · 라우터 00:1F.0 · 링크 60-63/68-6B) · DSDT `_PRT` (cpp).  ICH2 내부 = 표 5-49 (SMBus INTB → PIRQB · USB #1 → PIRQD ·
  USB #2 → PIRQH) · AGP INTA/B → PIRQA/B.  DSDT `src/guest/acpi/dsdt_i845.dsl` (PCI0 · AGP · HUB · LPC · LNKA-H · _S3/_S4/_S5).  FADT = PM 600h · SCI 9 · SMI_CMD B2.
  - §ga8irx-wire — 허브 버스 = GA-8IRX 실물 (BIOS F9 `8irx.BIN` 1DEC0h `$PIR` 틀 + DSDT HUB0._PRT + 매뉴얼): 슬롯 PCI1-6 = 00h-05h (C F G A 회전) · CT5880 = 0Ah (추론) ·
    CNR 08h.  `machine_pci_slot_dev(slot)` — 슬롯 번호는 두 보드 같고 장치 번호만 다름.  ★LHA 모듈은 7z 로 풀림 · `$PIR` grep 은 정규식 `$` 주의.
  - §prt-board (90s 보드): DSDT `_PRT` 의 확장 슬롯도 `board_slots.inc` 에서 cpp 로 (QEMU 스위즐이라 Linux NE2000 인터럽트가 0 이었다).
- **§sysconfig-600pg** — i845 POST 표를 **Award 6.00PG** 꼴로 (`sysconfig_screen.c` paint_600pg · 페이지 꼬리 4 B → SeaBIOS `bootsplash.c` 가 장치 줄 · 꼬리 없으면
  4.51PG 그대로).  문자열 = GA-8IRX F9 `_EN_CODE.BIN` (CPU Type · CPU ID/ucode ID · CPU Clock · … · «PCI Devices Listing ...» 머리 · 장치 분류 이름표) · `awardext.rom`
  («SDRAM/DDR at Row(s) · DRAM ECC Mode») · 격자 = 86Box atc6310bxii (6.00PG · 2000) 화면.  CPU ID/ucode = «0F24/00» (SeaBIOS 는 마이크로코드를 안 올림 · 실 보드는 0B).
  ★추정 (화면으로 못 봄 — P5 에서 확인): 장치 줄의 열 · 비-UDMA «,PIO n» · 99999 MB 넘는 «GB» · DRAM ECC Mode 줄.  시험 `OSA_SYSCFG_DUMP=<파일>` (그린 페이지 + 꼬리).
- **P5 계측 보드** — §0.3.

---

## 7A. E — USB 2.0 PCI 카드 (VIA VT6212 · EHCI)

- **부품 (Q10)**: VIA VT6202 가 그 시절 카드 · 데이터시트를 못 찾아 후속 **VT6212 r1.06** 값으로 — F0·F1 = UHCI 1106:3038 (INTA/INTB) · F2 = EHCI 1106:3104 (INTC) ·
  rev 60h · 포트 4 (HCSPARAMS 00002204h) · CAPLENGTH 10h · HCIVERSION 0100h · HCCPARAMS 00006872h.  VT6202 실물 = EHCI rev 51h (2 차 출처) · XP SP3 기본 드라이버가
  VIA EHCI 3104 rev 51 · UHCI 3038 을 이름으로 앎.  흔했던 NEC µPD720100 은 보조가 OHCI (기각).
- **E1·E2** (§usb2-card): `src/guest/pci/usb2_card.c` (빈 확장 슬롯 = 끝에서 첫 빈 자리 · F0 헤더 80h) + `src/guest/usb/ehci.c` — 레지스터 · CONFIGFLAG/PortOwner 로
  보조 UHCI 에 다시 꽂기 · FRINDEX G 시계 · 동기 QH/qTD 걷기 · 주기 목록 QH (프레임당 한 번 · iTD 는 §usb-iso · siTD 건너뜀) · IAA 즉시.  노브 `EHCI_TRACE=1`.
- **E3** (§usb-hs): 카드 포트의 USB 디스크 = 고속 (bcdUSB 2.00 · 벌크 512 · qualifier · other-speed) · 속도 = 포트가 정함.  HID 는 보조 UHCI 로.
- **E4 Setup**: Machine ▶ Integrated Peripherals «USB 2.0 Card» (`usb2_card = on`) · Devices ▶ USB Configuration 포트 5-8 = 카드 포트 1-4 (`usb_port5…8` · 입력 싱크 · HID/MSC 표 8) ·
  보드 포트 · 카드 포트가 둘 다면 소제목 둘.
- **E5** (§usb2-snap): 스냅샷 로드 뒤 장치를 PortOwner 쪽 · 그 속도로 다시 놓음.
- 확인: SeaBIOS EHCI → 고속 디스크 → FreeDOS 부팅 (`p4/e1-card.ini`) · **XP SP3 기본 드라이버** (`p4/e6-xp-usb2.ini` — VIA USB Enhanced Host Controller · Rev 5 or later UHCI ×2 ·
  고속 디스크 · xcopy 1390 파일 · 마우스 = 보조 UHCI) · 스냅샷 왕복.
- HV 축: EHCI 레지스터는 MMIO (BAR0).

## 7B. S — 온보드 소리 CT5880 + STAC9708T

- **부품 (Q11)**: ★CT5880 의 «AC'97 호환» 은 **코덱 층** 얘기 — 컨트롤러는 Ensoniq AudioPCI 계열 (ES1371/ES1373 · 1274:5880 rev 02) 로 ICH2 AC'97 (8086:2445) 과 다르고
  XP 드라이버도 다르다 (`es1371mp` vs `ac97intc`).  공유되는 것은 코덱 모듈.  코덱 = STAC9708T (벤더 7Ch=8384h 7Eh=7608h · AC'97 2.1).
- **S1** (§ac97-codec · `src/guest/sound/ac97_codec.{c,h}` — 컨트롤러와 따로 · 나중 ICH2 AC'97 도 씀): 데이터시트 Table 8 · §4.4 · ★**VRA 없음** (48 kHz 고정 —
  샘플률은 CT5880 SRC) · 확장 ID 0080h (SDAC → 4 스피커 조건) · 표·본문 엇갈림 셋 (04h · 38h · 2Ah) 은 파일 머리에 판단.  `[AC97-SELFTEST]` (디버그 빌드).
- **S2** (§ct5880 · `src/guest/sound/ct5880.{c,h}` · 허브 버스 0Ah): 레지스터 전부 (ES1373 r1.8 · ES1371 r1.1) · SRC RAM (배치·비율 = Linux `ens1370.c`) · 코덱 포트 ·
  DAC1/DAC2 재생 (G 시계 48 kHz 프레임마다 SRC 비율로 DMA · 선형 보간) · 샘플 카운터 인터럽트 · 녹음 (코덱 1Ah 선택대로 Mic / Line (호스트 잭 · 녹음 동안만) ·
  CD (`sb16_rec_tap_take`) · Stereo/Mono Mix · 1Ch 이득 · 마이크 +20 dB) · UART (송신만 → MIDI Out 슬롯) · 4 스피커는 앞 두 채널로 접음.
  - §src-state: SRC 상태 비트 18:16 을 읽을 때마다 000b/001b 로 번갈아 (Linux 코덱 접근이 «state 0» 대기로 헛돌던 것).
  - 케이블 규칙: CD · Mic · Line 은 Blaster 가 꽂혀 있으면 그 카드 것, 없으면 이 칩 것 (`ct5880_connect`).
  - **안 함**: DOS legacy 트랩 + NMI (SB 호환 = 레지스터 18h 트랩 + SERR# = NMI + TSR — VMM 에 NMI 주입 길이 없고 DOS TSR 없이 시험 불가) → DOS 소리는 SB 카드 슬롯.
  - 노브 `CT5880_LEVEL=1` (초당 최대값) · `CT5880_TRACE=<n>`.
- **S3 Setup**: Machine ▶ Integrated Peripherals ▶ «Onboard Audio» (i845 보드에서만 · `[audio] onboard_audio` 기본 on) · Devices ▶ Audio Configuration 맨 위
  «Onboard Audio (Creative CT5880)» — Mic In / Line In (`onboard_mic_in` 기본 auto · `onboard_line_in` 기본 none).  켰을 때만 묶음이 생긴다 (페이지를 다시 짓는다).
- **S4** 스냅샷: 재생 중 저장 → 로드 → 재생 이어짐.
- 확인 (XP SP3 기본 드라이버 «Creative AudioPCI (ES1371,ES1373) (WDM)» · «Creative Sound Blaster PCI»): 시작음 · wav · 녹음기 마이크 (XP 기본 부스트로 꽉 참 —
  계산대로) · MIDI «Creative Sound Blaster MPU-401» → FluidSynth.  ★XP 가 새 소리 장치를 처음 볼 때 설치가 두 단계 (재부팅 뒤 끝남 — 우리 결함 아님).
  남은 것 = §0.3 의 3.

## 8. M — 클래스 활성화 · XP · 하이브리드

- **M0** (§nm-pv · §disk-sizes · §0.1 12-05): CLASSES «Pentium 4 Class» · i845 · voodoo3_2k_pci 의 hidden 해제 · Setup ▶ Machine 탭 (Machine Class 연대순 셋 · Board & BIOS
  «Generic i845 · Intel 845/ICH2 · SeaBIOS» · Processor «Pentium 4 · 2400 MHz») · §chipset-label.  POST 표 = §sysconfig-600pg.
- **M1 XP** — 매체 **XP Professional SP3 한국어 x86** (`experiments/lib/xpmedia/winXP_Professional_SP3_Korean_x86.iso` · 라이브러리 디스크 xpmedia · ini
  `secondary_master = cd xpmedia:/winXP_Professional_SP3_Korean_x86.iso` 꼴 · 제품 키 = 같은 이름 .txt · 매체에 HALAACPI/HALMACPI/HALACPI).  86Box 에 이 보드가
  없으므로 우리에서 직접 설치 (`install_on_86box_first` 의 예외).  설치 ini `p4/m1-xp.ini` · 마스터 `XPPRO-SP3-KOR-i845.osad` · 부팅 ini `p4/xp-hd.ini`.
  HAL = `acpiapic_up` (ACPI Uniprocessor PC) · WMIC «Intel(R) Pentium(R) 4 CPU 2.40GHz» · ACPI S5 · S3 (DESIGN-POWER-MANAGEMENT).  반가상 판 마스터
  `XPPRO-SP3-KOR-i845-viostor` (DESIGN-PARAVIRT-DEVICES).
  - ★시험 요령: 스냅샷은 디스크를 안 싣는다 — 저장 뒤 게스트가 돌면 디스크가 어긋난다 → 콘솔 `open` → `snap` → 그대로 `stop`.  블루스크린은 `RESET_FREEZE=1` 로 읽고
    등록 안 된 MMIO 폴링은 `STUB2_WHY` 로.
- **M2 하이브리드** — 정본 엔진 = HYBRID (DESIGN-HYBRID).  XP 측정 · 판정 · 비용은 DESIGN-HYBRID §5 · DESIGN-WINDOWS-PORT 에 있다.

---

## 9. 갈래를 가로지르는 것

- **스냅샷**: `pci_inventory_hash` 가 바뀌면 옛 스냅샷 거부 — 1997 머신 자산에 영향이 가는 변경은 바이트 그대로를 지켰다 (P0 'PCI ' 16 레코드 · VRAM 4 MB 이하 · USB 크기별).
- **HV 축 exit 예산**: 새 장치마다 «HV 에서 무엇이 exit 하나 · coalesced 가능한가» (DESIGN-HV-EXITS 측정법).
- **검증 범위**: 바꾼 경로만 · CPU/JIT 를 건드렸을 때만 gate-quick.
- **오라클 규약**: V · S 는 86Box 포팅 → 86Box 일치만으로 닫지 않는다.  U · C · P · A · E 는 86Box 축이 없다 → 스펙 · QEMU · Bochs · 실 ROM · HV(호스트).
- **WHPX**: A (APIC · CPUID) · C (CPUID · MSR) · V (MMIO · RAM FIFO) 는 WHPX 에도 같은 처리 — DESIGN-WINDOWS-PORT.

---

## 10. 갈래 밖 — 실행 엔진 사실 (리눅스 · XP 점검에서)

리눅스 ISO (TinyCore 17.1 · Debian 12 i386) 로 i845 · 90s 를 HV · JIT 에서 돌리며 고친 것과 XMM 상주.  시험 마스터: `p4/a-tinycore.ini` · `a-tinycore-usb.ini` ·
`a-debian.ini` (설치) · `a-debian-hd.ini` (`DEBIAN12-i845.osad` · root/osa).

### 10.1 리눅스 점검 (A-OS)

- 지금: TinyCore · Debian 설치 · 설치본 모두 HV · JIT 에서 셸/로그인 — 인터럽트 전부 IO-APIC (timer 2-edge · acpi 9 fasteoi · PIRQ → GSI 16+) + LOC · systemd 실패 0 ·
  DHCP · `apt-get update` · `reboot` (8042 FE → CF9) · `poweroff` (S5).
- §atapi-dma — DMA PACKET (Bochs bmdma_read_sector (ATAPI) 꼴 · 끝 규칙 = 86Box sff_bus_master_dma) · 데이터 아웃 DMA (MODE SELECT) 는 없음.  (리눅스 libata 가 16 의 배수
  ATAPI 명령을 DMA 로 보내 31.5 초 멈췄다.)
- §gesn — ATAPI 4Ah GET EVENT STATUS NOTIFICATION (폴링 · 매체 부류 · MMC/QEMU 꼴 — ★86Box 는 길이 LE · 바이트 5 가 MMC 와 다름) · ALLOW_UA 에 46h.
  52h READ TRACK INFORMATION 은 보류 (86Box 원본 결함이 보이고 리눅스는 READ TOC 로 넘어감).
- §pf-inval — `pg_deliver_fault` (JIT #PF 전달 단 한 곳) 가 cr2 를 INVLPG 처럼 무효화 (소프트 TLB 는 캐시된 권한만 보므로 «가짜 폴트» 뒤 되풀이 #PF 가 끝없었다).
- §pse-split — 4 MB PSE 페이지를 4 KB 조각으로 TLB 에 (프레임 = PDE 베이스 | 오프셋 · `large` 표지 · PDE 의 D 를 쓰기 때 세움) · 창 폴트 분류 `pte_a || large`.
  시험 `psesplit` (tools/tests/cpu/pm).  TinyCore 부팅 실효 클럭 9–13 MHz → 242–355 MHz.
- §pf-cost — 측정 도구 `tools/tests/cpu/pm/pfcost.c` (`cpu/pfcost-rm.ini` · 페이지 폴트·INVLPG·PTE 쓰기·A/D 한 바퀴의 호스트 ns).  링 0 표본 도구 `R0_PROF` (DEBUG-INFRA §5).
- §x87-always — 창 안에서 호스트 x87 = 게스트 x87 · 이미지는 내보내기/들여오기로만 (정본 docs/cpu/DESIGN-JIT-X87.md · 계약 검사 `tools/check-x87-users.sh`).
- §again-if0 — REP 원소 되돌기 · `loop $` 가 IRQ 초인종을 IF=0 에서 보고 나가지 않는다 (측정 도구 `tools/tests/cpu/real/repirq.c`).
- §split-owner — 장치 TLB 항목은 읽기 주인 ≠ 쓰기 주인이면 영역을 안 든다 (페이서 §win-pace 가 쓰기도 가져가 Debian JIT 텍스트 글꼴이 chain-4 꼴로 흩어지던 것).
- 리눅스가 HV 에서 «tsc: Unable to calibrate against PIT» → PM 타이머로 보정 (값은 맞음): pit_calibrate_tsc 는 10 ms 동안 포트 61h 읽기 1000 바퀴가 필요한데 HV 는
  포트 읽기 하나가 exit (~10 µs).  JIT 은 «Fast TSC calibration» (§io-ns).  → Q1 (f) 와 같이 본다.
- `prun cmd` 는 US 배열 Shift 글자를 넣는다 (`| & $ ( ) …`).
- 안 고침 (실기와 같음): `acpi PNP0A03:00: fail to add MMCONFIG` (i845 엔 MMCONFIG 없음) · ATA IDENTIFY 일련번호 접두 `UEFI-DOS` (사용자 판단).

### 10.2 XMM 상주 (C2 뒤 · 사용자 설계 11-28)

- 측정 (§simd-meter · 노브 `SIMD_METER=1`): 이 시대 SSE 는 D3D 런타임 (DX7 PSGP) 쪽 — dxdiag D3D 시험 한 판에 SSE 위임 660 001 회 (결정적) · Q2 Glide · Win98 바탕화면 0.
  위임 하나 ~1 000 사이클 (진입 · 퇴장 · 게이트) 이었고 틈의 99.5 % 가 상주로 없어질 몫이었다.
- R0 (§xmm-r0): 진입의 호스트 XMM 대피를 뺐다 — 블록 호출 계약 (§jit-abi: 블록과 블록이 부르는 SysV 헬퍼는 XMM 을 다 깰 수 있다 · `jit_call_block` asm 의 XMM
  clobber 목록 · asm 안의 call 은 gcc 에게 call 이 아님) · 퇴장은 호스트 MXCSR 만 되돌림.
- R1 (§xmm-res): `jit_cpu_t.xmm_res` — 진입은 상주면 무 · 퇴장 무.  내리기 가드 = 번역 코드가 C 로 들어가는 모든 자리 (asm `je_xmm_guard` · C 첫 문장
  `JIT_XMM_GUARD[_C]` · 블록 복귀 · ★드라이버 복귀 · VM 안 #PF).  게이트 · 진입 · 퇴장 · 내리기 = `target("general-regs-only")`.  XSAVE init 최적화면 XMM = 0 (§xmm-init).
  함정 셋: `"+D"(cc)` (블록이 RDI 를 씀) · `jit_fpu_settle` 의 memcpy 가 xmm 을 씀 · 진단 memcmp 가 libc 로 감 → 정수 비교.
- R2 (§xmm-r2): 16 B 를 막던 x87 시절 폭 목록 셋 (잔류 꼬리 스텐실 · `jit_mem_b_form_ok` · 파일 판 EA 머리 `jit_emit_fast_ea_head_live`) 을 넓혀 16 B SSE 피연산자가
  인라인 빠른 길을 탄다.  정렬 폼은 A 판 (정렬 검사 통과).  ★곁 결함: 정렬 #GP(0) 를 «게스트 선형 주소» 로 본다 (staging 갈래가 16 정렬 버퍼를 줘 숨었다).
- R3 (§xmm-r3): FWAIT · FNCLEX 게이트를 general-regs-only 로 · 흔한 길은 안 내림.  BULK_COPY_RAW 는 저장/복구 그대로 (§0.1).
- §sse-fast: `xmm_res ≠ 0` ⇔ «실려 있고 그때 게이트가 GO» (CR0·CR4·MXCSR 는 C 에서만 바뀌고 C 입구는 모두 먼저 내린다) → 레지스터 꼴은 머리
  `push rcx ; mov ecx,[rbp+xmm_res] ; jrcxz SLOW ; pop rcx ; jmp` 뒤 곧 게스트 바이트 · 느린 팔 = `jit_helper_sse_gate_load`.
- §sse-mem: 메모리 꼴 (simd_p/s/pi/si) = MMX 메모리 꼴과 같은 잔류 꼴 (집·플래그 산 채로 · 포인터 RSI · 머리 `sse_head` · 주소 뒤 `sse_reload_r`) · 잔류 판의 정렬 검사는
  `test sil, 15` (AL 은 게스트 EAX 의 집).
- §simd-cost (simdcsem · 실모드 · 같은 명령 64 × 20 000 · §host-mark): 지금 addps 3.16 ns · paddd 3.29 · movaps 읽기 7.2 · movups 6.3 · MMX 2.63 · 정수 0.36.
  dxdiag: C 게이트 6 839 회 (상주 아닐 때만) · D3D «모든 테스트 성공».
- §guard-sse: asm 가드 (스텁 몸 · 장치 썽크) 는 **부품에 SSE 가 있을 때만** 굽는다 (`g_xmm_guard_on`) — 모드 X 그리기는 썽크를 초당 ~1600 만 번 지나 가드 한 줄이
  ~0.7 %.  ★P4 머신은 가드가 남는다 (장치 쓰기가 잦은 부하에서 ~0.7 % 가능 — 줄이려면 실림 때 썽크를 다시 굽는 꼴).
- 노브: `SIMD_METER=1` · `XMM_CHECK=1` (상주 중 깨짐 → 멈춤) · `XMM_RES=0` (퇴장마다 내림 — A/B · 옛 꼴).

---

## 11. 열린 관측 (원인 미확인 · 확인 못 한 것)

- U: 이름으로 고른 **실제 호스트 장치** 경로 (dev-box 는 /dev/input 을 못 읽어 (auto) 뿐 · uinput 시험은 root) — 실기나 sudo 판에서 · 키보드 둘을 두 포트에 동시에 ·
  EP0 단계 사이 저장 · HID 큐 찬 채 저장 · XP/2000/ME 의 USB 1.1 저장소.
- V: 24 bpp · 2X · PLL 재생률 · 크로마 키 · YUV · 확대/쌍선형 (탄 판 없음) · V3 ICD (`3dfxOGL.dll`) 길 · Bochs 축 대조 · 필터 01/10 실기 모양 · DDC 실제 읽기 ·
  I/O BAR 워드 접근 · CR11 vsync IRQ · strapInfo 실값 · 2D 블릿 도중 저장 · HYBRID 전환을 낀 저장.
- P: TSEG/H_SMRAM · Win98 이 `$PIR` 로 IRQ 를 조정하는지 (IRQ Steering 탭) · ICH2 UHCI 핀 실기 대조 · Win98 IDE «기본값 = 기본 채널만» 이 INF 규칙인지 (실기 대조 없음).
- C: XP 가 NX 없는 Northwood 에서 PAE 커널을 고르는지 · CLFLUSH 의 없는 페이지 #PF.
- A: XP 바탕화면 유휴에 포트 379h (LPT1 상태) 읽기 초당 ~3–9 천 (폴링) — HV 에선 exit · 다음 HV 비용 후보.
- E · S: §0.3.
