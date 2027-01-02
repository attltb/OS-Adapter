# 486 Class — 90 년대 초 머신 (486DX2-66 · ISA + VLB · 1992)

결정 (2026-11-19 사용자): New Machine 의 둘째 클래스는 «Pentium 90 · 1994» 가 아니라 **486DX2-66 · VLB · 1992**.
윗 클래스 (PII 300 · i440FX · 1997) 와 속도·기능 간격을 벌리려고 — 속도에 민감한 DOS 게임은 대부분 93 년 이전이다.
Pentium 급은 나중에 따로 끼울 수 있다.

관련: [DESIGN-MACHINE.md](DESIGN-MACHINE.md) (머신 = 원자 · 제품/계측 두 종류) ·
[DESIGN-SETUP-LAYOUT.md](../host/DESIGN-SETUP-LAYOUT.md) §1 (클래스 · 보드) · `tools/devspec.py` CLASSES.

## 지금 상태

구현됨: 계측 보드 `vli486sv2g` · 제품 보드 `486vlb` · SiS 471 · 486DX2 CPU 프로필 + #UD · 486 타이밍 모듈 · ISA VGA · S3 Trio64 (VLB) ·
Cirrus GD5428 (VLB) · NE2000 ISA · New Machine «486 Class» (486vlb · i486dx2 · 8 MB · 340 MB · `vga`).
사용자 경로 확인: Manager → New Machine → 486 Class → Start → FreeDOS 1.4 C:\> (UMB 78 KB · CD) · Setup ▶ 486 Class ▶ F10 → MS-DOS + EMS.

열린 것:
- 계측 보드 EMM386 상위 메모리 2 KB @C600 (오라클 98 KB @C600).  C6000–DFFFF 는 0xFF 로 읽힌다 — 원인 미확인.
- Windows 3.1 on 486 보드 미검증 (Trio64 VLB 의 S3 드라이버 · LFB · 가속 · 5428 드라이버 포함).  Trio64 VLB 실 ROM 판도 안 봄.
- GD5428 + Win95: 86Box 대조 (계측 보드 처녀 NVRAM 을 몰아야 함) · 486 에 새로 설치하는 Win95 는 안 봄.  256 색 800x600 · 1024x768 · 1280x1024 통과 (2026-12-29 · 옮긴 마스터에 하드웨어 마법사로 드라이버를 다시 잡음 — CD 는 재부팅 전까지 안 보여 WIN95 폴더를 C: 에 넣었다).

## 1. 보드 둘 (DESIGN-MACHINE D4-b 짝)

| | 제품 | 계측 |
|---|---|---|
| 이름 | Generic 486 VLB (SeaBIOS) · `486vlb` | ASUS VL/I-486SV2GX4 (Award) · `vli486sv2g` |
| 칩셋 | SiS 85C471 (우리 모델) | 같음 |
| 펌웨어 | SeaBIOS 비 PCI 판 (§4) | 실 Award ROM `0402.001` (64 KB · 86Box `vli486sv2g` · `sysbios486.inc`) |
| 오라클 | — | 86Box `vli486sv2g` (같은 ROM · `tools/86run.sh` 486 분기) |

계측 보드부터 세웠다: 같은 펌웨어에서 우리 칩셋을 86Box 와 I/O 단위로 맞춘 뒤 SeaBIOS 를 손댔다.
대조 (같은 ROM · 처녀 NVRAM): POST 코드열 · 화면 · «DISK BOOT FAILURE» (이 ROM 의 기본값 — Setup 의 IDE HDD AUTO DETECTION 이
필요) · 메모리 크기 탐지 (뱅크 뒤섞기 모델 없이 16384K) · Setup 진입·HDD 탐지가 오라클과 같다.  처녀 NVRAM → Setup IDE 탐지 →
Save & Exit → (웜 재시작) MS-DOS C:\> (EMM386 숫자까지 오라클과 같음).  시험 ini `experiments/ini/486/vli486sv2g-msdos.ini` ·
`486vlb-msdos.ini`.

## 2. 머신에서 갈리는 것 (`machine_def_t` 속성)

| 속성 | i440FX 보드 | 486 보드 |
|---|---|---|
| 버스 | PCI (CF8/CFC) | ISA + VLB — **PCI 구성 공간 없음** |
| 칩셋 | i440FX + PIIX3 (+ PIIX4 ACPI) | SiS 85C471 (포트 22h/23h 색인 레지스터) |
| 섀도 RAM | PAM 0x59-0x5F | 471 reg 02h (C0000-FFFFF 32 KB 단위, 읽기/쓰기 비트) — 둘 다 `guest/chipset/shadow.c` (§shadow-engine) |
| SMRAM | i440FX 0x72 | 471 reg 13h (A0000/B0000/E0000 ← 호스트 E0000/60000) |
| 소프트 SMI | APM B2h (머신 smi_gate) | 471 reg 14h/15h 가 정한 포트 (reg 0Bh bit7 · 18h bit1) |
| 포트 92h | PIIX3 | 471 reg 22h bit0 이 켤 때만 (`a20.c` 에 칩셋이 붙였다 뗌) |
| ELCR 4D0h · CF9h · B2h | PIIX3 | 없음 |
| IDE | PIIX3 IDE (PCI 함수) | 레거시 ISA IDE (1F0/170 · IRQ 14/15 고정) |
| 비디오 | PCI 카드 | ISA/VLB 카드 — VBIOS 는 C0000 의 ISA ROM (PCI ROM BAR 아님).  빈 ISA 구간 C0000–DFFFF = 0xFF |
| NIC | NE2000 PCI | NE2000 ISA |
| KBC | 우리 i8042 | AMIKey-2 (86Box `KBC_VEN_AMI \| 0x4800`) — 차이는 대조에서 |
| RAM | 8 MB – 1 GB | 1 – 64 MB (86Box 표) |
| CPU | PII / PPro | 486DX2 (§5) |
| CPU Speed (auto) | Max | Real-time (`speed_auto_realtime` · `setup_cfg_speed_realtime`) |

기타 머신 속성: `bus` · `chipset` · `nvram_seed` · `rom_flash` · `cmos_bootseq_3c` (p65up5 의 CMOS 0x3C 부팅 순서 규약 — 이 ROM 에
쓰면 체크섬이 깨진다).  카드·보드에 `bus` (pci/isa) — Setup 목록 · devcfg · config.py · New Machine 이 다른 버스 카드를 거른다.

CMOS: 외래 BIOS 보드에선 0x30/0x31/0x34/0x35 도 저장값대로 복원 (안 하면 이 ROM 의 0x34–0x38 체크섬이 깨져 매 부팅
«CMOS checksum error»).  체크섬 넷: 0x10–0x2D→2E/2F · 0x34–0x38→39/3A · 0x40–0x5E→5F/60 · 0x67–0x79→7A/7B (빅엔디언).
★§nvram-486 (2026-12-19): 새 머신은 `resources/nvram/vli486sv2g-0402.cmos.bin` 에서 시작한다 (체크섬 에러 · F1 없음).  이 ROM 에는 디스크 종류
«Auto» 가 없어 첫 부팅에 붙은 디스크를 우리가 적는다 — Setup 의 IDE HDD AUTO DETECTION + Y (LBA) 가 쓰는 바이트 그대로 (네 자리 대조 같음):
종류 46 = 19 (주 마스터) · 1A · 67 · 70 (부 슬레이브) / 실린더 2 · 헤드 · FF FF · 착륙 2 · 섹터 = 26 · 1E · 68 · 71 부터 / LBA = 3B.2 · 3C.2 · 79.0 · 79.2 · 3D.0.
저장된 CMOSREAL.BIN 의 체크섬이 안 맞으면 (다른 보드에서 설치한 C: 마스터의 .nvram · 에러 화면에서 끈 것) 버리고 시드에서 시작한다.
그 뒤에 디스크를 더하거나 바꾸면 실기처럼 Setup 에서 다시 잡는다.

## 3. SiS 85C471 모델 (`guest/chipset/sis471.c`)

정본 = 86Box `chipset/sis_85c4xx.c` (`sis_85c471_device`, reg_base 0x50, reg_last 0x76).
레지스터 파일은 그대로 (쓰기 = 저장 · 읽기 = 저장값, reg 1Ch 읽기는 70h 를 돌려줌).  동작이 붙는 것:

- 02h/03h/08h → 섀도 (32 KB 8 칸, F0000/F8000 은 늘 02h bit 7/6 을 따름) · 03h/08h 의 ROMCS 비트는 «섀도 꺼진 칸이 ROM 을 읽나» 만 바꾼다.
  F 영역은 64 KB 로 한 번에 넘긴다 (32 KB 씩 넘기면 엔진의 64 KB F 영역이 안 바뀌어 F 세그먼트 쓰기가 버려진다).  섀도 ROM 백킹
  재캡처는 «읽기가 ROM 인 칸 (속성 0·2)» — SiS 는 F 영역이 속성 2 로 깨어난다.
- 09h → DRAM 뱅크 구성.  86Box 는 BIOS 의 크기 탐지 동안 행/열 주소 뒤섞기까지 흉내 낸다 (`sis_85c471_read_ram`).
  우리는 안 한다 — 평평한 RAM 에서 BIOS 가 맞는 크기를 본다 (대조).  잘못된 크기를 보는 BIOS 가 나오면 그때 모델링.
- 0Bh/14h/15h/18h → 소프트 SMI 포트 · 13h → SMRAM · 22h → 포트 92h.
- 리셋값: 09h = 0x40 | (뱅크 코드), 11h = 09h, 12h = FFh, 1Fh = 20h, 23h = F0h, 26h = 01h.

## 4. SeaBIOS 비 PCI 판 (제품 보드)

- `fw/shadow.c`: i440FX/Q35 브리지가 없으면 SiS 471 (22h/23h · reg 61h = 09h 로 식별) — 포트 92h 켬 (72h bit0) + 곧바로 A20 열기
  (POST 첫 32 비트 전환이 92h 없을 때 지나감) · 섀도 해제 = 52h←3F, C0000–FFFFF 를 **플래시 고위 별칭에서** 채움 (창 자신은
  C/D 에서 빈 버스, 그리고 code32flat 이 D3F00 부터) · 52h←BF.  잠금 = 실 471 BIOS 처럼 전역 쓰기 보호 — 옵션 ROM
  [C0000, rom_get_last) 과 BIOS [rom_get_max, 1 MB) 만 섀도, 사이 칸은 ISA 버스로.
- ★EMM386 은 ROM 구간이 읽기 전용이어야 한다 (쓰기 가능이면 «Unable to set page frame base address»).  SeaBIOS 의 상위 메모리
  malloc (E8800–EFFFF 에 런타임 데이터) 은 전역 쓰기 보호와 못 산다 → ISA 판 빌드 `.config-isa` (`CONFIG_MALLOC_UPPERMEMORY` 끔) ·
  `seabiosisa.inc` · bios_init 이 ISA 보드에 고른다.  결과: MS-DOS · EMM386 EMS 페이지 프레임 D000 · 상위 메모리 30 KB.
- VGA ROM: SeaBIOS 는 C0000 을 지우고 fw_cfg `vgaroms/` 에서 싣는다 → fw_cfg 파일 6 `vgaroms/vgabios-isa.bin` (SeaVGABIOS `.config-vga-isa`).
- ISA 부팅 순서 = `/isa/ide@1f0/drive@N` · `/isa/fdc@03f0/floppy@N` (SeaBIOS 는 PCI 없는 기계의 bootorder 를 안 받던 것을 우리가 더함).
- §isa-sysconfig — POST 요약 표를 당시 꼴로: 실 Award 4.51G 는 PCI 표 없이 상자 바로 아래에서 부팅 글이 이어진다 (상자 셋째 줄 =
  Co-Processor · 오른쪽 아래 셋 = Display/Serial/Parallel 뿐) → sysconfig_screen.c ISA 변종 + bootsplash.c 가 PCI 0 개면 커서 (0, 13).
  CPUID 없는 부품은 리셋 EDX 로 (80486DX2 · 0433 · L1 8 KB).

## 5. CPU — 486DX2-66

86Box `i486DX2` 66: `CPU_i486DX` · `cpuid_model 0` = **CPUID 없음** (EFLAGS.ID 못 바꿈) · 리셋 EDX = 0x433 · CR4 없음.
그래서 게스트에 안 보여야 하는 것: CPUID · CR4 · RDTSC · RDMSR/WRMSR · CMPXCHG8B · CMOV/FCMOV/FCOMI · RDPMC · SYSENTER · MMX · UD2 이후 P6 것.
- 프로필: `cpu_model = i486dx2` (devspec CPUS) · `cpuid.c` (빈 CPUID 표 · `cpuid_features()` CPUF_* · `cpuid_reset_edx()` 0x433 —
  전원 투입과 소프트 리셋 둘 다) · `jit_cpu_t.efl_id` + DSL `idbit()` 로 POPF·IRET·태스크 전환의 EFLAGS.ID 를 부품대로.
  PII·PPro 는 CPUF_ALL.  클럭 40/50/66.
- JIT: 모델별 #UD — `jit_fast` 입구 게이트 `jf_cpu_absent` (위 명령 → 게스트 #UD 합성, 번역 시점).
- HV 축: CPUID 는 늘 VM exit 이라 #UD 주입 가능 · RDTSC 는 링 3 만 CR4.TSD 로 — 완전히 숨길 수 없다 (HV 는 이 클래스의 정본 엔진이 아님).
- ★**계측 보드 (실 Award) 의 POST 는 HV 엔진에서 검은 화면으로 멈춘다 — 그 BIOS 의 속도 측정 한계** (2026-12-29 확인).
  POST 가 나눗셈 310 번 (62 × 5) 에 걸린 8254 눈금을 CX 로 세어 `5A26F5h ÷ CX` 를 낸다 (RAM 에 푼 코드 `1000:013B`).  486DX2-66 이면 CX ≈ 900,
  호스트 CPU 가 직접 돌면 5 ~ 26 → 몫이 16 비트를 넘음 (CX ≤ 5Ah) → #DE → 기본 처리기 (`F000:EF6F`) 가 그 명령으로 되돌아와 끝없이 반복.
  확인: 멈춘 자리의 저장된 CX 를 383h 로 고쳐 주면 HV_ONLY 로 MS-DOS 6.22 까지 간다.
  **HYBRID 는 POST 동안만 JIT_ONLY (장부 시계) 로 돌고 부트 섹터부터 Hybrid** (§post-jit · 2027-01-02 · DESIGN-HYBRID §6.3).
  HV_ONLY 는 여전히 안 켜진다 — Setup 이 고를 때 알린다.  P65UP5 (Award) 는 HV_ONLY 로도 켜진다 (`post_needs_jit` 아님).
- 타이밍: 86Box `codegen_timing_486.c` 표 그대로 + AGI 1 사이클 = `timing/timing_486.c` (DESIGN-PACER §5.1 모델 모듈) · 사건 비용은
  cpu.c CPU_i486DX 값.  클럭 66 MHz · 버스 33.  실시간 페이싱에서 POST «80486DX2 CPU at 66MHz» = 오라클 · BIOS 속도 측정 카운터
  FC5C vs 오라클 FC5D.  §max-floor — Max 클럭 바닥 = 66 MHz (DESIGN-PACER §11) → Max 에서도 POST 측정 = 실시간 · 오라클.

## 6. 카드

- **IBM VGA (ISA)** `vga` (86Box `vga`) — 486 보드 기본 카드.  `video_bios = real` = ibm_vga.bin +0x2000 24 KB (dev 내장
  `isavgareal.inc`, Setup ROM File 우선).  Award 웜 POST (Ctrl+Alt+Del · Save & Exit) 뒤 검은 화면이던 것은
  §vga-repost (2027-01-02) 로 고침 — 우리 VGA BIOS 가 두 번째 POST 를 건너뛰었다 (IVT 는 Award 가 비운 뒤).  이제 건너뛰는 것은
  SeaBIOS 의 S3 재개뿐이다 (ECX 표식 `VGA_POST_S3_RESUME`).  그때 C0000 셰도가 쓰기 금지일 수 있어 ROM 안 변수로 판단하지 않는다.
- **NE2000 ISA** `ne2k` (86Box `ne2k` · 점퍼 300h–360h · IRQ 3/5/9/10/11) — ne2k.c ISA 모드 (고정 베이스 · 8259 IRQ) · 486 보드
  nic1 기본.  확인: `486vlb-net.ini` + `tools/make-net486-floppy.sh` — Crynwr 패킷 드라이버 · mTCP DHCP.
- **S3 Trio64 (VLB)** `s3_trio64_vlb` — 같은 Trio64 모델을 PCI 함수 없이 · CR36 버스 스트랩 VLB · 선형 창 = CR59/5A · 오픈 VBIOS 는
  VLB 면 CR59/5A=E0000000 · 실 ROM = Phoenix 86c764x1.bin (86Box 도 같은 파일).  확인: `486vlb-trio64.ini` · VBETEST «VBE 1.2 ·
  4096 KB» · 800x600x8 뱅크 그리기.
- **Cirrus GD5428 (VLB)** `cirrus_gd5428_vlb` (86Box `cl_gd5428_migrated_vlb` · 사용자 선택 — 1993 · 32 비트 · 당시 가장 흔한 VLB
  카드).  Cirrus 층 하나에 칩 ID 를 변수로 (`cirrus_chip_id` · `cirrus_set_model`) — 5428 이 5446 과 갈리는 자리는 86Box 의 칩 ID 분기 그대로:
  - SR6 키 잠금 (`cirrus_locked` — 5429 미만은 SR6=12h 일 때만 SR7+ · GR10+ · CR19/1A/1B/1D/25/27 · 숨은 DAC) ·
    SR0A/SR0F = 2 MB · SR15 하위 니블 0 · SR17 버스 = VESA (6) · CRTC 인덱스 6 비트 · DDC 없음 (5434+) ·
    GRE 전원 관리 없음 (`cirrus_gre` — 5429+) · CR1D[7] MA19 · CR1C 수평 보정 없음 (5430+) · 숨은 DAC 은 읽어도 안 풀림.
  - 메모리: VRAM 2 MB (`vs.memsize`; 할당은 그대로 4 MB) · B8000/선형 MMIO 없음 (5429+) · set/reset 끄기 없음 (5429+) ·
    선형 창 = SR07[7:4] MB (16 KB 뱅크면 1 MB · 4 KB 면 SR07[7:5] · 2 MB) — 24 비트 디코드라 16 MB 안, 게스트 RAM 위일 때만 ·
    BitBLT 레지스터 폭 (가로 11 · 세로 10 · 주소 21 · 색 16 비트) · GR33/AUTOSTART 없음 (5436+) · 투명색 마스크 GR38/39.
  - 렌더: SR07[2:1] 분주 (÷2 16 bpp · ÷3 24 bpp) · 32 bpp 없음 · 512 줄 두 배 폭 없음 (5434+).
  - 버스 표 카드 3 = 86Box timing_gd54xx_vlb (쓰기 4·4·8 · 읽기 10·10·20 VL 클럭) · 빠름 = SR07 패킹까지 (86Box).
  - VBIOS: `real` = Cirrus «CL-GD542X VGA BIOS 1.41» (86Box Generic, vlbusjapan.BIN 앞 32 KB · dev 전용 · SHIP=1 은 빈 판) ·
    `open` = SeaVGABIOS Cirrus 백엔드를 PCI 머리 없이 (`.config-vga-cl-isa`).
  - §cl5428-modes — 오픈 VBIOS 의 5428 모드 표 = 실 ROM 의 레지스터 덤프에서 생성: `clvdump-cl5428.ini` →
    `docs/ref/vbios/cirrus5428-vbios-regdump.log` → `tools/gen-cirrus-modes.py --chip GD5428` → `vgasrc/cirrusmodes5428.inc`
    (Kconfig `VGA_CIRRUS_5428` · `.config-vga-cl-isa` 만).  17 모드 — 132 열 텍스트 109h (14 줄 글꼴) · 10Ah (8 줄) · 14h,
    32 bpp 없음 · 2 MB 안.  MCLK SR1F 도 덤프에서 (5446 2Dh · 5428 1Ch).  vbe.c 4F01: Cirrus 텍스트 모드 = 평면 1 · 창 함수
    0:0 · 페이지 = 32 KB / 화면 · 5428 은 1280 모드에도 TTY 비트.  clvdump 의 HDR 읽기는 다섯째 읽기 (우리 장치는 TRM 대로
    넷 무장 → 다음 접근).  vbeinfo-cl5428-{open,real} 4F01 전부 같음 (포인터 제외) · 남은 차이 = ROM 이 102h 를 두 번 광고 ·
    4F03 비트 15 · 4F06 (VBE-ROM-DIFF 의 알려진 차이 부류).
  - §cl-4f05-dl — 오픈 Cirrus VBIOS 의 4F05 는 DL 만 쓴다 (카드 ROM 과 같다 · VBETEST 는 DH 에 쓰레기를 둔 채 부른다).
  - §cl5428-1280 — INT 10h 1200h BL=80h/81h/82h 는 실 ROM 값 그대로 (0018h · 0141h · 0000h) — 모르면 Win95 드라이버가 어댑터를
    «구성되지 않음» 으로 둔다.
  - §cl-ext-wm45 — 창 판정 `cirrus_scaled_ashift` 를 86Box 대로 쓰기 · 읽기로 나눈다 (쓰기: BY16+4/5 ×16 · 4/5 ×8 · BY8 ×8 ·
    체인-4 끔 ×4 / 읽기: BY16 ×16 · BY8 ×8) + 16 bpp 색 확장 (BY16 · GR11:GR01 / GR10:GR00) + GR05 가 바뀌어도 사상을 다시 정함 —
    Win95 Cirrus 드라이버가 글자를 확장 쓰기 모드 4/5 로 A0000 에 그린다.  5446 도 같은 경로.
  - Win95 (한글 OSR2 · `experiments/ini/486/win95-cl5428.ini`, PII + GD5446 마스터를 옮김) 이 CIRRUS.DRV/.VXD 4.03.00.2030 으로 뜬다.
    ★prun 은 라이브러리 미디어 디스크 안의 ISO 를 CD 로 못 연다 (루프·마운트 권한 없음) → 이 ini 는 머신 폴더의 사본
    `meta:/WIN95KOR.ISO` 를 쓴다 (판 시작 전에 복사 · OSA_KEEP=1).
