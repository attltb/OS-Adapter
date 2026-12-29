# 머신(보드) 모델

구현: `src/guest/machine.h` (`machine_def_t`) · `src/guest/machine.c` (표 `g_machines[]` = 원장, 조회 `machine_get()`).
ini: `machine = 90s | p65up5 | 486vlb | vli486sv2g | i845` (`[system]`) — 486 · P4 클래스는 [DESIGN-486-CLASS.md](DESIGN-486-CLASS.md) · [DESIGN-P4-CLASS.md](DESIGN-P4-CLASS.md).  아래 표는 `90s` · `p65up5` 짝 기준이다.  옛 철자 `system_bios = real` 은 `machine = p65up5` 의 별칭이고,
둘을 같이 쓰면 `tools/config.py` 가 거절한다 (같은 사실이 두 벌이면 줄 순서가 승자를 정하므로).

## 결정

### D1. 원자 단위는 «머신» 이다

부품을 하나씩 고르게 하면 존재한 적 없는 기계가 만들어진다.  **머신 하나를 고르면 칩셋 ·
시스템 ROM · 온보드 부품 · NVRAM 소유자가 유도된다** (86Box `machine_t` 와 같은 답).

### D2. BIOS 와 칩셋은 같은 머신 정의에서 나온다

시스템 ROM 은 그 보드용으로 쓰였다 — 칩셋 초기화 · 인터럽트 배선 · SMI 무장 방식이 ROM 안에
박혀 있다.  예: 우리가 돌리는 두 펌웨어는 서로 다른 SMI 게이트를 무장한다 (Award → PIIX3
`SMICNTL bit0 && SMIEN bit7`, SeaBIOS → PIIX4 `DEVACTB bit25 APMC_EN`).  한쪽만 게이트하면 다른
축이 죽으므로 게이트는 장치 코드의 `||` 가 아니라 머신 속성(`smi_gate`)이다.

### D3. 호환은 3 층이다

| 층 | 무엇 | 모델에서 |
|---|---|---|
| ① 보드 고정 | 노스+사우스브리지 쌍, 시스템 ROM, 온보드 KBC · Super I/O, NVRAM 레이아웃, PIRQ 배선, IDE 채널 수 | 머신 정의가 소유 |
| ② 소켓 제약 | CPU, RAM, 캐시 | 머신이 범위를 주고 그 안에서 선택 (`tools/devspec.py` `Machine.cpus` · `ram_mb` — `config.py` 가 검사) |
| ③ 버스 자유 | PCI/ISA 카드, 드라이브 | 슬롯 · IRQ · 채널 여유만큼 자유 |

### D4. 머신은 실보드일 필요가 없다 — 세대 추상화

제품이 제공하는 것은 세대별 OS 를 위한 플랫폼이고, 축은 보드가 아니라 **세대**다 (`90s` …).
다만:

- **a.** 추상 머신도 내부적으로 하나의 이야기다 — 사우스브리지 하나, SMI 게이트 하나, NVRAM 소유자 하나.
- **b. 머신은 두 종류다.**

  | 종류 | 예 | 펌웨어 | 배포 | 목적 |
  |---|---|---|---|---|
  | 제품 머신 | `90s` | 우리가 통제 (SeaBIOS) | 제품에 실림 | 게스트를 돌린다 |
  | 계측 머신 | `p65up5` | 당대 실 ROM (86Box p65up5 의 `NDKN0218.AWD`) | dev 박스 전용 (ROM 재배포 불가) | 같은 펌웨어에서 86Box 와의 갭을 잰다 |

- **c.** 세대 머신은 대응 오라클 머신이 있어야 한다 (대조 인프라는 실보드만 갖고 있다).
- **d.** 세대 경계는 게스트가 갈리는 축으로 긋는다 (버스 · 인터럽트 · 전원 · 저장장치 · CPU 기능 · 메모리 상한 · 펌웨어 인터페이스),
  그리고 세대마다 원형을 하나 명시한다 (`90s` = i440FX 급).

### D5. 바꾸는 것은 SeaBIOS 가 아니라 우리 칩셋이다

펌웨어(SeaBIOS)는 그대로 두고, 우리 칩셋 구현이 머신마다 달라진다.  그래서 제품 머신 `90s` 는
SeaBIOS 가 향해 쓰인 모양 그대로다 — i440FX + PIIX3 + `00:01.3` PIIX4 ACPI 함수
(Bochs/QEMU `pc` 와 같은 모양, SeaBIOS `smm_device_setup()` 이 `8086:7113` 을 찾는다).
«당대 실보드엔 없던 부품» 은 계측 머신의 기준이지 제품 머신을 고칠 이유가 아니다.

판단 기준: 오라클과 다르면 **«정본이 실리콘인가, 에뮬레이터 편의인가»** 를 먼저 묻는다.  실리콘이면
우리를 고치고, 오라클 편의면 계측 머신 속성으로 격리한다.  반대로 우리 쪽 편의가 SeaBIOS 의 전제이면
제품 머신 속성으로 둔다.

## 머신 속성 (`machine_def_t`)

| 속성 | `90s` (제품) | `p65up5` (계측) | 이유 |
|---|---|---|---|
| `system_rom` | SeaBIOS | 당대 Award | D2 |
| `firmware_owns_nvram` | 아니오 (우리 시더) | 예 (ROM 이 CMOS 를 소유, 축 자체 NVRAM 파일) | 당대 BIOS 는 Setup 을 같은 레지스터에 둔다 |
| `smi_gate` | PIIX4 APMC_EN | PIIX3 SMICNTL ∧ SMIEN | D2 |
| `has_piix4_acpi` (`00:01.3`) | 있음 | 없음 | 이것만 빼면 계측 머신의 PCI 인벤토리가 86Box `p65up5_cpknd` 와 BDF·ID 까지 같다.  없는 머신에선 PWRBTN# 가 전원을 바로 끊는다 (당대 ATX) |
| `drb_mirrors_installed_rows` | 아니오 (DRB = 평범한 R/W) | 예 | 86Box 는 DRB 쓰기를 자기 DIMM 구성으로 재유도한다 (오라클 편의).  SeaBIOS 는 쓰고-되읽기로 사이징 |
| `has_w83877_superio` | 없음 (COM/LPT 는 레거시 주소로 켜짐) | 있음 | Award ROM 이 프로그램한다.  [DESIGN-SERIAL-LPT.md](DESIGN-SERIAL-LPT.md) §2.3 |
| `ide_bmiba_decodes_16bit` | 아니오 | 예 | SeaBIOS 는 32 bit 로 BAR 를 사이징해 상위 0 이면 패닉 |
| `ide_enabled_at_por` | 예 (PIIX3 IDE 가 디코드 켠 채 깨어남) | 아니오 (실리콘대로 꺼짐) | SeaBIOS 는 IDETIM 을 쓰지 않는다 |

**ROM 이 안 박힌 빌드에서의 강등은 머신 통째로** 한다 (`[MACHINE] … running '90s' instead`) — 계측 머신의
NVRAM 규칙·SMI 게이트를 SeaBIOS 에 쥐여 주면 초기 SMM 셋업에서 멈춘다.

PCI 인벤토리를 바꾸는 속성(`has_piix4_acpi`)은 `pci_inventory_hash` (`src/tools/snapshot.c`) 를 바꾸므로 그 축의 스냅샷은
다시 떠야 한다.  ACPI 표는 fw_cfg 로만 나가고 Award ROM 은 fw_cfg 를 읽지 않는다 — `acpi_build.c` · `dsdt.dsl` 은 제품 머신
전용 관심사다.  `$PIR` · MP 표는 우리 코드에 생산자가 없다 (축마다 그 펌웨어가 만든다).

## 열린 것

- 층별 오버라이드 범위(③ 자유 · ② 범위 · ① 금지)를 ini 스키마 · `config.py` 로 강제하는 법.
- 세대 머신 ↔ 오라클 머신 대응을 어디에 적을지 (지금은 86run 이 ini 부품 키를 자기 템플릿으로 번역한다).
- 미모델링: fast-off 타이머 (SMIREQ bit5) · i440FX `cfg[51]` 의 `cpu_busspeed` 의존 비트.
