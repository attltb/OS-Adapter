# OS Adapter 자가 업데이트

2026-11-24 사용자와 합의 · 구현됨 (조각 나눠 받기까지).  설치 배치는 [DESIGN-INSTALL-LAYOUT.md](DESIGN-INSTALL-LAYOUT.md).

## 열린 것

- 시험 안 한 길: MOK 등록 요청이 남은 채 OS Adapter 로 부팅 (MokTimeout 을 그대로 둬야 함) · `MOKTIMEOUT.TXT` 의 `prev N`
  (사용자가 따로 정해 둔 값) — 코드 길만 있음.
- Fedora GRUB 엔 ntfs · exfat 모듈이 없다 (Secure Boot 와 무관) — 그 GRUB 으로 NTFS · exFAT 설치 폴더를 읽는 길은 따로 볼 일.
- 형식 1 다리 (아래 §나눠 받기) 를 언제 걷을지 — 남은 옛 판 사용자가 없을 때.
- Wi-Fi 만 있는 컴퓨터: 어플라이언스가 지금 유선만 — 게스트 네트워크와 **같은 기존 한계**라 따로 다루지 않는다.  어플라이언스
  Wi-Fi 지원이 생기면 확인 경로도 같이 풀린다 (사용자 2026-11-24).

## 누가 무엇을 업데이트하나

- **OS Adapter (베어메탈 앱 = 설치 폴더의 `boot/`: 커널 · initramfs · 에셋) 는 스스로 업데이트한다.**  자체 OS 성질을
  가진 기계이기 때문이다 (사용자).
- 각 OS 의 패키지 · 설치기 (.deb · .rpm · 윈도우 Inno) 가 업데이트하는 것은 **번들 · 원격 컨트롤러** 뿐이다.  OS 패키지
  안의 페이로드는 «처음 설치하는 매체» 다.  패키지 업그레이드 (.deb postinst · .rpm %post · tar `install.sh`) = `grub-linux` 만
  (새 grub.d 스크립트로 메뉴만 다시) — `boot/` 는 안 건드림.  윈도우 업데이트 = 번들 파일만 (도우미 안 부름).
  ★내려가기 막기: `create` / `install` 이 이미 있는 `boot/` 가 페이로드보다 **새 판** (자가 업데이트로 올라간) 이면 거절
  («… newer than this installer's … (it updates itself) — left as it is») · `--allow-older` 로만 덮음.  같은 판 이하면
  새로 고침 (마법사 다시 돌리기 = 고치기).
- 윈도우 ① 의 ESP 파일 (shim · MokManager · GRUB) 은 `boot/` 밖이라 자가 업데이트가 안 바꾸고, 윈도우 번들 업데이트가
  `osa-install esp-refresh` 로 바꾼다 (DESIGN-INSTALL-LAYOUT.md §bl-guard).
- 원격 관리자 (리눅스 · 윈도우 — 설치 폴더를 다른 OS 에서 다룰 때) 도 같은 «받기» 를 한다: 어플라이언스가 남긴
  `manager/UPDATE.INI` 를 읽어 묻고, 승낙하면 그 OS 의 `osa-install update-fetch` 가 `boot.new` 를 준비 — 교체는 여전히
  어플라이언스의 다음 시작.  §win-selfupdate (2026-11-27): 윈도우는 번들의 `osa-install.exe` (내려받기 = 윈도우 기본
  `curl.exe` · 풀기 = `tar.exe` · 같은 볼륨이면 하드 링크) · `tools/pieces-update-selftest.sh` 가 윈도우 도우미로도 통과.

## 사용자에게 보이는 흐름 — 기본은 수동

- 확인: 어플라이언스가 네트워크에 붙으면 (appliance-init 의 배경 DHCP — 지금 유선만) 배경에서 새 버전을 확인하고 결과를
  설치 폴더에 기록한다.  ★확인은 자동, **적용은 사용자가 고른 뒤 다음 부팅** (사용자) — 자동 업데이트가 아니다.
- **Manager 에 들어올 때** 새 버전이 기록돼 있으면: 새 버전 안내 + 업데이트할지 묻는다 (`PG_UPDATE` · «OS Adapter X is out …
  about N MB» · Update to X / Not Now — Not Now 는 이 세션만) · 받는 중 진행 MB · 끝나면 목록 상태 줄 «ready - it starts from
  the next start».
- **GRUB 에서 머신을 바로 켰을 때**: 묻지 않는다.  Setup Main ▶ Version Number (`DV_VERSION`) 에 새 판이면 `[New: X]` 깜빡
  (1 Hz) · 받는 중 `[n/m MB]` · `[Ready: X]` · Enter = 확인 모달 → 받기 · 토스트로 진행·완료·실패.
- 승낙 → 받아서 검증 → `boot.new` 에 준비 → **다음 부팅** 에 교체.  이전 판은 남겨 되돌릴 수 있게 한다.
- 구현 = `src/host/selfupdate.{h,c}` — 상태를 설치 폴더 파일에서만 읽는다 (UPDATE.INI · `.update/fetch.pid` 살아 있음 = 받는 중 ·
  `boot.new/.staged` = 준비됨 · `fetch.log` 마지막 줄 = 실패 · 진행 = `.update/osa-*.tar` 크기 합 · 크기 = UPDATE.INI `size`) → VMM
  이 다시 떠도 (머신 시작) 같은 상태.  «예» = 두 번 fork 한 `osa-install update-fetch` (VMM re-exec 에도 살아남음).

## Secure Boot — (A) 프로젝트 키 (사용자 결정)

- 서명 검사 고리: 펌웨어 → shim (Microsoft) → 배포판 GRUB → **우리 커널 파일 (`boot/bzImage`)** 만.  initramfs · 커널 명령줄 ·
  설치 폴더의 나머지는 검사 대상이 아니다.  우리 커널은 모듈 서명 강제 · lockdown 이 꺼져 있다 (`CONFIG_MODULE_SIG` ·
  `CONFIG_SECURITY_LOCKDOWN_LSM` 없음).  → **다시 서명이 필요한 업데이트 = 커널 자체가 바뀔 때뿐** (버전 · `.config`).  VMM · UI ·
  appliance-init · 모듈 · 에셋만 바뀌는 업데이트는 서명과 무관.
- (A): 커널은 **우리가 빌드 때 프로젝트 키로 서명**해 배포한다.  사용자는 처음 한 번 프로젝트 공개 인증서를 MOK 로 등록 (설치
  때 — MokManager 화면).  이후 커널 업데이트는 서명된 채로 와서 컴퓨터에 개인키가 필요 없다 → 윈도우에서 설치한 경우도 같은 길
  (DESIGN-INSTALL-LAYOUT.md §mok-win).  대가: 프로젝트 개인키를 우리가 안전하게 관리한다.
- 기각: (B) 이 컴퓨터 키를 설치 폴더에 (누구나 읽음 — 그 키를 믿는 리눅스까지 약해짐) · (C) 커널만 OS 패키지가 (원칙과 어긋남).
- 참고 — 지금 Secure Boot 가 막는 범위는 커널 파일뿐 (initramfs 바꿔치기는 못 막음).  더 단단히 하려면 initramfs 를 합친 단일
  서명 이미지 + 모듈 서명이 필요하고, 그러면 모든 업데이트가 서명 대상이 된다 — 지금 구조 유지 (2026-11-24 논의).
- 리눅스 설치기: 프로젝트 인증서는 설치기에 **내장** (`src/install/project_sb_cert.h` — `tools/gen-sb-cert-h.sh` 가 `keys/` 에서
  만들고 빌드가 어긋나면 거절) → `osi_linux_sb_enroll`: Secure Boot 가 켜져 있으면 ① 깔 커널 (페이로드의 `bzImage`) 이 프로젝트
  키로 서명됐는지 `sbverify` — 아니면 (개발 빌드) **아무것도 복사하기 전에** 거절 · ② 인증서가 이미 등록됐으면 끝 · ③ 아니면
  `mokutil --import` (한 번용 암호).  이 컴퓨터에서 서명하지 않고 키도 두지 않는다.  `osa-install sb-state` (off · enrolled ·
  enroll — root 불필요) → 마법사는 등록이 필요할 때만 암호를 묻는다.
- MokManager 는 10 초 안에 키를 안 누르면 부팅이 이어지고 **등록 요청이 사라진다** → 설치기가 `mokutil --import` 뒤
  `mokutil --timeout -1` (사용자 11-24) — 요청이 걸려 있을 때만 뜨므로 평소 부팅은 그대로 (컴퓨터 전체 설정이라 다른 프로그램의
  등록 요청도 기다림).  되돌리기: 바꾸기 전 값을 `manager/MOKTIMEOUT.TXT` 에 (`prev absent` | `prev N` — 처음 한 번만) → 어플라이언스가
  시작할 때 (`osa-install mok-timeout-restore`) 대기 중인 등록 요청 (`MokNew`) 이 없으면 원래대로 하고 적은 것을 지운다.
- GRUB 로더: 서명된 GRUB (`$lockdown = y`) 은 디스크의 .mod 를 모두 거절 → lockdown 이면 insmod 안 함 (내장 모듈뿐).  우분투
  서명 GRUB 에 **exfat 모듈이 내장돼 있지 않다** (ntfs · ext2 · fat · btrfs 는 있음) → 볼륨 상태 `OSI_VOL_SB_EXFAT` («exFAT —
  Secure Boot 가 켜져 있으면 쓸 수 없음» · 마법사 목록에서 못 고름 · `create`/`install` 도 거절).  이동식 표시가 먼저라 부팅 USB 는
  그대로 — USB 는 우리 GRUB (모듈 전부 내장) 이라 exFAT 을 읽는다 (사용자 11-24).
- 시험 `tools/mok-vm-test.sh` (우분투 24.04 · OVMF ms · Secure Boot 켜짐 · `boot1 · boot2 · boot3` · `REL=` 로 릴리스 묶음을 페이로드로).

## 배포 위치 — GitHub 릴리스 (2026-11-24 사용자 합의)

- 이 저장소의 GitHub 릴리스.  저장소는 지금 비공개지만 첫 공개 전 임시일 뿐 — **설치기가 완성된 뒤가 공개 시점** (사용자).
  익명으로 받으려면 공개여야 한다.
- 어플라이언스가 아는 주소는 **버전 목록 파일 하나** (`releases/latest/download/<목록>` — API 없이 · 익명 호출 한도 무관).
  묶음의 위치는 그 목록이 알려 준다 → 나중에 자체 도메인 등으로 옮겨도 이미 설치된 기계가 따라온다.
- **GitHub 는 믿음의 근거가 아니다**: 묶음은 프로젝트 키로 서명하고 어플라이언스는 그 서명을 확인한 뒤에만 적용한다 (계정 탈취 ·
  중간 바꿔치기 대비).
- 묶음은 배포 빌드 규칙 그대로 — 실 ROM 없음 (`make SHIP=1` + `ship-check`).

## 묶음 서명 (2026-11-24 사용자 합의)

- 서명하는 것은 **매니페스트 하나**: 버전 · 조각 목록 (아래 §나눠 받기).  어플라이언스는 매니페스트 서명을 확인하고 받은
  파일마다 해시를 맞춘 뒤에만 적용한다.
- **Ed25519** — TweetNaCl (`src/third_party/tweetnacl` · 공개 도메인 · 그대로).  공개키는 `keys/update-ed25519.pub` 에서 빌드 때
  (`vmm.mk`) 어플라이언스 안에 박는다.  해시 = **SHA-512** (TweetNaCl 의 것 하나로 — 스트리밍).
- **업데이트 키 ≠ Secure Boot 키**: MOK 커널 서명은 X.509 (RSA) 라 형식이 다르고, 나눠 두면 하나가 새어도 다른 하나는 안전하다.
  업데이트 개인키는 오프라인 보관.
- **낮은 버전 거부**: 지금 판보다 낮거나 같은 버전은 서명이 맞아도 받지 않는다 (예전 정상 판을 다시 내미는 공격).
- 전송: initramfs 의 busybox `wget` + `ssl_client`.  busybox TLS 는 인증서 체인을 검증하지 않지만 믿음의 근거는 위 서명이라
  상관없다 → 루트 인증서도 필요 없다.
  ★우분투 26.04 의 busybox 1.37.0 은 github.com 과 TLS 를 못 맺었다 («alert code 20: bad MAC» · 5/5 실패) · 우리가 빌드한 1.38.0 은 5/5 성공 (2026-12-25).

## 릴리스의 소스 코드 (GPL · 2026-12-25 사용자)

`tools/make-release.sh` 가 마지막에 `tools/make-sources.py` 를 불러 릴리스 폴더에 넷을 더한다 — **릴리스를 올릴 때 늘 함께 올린다**:
- `osa-source-V.tar.gz` = 우리 소스 (빌드한 커밋 · GPL-2.0).  저장소 통째가 아니라 SHIP 빌드에 필요한 폴더만이다 — 저장소에는 우리가 나눠 줄 수
  없는 것 (상용 벤치 · 옛 프로그램) 이 있다.
- `osa-source-parts-V.tar` = 버전을 고정해 받는 것 (Linux · BusyBox (+ glibc) · GRUB · shim · OpenGLide · FreeDOS 꾸러미 · GNU FreeFont).
- `osa-source-ubuntu-V.tar` = 빌드 PC 에서 복사한 우분투 라이브러리 · 도구의 소스 패키지 (정확한 버전 · Launchpad).
- `SOURCES-V.txt` = 어느 파일이 어느 소스에서 왔나 · SHA-256.

payload 와 initramfs 의 **모든 파일** 이 출처와 맞아야 한다 (설치된 패키지와 바이트 비교 · 아니면 `KNOWN` 표) — 하나라도 모르면 릴리스가 멈춘다.
새 부품을 실으면 `KNOWN` 과 `parts()` 에 더한다.  확인 = `tools/sources-selftest.sh DIR` (소스만으로 다시 빌드).  `--as-version` (시험) 은 안 만든다.

**윈도우 설치기** (`tools/make-installers.sh --windows` 로 따로 만든다) 를 올릴 때는
`tools/make-sources.py --version V --windows build/setup-win/build/isrc --out build/release/V` 를 한 번 더 →
`osa-source-windows-V.tar` + `SOURCES-windows-V.txt` (FFmpeg · SDL2 · virglrenderer · MSYS2 꾸러미: DLL 과 exe 안에 정적으로 든 것).
커밋 (`win/COMMIT.txt`) 과 payload (`PIECES`) 가 그 릴리스와 같아야 하고, 출처 모르는 DLL 은 거절한다.  MSYS2 꾸러미 파일은 `~/opt/dl` 에 남겨 둔다.
FFmpeg 은 우리가 빌드한 작은 판이다 (`tools/ffmpeg-win` · AAC 인코더와 MP4/MKV 만 · LGPL-2.1).  BtbN 완성본은 라이브러리 60여 개가 한 DLL 에 든
LGPL-3 이라 소스 제공이 어렵고 우리 GPL-2.0 과도 안 맞았다.

**펌웨어** 는 소스가 아니라 라이선스 전문이 따라가야 한다: `OSAGPU.SQF` 안 `lib/firmware/{WHENCE,LICENSE,LICENSES/}` (없으면 stage-gpu.sh 가 멈춤).

## 릴리스 빌드

- 버전: 판마다 올라가는 번호를 빌드에 박고, 설치 폴더 (`OSADAPTER.INI` · `boot/VERSION`) · 어플라이언스 · Setup 이 같은 값을 읽는다.
- `tools/release-keys.sh` (개인키 `~/.config/os-adapter-release` 0700 · 공개 `keys/update-ed25519.pub` · `keys/project-sb.{der,pem}`).
- `tools/make-release.sh` → `build/release/<판>/`.  HEAD 의 git 워크트리에서 SHIP=1 + ship-check (개발 `build/` 안 건드림 — SHIP 판
  ROM 칸이 개발 판에 남는 함정도 피함) → 커널을 프로젝트 키로 sbsign → 조각 tar · 매니페스트 + 서명.  git 밖 입력은 링크: 커널 +
  모듈 (본 트리 것, 커널 입력이 HEAD 와 같을 때만) · GPU 펌웨어 · FreeDOS 마스터.  86Box ROM 세트는 안 링크.  프린터 글꼴은 전부
  자유 글꼴 (GNU FreeFont GPL3+ · FX Matrix OFL 1.1 · Domestic Manners GPL2+ · OCR-A 퍼블릭 도메인) → `resources/printer-fonts/`
  (라이선스 동봉) 로 git 이 싣는다.  `--as-version V` = 시험 전용 번호.

## 받기 · 교체 (`osa-install`)

- `src/install/osi_update.c`.  `osa-install update-check | update-fetch | update-swap --dir <설치 폴더> [--url]` (기본 URL
  `OSI_UPDATE_URL` · 노브 `OSA_UPDATE_URL`).
  - `update-check` = 매니페스트 받기 · 서명 · 버전 비교 → `manager/UPDATE.INI` 에 기록 (`size` = 받을 조각 합 · `total`).
  - `update-fetch` = `.update/` 에 받기 · 매니페스트를 **다시** 받아 검증 (UPDATE.INI 는 메모일 뿐) → `boot.new` (`boot/grub/`
    — loader · machines.cfg — 를 같이 옮김) · `.staged` 표식.
  - `update-swap` = `.staged` 표식이 있어야 · `boot` → `boot.old`, `boot.new` → `boot` · 마커 판 갱신.
- appliance-init: DHCP 뒤 배경 `update-check` (읽기 전용 볼륨이거나 `OSA_UPDATE_CHECK=0` 이면 안 함) — **기록만** · VMM 이 끝난
  뒤 (끄기 직전) `boot.new` 가 있으면 `update-swap` · 시작 때 «OS Adapter <boot/VERSION>» 한 줄.  시험용 노브
  `OSA_UPDATE_TEST_FETCH=1` 만 받기까지 한다 (사용자 «예» 대신).
- 설치기 (osi_folder_install) 의 임시 이름은 `.boot-install.new/.old` — `boot.new/boot.old` (받아 둔 업데이트 · 이전 판) 와 안 겹치게.

## 적용과 되돌리기 (2026-11-24 사용자 합의)

- GRUB 은 우리 코드보다 먼저 `boot/` 의 커널을 읽는다 → «다음 부팅 적용» = 승낙 → 받아서 검증 → `boot.new` → **어플라이언스가
  끌 때 · 재부팅할 때** 교체 → 다음 부팅부터 새 판.
- 되돌리기는 **수동 항목**: `boot.old` 가 있는 동안 GRUB 메뉴에 «OS Adapter Manager (previous version)» 항목 (우리 `machines.cfg`
  안 — update-grub 불필요).  다음 업데이트 때 `boot.old` 정리.
  - 구현 `osi_machines_cfg_prev` — 교체 때 Manager 항목의 linux · initrd 줄에서 만든다 (`boot/` → `boot.old/` ·
    `osa.bootdir=boot.old`) · GRUB `if [ -f …/boot.old/bzImage ]` 로 감싸 `boot.old` 가 있을 때만 보인다 · 표식 줄 사이 — 다시
    만들면 바꿔 끼움.  Manager 의 machines.cfg 다시 쓰기는 Manager 항목 **뒤까지** 보존.  appliance-init: `osa.bootdir=boot.old` →
    BOOTD · OSA_ASSETS = boot.old (그 판의 VMM 이 그 판의 에셋).
- ★GRUB 에 올린 머신 항목은 모두 같은 `boot/` 를 읽는다 → 교체 뒤엔 Manager 도 머신도 **전부 새 판**.  «이전 판» 항목은
  **하나뿐** — `boot.old` 로 **Manager** 를 띄운다.  머신별 이전 판 항목은 두지 않는다 (메뉴가 너무 많아짐 · 사용자 2026-11-24).
  이전 판으로 머신을 돌리려면 그 Manager 에서 켠다 (Manager 가 켜는 머신은 같은 어플라이언스 안 = 이전 판).
  주의: 새 판이 쓴 머신 설정 키 · 스냅샷 형식을 이전 판이 모를 수 있다 (모르는 키는 무시 · 스냅샷은 안 열릴 수 있음).
- 자동 되돌리기는 하지 않는다 — GRUB 이 부팅 성공을 기록할 자리 (`grubenv`) 가 NTFS · btrfs 위에서 믿을 만하지 않다.

## 나눠 받기 — 조각 단위 (2026-11-24 사용자 합의)

까닭: 묶음 (≈ 628 MB) 을 업데이트마다 통째로 받지 않게.  거의 모든 업데이트에서 바뀌는 것은 `initramfs.gz` (VMM · UI ·
appliance-init · osa-install · 커널 모듈 — 14 MB) 뿐이다.

| 조각 | 담는 것 | 크기 | 바뀌는 때 |
|---|---|---|---|
| `core` | `bzImage` · `initramfs.gz` · `VERSION` · `ASSETS/` · `PRINTER/` | ≈ 31 MB | 매 릴리스 |
| `gpufw` | `OSAGPU.SQF` (GPU 펌웨어뿐 — 모듈은 initramfs) | 145 MB | 펌웨어 판을 올릴 때 |
| `mesa` | `MESA/` (그중 LLVM 137 MB) | 219 MB | Mesa 판을 올릴 때 |
| `ffmpeg` | `FFMPEG/` | 161 MB | 드묾 |
| `midi` | `MIDI/` | 59 MB | 거의 안 바뀜 |
| `freedos` | `FREEDOS/` | 15 MB | 드묾 |

결정 (사용자 — 셋 다 추천대로):
1. **조각 = 위 여섯** (파일 단위는 기각 — 매니페스트 수백 줄 · 릴리스 첨부 수백 개).  조각 정의는 한 곳 (`tools/pieces.conf`
   — 릴리스 · 페이로드가 같이 읽음) 이고, 매니페스트가 조각마다 구성원 (최상위 경로) 을 적어 클라이언트는 정의를 따로 갖지 않는다.
   정의에 없는 최상위 항목이 묶음에 있으면 릴리스가 거절 (빠짐 없게).
2. **매 릴리스가 모든 조각을 다시 올린다** — 릴리스 하나로 완결 · 옛 릴리스를 지워도 된다.  올리는 비용은 우리만.
3. **빌드 환경 탓 변경은 릴리스가 붙잡는다** — Mesa · FFmpeg 는 빌드 컴퓨터 (우분투) 패키지에서 오므로 그 컴퓨터를 업데이트하기만
   해도 내용이 바뀐다.  `make-release` 가 직전 릴리스 (`--prev DIR` · 없으면 릴리스 사이트의 `osa-manifest-2.txt` · 없으면 로컬
   `build/release/*` 중 더 낮은 최신 · 없으면 «첫 조각 릴리스») 의 조각 해시와 비교해 core 밖 조각이 바뀌면 «mesa 바뀜 (+219 MB)»
   로 알리고 명시 확인 (`--accept mesa,…`) 없이는 멈춘다.

꼴:
- **내용 해시** = 조각의 정체.  tar 파일의 해시는 빌드마다 (시각 · 순서) 달라지므로 쓰지 않는다 → 조각 구성원 아래 모든 파일을
  바이트 순으로 줄 (`F 경로 크기 sha512` · `L 경로 대상` (심볼릭 링크) · `- 구성원` (없음) · 빈 폴더는 안 셈) 로 늘어놓은 것의
  SHA-512.  계산은 한 구현 (`osi_piece_hash` · `osa-install piece-hash --dir D MEMBER…`) — 빌드 스크립트도 그것을 부른다.
  GPU 펌웨어 squashfs 는 `stage-gpu.sh` 의 `-mkfs-time 0 -all-time 0` 으로 빌드마다 바이트까지 같다 (아니면 릴리스마다 «gpufw 바뀜»).
- **매니페스트 형식 2** (서명은 매니페스트 하나):
  `osa-update 2` · `version V` · 조각마다 `piece NAME CONTENT-HASH TAR-SIZE TAR-SHA512 MEMBER…`.  받을 파일 = `osa-<NAME>-V.tar`.
- **설치된 상태** = `boot/PIECES` (조각 이름 · 내용 해시) — `tools/write-pieces.sh BOOTDIR` 가 `make-install-dir` 끝 (→ 페이로드 →
  설치기가 그대로 복사) 과 `make-release` 의 서명 · VERSION 뒤에 쓴다 · 교체는 `boot.new` 것을 그대로.  없으면 (옛 폴더) 그 자리에서
  계산.  확인은 이 파일만 보므로 빠르다.
- **받기**: 가진 조각은 `boot/` 에서 하드링크 (ext4 · btrfs · NTFS — 파일을 고쳐 쓰는 일은 없고 늘 새 파일로 바꾸므로 안전 · `boot`
  와 `boot.old` 가 공간을 나눔 · 안 되면 FAT · exFAT 처럼 복사) 하고 **내용 해시를 다시 확인** (손상이면 그 조각을 받음) → 나머지를
  받아 크기 · SHA-512 · 풀린 내용 해시 확인 → `boot.new/PIECES` = 매니페스트 것.  `boot.old` 는 계속 완전한 판.
- **보이는 크기** = 받을 조각의 합 (UPDATE.INI `size`) — 보통 «about 31 MB».
- **옛 판과의 다리**: 0.7 (형식 1 만 앎) 은 `osa-manifest.txt` 를 읽는다 → 그 이름은 형식 1 (통째 묶음 `osa-boot-V.tar`) 로
  그대로 올리고, 형식 2 는 `osa-manifest-2.txt` (+ `.sig`).  새 판은 형식 2 를 먼저 찾고 없으면 형식 1.  0.7 이 통째로 한 번 올라오면
  그다음부터 조각.

## 구현 순서 번호 (모두 됨 — 코드 주석이 «§구현 순서 N» · «§5» 로 가리킨다)

| N | 자가 업데이트 | 이 문서의 자리 |
|---|---|---|
| 1 | 버전 정체성 | §릴리스 빌드 |
| 2 | 키와 릴리스 빌드 | §릴리스 빌드 |
| 3 | 검증 · 받기 · 교체 (`osa-install`) | §받기 · 교체 |
| 4 | 어플라이언스에 잇기 | §받기 · 교체 (appliance-init) |
| 5 | UI | §사용자에게 보이는 흐름 |
| 6 | 이전 판 항목 | §적용과 되돌리기 |
| 7 | Secure Boot 를 프로젝트 키로 | §Secure Boot |
| 8 | 패키지 역할 줄이기 | §누가 무엇을 업데이트하나 |
| 9 | 끝까지 시험 | §시험 |

§나눠 받기의 «구현 순서 N»: 1 조각 정의 + 내용 해시 · 2 `boot/PIECES` · 3 릴리스 (직전 비교 · `--accept`) · 4 받기 · 5 UI · 6 끝까지 시험.

## 시험

- `tools/update-selftest.sh` (호스트 · 루트 없이 · 로컬 http · 실제 키): 같은 판 · 낮은 판 · 남의 서명 · 변조 묶음 거부 · 받기 →
  교체 → boot.old · 마커 · 이전 판 항목.
- `tools/piece-selftest.sh`: 셸로 따로 짠 같은 형식 (find · sort · sha512sum) 과 일치 · 시각 · tar 왕복 = 같음 · 한 바이트 · 이름 ·
  링크 대상 · 없음 = 다름 · pieces.conf 가 payload 최상위를 다 덮음.
- `tools/pieces-update-selftest.sh` (작은 가짜 트리 · 진짜 키): core 만 → core 만 받음 · 나머지 같은 inode · PIECES 없는 폴더 → 계산 ·
  손상된 로컬 → 그 조각 받음 · 변조 tar 거절 · 형식 1 만 → 통째.
- `tools/update-vm-test.sh [ui]` (QEMU 어플라이언스 · 로컬 서버 · `BASE=` · `REL=` 로 진짜 릴리스 · `FS=exfat` = 복사 길): 확인만 기록 →
  Manager 묻기 → 받기 → 끌 때 교체 → 새 판 · GRUB 이전 판 항목 → 옛 판 · 변조 · 낮은 판 거부.

## §own-grub — ESP 의 우리 GRUB 도 같이 (2026-12-18)

커널 · initramfs 는 늘 설치 폴더에 있으므로 받기 · 확인 · 교체는 그대로다 (ESP 가 없거나 차 있어도 업데이트된다).  core 조각에 우리 GRUB
(`boot/GRUBX64.EFI`) 이 들어 있고, 교체 뒤 `boot-place-sync` 가 그것과 이름 목록을 ESP 로 옮긴다.  12-17 판 설치 (커널이 ESP) 는 이때 폴더로
되돌린다.  정본 = DESIGN-INSTALL-LAYOUT.md §own-grub.
