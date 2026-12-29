# 칩 데이터시트 — 받는 곳 (비디오 · 사운드)

PDF 와 `pdftotext -layout` 결과(.txt)는 저작물이라 커밋하지 않는다(.gitignore).
없으면 아래에서 다시 받는다.  .txt 는 grep 용이다.

| 우리 축 | 문서 | 받는 곳 |
|---|---|---|
| `video = cirrus_gd5446` (CL-GD5446) | CL-GD5446 Technical Reference Manual (641 쪽) | http://vgamuseum.info/images/doc/cirrus/cl-gd5446technical.pdf |
| `video = s3_trio64` (86C764) | S3 DB014-B Trio32/Trio64 Graphics Accelerators (1995-03, 278 쪽) | http://bitsavers.trailing-edge.com/components/s3/DB014-B_Trio32_Trio64_Graphics_Accelerators_Mar1995.pdf |
| `video = s3_virge_dx` (86C375 ViRGE/DX) — 기본 | S3 DB019-B ViRGE Integrated 3D Accelerator (1996-08, 384 쪽) — ★**원조 ViRGE(86C325, 장치 ID 5631)** 문서 | http://bitsavers.trailing-edge.com/components/s3/DB019-B_ViRGE_Integrated_3D_Accelerator_Aug1996.pdf |
| `video = s3_virge_dx` (86C375 ViRGE/DX) — 차이 | ViRGE/DX & GX 3D Accelerators, Preliminary (1997-04, 68 쪽) — «Functional/Register Changes from ViRGE» | https://theretroweb.com/chip/documentation/virge-dx-gx-6a9ac4a644e84198836500.pdf |

    pdftotext -layout <pdf> <txt>

★bitsavers 미러는 느리다(수십 KB/s) — `curl -sSL -C - -o` 로 끊겨도 이어받는다.
★GD5446 TRM 의 표준 VGA 블록 페이지는 IBM 원본을 베낀 채라 확장 장과 모순될 수 있다 —
  그때는 확장 장이 이긴다.
★우리 ViRGE 는 **/DX(86C375, 8A01)** 다.  DB019-B 는 원조 ViRGE(86C325, 5631)를 서술하므로 판정자는
  **DB019-B + DX/GX 차이 문서** 다(둘이 다르면 차이 문서가 이긴다).  파일 이름: `S3-ViRGE-DX-GX-1997-04-delta.*`.
★같은 폴더(bitsavers components/s3/)의 DB018 Trio64V+ · DB025 ViRGE/VX 는 **다른 부품**이다.

## 사운드 (2026-10-29 추가)

| 우리 축 | 문서 | 받는 곳 |
|---|---|---|
| `soundN = sb16` (SB16 DSP 4.xx · 믹서 · MPU-401) | Creative «Sound Blaster Series Hardware Programming Guide» (141 쪽 · DSP 명령 · 믹서 · DMA/IRQ) | https://pdos.csail.mit.edu/6.828/2008/readings/hardware/SoundBlaster.pdf |
| OPL3 (`soundN_adlib` · 독립 `adlib` · SB16 의 FM) | Yamaha YMF262 (OPL3) 카탈로그 No. 4MF262A6 (20 쪽, **스캔본 — 텍스트 층 없음**) · 레지스터 설명 8 쪽 · 상태 15 쪽 | http://map.grauw.nl/resources/sound/yamaha_ymf262.pdf |

    파일 이름: Creative-SB-Hardware-Programming-Guide.* · Yamaha-YMF262-OPL3.pdf

★YMF262 는 스캔본이라 grep 이 안 된다 — `pdftoppm -r 130 -png -f N -l N` 으로 쪽을 그려서 읽는다.
★Creative 가이드는 **문서화된** 명령만 싣는다.  E2h(식별·보호) 같은 문서 밖 명령은 86Box snd_sb_dsp.c 가 판정자다.
★YMF262 카탈로그는 짧다: «마스크된 타이머 플래그가 상태 읽기에 보이나» 같은 빈칸은 ymfm(86Box 트리
  src/sound/ymfm, 실칩 시험 기반) · DOSBox Staging(docs/ref/dosbox-staging-master) 으로 메운다.
★아직 없음: Yamaha YM3812(OPL2) 애플리케이션 매뉴얼 — OPL2 전용 게임의 감지 동작을 다툴 때 필요.

## 칩셋 · USB · 3dfx · CPU (2026-11-27 추가)

| 대상 | 문서 | 받는 곳 |
|---|---|---|
| i845 MCH (SDR) | Intel 845 Chipset: 82845 MCH for SDR Datasheet, 290725-002 (2002-01, 148 쪽) — PAM §3.5.21 p59 · SMRAM §3.5.23 p63 · ESMRAMC §3.5.24 · 레지스터 표 §3.5 p43 | https://dtsheet.com/model/262685 (미러 · PDF 메타 제목이 icpdf.com — 본문은 Intel 원본) |
| i845(D) MCH (DDR) | Intel 845 Chipset: 82845 MCH for DDR Datasheet, 298604-001 (2002-01, 149 쪽) — PAM §3.5.21 p59 · SMRAM §3.5.23 p63 | https://www.intel.com/content/dam/doc/datasheet/845-chipset-82845-memory-controller-hub-ddr-datasheet.pdf (Intel 은 curl 을 막는다 — 브라우저로) |
| i845E MCH | Intel 845E Chipset Datasheet: 82845 MCH for DDR, 290742-001 (2002-05, 152 쪽) — PAM §3.5.21 p60 · SMRAM §3.5.23 p64 | https://peertje.daanberg.net/drivers/intel/download.intel.com/design/chipsets/datashts/29074201.pdf (download.intel.com 미러) |
| ICH2 (82801BA/BAM) | Intel 82801BA ICH2 / 82801BAM ICH2-M Datasheet, 290687-002 (2000-10, 498 쪽) — LPC D31:F0 레지스터 §9.1 p9-1 (PMBASE §9.1.10 p9-6 · ACPI_CNTL §9.1.11 · PIRQ[A-D]_ROUT §9.1.16 p9-8 · PIRQ[E-H]_ROUT §9.1.18 p9-9 · GEN_CNTL §9.1.22 p9-11) · PM 구성 §9.8.1 p9-54 · PM I/O §9.8.3 p9-61 · USB D31:F2/F4 구성 §11.1 p11-1 (USB_LEGKEY §11.1.15 p11-6) · USB I/O §11.2 p11-8 | https://sunsite2.icm.edu.pl/Linux/alsa/manuals/intel/29068702_ICH2.pdf |
| I/O APIC | Intel 82093AA I/O APIC Datasheet, 290566-001 (1996-05, 20 쪽) | https://pdos.csail.mit.edu/6.1810/2006/readings/ia32/ioapic.pdf |
| I/O APIC 정오표 | Intel 82093AA Specification Update, 290710-001 (2001-01, 15 쪽) | https://peertje.daanberg.net/drivers/intel/download.intel.com/design/chipsets/specupdt/29071001.pdf |
| UHCI | Intel UHCI Design Guide Rev 1.1 (1996-03, 47 쪽) | https://stuff.mit.edu/afs/sipb/contrib/doc/specs/protocol/usb/UHCI11D.PDF |
| USB 1.1 | USB Specification Revision 1.1 (1998-09-23, 327 쪽) | https://stuff.mit.edu/afs/sipb/contrib/doc/specs/protocol/usb/usb11.pdf |
| USB HID | Device Class Definition for HID 1.11 (2001, 97 쪽) | https://www.usb.org/sites/default/files/hid1_11.pdf |
| USB 대용량 저장 | Mass Storage Class Bulk-Only Transport 1.0 (1999-09, 22 쪽) | https://www.usb.org/sites/default/files/usbmassbulk_10.pdf |
| Voodoo Banshee 2D | 3Dfx «Voodoo Banshee Universal Access 2D Databook» r1.0 (1998-06, 118 쪽) | https://bitsavers.mirrorservice.org/components/3dfx/Voodoo2_Banshee-2D_Databook_r1.0_199806.pdf |
| Voodoo Banshee | 3Dfx «Banshee High Performance Graphics Engine» spec r1.1 (1998-11, 209 쪽) | https://bitsavers.mirrorservice.org/components/3dfx/Voodoo2_Banshee_Spec_r1.1_199811.pdf |
| Voodoo3 (Avenger) | 3Dfx «Avenger (Voodoo3)» spec r1.0 (1999-11, 211 쪽) — Banshee 대비 추가분 포함 | https://bitsavers.mirrorservice.org/components/3dfx/Voodoo3_Spec_r1.0_199911.pdf |
| Voodoo3 | 3Dfx Voodoo3 Data Book r1.0 (1999-08, 64 쪽) | https://bitsavers.mirrorservice.org/components/3dfx/Voodoo3_Data_Book_r1.0_199908.pdf |
| Voodoo3 | 3Dfx Voodoo3 Programming Guide r1.4a (1999-06, 267 쪽) | https://bitsavers.mirrorservice.org/components/3dfx/Voodoo3_Programming_Guide_r1.4a_199906.pdf |
| Pentium 4 (Northwood) | Intel Pentium 4 with 512-KB L2 on 0.13 µm / P4 EE Datasheet, 298643-012 (2004-02, 85 쪽) | https://dtsheet.com/model/443634 (미러) |
| Pentium 4 정오표 · CPUID | Intel Pentium 4 Processor Specification Update, 249199-071 (2008-08, 74 쪽) — 스테핑·CPUID 서명 표 | https://intel.com/content/dam/support/us/en/documents/processors/24919969.pdf (Intel 은 curl 을 막는다 — 브라우저로) |

    파일 이름: Intel-82845-MCH-SDR-290725-002.* · Intel-82845-MCH-DDR-298604-001.* · Intel-845E-82845-MCH-290742-001.* ·
    Intel-82801BA-ICH2-290687-002.* · Intel-82093AA-IOAPIC-290566-001.* · Intel-82093AA-IOAPIC-SpecUpdate-290710-001.* ·
    Intel-UHCI-Design-Guide-r1.1-1996-03.* · USB-1.1-Spec-1998-09.* · USB-HID-1.11.* · USB-MSC-BulkOnly-1.0.* ·
    3dfx-Banshee-2D-Databook-r1.0-1998-06.* · 3dfx-Banshee-Spec-r1.1-1998-11.* · 3dfx-Voodoo3-Spec-r1.0-1999-11.* ·
    3dfx-Voodoo3-Data-Book-r1.0-1999-08.* · 3dfx-Voodoo3-Programming-Guide-r1.4a-1999-06.* ·
    Intel-Pentium4-512KB-130nm-Datasheet-298643-012.* · Intel-Pentium4-SpecUpdate-249199-071.*

★845 MCH 세 판(SDR · DDR · 845E)은 레지스터 장 구성이 같다 — 쪽 번호만 1 쪽쯤 어긋난다.
★Voodoo3 Data Book · Programming Guide 는 «Confidential — Do Not Copy» 워터마크가 텍스트 층에 섞여 나온다 (grep 때 주의).
★아직 없음: ICH2 Specification Update (Intel 정본·미러를 못 찾음).

## P4 클래스 USB 2.0 · AC'97 (2026-11-30 추가)

| 대상 | 문서 | 받는 곳 |
|---|---|---|
| EHCI | Intel «Enhanced Host Controller Interface Specification for USB» Rev 1.0 (2002-03-12, 155 쪽) | http://web.archive.org/web/20060109022530/http://www.intel.com/technology/usb/download/ehci-r10.pdf (Intel 정본 https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/ehci-specification-for-usb.pdf 은 curl 을 막는다) |
| USB 2.0 | Universal Serial Bus Specification Revision 2.0 (2000-04-27, 650 쪽) — usb_20.zip 안의 usb_20.pdf 만 | https://stuff.mit.edu/afs/sipb/contrib/doc/specs/protocol/usb/usb_20.zip |
| AC'97 | Intel «Audio Codec '97» Component Specification Rev 2.2 (2000-09, 105 쪽) | https://sunsite.icm.edu.pl/Linux/alsa/manuals/intel/ac97r22.pdf |
| VIA USB 2.0 PCI 카드 | VIA VT6212/VT6212L PCI USB 2.0 Controller Data Sheet Rev 1.06 (2005-12-07, 26 쪽) — ★VT6202 아님 (후속 칩) · F0/F1 UHCI 1106:3038 · F2 EHCI 1106:3104 · rev 60h · 레지스터 요약 p8–10 | https://monitor.espec.ws/download.php?id=81915 |
| GA-8IRX 보드 | Gigabyte GA-8IRX «P4 Titan DDR» User's Manual Rev. 2.0 First Edition (12MD-8IRX-2001, 24 쪽) — 소리 = Creative CT5880 + SigmaTel 9708T (p5) | https://mbmanuals.retropc.se/manuals/47/8irx_2001.pdf |
| STAC9708T 코덱 | SigmaTel STAC9708/11 Multi-Channel AC'97 Codec, Preliminary (1998-10-02, 56 쪽) — Vendor ID 7Ch=8384h · 7Eh=7608h (§4.4.14 p33) | https://sunsite.icm.edu.pl/Linux/alsa/manuals/sigmatel/9708spec.PDF |

    파일 이름: Intel-EHCI-Spec-r1.0-2002-03.* · USB-2.0-Spec-2000-04.* · Intel-AC97-Spec-r2.2-2000-09.* ·
    VIA-VT6212-USB2-PCI-Datasheet-r1.06-2005-12.* · Gigabyte-GA-8IRX-Manual-Rev2.0-12MD-8IRX-2001.* ·
    SigmaTel-STAC9708-11-AC97-Codec-Prelim-1998-10.*

★GA-8IRX 의 소리는 ICH2 AC'97 이 아니라 **PCI 의 Creative CT5880** 에 9708T 가 붙은 꼴이다 (매뉴얼 p5).
★아직 없음: VT6202 데이터시트 · Creative CT5880 데이터시트.

## GA-8IRX 소리 — Ensoniq AudioPCI 97 (CT5880 계보) (2026-11-30 추가)

| 대상 | 문서 | 받는 곳 |
|---|---|---|
| ES1371 | ENSONIQ «AudioPCI 97 ES1371 Specification» Rev 1.1 (1997-10-01, 36 쪽) — PCI 1274:1371 · rev 02H · Legacy 레지스터 18H (SB·AdLib·MPU·PIC·DMA 포트 포착 → IRQ/SERR#) p22–23 | https://bitsavers.mirrorservice.org/components/ensoniq/ES1371_199710.pdf |
| ES1373 | ENSONIQ «AudioPCI 97 ES1373 Specification» PRELIMINARY Rev 1.8 (1998-05-28, 33 쪽) — rev 04H · S/PDIF out / I2S in · SERR# = NMI | https://shot.org/mirrors/dos/dosdays.co.uk/media/ensoniq/AudioPCI/ES1373_datasheet.pdf |

    파일 이름: Ensoniq-ES1371-AudioPCI97-Spec-r1.1-1997-10.* · Ensoniq-ES1373-AudioPCI97-Spec-Prelim-r1.8-1998-05.*

★CT5880 자체 데이터시트는 온라인에서 못 찾음 — ES1373 판이 가장 가깝다 (리눅스 ens1370.c 가 1274:5880 을 «ES1373 - CT5880» 으로 같은 길로 몬다).
