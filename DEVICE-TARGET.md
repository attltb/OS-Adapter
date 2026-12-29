# 구현된 장치 현황

게스트가 보는 기계(레거시 BIOS PC)에서 **지금 구현되어 있는 것만** 적는다.  기준은 코드
(`src/guest/`)이고, 계획·제외 목록은 두지 않는다.  2026-12-08 코드 기준.

## 머신 (보드)

| 클래스 | 보드 (`machine`) | 칩셋 · 버스 | 설계 |
|---|---|---|---|
| Pentium II Class (PII 300 · 1997) | `90s` Generic i440FX (SeaBIOS) · `p65up5` ASUS P/I-P65UP5 (실 Award) | i440FX + PIIX3/PIIX4 · PCI + ISA | — |
| 486 Class (486DX2-66 · 1992) | `486vlb` Generic 486 VLB (SeaBIOS) · `vli486sv2g` ASUS VL/I-486SV2GX4 (실 Award) | SiS 85C471 · VLB + ISA (PCI 없음) | [DESIGN-486-CLASS](docs/device/DESIGN-486-CLASS.md) |
| P4 Class (P4 2.4 GHz Northwood · 2002) | `i845` Generic i845 (SeaBIOS) | i845 MCH + AGP + ICH2 · LAPIC + IOAPIC · PCI + ISA | [DESIGN-P4-CLASS](docs/device/DESIGN-P4-CLASS.md) |

보드가 버스를 정하고, 카드는 그 버스 것만 고를 수 있다 (`tools/devspec.py`).

## 칩셋 · 마더보드

PCI 칩 (i440FX · PIIX) 은 Pentium II 보드, i845 · ICH2 는 P4 보드, SiS 471 은 486 보드에만 있다.

| 장치 | 코드 | 구현 범위 |
|---|---|---|
| SiS 85C407/85C471 (486 VLB 코어 로직) | `chipset/sis471.c` · `chipset/shadow.c` | 22h/23h 색인 레지스터 · 섀도 RAM (C0000–FFFFF, 32 KB 단위) · 포트 92h 디코드.  DRAM 뱅크 · SMRAM · 캐시 · ISA 클럭은 값만 저장 |
| i440FX PCI/메모리 컨트롤러 (82441FX, 00:00.0) | `pci/i440fx.c` | PCI 설정 공간 · PAM(섀도 RAM) · SMRAM · DRB.  주소 라우팅은 EPT/NPT 페이지 권한으로 낸다 |
| PIIX3 PCI-ISA 브리지 (82371SB, 00:01.0) | `pci/piix3.c` · `pci/pci_irq.c` | PIRQ 라우팅 · ELCR · APM/SMI · ISA 디코드 |
| PIIX3 IDE (82371SB, 00:01.1) | `pci/piix3_ide.c` | 채널 디코드 · 버스 마스터 DMA (SFF-8038i) |
| i845 MCH + AGP 브리지 (82845, 00:00.0 · 00:01.0) | `pci/i845.c` · `pci/board_i845.inc` | PAM · SMRAM · AGP 어퍼처 + GART.  ESMRAMC 의 H_SMRAM · TSEG 는 없음 |
| ICH2 (82801BA) | `pci/piix3.c` · `piix3_ide.c` · `piix3_usb.c` · `piix4_acpi.c` 의 ICH2 갈래 | LPC · IDE · UHCI 둘 (1F.2 · 1F.4) · ACPI · 허브 버스 배선 |
| UHCI USB (PIIX3 00:01.2 · ICH2) | `pci/piix3_usb.c` · `usb/uhci.c` · `usb/usb_core.c` | 컨트롤러 인스턴스마다 레지스터 · 프레임 · 스케줄 |
| USB 2.0 PCI 카드 (VIA VT6212 — UHCI 둘 + EHCI) | `pci/usb2_card.c` · `usb/ehci.c` | EHCI 레지스터 · 컴패니언 라우팅 · 주기/비동기 스케줄 |
| USB 장치 | `usb/usb_hid.c` · `usb/usb_msc.c` · `usb/usb_ports.c` · `usb/usb_auto.c` · `usb/usb_host.c` | HID 키보드 · 마우스 (부트 프로토콜) · 대용량 저장 (Bulk-Only + SCSI 디스크) · 실행 중 꽂고 빼기 (§usb-live) · 꽂힌 USB 저장장치 자동 (§usb-auto) · 이 컴퓨터의 USB 장치 통째로 (§usb-pass · 소리 · 웹캠 = §usb-iso) |
| Local APIC · I/O APIC | `irq/lapic.c` · `irq/ioapic.c` · `irq/apic_bus.c` · `irq/gsi.c` | P4 보드.  LAPIC 타이머 · IOAPIC 24 핀 |
| §vapic (TPR 패치 · QEMU kvmvapic 포팅) | `irq/vapic.c` · `irq/vapic/` | HV 축의 TPR 접근을 패치된 ROM 으로 |
| MSI-X | `pci/msix.c` | virtio · IVSHMEM |
| PIIX4 ACPI (82371AB, 00:01.3) | `pci/piix4_acpi.c` · `acpi/acpi_build.c` · `pm/s3.c` · `pm/s4.c` | PM 타이머 · SCI · 전원 버튼/끄기 · SMBus + SPD EEPROM · S3(Suspend-to-RAM) 진입·복귀 · S4(Hibernate) 진입 · ACPI 표 생성 (i845 는 `dsdt_i845.dsl`) |
| 8259A PIC × 2 | `pic/pic.c` | 마스터/슬레이브 · ELCR 연동 |
| 8254 PIT | `pit/pit.c` | 3 채널 소프트웨어 에뮬레이션 (CH0 → IRQ0, CH2 → PC 스피커) |
| 8237 DMA × 2 | `dma/dma.c` | 8/16 비트 채널 · 캐스케이드 · 자동 재시작 · 페이지 레지스터 |
| CMOS/RTC (MC146818) | `cmos/cmos.c` | RTC · CMOS RAM · 주기 인터럽트 |
| A20 / 포트 92h | `a20.c` | A20 게이트 · 빠른 리셋 |
| 외부 FPU IRQ (#FERR) | `extfpuirq.c` | 포트 0xF0 → IRQ13 해제 |
| SMM | `smm.c` | SMI# 진입 · SMRAM 겹치기 · RSM |
| 시스템 BIOS 플래시 (SST 29EE010) | `bios/sysflash.c` | 실 BIOS(Award, p65up5) 가 쓰는 플래시 쓰기 |
| fw_cfg | `fw_cfg/fw_cfg.c` | QEMU 식 고전 프로토콜 (0x510/0x511) — SeaBIOS 가 읽는다 |

## 입출력 포트

| 장치 | 코드 | 구현 범위 |
|---|---|---|
| Winbond W83877F 슈퍼 I/O | `port/superio.c` | 설정 레지스터 · 아래 포트들의 주소·IRQ·모드 배치 (p65up5 구성) |
| 16550A UART (COM1/COM2) | `port/com.c` | 레지스터·FIFO·IRQ.  꽂는 장치는 아래 «호스트 시리얼 포트» 하나 (시리얼 마우스·모뎀 모델은 없다) |
| 호스트 시리얼 포트 (COM1/2 에 꽂는 것 · `com1 = host_serial` · `com1_host_port`) | `port/com_pass.c` · `host/com_host.c` · `host/win/com_host_win.c` | 이 컴퓨터의 COM · USB-시리얼 어댑터를 게스트가 혼자 쓴다 · 속도·데이터 비트·패리티·break · DTR/RTS ↔ CTS/DSR/DCD/RI · 뽑았다 꽂으면 다시 이어짐.  기본값 `(none)`.  DESIGN-SERIAL-LPT §9 |
| 패러럴 포트 (SPP + ECP) | `port/lpt.c` | **포트까지.**  SPP · ECP(ECR · 16 바이트 FIFO) · EPP 디코드 폭.  연결 장치는 아래 프린터 하나 |
| Epson ESC/P 2 도트 프린터 (LPT1 에 꽂는 것 · `lpt1 = dot_matrix`) | `port/prt_escp.c` · `prt_pdf.c` | 86Box 모델 포팅 (텍스트 · ESC * · **ESC . 래스터는 우리 것**) · **LPT1 기본값** · 작업 하나 = 머신 폴더 `PRINTOUT/PRINTnnnn.PDF` (5 초 쉬면 작업 끝) 또는 호스트 프린터 (CUPS 큐 · IPP Everywhere · USB — IPP-over-USB / 프린터 클래스 PWG·PDF·PCL·PS).  DESIGN-SERIAL-LPT.md §8 |
| i8042 PS/2 컨트롤러 + 키보드 + 마우스 | `kbd/i8042.c` | 키보드 · PS/2 마우스 (IntelliMouse 휠 포함) |

## 저장 장치

| 장치 | 코드 | 구현 범위 |
|---|---|---|
| ATA 하드디스크 | `disk/ata.c` · `disk/disk.c` · `disk/disk_pool.c` | PIO · 멀티워드 DMA · 이미지 디스크 (공유 풀 `disks/` · `$OSA_POOL`) + 패스스루 디스크 ([DESIGN-GUEST-DISK](docs/platform/DESIGN-GUEST-DISK.md)) |
| ATAPI CD-ROM | `disk/ata.c` · `disk/cd_backend.c` | ISO · CCD 등 이미지와 실 드라이브 · 실행 중 교체 · CD-DA 재생 (`sound/cdda.c`) · 서브채널 (`.sub` · 2448 바이트 `.mdf` · 없으면 TOC 로 Q 생성 · §cd-subq) |
| DVD-ROM 드라이브 (`cd_model = dvd`) | `disk/ata.c` | GET CONFIGURATION · READ DVD STRUCTURE · 큰 이미지 · CSS 없음 |
| 호스트 CD/DVD 드라이브 연결 | `host/disk_optical.c` | `/dev/sr*` · 내장 · USB · 데이터 + 음악 + 여러 세션 · 드라이브도 켠 채로 꽂고 뽑기 (§cd-live) |
| 실물 디스크로 명령 통과 (`cd_model = writer`) | `disk/cd_pass.c` · `host/optical_dev_linux.c` · `host/win/optical_dev_win.c` | CD-R/RW · DVD-RW 굽기 · 지우기 · 원시 섹터 · 서브채널 — 확인은 가상 드라이브까지 (§cd-pass) |
| 82077AA 플로피 컨트롤러 | `disk/fdc.c` | 드라이브 4 대 · DMA 채널 2 · IRQ6 |
| VirtIO 블록 (`virtio_blkN`) | `virtio/virtio_blk.c` · `virtio/virtio_pci.c` | 위치마다 PCI 장치 하나 · 요청 큐 하나 · 디스크 층은 ATA 와 같음 |
| VirtIO SCSI (`virtio_scsiN`) | `virtio/virtio_scsi.c` · `disk/mmc.c` | 컨트롤러 하나 · 타깃 4 · HDD (SBC) · CD/DVD (MMC) |

## 비디오

| 장치 | 코드 | 구현 범위 |
|---|---|---|
| VGA 코어 | `vga/vga_regs.c` · `vga_mem.c` · `vga_render_gfx.c` · `vga_raster.c` | 전체 VGA 레지스터 · 텍스트 · planar/CGA/chain-4/Mode X · 줄 단위 래스터 스캔아웃 |
| Standard VGA (`std` — Bochs DISPI VBE) | `vga/vbe.c` | VBE 3.0 · 8~32 bpp LFB |
| Cirrus Logic GD5446 | `vga/cirrus_gd54xx.c` · `vga/vbe.c` | 확장 레지스터 · BitBLT · HW 커서 · 비디오 오버레이 창 |
| S3 Trio64 | `vga/vbe.c` · `vga/s3_accel.c` | 확장 레지스터 · Enhanced Commands(8514/A 계열) 가속 · HW 커서 |
| S3 ViRGE/DX | `vga/vbe.c` · `vga/s3d_3d.c` · `vga/vbe_render.c` | S3D 2D 블리터 · 3D 엔진(선·삼각형) · 스트림 프로세서(오버레이) · HW 커서 |
| 3dfx Voodoo3 2000 (PCI · P4 클래스 기본 카드) | `vga/banshee.c` · `vga/voodoo/` | Banshee/Voodoo3 카드 층 — [DESIGN-P4-CLASS](docs/device/DESIGN-P4-CLASS.md) §4 |
| Bochs Display (`bochs_display` — VGA 없음) | `vga/vga_device.c` · `vga/vbe.c` | 기본 카드의 DISPI 프레임버퍼 · 자기 VBIOS |
| VMware SVGA II (`vmware_svga` · 2D) | `vga/vmsvga.c` · `vga/vga_device.c` | 기본 카드 + SVGA 레지스터 (BAR0 I/O) · VRAM 16 MB (BAR1) · 명령 FIFO (BAR2) · RECT_FILL/COPY · HW 커서 · QEMU 의 VMware VBIOS — [DESIGN-PARAVIRT-DEVICES](docs/device/DESIGN-PARAVIRT-DEVICES.md) X3 |
| VirtIO VGA (`virtio_vga`) | `virtio/virtio_gpu.c` · `vga/vga_device.c` | virtio-gpu 2D + VGA · 3D = VirGL · Venus (`VGPU_3D`, 호스트 virglrenderer) — [DESIGN-PARAVIRT-DEVICES](docs/device/DESIGN-PARAVIRT-DEVICES.md) |
| IBM VGA (ISA) | `vga/` VGA 코어 | 486 보드의 기본 카드 — 확장 없는 VGA |
| S3 Trio64 (VLB) | `vga/vbe.c` · `vga/s3_accel.c` | PCI Trio64 와 같은 칩 · 486 보드 (VLB) |
| Cirrus Logic GD5428 (VLB) | `vga/cirrus_gd54xx.c` | GD5446 과 같은 코드의 5428 분기 · 486 보드 (VLB) · 5428 모드 표 |
| 보조 비디오 카드 (`video2` — 듀얼 모니터) | `vga/vga_device.c` · `vga/vga_route.c` · `render/` | Cirrus GD5446 · S3 ViRGE/DX (PCI 보드만) · Win98 다중 모니터 · 둘째 출력 (DRM 둘째 커넥터 · SDL 둘째 창) 또는 출력이 하나면 핫키 전환 · 스냅샷 · [DESIGN-DUAL-HEAD](docs/device/DESIGN-DUAL-HEAD.md) |
| 모니터 PnP (EDID · DDC2B) | `vga/ddc.c` | I²C EEPROM 0x50 · 내장 EDID 1.3 또는 파일 · Cirrus SR8 · ViRGE E8h/MMFF20 · VBE 4F15h (Cirrus · ViRGE) · 카드마다 |
| 3dfx Voodoo 1 / 2 애드온 (SLI) | `vga/voodoo.c` · `vga/voodoo/` | 86Box 코어 · x86-64 재컴파일러 · 패스스루 · 스냅샷 · DESIGN-DEVICE-OPTIONS §1.2.1 |
| Glide · Mesa GL 패스스루 (`addon3d = glide_pt` — 카드 아님) | `glidept/` | 게스트 GLIDE2X.DLL · OPENGL32.DLL (qemu-3dfx 포크) → 자기 IVSHMEM (1AF4:4750) → 호스트 GPU · [SPEC-GLIDE-PT](docs/device/SPEC-GLIDE-PT.md) |
| 비디오 BIOS | — | 열린 SeaVGABIOS(기본) 또는 카드의 실 VBIOS |

## 사운드

| 장치 | 코드 | 구현 범위 |
|---|---|---|
| Sound Blaster 16 | `sound/sb16.c` | DSP 4.05 · CT1745 믹서 · 8/16 비트 DMA · 직접 DAC · SB-MIDI · **녹음 (ADC)**: Mic In · Line In 단자 ← 호스트 입력 (아래 «오디오 입력») · 믹서 입력 스위치 · 입력 이득 · 직접 ADC (20h) · 카드 자신의 CD · FM (MIDI) 도 녹음.  마이크 AGC 없음 |
| Sound Blaster Pro 2 (`soundN = sbprov2`) | `sound/sb16.c` | DSP 3.01/3.02 · CT1345 믹서 · 8 비트 · 믹서 0Eh 스테레오 · 출력 필터 · OPL3 · MPU-401 없음 · 녹음 (0Ch 입력 선택 = 마이크 · CD · 라인) |
| Sound Blaster AWE32 · AWE64 (`soundN = sbawe32 · sbawe64`) | `sound/emu8k.c` · `emu8k_core.c` | SB16 부분 (녹음 포함) + EMU8000 · DRAM 0–28 MB · 점퍼식 (PnP 없음) · 롬은 사용자 폴더 |
| Gravis UltraSound 클래식 · 3.7 (`soundN = gus · gusv37`) | `sound/gus.c` | GF1 32 보이스 · DRAM 256 KB–1 MB · DMA · 타이머 · ICS2101 (MAX · ACE · NMI · 녹음은 없음) |
| Creative CT5880 (AudioPCI 97) + STAC9708 AC'97 코덱 — P4 보드 온보드 (`onboard_audio`) | `sound/ct5880.c` · `sound/ac97_codec.c` | ES1373 계열 레지스터 · DAC · ADC · 코덱 레지스터 |
| OPL3 FM | `sound/opl3.c` · `sound/nuked_opl3.c` | Nuked OPL3 · 0x388 AdLib 포트 겸용 |
| AdLib (`soundN = adlib`) | `sound/sb16.c` | 블라스터 없는 FM 카드 |
| MPU-401 (UART 모드) | `sound/mpu401.c` · `sound/midi_fluid.c` | GM 합성은 FluidSynth + SoundFont |
| Roland MT-32 · CM-32L (`midi_out = mt32 · cm32l …`) | `sound/midi_mt32.c` | Munt · 롬은 사용자 폴더 · UART 뿐 |
| Roland SC-55 v1.00–2.00 · mk2 (`midi_out = sc55_*`) | `sound/midi_sc55.c` | Nuked SC-55 · 롬은 사용자 폴더 |
| PC 스피커 | `sound/pcspk.c` | PIT CH2 게이트 · 포트 0x61 · 공용 오디오 믹서 출력 |
| 오디오 출력 | `sound/audio.c` · `host/alsa.c` · `host/win/wasapi.c` | 모든 소리 장치를 섞어 호스트 ALSA (윈도우 박스 러너는 WASAPI) 로 |
| 오디오 입력 (§audio-in) | `host/alsa.c` | 카드 단자 (Mic In · Line In) 마다 호스트 캡처 장치 — Setup ▶ Audio ▶ 카드 Settings (Mic In 기본 (auto) = Host Audio ▶ Microphone · Line In 기본 (none)).  게스트가 녹음하는 동안만 연다 · 두 단자가 같은 장치면 한 번 연다.  시험 `tools/sb16rec-run.sh` |

## 네트워크

| 장치 | 코드 | 구현 범위 |
|---|---|---|
| NE2000 PCI (RTL8029AS, 10EC:8029) | `net/ne2k.c` | DP8390 레지스터 전체 · 32 KB 온칩 메모리.  호스트 쪽은 slirp(사용자 모드) 또는 브리지 · IPX 터널 |
| Novell NE2000 ISA (`nic1 = ne2k`) | `net/ne2k.c` | 같은 칩 · 점퍼식 포트 (300h–360h) · IRQ (기본 3) · 486 보드 |
| VirtIO Network (`nic1 = virtio_net`) | `virtio/virtio_net.c` | 받기 · 보내기 큐 · MAC · STATUS · 오프로드 없음 · 같은 호스트 백엔드 |

## 그 밖 (반가상)

VirtIO 장치는 모두 Machine ▶ Board & BIOS ▶ VirtIO (`[ports] virtio = on`) 아래에서만 선다 (PCI 보드).

| 장치 | 코드 | 구현 범위 |
|---|---|---|
| VirtIO RNG (`virtio_rng`) | `virtio/virtio_rng.c` | 요청 큐 하나 — 호스트 난수 |
| IVSHMEM (`[ports] ivshmem = plain · doorbell`) | `ivshmem/ivshmem.c` | 1af4:1110 · BAR2 공유 메모리 · doorbell 은 MSI-X |

## 디버깅

| 장치 | 코드 | 구현 범위 |
|---|---|---|
| 포트 0x80 | `dma/dma.c` | DMA 여분 페이지 레지스터로 읽고 쓴다 (POST 코드 포트 자리) |
| 게스트 디버그 포트 (0xE9 계열) | `debug/guest_debug_port.c` | Bochs e9 핵 호환 LOG · BREAK |
| 유닛 테스터 | `debug/unittester.c` | 86Box Unit Tester 호환 — 포트 0x80 에 정해진 열을 쓰면 켜진다 · 시험 스위트용 화면 판독(READ_RECT/CRC) |
