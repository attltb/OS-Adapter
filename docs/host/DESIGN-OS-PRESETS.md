# New Machine — OS 로 고르는 추천 구성 (§os-preset)

상태: **구현 (2026-12-22)**

## 1. 결정 (2026-12-22 사용자)

- New Machine 에 «추천 구성» 입구를 둔다 — 설치할 OS 를 고르면 그 OS 에 맞는 구성이 채워지고
  사용자는 **확인만** 한다.  지금의 하드웨어부터 묻는 마법사는 «직접 구성» 으로 그대로 남는다.
- 확인 화면은 **지금의 Summary 를 그대로** 쓴다.  항목마다 «왜 이 값인지» 붙이지 않는다 (사족 — 지저분해 보임).
- **설치 매체 줄**을 넣는다 — 사용자가 **가진** CD · 플로피 이미지 파일을 Picker 로 고른다.
  우리는 어떤 OS 설치 디스크도 번들하지 않는다 (FreeDOS 만 GPL 이라 번들 — 지금 그대로).

## 2. 흐름

```
Name ─▶ Setup Type ─┬─ Set It Up for an Operating System ─▶ Operating System ─▶ Installation Media ─▶ Summary
                    └─ Choose the Hardware Manually ─▶ (지금의 페이지들: Class · Paravirtual · Memory · Video · Sound · Clock · C: …) ─▶ Installation Media ─▶ Summary
```

- **Setup Type** (새 페이지): 첫 줄 = «Set It Up for an Operating System» (기본 선택) · 둘째 줄 = «Choose the Hardware Manually».
  설명 문단 · 줄 옆 작은 글씨 없음 — 이름이 하는 일을 말한다 (2026-12-22 사용자).
- **Operating System** (새 페이지): §3 의 표, 연대순.  고르면 `mg.nw` 를 그 프리셋으로 채운다
  (`apply_class_defaults` 뒤에 프리셋 값을 덮는 모양 — §new-defaults 와 같은 길).
- **Installation Media** (새 페이지 · 두 길 공통 · FreeDOS 를 까는 머신은 건너뜀): «None» · «CD Image…» · «Floppy Image…»
  (MS-DOS · 3.1 은 플로피 줄이 위).  파일은 Manager 의 파일 목록 (`ui/mgr_files.c` — Setup 의 Picker 가 아니다 · 12-21) 에
  «OS Adapter Folder» (설치 폴더) 를 첫 자리로 · 마지막으로 고른 이미지의 폴더에서 열림 (§media-place 12-30) · CD 묶음은 기술 파일 하나만 (§cd-set 과 같은 규칙) · 플로피 목록은 4 MB 넘는 파일을 뺀다 (하드디스크
  이미지 .img).  고른 파일은 머신이 여는 참조로 적는다: 디스크 풀 안 = `pool:/…` · 그 밖 = 그 파일이 있는 볼륨의 `gpt:` / `mbr:`
  (fs_volume 에서 st_dev 로 찾음 · 머신이 못 보는 드라이브면 거절).  고르면 그 슬롯에 매체를 꽂고 부팅 순서를 그 드라이브 먼저로:
  CD → `0xE0, 0x80` · 플로피 → `0x00, 0x80` (검증된 설치 ini 들과 같은 순서 — §4).  None = 지금처럼 C: 만.
- **Summary**: 지금 그대로 + 한 줄 «Installation Media: <파일 이름>».  Back 은 직전 페이지로.

### 2.1 새 머신의 시계 — 클래스의 연도에서 시작 (§class-clock · 2026-12-27 사용자)

- 486 = 1992 · Pentium II = 1997 · Pentium 4 = 2002 (`tools/devspec.py` CLASSES `year`).  **연도만** 바꾸고 월 · 일 · 시각은 지금 그대로.
- 직접 고르는 길에는 «Clock» 쪽 (Sound Card 다음): `Year <연도>` · `Current Time`.  OS 추천 구성은 묻지 않고 Summary 에 보인다 —
  Linux (Debian 12) 만 현재 시각 (`now` · apt 와 TLS 가 서명보다 이른 시계를 거절한다).
- 머신 폴더의 `CMOS.DEFAULTS.INI` (`year` · `first_start = 1`) → 저장된 CMOS 가 없는 첫 시작과 Load Setup Defaults 때 적용 (`cmos.c`).
  `CMOS.BIN` 을 미리 만들지 않는다 — 있으면 첫 부팅의 하드웨어 시더가 물러난다.
- 이미 만든 머신, 하네스가 만든 머신 (`first_start` 없음) 의 시계는 그대로.  Setup 에서 클래스를 바꿔도 시계는 건드리지 않는다.

## 3. OS 프리셋 (초안 — 근거가 있는 것만)

연대순.  값은 **검증된 마스터** (`experiments/masters/installed/`) 가 실제로 돈 구성에서 가져온다.
Class 는 New Machine 의 클래스 (`tools/devspec.py` CLASSES).  한국어판 · 영문판은 하드웨어 구성이 같아 한 줄로 둔다.

| OS | Class | Memory | Video | Sound | C: | FreeDOS | 근거 (마스터 · ini) |
|---|---|---|---|---|---|---|---|
| MS-DOS 6.x | 486 | 32 MB | S3 Trio64 (VLB) | SB16 (클래스 기본) | 512 MB | No | MSDOSKR-trio64-installed · `msdoskr/trio64/install.ini` (플로피 설치) · `486/486vlb-trio64.ini` |
| Windows 3.1 | 486 | 32 MB | S3 Trio64 (VLB) | SB16 (클래스 기본) | 512 MB | No | WIN31*-trio64-installed (MS-DOS 위 설치) |
| FreeDOS | Pentium 4 | 클래스 기본 | Voodoo3 2000 (클래스 기본) | **SB16** (+ 보드 내장) | 클래스 기본 | **Yes** | FREEDOS-{cirrus,trio64,virge} · i845 + SB16 검증 (§3.1) |
| Windows 95 | Pentium II | 32 MB | S3 Trio64 | SB16 (클래스 기본) | 4 GB | No | WIN95-trio64-installed-kor-4g · `win95/trio64/full.ini` · `install-kor.ini` (OSR2 CD 부팅) |
| Windows 98 | Pentium II | 128 MB | S3 Trio64 | SB16 (클래스 기본) | 4 GB | No | WIN98-trio64-installed-kor · `win98/trio64/full.ini` · `install-kor.ini` (SE OEM CD 부팅) |
| Windows XP | Pentium 4 | 512 MB | Voodoo3 2000 (클래스 기본) | 보드 내장 | 클래스 기본 | No | XPPRO-SP3-KOR-i845 · `p4/xp-hd.ini` |
| Linux (Debian 12) | Pentium 4 | 512 MB | Voodoo3 2000 (클래스 기본) | 보드 내장 | 클래스 기본 | No | DEBIAN12-i845 |

**«클래스 기본» C: 가 볼륨에 안 들어갈 때 (§preset-fit · 2026-12-28)** — Pentium 4 의 80 GB 는 64 GB USB 에 안 들어가 XP · FreeDOS · Linux 가
거절됐다.  이제 그 클래스의 크기 목록에서 **빈 공간의 절반 이하인 가장 큰 것**으로 줄인다 (64 GB USB → 16 GB · 절반에 드는 것이 없으면 목록의
가장 작은 것 · 그것도 안 들어가면 예전대로 거절).  «들어가는 가장 큰 것» 이 아닌 까닭: exFAT 는 이미지를 통째로 써야 하고 (§image-fill) 볼륨을
한 디스크가 다 차지한다.  줄인 크기는 Summary 에 보인다.  표에 크기가 적힌 OS (512 MB · 4 GB) 는 줄이지 않는다.
확인 (어플라이언스 · QEMU · exFAT 볼륨): 58.6 GB → FreeDOS · XP · Linux 16 GB · 6 GB → 4 GB (둘 다 FreeDOS 를 만들어 `C:\>` 까지) · 3.5 GB → 거절.

결정 (2026-12-22 사용자):
- **XP 비디오 = Voodoo3 2000** — XP 가 드라이버를 스스로 잡아 설치가 쉽고, 늘 동작한다.  Glide PT 는 붙이지 않는다 — §3.2.
- **95 · 98 소리 = SB16** — `full.ini` 들 (ini 에 sound1 이 없으면 슬롯 기본 SB16) 에서 가장 많이 검증됐고 Pentium II 클래스 기본이다.
- **MS-DOS · 3.1 비디오 = S3 Trio64 (VLB)** (사용자가 맡김) — DOS 마스터들이 돈 Trio64 와 같은 칩, VESA (VBE) 가 있어 SVGA 게임이
  돈다.  ISA VGA 는 VESA 가 없다 · GD5428 VLB 는 2 MB 에 MMIO BitBLT 없음.
- **Windows 3.1 설치 매체 = DOS 부팅 플로피** (MS-DOS 와 같이) — DOS 를 먼저 깔고, 3.1 디스크는 그 뒤 Setup 에서 바꿔 끼운다.

### 3.1 FreeDOS 의 클래스 = Pentium 4 (2026-12-22 사용자 결정)

사용자 의견 (2026-12-22): FreeDOS 는 BIOS 시대 끝까지 쓰였고 LiveCD 의 게임들도 사양이 낮지 않다 — 486 이 아니라 P4 가 맞지 않나.
- 486 이 아닌 것은 동의.
- P4 의 걸림돌 = **소리**: P4 클래스는 보드 내장 CT5880 (PCI) 이고 ISA SB16 이 기본이 아니다 — DOS 게임은 SB 포트를 직접 친다.
  i845 + SB16 은 검증된 판이 없다 (`experiments/ini` 에 machine = i845 · sound1 = sb16 조합 0).
- 안 = **Pentium II** (SB16 기본 · 검증된 FreeDOS 마스터의 PCI 카드들과 같은 쪽) — 또는 P4 + SB16 을 먼저 검증.
- **검증 (2026-12-22)** — `sound/sb16.ini` · `sound/sb16-rate.ini` 를 i845 + Voodoo3 + `sound1 = sb16` 로 바꿔 돌림:
  - JIT_ONLY: 기본 시험 (DSP · 8/16 비트 DMA · IRQ5 · 믹서) 통과 · 속도 행렬 13/13 — 기본 보드와 같은 결과.  **i845 보드 자체는 걸림 없음.**
  - HYBRID (i845 의 기본 엔진 · machine.c `engine_auto_hybrid`) 의 속도 행렬 1/13 은 **시험의 결함**이었다 — 대기 한도가 바쁜 대기 횟수
    (`spin = 0x4000000`) 라 빠른 HV 에서 0.7 초 만에 끝나 모든 줄이 714 ms 였다 (블록 간격 자체는 맞았다).  한도를 BIOS 틱으로 바꾼 뒤
    (`tools/tests/device/sb16rate.c`) i845 HYBRID · i440FX HYBRID · HV_ONLY · JIT_ONLY 모두 13/13.
  - **결론: P4 + SB16 은 걸림 없음.**

### 3.2 XP 의 Glide PT — 붙이지 않음 (2026-12-22 사용자)

2026-12-22 확인 (HYBRID · 설치된 XPPRO-SP3-KOR-i845 · Voodoo3 + `addon3d = glide_pt`): 부팅 · 바탕 화면 정상 · 호스트 Glide 라이브러리 실림.
단 **이미 설치된 XP 에 붙이면 첫 부팅에 «새 장치를 설치했습니다 — 다시 시작하시겠습니까?»** 가 한 번 뜬다 (다시 시작 뒤 조용).
XP 가 장치를 machine.inf «표준 시스템 장치» 에 묶는 것이고 (SPEC-GLIDE-PT §XP 설치) 프리셋은 새 설치라 설치 중에 묶일 것 — **새 설치에서 상자가
안 뜨는지 확인한 뒤** 붙인다.  붙여도 Glide · OpenGL 은 게스트 쪽 `OSASETUP.EXE` 를 깔아야 쓰인다.
목록에 없는 OS (NT4 · 2000 · ME 등) 는 검증 마스터가 생기면 줄을 더한다.

## 4. 구현 (2026-12-22)

- 프리셋 표: `tools/devspec.py` `OS_PRESETS` (`OsPreset` · check() 가 보드 · 버스 · 메모리를 검사) → `devspec_ospresets[]`.
- `mgr_new_t` (manager_create.h): `media` (none · cd · floppy) · `media_ref`.  `mgr_create` 가 TOPOLOGY.INI 에 `[cd.0] image` /
  `[fdd.a] image`, BOOT.INI (+ DEFAULTS) 에 `priority = 0xE0, 0x80` / `0x00, 0x80` 을 쓴다.  매체가 없으면 BOOT.INI 없음 (예전대로 C: 만).
- 페이지: `PG_SETUPTYPE` · `PG_OS` · `PG_MEDIA` · `PG_MEDIA_FILE` (ui_manager.c).  Custom 길은 PG_CLASS 로 들어가 예전과 같고,
  FreeDOS 를 안 까는 경우 (빈 디스크 · 패스스루 · 디스크 없음) 끝에 Installation Media 가 붙는다.
- 확인 (prun · Manager 화면 · 디스크 풀의 파일): Win95 → W95KOR.ISO → TOPOLOGY · BOOT 이 위대로 · 켜면 «Booting from DVD/CD» ·
  MS-DOS → hdos62-1.img → 켜면 한글 MS-DOS 6.2 설치 화면 · FreeDOS → P4 · SB16 · 80 GB 에 FreeDOS 1.4 부팅 · Custom 길 예전 기본값.
  **안 해 본 것**: 디스크 풀 밖 드라이브의 파일 (`gpt:` / `mbr:` 참조 — prun 엔 호스트 드라이브가 없다) · 박스 러너 창 · 윈도우 빌드.
