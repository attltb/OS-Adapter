# Pre-VM Setup + Vintage POST 화면

게스트 시작 전 단계의 UX: VMM이 뜨자마자 그리는 **vintage POST 화면**, 거기서 **DEL로 들어가는
pre-VM Setup**, 게스트 OS 인계 직전의 **Award-style System Configurations 표 (R4)**.
실제 PC의 «POST 진행 화면 + DEL to enter Setup» 경험과 형태·타이밍을 맞춘다.

## 불변

- **Layer 1 = runtime-only.** Pause/Snapshot/Screenshot은 게스트 의존이라 pre-VM 단계엔 없다.
- **Layer 2(Setup) = 단계 무관.** 자체 `hypervisor_surface`에 풀스크린.  진입점 두 곳: pre-VM
  (POST 중 DEL), Running (메뉴 핫키 — 기본 Ctrl+Alt+Pause → Layer 1 메뉴 → Setup).
- **Vintage POST 화면 = 항상 표시, 토글 없음.** POST 진행 메시지는 실제 호스트 단계를 반영한다
  (가짜 애니메이션 없음).
- **DEL 힌트 = 부팅 화면 하단 상시 슬롯, 첫 화면부터.** 카운트다운/별도 대기 없음 — 호스트·장치
  init 자체가 입력 윈도다.
- **DEL 키만** (F2/F12 등은 받지 않는다).
- **POST 중 DEL 이 회복 경로.** 토폴로지 오설정으로 부팅이 깨져도 다음 부팅의 DEL 로 Setup 에 들어가 고칠 수
  있다 (메뉴 핫키는 2026-11-18 부터 바꿀 수 있어 회복 경로가 아니다).
- **통합 렌더링 경로.** POST 화면 / UI / 게스트 모두 같은 파이프라인(`present` + `compositor`)이라
  Setup에서 바꾼 화면 모드가 부팅 화면에도 적용된다.
- **시각 자산 = BMP V5 파일** (32-bit BGRA, 무압축): 우리 로고 = 설치 폴더 `boot/ASSETS/LOGO.BMP` (SETUP.INI
  `post_logo_image = auto` · 기본값 · 머신마다 사본을 두지 않고 직접 읽음 — 2026-12-20 사용자 · 플러그 그림 = `tools/gen-logo.py`,
  VGA 16 색 중 한 색 — POST 화면이므로 한두 색만) · 사용자가 고른 그림은 그 파일의 ref · 인증 마크는 기본 없음 (사용자가 고른 것만).
  설치 폴더 없이 홀로 도는 머신 폴더 (dev 하네스) 는 제 `ASSETS/` 가 그 자리다 (`meta_asset_root`).  전에 만든 머신의 사본은
  열 때 우리 그림과 바이트까지 같으면 지워지고 설정이 auto 가 된다 (§post-pic · setup_cfg.c · 옛 마크도 지움).  누락은 silent skip
  (자리만 비움).  BMP V5 = 무손실 + 알파 + 외부 의존 없음.
- **부팅 화면 텍스트 색 = 밝은 회색 (CGA #07, 0xAAAAAA on 0x000000).**

## DEL → pre-VM Setup

- `input_router`가 `UI_MODE_BOOT` 중 DEL을 보면 `early_del_set()`으로 래치한다 (`src/driver/early_del.h`).
- `vmm_main.c`가 호스트 init 뒤·게스트 인계 전에 `early_del_was_pressed()`를 본다.  참이면
  디스플레이를 DRM으로 승격(`host_display_promote`)하고 `ui_setup_set_pre_vm(TRUE)` +
  `ui_setup_enter()`, Setup 계열 모드가 끝날 때까지 호스트 poll로 대기한다.
- 같은 진입을 `FORCE_SETUP=1`(어플라이언스 `osaenv.FORCE_SETUP=1`)이나 Setup 안에서 시작하는
  SELFTEST가 강제한다.  스냅샷 auto-load로 시작하면 건너뛴다.
- pre-VM Setup의 Save는 «Save & Continue» (즉시 reload+적용) — «Save & Reboot»은 숨긴다.
- Setup 풀스크린은 진입 즉시 POST 화면을 덮고, POST 화면으로 돌아가지 않는다.
- `POST_WARMUP_MS` (최대 5000): 콜드 부팅 때 모니터가 깨어날 시간을 POST 화면에서 붙든다
  (DEL로 끊김, 재부팅 re-exec 때는 건너뜀).

## R4 System Configurations 표

- **게스트 VGA 텍스트 버퍼(B8000)에 직접 사전-페인트**하고 OS handoff 때 보존된다
  (`src/ui/sysconfig_screen.c` `sysconfig_paint_screen`).  SeaBIOS 패치(`third_party/seabios/src/
  bootsplash.c` — mode 3 NOCLEAR + 배너 suppress)가 mode 3 set 때 지우지 않게 한다.  fw_cfg 데이터
  채널은 쓰지 않는다 — 필드를 다 가진 hypervisor가 셀 단위로 쓴다.
- **필드 default = 호스트 패스스루 (`auto`)** — CPU/cache는 CPUID/MSR/TSC에서 `sysconfig_resolve`
  (`src/ui/sysconfig.c`)가 그 자리에서 푼다.  Serial/Parallel 은 에뮬된 COM/LPT 가 디코드하는 주소를
  BIOS 탐색 순서로 (3F8 2F8 3E8 2E8 · 378 278 — SETUP.INI 의 `None` 은 auto 로 읽는다).  원천이 없는 필드(DRAM rows)는 정직하게 `None`.  상자 셋째 줄은 두 보드 모두 `Co-Processor : Installed` (계측 보드 둘의 Award 4.51 꼴).
- **꼴 = 계측 보드의 실 Award 4.51** (11-20 — ROM 의 서식 문자열과 화면에서 읽음): PII 보드 = 4.51PG (p65up5) ·
  486 보드 = 4.51G (vli486sv2g).  공통 격자 = 제목 1 행 · 상자 2–13 행 · 라벨 2/42 열 · 값 22/62 열.  PII:
  `CPU : Pentium II CPU at 300MHz` · Cache Memory = L2 · 하드 = `<CHS |LRG |LBA >,Mode N, nnnMB` (변환은
  SeaBIOS 규칙 · Mode 는 IDENTIFY word 64) · `EDO DRAM at Row` = 440FX DRB 맵 · `BEDO DRAM at Row : None` ·
  PCI 목록 = 브리지 빼고 19 행부터 · IDE IRQ `14/15`.  486 (4.51G): 하드 = `User Type ,  nnnMB` · CD = `None` (4.51G 는 ATAPI 를 모른다) ·
  Cache Memory = 보드 외부 캐시 = 모델 없음 → `None` (실 ROM 은 우리 보드에서
  1024K — 캐시 크기 탐침이 앨리어싱을 하나도 못 찾으면 마지막 단계로 떨어져 최대값 1 MB 를 쓰는 것.
  캐시가 없는 에뮬 (우리 · 86Box) 은 늘 이 길이라 캐시가 있다는 뜻이 아니다 — sysconfig.c 주석).  옛 기계 흉내는 사용자가 SETUP.INI에 verbatim 값으로 (예: `cpu_type = PENTIUM-S`,
  `cpu_clock_mhz = 75`).

## 저장 매핑

| 항목 | 위치 | 비고 |
|---|---|---|
| `post_logo_image` · `post_mark_image` | `setup_cfg` | 로고 · 우상단 마크 그림 (빈 값 = 없음) · 로고의 기본 `auto` = 설치 폴더 `boot/ASSETS/LOGO.BMP` · 마크는 없음 |
| `[sysconfig]` 필드 (R4) | `setup_cfg` (auto/verbatim) | CPU / cache / I/O 그룹 |

## 구현 위치

- POST 화면: `src/ui/ui_boot.{h,c}` (라인 누적, dot-leader, pending/ok, chrome, 자산 로드)
- DEL 래치: `src/driver/early_del.h`, `src/driver/input_router.c`, 구현 `src/host/ui_screen_stubs.c`
- pre-VM Setup 진입: `src/vmm_main.c`
- R4: `src/ui/sysconfig.c` (resolver), `src/ui/sysconfig_screen.c` (B8000 쓰기),
  `src/config/setup_cfg.{h,c}` (필드)

## 참조

- `../host/DESIGN-HYPERVISOR-UI.md` — Layer 1 / Layer 2 전반.
