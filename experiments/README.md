# experiments/

실험 환경 설정을 담는다. `make new` (우리 OS Adapter 에뮬), `make new-dos`
(네이티브 QEMU+SeaBIOS 베이스라인), `tools/qrun.sh` (자동 테스트 세션)이
모두 동일한 `.ini` 파일을 단일 진실 원본으로 읽는다.  DEBUG-INFRA.md
§7.6의 "동일 실험에서 네이티브 vs 우리 에뮬 동작 비교"가 정직하려면
**양측이 같은 config에서 출발해야 한다**.

형식 전체 = [docs/oracle/DESIGN-EXPERIMENT-INI.md].
본 문서는 사용법 + 빌드 파이프라인 측면만.

## ini 는 게스트 PC 를 묘사한다

```ini
[experiment]
schema      = v3
name        = full
description = Win98 SE · Trio64 · 설치 끝난 상태

[disk.c]                            ; 게스트 하드 디스크 이미지 (빈 디스크는 size_mb = 512)
image = experiments/masters/installed/WIN98-trio64-full.osad

[machine]                           ; 게스트 PC — 슬롯 = <종류> <내용>
ram_mb           = 128
priority         = 0xE0, 0x80
video            = s3_trio64
primary_master   = hdd c            ; [disk.c]
primary_slave    = hdd doskit:      ; 자산 통째
secondary_master = cd w98media:/kor/ko_win98_se_oem.iso   ; 자산 안의 파일
floppy_a         = 3.5_hd           ; 빈 드라이브
```

- 우리 앱 · 박스 러너 · 86Box · QEMU · Bochs · DOSBox 가 이 한 정의에서 같은 PC 를 만든다 (`tools/ini_axes.py`).  그 프로그램에 없는
  장치면 멈추고, ini 의 `[axis.qemu]` 등이 대신 쓸 것을 정한다.  무엇이 다른지는 `tools/config.py runs-on <축> <ini>`.
- 우리가 도는 호스트의 배선 (USB 자동 마운트 등) 은 그것이 시험 대상일 때만 `[host.usb.x]` 로 적는다 — 우리 앱만 돌린다.
- 자산 (`doskit:` · `w98media:`) = `experiments/lib/<이름>/` 폴더.  무엇이 없고 어떻게 구하나 = `tools/config.py check <ini>` · `tools/assets.py`.
- 슬롯이 없으면 그 머신의 기본 장치다 — 채워진 모양은 `tools/config.py devices <ini>`.  보드에 늘 있는 것 (PIT · PIC · RTC …) 은 안 적는다.

## 디렉터리 구조 (`experiments/ini/<분류>/`)

`.ini` 는 분류별 하위 디렉터리에 모아 둔다 (`testcpu/` 를 일반화한 형태).
파일명에서 분류가 이미 드러나는 중복 토큰은 뺀다 — 예: `win31/installed.ini`
(옛 `installed-win31.ini`), `disk/atapi.ini` (옛 `atapi-test.ini` (소실)).

| 분류 | 담는 것 |
|---|---|
| `freedos/`  | FreeDOS 기본·설치·플로피 부팅 (`default`, `install-*`, `installed-floppy*`) |
| `msdos/`    | MS-DOS / DOS 6.2 설치·부팅 (`install`, `installed`, `*-hdos62`) |
| `win31/`    | 영문 Windows 3.1 (`installed`, `cirrus`, `s3`, `koumei*`) |
| `win31kr/`  | 한글 Windows 3.1 (`installed`, `koumei*`, `s3`) |
| `rung/`     | 실제 앱·게임 회귀 (`r1hp`, `r2wolf3d`, `r7doom`, `pop14` …) |
| `cpu/`      | CPU 정확성 프로브 (`tcpu*-rm`, `stoswrap` …; 옛 `testcpu/`) |
| `sound/`    | OPL3 / SB16 / PC 스피커 / CD-DA |
| `video/`    | VBE·VGA·Cirrus·S3 렌더 (`vbe*`, `vga*`, `s3*`, `lfbtest`, `scrncrc` …) |
| `disk/`     | IDE·ATAPI·CUE·플로피 백엔드 |
| `input/`    | i8042·PS/2 키보드/마우스 |
| `platform/` | PIT·CMOS·PIC·PCI·ACPI·전원상태·NE2000·XMS |

새 실험은 알맞은 분류에 넣는다.  `tools/make-repro.sh` 가 만드는 임시 repro
`.ini` 는 최상위(`experiments/`)에 떨어질 수 있고, 그건 그대로 둔다(수명이 짧음).

## 사용

```bash
make new                                         # experiments/ini/freedos/default.ini
make new CONFIG=experiments/foo.ini              # 임의 실험
make new-dev                                     # default-dev.ini 래퍼
make new-dos CONFIG=experiments/foo.ini          # 위와 동일 실험, 네이티브 비교
tools/qrun.sh --config experiments/foo.ini       # 자동 테스트 세션
tools/brun.sh --config experiments/foo.ini       # Bochs 베이스라인
make new-86box CONFIG=experiments/foo.ini        # 86Box 실기급 오라클 (GUI)
tools/86run.sh --config experiments/foo.ini --headless  # 86Box 헤드리스 (key/vramdump)
```

`make new-bochs` 는 이미 설치된 게스트를 부팅하는 용도라 설치 시나리오 (빈 C: — `[disk.c] size_mb`) 와는 안 맞는다.

## 빌드 파이프라인에서의 역할

`tools/make-machine-dir.sh --config <ini> <폴더>` 가 ini 하나를 머신 폴더 (VMM 의 META) 로 만든다 — 하니스와 `make new` 가 부른다:

- `SETUP.INI` · `TOPOLOGY.INI` · `BOOT.INI` 와 그 `.DEFAULTS` 사본 ← `config.py setup-ini` · `topology-ini`
- `CMOS.DEFAULTS.INI` ← `[experiment] rtc_seed`
- `SNAPSHOT/` ← `initial_state` · `ASSETS/` · `meta_seed` 파일
- `disks/` ← 게스트 디스크 (`tools/run-guest-images.sh`: 마스터를 펼치거나 빈 디스크를 만든다)

QEMU/Bochs 조립:
- `tools/config.py qemu-devices --side our` → 호스트 측 `-drive`/`-device`
- `tools/config.py qemu-devices --side native` → `make new-dos` 용 게스트 PC 전체 (`tools/ini_axes.py`)
- `tools/config.py bochs-devices` → `tools/brun.sh` 의 bochsrc

## `tools/config.py` 서브커맨드

| 커맨드 | 용도 |
|---|---|
| `get <path> <section.key>` | 단일 값 — 키는 `config.py` 안쪽 이름 (`IMG.c.image` · `NVME.boot.main.ram_mb` · `host.ram_mb`) |
| `dump-make <path>` | `CFG_* := value` 형태로 모든 스칼라 덤프 (Makefile 용) |
| `dump-header <path>` | OS Adapter 가 `#include` 할 `#define CFG_*` 생성.  target 인스턴스 키는 `CFG_GUEST_*` 별칭으로도 emit (.efi-side stable name) |
| `qemu-devices <path> --side {our,native}` | 호스트 디스크 → QEMU 플래그.  native 측은 게스트 PC 전체 (디스크 · RAM · 카드 · 소리 · 네트워크) |
| `bochs-devices <path>` | 게스트의 드라이브 → bochsrc 지시어 |
| `topology-ini <path>` | 인스턴스 평탄 토폴로지 → `/TOPOLOGY.INI` 본문 (FDD form-factor → CMOS 캐노니컬 변환) |
| `build-deps <path> [--folders]` | ini 가 쓰는 자산의 구운 이미지 경로 한 줄씩 — make 가 실행 전에 굽는다 (`--folders` = 원본 폴더로 붙는 것은 뺌) |
| `runs-on <축> <path>` | 그 축이 못 돌면 까닭 · 돌면 거기서 ini 와 다른 점 |
| `check <path>` | 이 컴퓨터에서 어느 축이 돌 수 있나 · 없는 파일과 구하는 법 |
| `resolve <path>` | 게스트 PC 를 실제 파일로 푼 JSON |
| `instance-target <path>` | `.efi 디스크 섹션 이름` + `target 인스턴스 sub-section 이름` 두 줄로 emit |
| `guest-images <path>` | `[disk.*]` 마다 `<파일 이름> <원본 \| -> <size_mb \| -> <blank_style>` — run-guest-images.sh 용 |
| `img-prep <path>` | 대조 축이 쓸 C: raw 준비 (마스터 펼침 · 빈 디스크) |
| `setup-ini <path>` | target 인스턴스 SETUP 키 → `/SETUP.INI` 본문 (setup_cfg.c 의 multi-section 포맷) |

Make/C 헤더 변수명 규칙: `CFG_<SECTION>_<KEY>` 대문자, 점은 `_` 로 치환.
target 인스턴스 키는 `CFG_GUEST_<KEY>` 로 alias.

[docs/oracle/DESIGN-EXPERIMENT-INI.md]: ../docs/oracle/DESIGN-EXPERIMENT-INI.md
