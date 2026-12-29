# 전원 관리 설계

요구: 호스트 본체의 전원/재시작 버튼, 게스트 OS 안의 종료/재시작이 **진짜 90년대 PC 와 구분 안 가게**
동작한다 — 짧은 전원 누름 → 게스트 OS 의 종료 대화상자, 게스트 «시스템 종료» → 본체 전원 차단,
재시작 → 부팅 화면부터 다시.

게스트 쪽 표면은 ATX/ACPI 1.x 시대 PIIX4 동급 ACPI (`src/guest/pci/piix4_acpi.c` — 제품 머신 `90s` 의 `00:01.3` ·
i845 는 같은 파일의 ICH2 갈래 · [DESIGN-MACHINE.md](DESIGN-MACHINE.md)).  원칙: **에뮬레이션 대상의 동작은 우회하지 않는다** —
게스트가 S3 를 쓰면 S3 를 구현한다.

## 양방향 ACPI bridge

- **게스트 → 호스트**: 게스트가 PM1_CNT 에 SUS_EN 과 함께 쓴 SLP_TYP 을 호스트 동작으로 옮긴다.
  값은 우리 DSDT (`src/guest/acpi/dsdt.dsl` · i845 는 `dsdt_i845.dsl`) 가 정한다:

  | 상태 | DSDT 패키지 | SLP_TYP | 동작 |
  |---|---|---|---|
  | S5 soft-off | `_S5 (0,0,0,0)` | 0 | `host_power_off()` — VMM 종료 (에뮬 기계 전원 꺼짐) |
  | S3 suspend-to-RAM | `_S3 (1,1,0,0)` | 1 | `pm_s3_enter()` (`src/guest/pm/s3.c`) — 아래 §s3-carry |
  | S4 hibernate | `_S4 (2,2,0,0)` | 2 | `pm_s4_enter()` (`src/guest/pm/s4.c`) — 스냅샷을 `SNAPSHOT_HIBERNATE_SLOT` (3) 에 저장하고 전원 차단 (저장 실패면 깨어 있는다).  시작 경로(`vmm_main.c`)는 이 슬롯을 **자동 로드하지 않는다** — 다음 정상 부팅에서 게스트 OS 가 자기 hibernate 파일로 스스로 복귀한다.  UI 스냅샷 목록은 이 슬롯을 숨긴다 |

  S3/S4 뒤에는 RSM_STS 를 세워 게스트 `_WAK` 경로가 깨어난 원인을 본다.

- **호스트 → 게스트**: 호스트 `KEY_POWER` (`src/host/evdev.c`, 장치를 grab 해 logind 가 먼저 먹지 않게) →
  `piix4_acpi_pwrbtn_press()`:
  - ACPI 모드 (SCI_EN=1): PM1_STS PWRBTN_STS 를 세우고 SCI 를 올린다 → 게스트 OS 의 종료 대화상자 → 위 S5 경로.
    **4 초** (`PWRBTN_TIMEOUT_US`) 안에 게스트가 PWRBTN_STS 를 W1C 하지 않으면 강제 `host_power_off()`
    (멈춘 게스트 대비 — ATX PWRBTN_OR# 4 초 override 흉내).  W1C 하면 취소.
  - 레거시 모드 (SCI_EN=0, DOS): 즉시 `host_power_off()`.
  - ACPI 함수가 없는 머신(계측 머신)은 PWRBTN# 가 바로 전원을 끊는다.
- 호스트의 실제 4 초 long-press override 와 front-panel RESET 은 칩셋이 직접 처리하므로 우리 코드가 볼 수 없고 볼 필요도 없다.

## S3 — §s3-carry (2026-12-07 사용자 A)

실기 · 86Box (`acpi.c` SUS_RESET_PCI) · QEMU 처럼 **장치는 전원 켤 때로, RAM 은 그대로**.

1. `pm_s3_enter` 가 FACS 를 걸어 FirmwareWakingVector 를 찾고 `VM_RESET_S3_WAKE` 를 건다 → 루프 맨 위의 `pm_s3_reexec`.
2. 넘길 것을 임시 파일로 쓰고 VMM 을 다시 띄운다 (`host_reset_warm` · 경로는 `OSA_S3_RESUME`):
   게스트 RAM (0 이 아닌 페이지 · A0000-FFFFF 빼고) · 셰도 RAM (PAM 속성 + DRAM 내용 — SeaBIOS 의 F 세그먼트 복사본
   HaveRunPost=1 · 런타임 변수 · 옵션 ROM · QEMU 의 i440FX 도 리셋에 PAM 을 안 되돌린다) · 호스트 브리지 40h-FFh ·
   모든 PCI 함수의 헤더 (BAR · 브리지 창 · IRQ 줄 · 명령 — 당대 BIOS 재개 경로가 저장해 둔 표로 되살리는 몫 · XP 는 디스플레이
   카드 BAR 를 다시 안 쓴다: 실측) · vapic 상태 (`vapic_s3_save/load`) · PM1_EN 의 대기 전원 비트 (PWRBTN_EN · RTC_EN).
   XP 512 MB 판에서 ~145 MB.
3. 새 이미지는 장치 · 펌웨어를 세운 뒤 `pm_s3_resume_load` 로 되돌리고 CMOS 0x0F = 0xFE · PM1_STS WAK_STS · PWRBTN_STS.
   POST 화면 · 시스템 구성 표는 안 그린다 → SeaBIOS 리셋 벡터 → `handle_resume` → `s3_resume` (`pci_resume`: PIIX4 PM ·
   **ICH2 LPC** (우리 패치)) → 깨움 벡터.
4. 파일을 못 쓰면 CPU 만 리셋 (RAM · 장치 그대로) 하고 `pm_s3_resume_cpu` 가 깨움 벡터로 간다 — XP + Voodoo3 는 이 경로에서
   STOP 0xEA.  EFER 는 새 이미지라 리셋된다 (CPU 만 리셋 경로에서는 남는다 — 32 비트 게스트엔 무관).

깨움이 서려면 필요한 것 (XP + Voodoo3 로 찾음):
- SeaBIOS 재개의 셰도 잠금은 POST 때 값 (`LockRomLast/LockRomMax` · fw/shadow.c) — 재개 때 `rom_get_max()` 는 POST 전용
  영역이라 쓰레기 → E8000 이 읽기 전용 → SeaVGABIOS 여분 스택 push 가 버려져 V86 BIOS 호출에서 #DB.
- VGA ROM 의 재실행이 카드 POST (`banshee_post`) 와 모드 3 을 다시 한다 (vgasrc · 실 카드 ROM 은 쓰기 막힌 셰도에서 돌아
  «돌았다» 를 모른다) — 안 하면 Voodoo3 가 전원 켤 때 DRAM/PLL · CRTC 0.
- FADT PWR_BUTTON 을 내린다 (고정 전원 버튼) + PM1_EN 대기 전원 비트를 넘김 — 없으면 XP 가 깨움 원인을 못 찾아 «무인 깨움» 으로
  보고 첫 입력까지 화면을 끈다.  이미 설치된 XP 는 이 단추를 새 장치 «ACPI 고정된 기능 단추» (`ACPI\FixedButton`) 로 한 번
  깔며 «새 장치 — 다시 시작?» 을 띄운다 (마스터 디스크에서 매번 새로 뜨는 판은 부팅마다).
- Voodoo 2D 엔진이 링에 쓴 것을 RAM FIFO 가 명령으로 안 먹게 (DESIGN-WINDOWS-PORT §whpx-ramfifo).

지금 상태: XP (p4/xp-hd · Voodoo3) 가 깨어 환영 화면 → 바탕화면 — 윈도우 JIT_ONLY · HV_ONLY · HYBRID, 리눅스 KVM HV_ONLY ·
HYBRID.  깬 뒤 재부팅도 우리 POST 부터 정상 부팅 (`OSA_S3_RESUME` 안 남음).  진단 노브 `S3_WAKE_CPU=JIT_ONLY|HV_ONLY|HYBRID` —
깬 이미지만 그 엔진으로.

호스트 실제 suspend 는 `host_enter_s3()` (`/sys/power/state` 에 `mem`), `OS_ADAPTER_REAL_HOST_SLEEP` 이 있을 때만
(appliance-init 이 export, dev 박스는 안 잔다).

## Reset 강도 — 두 층만

| 층 | 무엇 | 출처 |
|---|---|---|
| **앱 재실행** (`host_reset_cold` / `host_reset_warm`, `src/host/reset.c`) | VMM 프로세스를 re-exec — 새 VM · 장치 전부 재초기화 · SeaBIOS 재적재 (HaveRunPost = 0 → 진짜 POST) · 부팅 화면부터 | cold: Setup «Save & Reset» (실행 중 · VM 전 동일).  warm: 게스트 0xCF9 RCPU=1 (SeaBIOS hard reboot) · 게스트 트리플 폴트 |
| **CPU-INIT (SOFT)** (`vc_do_reset` → `reset_cpu`) | CPU INIT 만, 장치·메모리 보존 (AT 시대 warm boot) | 게스트 0x92 bit 0 · 0xCF9 RCPU=0 · 8042 출력 포트 펄스 (0xFE · 0xD1) |

모든 reset 출처는 하나의 router 에서 분류되어 위 두 층 중 하나로 간다.  **장치만 재초기화하는 앱 안 reset 은 없다** —
부팅 화면을 건너뛰고 SeaBIOS POST 로 직행하는 UX 단절 때문이다.  (S3 깨움의 재실행은 POST 화면을 안 그리는 별도 경로다 — 위.)
게스트 SOFT reset 뒤 SeaBIOS 는 HaveRunPost 가 서 있어 resume 에 실패하고 0xCF9 RCPU=1 로 올라가 결국 warm 재실행에 닿는다
(실기와 같은 순서).

re-exec 는 열린 fd 를 물려받는다 (`/dev/kvm` · SDL/DRM 핸들은 다음 close 까지 남는다 — 재부팅에선 허용).

## 트랙 B — 게스트 ACPI 표

`src/guest/acpi/acpi_build.c` 가 RSDP / RSDT / FADT / FACS / MADT 와 romfile-loader 스크립트(ALLOCATE · ADD_POINTER ·
ADD_CHECKSUM)를 만들어 fw_cfg 로 publish 한다 (`etc/acpi/rsdp` · `etc/acpi/tables` · `etc/table-loader`, DSDT 는
`etc/acpi/dsdt` 로 따로, FADT.dsdt 가 ADD_POINTER 로 가리킨다).  QEMU 가 SeaBIOS 에 주는 것과 같은 표면이라
SeaBIOS `romfile_loader_execute` 가 그대로 깐다.  `acpi_build_init` 은 `fw_cfg_init` 보다 먼저 돌아야 한다.

- DSDT = Bochs `acpi-dsdt.dsl` 포팅 (HPET 제거).  빌드: cpp → iasl → xxd.
- 게스트 ACPI 는 호스트와 무관하게 머신 모델 기준으로 합성한다 (호스트 ACPI 패스스루 안 함).
- ACPI 함수가 없는 머신에서는 publish 하지 않는다 (`fw_cfg.c`, `has_piix4_acpi`).  Award ROM 은 fw_cfg 를 읽지 않는다.

## 열린 것

- 실기에서의 호스트 S3 진입·복귀 — 검증 안 됨.
- 호스트 lid / thermal SCI 전달.
- APM 1.x (INT 15h AX=53xxh) 를 어디까지 — 최소한 power-off / standby / suspend 는 ACPI 와 같은 라우팅.
