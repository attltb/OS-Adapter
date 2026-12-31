# 설치 배치 — 설치 폴더 · 머신 폴더 · 두 가지 설치 용도

상태: **구현** (2026-11-13 사용자와 합의한 배치) — 머신 폴더 · 설치 폴더 부팅 · ② USB · 설치기 (리눅스 · 윈도우) · Manager ·
이미지 마운트 번들 · 박스 실행기 · 원격 매니저.
관련: [DESIGN-GUEST-DISK.md](DESIGN-GUEST-DISK.md) (게스트 디스크 = 패스스루 | 이미지 파일) ·
[DESIGN-META-KERNEL-FS.md](DESIGN-META-KERNEL-FS.md) (META 마운트 계약) · [DESIGN-LINUX-KVM-PIVOT.md](DESIGN-LINUX-KVM-PIVOT.md) §2.5.

## 남은 일

- ☐ 리눅스 설치기: 윈도우가 있는 PC 면 설치 폴더를 공유 볼륨 (NTFS · exFAT) 에 두라고 권하기 (§ext4-find 의 짝 · TODO-LINUX D).
- ✅ ③ 관리 프로그램만 — 다른 OS · 베어메탈에서 설치한 것에 대고 (§tools-only · 2026-12-26 사용자): 두 설치기 · 실기 (실제 부팅 USB 도 · 2026-12-27).
- ✅ 제거 — 누가 설치했든 (§rm-any · 2026-12-26 사용자): 두 설치기 · 실기.
- ◐ **§own-grub** (2026-12-18 사용자 · 리눅스 · 베어메탈 · **윈도우 설치기 구현**): 모든 설치 = 우리 GRUB + 펌웨어 항목 (기존 우선순위 보존) · 리눅스만 기존 GRUB 에도 추가하는 옵션.
  ✅ 윈도우 설치기 실기 (2026-12-26 · Windows 10 22H2 · 우분투와 듀얼 부팅 · Secure Boot 꺼짐) — §win-real 아래.  ☐ Secure Boot 켠 PC · 예전 «GRUB 맨 앞» 설치의 전환.
- 이미지 마운트: 리눅스 실제 데스크톱 (polkit 확인 창 · 파일 관리자 사이드바) · 윈도우 제거 때 붙어 있는 이미지 떼기 (지금은
  남음 — 다음에 여는 쪽이 꼬리말을 자름 · §vhd-tail) · 윈도우 마운터와 박스 러너가 같은 디스크를 서로 막는지 (리눅스는 §box).
- 박스 실행기 (리눅스): 실제 데스크톱의 pkexec 암호 창 · GL postfx 경로의 창 크기 변경 (Xvfb 엔 GL 이 없어 못 봄).
- 윈도우 설치기: 업데이트 분기 (§bl-guard 흐름 끝까지 — BitLocker 전 설치 상태가 필요) · 코드 서명.
- 윈도우 설치본 미검증: 설치본에서 녹화 DLL 실제 동작 · 실제 릴리스로 자가 업데이트 · ext4 «찾음» 경로 (우분투에 설치한 뒤 윈도우 find) · 리눅스 `os-adapter-manager --start`.
- ✅ ② 리눅스 설치기로 실물 USB (2026-12-27 · SanDisk 57.3 GB · §usb-busy 를 찾아 고침) · 그 USB 로 실제 부팅 (사용자).  ✅ 그 USB 의 Manager 에서 머신 만들고 켜기 (FreeDOS).
- ✅ ② 윈도우 설치기로 실물 USB (2026-12-27 · Windows 10 · 같은 막대 · payload 292 파일 대조) · 그 USB 로 실제 부팅 (Manager 까지).
  §usb-noprompt: 파티션을 `diskpart` 로 만들면 Windows 가 «F: 드라이브의 디스크를 사용하기 전에 포맷해야 합니다» 를 띄운다 — 숨은 종류를
  달라고 해도, automount 를 꺼도 마찬가지.  그래서 빈 FAT32 를 먼저 써 넣고 파티션 표를 우리가 한 번에 쓴 뒤 `diskpart` 는 포맷만 한다.
- 실기: 이 PC 에 설치 (리눅스 · 윈도우) · 부팅 USB 의 Secure Boot ·
  ~~설치 폴더가 둘째 디스크일 때~~ → 실기에서 확인됨 (아래).

## 왜 바꾸나

앱 전용 파티션 대신 호스트 파일시스템의 폴더에 산다.  앱이 리눅스 위에서 돌고 리눅스가 NTFS · ext4 · exFAT … 모두에
믿을 만한 쓰기 드라이버를 주므로 호스트 디스크 쓰기를 피할 이유가 없다.  고정 크기 파티션은 대용량 캡처(동영상 등)나
여러 머신의 디스크 이미지를 담을 수 없다.

## 설치 프로그램 (2026-11-24 사용자)

- **윈도우용 · 리눅스용 설치 프로그램 둘뿐** — 기존 OS 위에서 실행한다.  설치 전용 부팅 매체는 따로 없다
  (② 부팅 USB 가 곧 설치 디스크 — USB 로 켠 Manager 에서 그 컴퓨터에 설치한다 · 2026-12-18 사용자 · §bm-install).
- 옵션 셋: ① 이 컴퓨터에 설치 · ② 이동식 드라이브에 설치 (USB 메모리 · 외장 SSD 등 · 아래 글의 «부팅 USB» 가 이것 · 2026-12-22 사용자가 이름을 바꿈) · ③ **호스트 번들만 설치** — 이미 설치된 OS Adapter (다른 OS 에서
  설치했거나 USB) 를 그 OS 에서 다루는 번들 프로그램만 깐다.  예: 리눅스에서 설치했고 같은 컴퓨터의 윈도우에서도 다루고 싶을 때.
- 번들의 접근 경로 = **그 OS 가 읽고 쓸 수 있는 볼륨** (윈도우: NTFS · exFAT · FAT).  ★§ext4-find (2026-11-27 사용자):
  윈도우는 리눅스 볼륨에 쓰지 않는다 (§grub-mark 와 같은 이유 — 쓰기는 실행 중인 리눅스만).  ③ 의 찾기는 리눅스 (ext2/3/4)
  파티션을 **읽기 전용** 으로 들여다봐 (`osi_ext4.c` · 관리자 · `/etc/default/os-adapter` 의 OSA_INSTALL_DIR ·
  `/var/lib/os-adapter` · 최상위 폴더) 설치가 있으면 «그 리눅스 볼륨에 있어 윈도우에서 다룰 수 없다 — 그 리눅스에서 다시
  설치하며 NTFS · exFAT 볼륨을 고르라» 고 **알리기만** 한다 (고를 수 없음).  LVM · LUKS · btrfs 안은 못 봄.

### 번들 (2026-11-25 사용자)

원격 관리자 · 디스크 마운터 · 박스 러너 · 언인스톨러 — 리눅스는 앞의 셋 (언인스톨러는 패키지 관리자 · 아래 §리눅스 배포),
윈도우는 넷.  ★**박스 러너 = 원격 관리자의 Start** (별도 프로그램 · 메뉴 항목 아님): 실행할 머신을 고르는 화면이 곧 관리자라
따로 두면 겹치기만 한다 (베어메탈도 관리자에서 고르면 같은 프로세스가 머신으로).  그래서 사용자에게 보이는 프로그램은 리눅스 둘
(원격 관리자 · 디스크 마운터).  한 머신을 아이콘 하나로 바로 켜는 바로가기가 필요해지면 «그 머신을 Start» 실행 옵션으로 (별도
프로그램 아님) — 지금은 안 만듦.  윈도우 판은 [DESIGN-WINDOWS-PORT.md](DESIGN-WINDOWS-PORT.md).

### 이미지 마운트 (2026-11-25 사용자)

**게스트 디스크를 호스트 OS 에 실제로 마운트** — 사용자는 평소 파일 관리자로 다룬다.  근거 = 체감: 게스트 OS 가 실제 멀티부팅
OS 처럼 느껴지려면 설치 폴더를 가진 호스트 OS 에서 그 OS 의 디스크에 닿아야 한다.  **머신 접근**: 머신 고르기 → 그 머신의 하드
디스크 (여럿) → 마운트.  원격 Manager 와는 별개 도구다 (원격 Manager = 베어메탈 Manager 와 같은 기능 — 게스트 디스크 안 파일은
안 다룸).  이미지 형식은 raw 그대로.

- ★**보이는 이름 (2026-12-27 사용자)**: 데스크톱에서는 하는 일이 앞에 온다 — «머신 관리 (OS Adapter)» · «디스크 연결 (OS Adapter)» · 리눅스 «설치 관리
  (OS Adapter)» (영어 Machine Manager · Disk Mounter · Installer).  «OS Adapter» 라는 이름 자체는 베어메탈에서 뜻이 통하므로 데스크톱 앱에 홀로 쓰지 않는다.
  부팅 메뉴 항목 · Manager 화면 제목은 «OS Adapter Manager» 그대로 (코드가 그 이름으로 항목을 찾는다) · 실행 파일 · .desktop 파일 이름도 그대로 ·
  윈도우 setup.exe 와 «설치된 앱» 은 «OS Adapter».  상수 = `osi.h` `OSI_NAME_*`.  아래 글의 «OS Adapter Disks» 등은 옛 이름이다.
- 리눅스 «OS Adapter Disks» (`osa-disks` · GTK4): 설치 폴더 = 인자 · `/etc/default/os-adapter` · 마운트된 볼륨에서 찾은 설치
  (부팅 USB 포함).  머신의 TOPOLOGY `[hdd.N] image =` (풀 이름 · `gpt:` · `mbr:` — 그 파티션이 이 OS 에 마운트돼 있어야) →
  udisks (`udisksctl loop-setup` → 파티션마다 `mount` · 사용자 권한 — §owner) → 파일 관리자에 USB 처럼.  Mount · Unmount ·
  Open · Mount All.  패스스루 물리 디스크도 같은 버튼 (사용자 11-25: 마운트돼 있다는 보장이 없다) — identity_gpt_disk ·
  identity_mbr (+ volser) → lsblk PTUUID · UUID → 그 파티션을 그대로 udisks mount (루프 없음) · 해제는 udisks 마운트 (/media)
  만, 시스템 마운트는 그대로.  앱 밖 수정은 머신이 다음에 열 때 `.osaw` 가 «outside OS Adapter» 로 세대를 올린다.  코어 =
  `src/install/osi_disks.c` (`osa-install machine-disks · disk-mount · disk-unmount`).  시험 = `tools/setup-gtk-vm-test.sh`.
  이름: udisks 가 마운트 위치를 볼륨 레이블로 정한다.
- 윈도우 «OS Adapter 디스크» (`osa-disks.exe` · Win32): raw 이미지 붙이기 = **고정 VHD 꼬리말 임시** (사용자 11-25 결정 —
  서드파티 드라이버 · iSCSI 루프백 대신): 마운트 때 512 B 꼬리말 («conectix» · 생성기 «osa » · 크기 = 나머지) 을 붙이고
  `OpenVirtualDisk` + `AttachVirtualDisk` (PERMANENT_LIFETIME — 마운터를 닫아도 유지) → 윈도우가 드라이브 문자 · 해제 =
  `DetachVirtualDisk` + 꼬리말 자름 → 마운트 중이 아니면 파일은 raw 그대로.  확장자 `.img` 그대로 열림.
  **§vhd-tail — 남은 꼬리말** (마운트 중 윈도우가 꺼짐): 다음에 여는 쪽이 자른다 — VMM (disk.c · 잠금 뒤 크기 재기 전 ·
  `[IMG-HDD] … VHD footer … cut off`) · 리눅스 마운터 (`osi_vhd_strip` · loop-setup 전) · 윈도우 마운터 (있는 꼬리말 그대로
  붙이고 해제 때 자름).  상태 = 붙은 VHD 의 PhysicalDriveN → 그 위 볼륨 → 문자.  패스스루 디스크 = GPT 디스크 GUID / MBR
  서명으로 PhysicalDriveN 찾기 · 윈도우가 직접 마운트하므로 보이기만 (마운트/해제 없음).  `gpt:`/`mbr:` 참조 = 볼륨의 파티션
  GUID / (디스크 서명 + 파티션 번호) → 드라이브 문자.  화면 = 리눅스 판과 같은 짜임 · 영어 + 한국어 (po/ko.po 와 같은 문구) ·
  관리자 매니페스트 (VHD 붙이기에 필요 — 바로가기로 열면 UAC 확인 한 번) · 단추 단축키 «마운트(&M)».  설치기: 모든 용도
  (③ 포함) 에 깔고 시작 메뉴 «OS Adapter 디스크».  빌드 `tools/win-build.sh` (llvm-mingw).

### 박스 실행기 (리눅스 · 2026-11-25 사용자)

원격 Manager 의 Start — 그 머신을 이 OS 의 창에서, **실제 머신 설정대로** (머신 폴더 · 디스크 풀 · 패스스루 디스크까지).
`/dev/kvm` 이 없으면 안내 (kvm 그룹 · 펌웨어).

- 시작 전 점검 `osa-install box-check` (§box): 게스트 디스크 (이미지 · 패스스루) 가 호스트에 마운트돼 있으면 거부 +
  «먼저 해제».  **우리 마운트 번들이 마운트한 것은 자동 해제** (사용자 · 마운트 때 남긴 런타임 표식
  `$XDG_RUNTIME_DIR/os-adapter/mounts/`) — 파일이 사용 중이라 실패하면 거부 + 이유.  끈 뒤 다시 마운트하지는 않는다.
- 반대 방향: 박스가 쓰는 디스크는 OS Adapter Disks 가 마운트 거부 (이미지 = VMM 의 §pool-lock flock · 물리 = 박스
  표식 `…/os-adapter/box/` = pid).
- 이 컴퓨터의 디스크: 머신의 패스스루 디스크만 (`KVM_HOST_DISKS` — 어플라이언스처럼 /sys/block 전체가 아니다).
- 패스스루 권한 = **안 가 (사용자)**: `pkexec osa-install open-disk` 가 그 장치 하나만 root 로 열고 (마운트된 파티션이
  있으면 거부) 러너의 유닉스 소켓으로 fd 를 넘긴다 (SCM_RIGHTS) → re-exec 로 머신에 → `KVM_HOST_DISKS=/dev/sdb:fd=N`
  → VMM 은 열지 않고 그 fd.  polkit `auth_admin_keep` — 암호 한 번에 몇 분.
- USB 장치 패스스루 권한 = **장치별 허용 (§usb-allow · 2026-12-26 사용자)**: Setup 에서 Allow → `pkexec osa-install allow-usb --port 1-2 --id VID:PID` 가
  `/etc/udev/rules.d/70-os-adapter-usb.rules` 에 그 장치 (VID:PID + 시리얼) 의 `uaccess` 한 줄을 더하고 바로 적용한다.  디스크와 달리 fd 를 넘기지 않는
  까닭 = USB 는 라이브로 꽂고 빼므로 꽂을 때마다 묻게 된다.  «허용» 은 **이 컴퓨터 화면에 로그인한 사용자**에게 준다 — 그 사용자의 다른 프로그램도 그
  장치를 쓸 수 있고, ssh 로만 들어온 사용자는 못 쓴다.  장치가 주는 시리얼은 믿지 않는다 (평범한 글자 밖은 `?`).  취소 = 그 줄이나 파일을 지움 · 앱을
  제거하면 파일도 지운다.  암호 창이 입력을 받도록 묻기 직전에 키보드 · 마우스 캡처를 놓는다 (`fb_drop_capture`).
  러너가 죽어 드라이버 없이 남은 장치는 다음 머신이나 Manager 시작 때 돌려준다 (허용된 장치만 · `usbdev_recover`).
  확인 (Ubuntu 24.04 VM · 일반 사용자 · 가상 마이크 · 웹캠): 거부 · Allow · Not Now 뒤 다시 골라 Allow · 다른 구멍에 다시 꽂기 · 강제 종료 뒤 돌려주기 ·
  배포 정책 그대로 실제 암호 (글자 화면의 polkit 에이전트) · X11 (Xvfb) 에서 묻는 동안 다른 창이 키보드를 받음.  남음: 실제 데스크톱의 암호 창 · 실물 장치.
- 창: 머신은 키보드 독점 · 마우스 캡처 (dev-box 처럼) · 제목 «<머신> - OS Adapter».  Manager · Setup 은 데스크톱 앱
  (독점 · 캡처 없음).  실행기가 `KVM_RUN_SECS=0` (없으면 VMM 의 10 초 안전 한도에 머신이 꺼진다).
- 창 크기 (2026-12-06 사용자): Settings ▸ This Computer Only ▸ Window Size = **(auto (Follow Guest))** (기본 · 2026-12-20 사용자 · 우리 POST 640x350 과 부팅 전 Setup 의 화면도 따라간다) · 고정 크기
  (§win-follow — 머신 창 = 게스트 화면 크기 × 이 화면에 들어가는 가장 큰 정수배 · 모니터의 Scale Cap 이 상한 ·
  화면보다 큰 게스트는 비율 지켜 줄임 · 해상도가 250 ms 머문 뒤 따라감 · Manager 는 게스트가 없어 화면의 90 % 4:3 · 최대화 중엔 안 따라감).
  따라간 직후의 창은 정확히 n 배라 Integer · Fit · Stretch 가 같은 그림이고 AA 를 안 한다 (§whole-scale — `scale_geom_whole` ·
  모든 백엔드) — 창을 끌거나 전체 화면일 때만 갈린다.
  창은 늘 끌어서 크기를 바꿀 수 있다 (§win-size — 그림은 모니터의 Scaling 설정대로 들어가고 남는 곳은 검게) · 끈 크기는
  그 판만 (기억 안 함 · 사용자) · Follow Guest 면 다음 해상도 변경 때 다시 따라감.  전체 화면 = 핫키 Full Screen On/Off
  (기본 Ctrl+Alt+F · QEMU 와 같음).
- 시험 = `tools/box-vm-test.sh` (Ubuntu 24.04 · 중첩 KVM · 일반 사용자 · sudo 가 pkexec 대신).

### 원격 매니저 (리눅스 · 2026-11-25 사용자)

같은 Manager 를 데스크톱 창으로 — `os-adapter-manager` (`tools/pkg/` · 설치 폴더 = 인자 또는 `/etc/default/os-adapter`
`OSA_INSTALL_DIR`) → `/usr/lib/os-adapter/osa-vmm` 을 `OSA_MANAGER=1 OSA_REMOTE=1` 로.  §remote: Start = 박스 실행기 (위) ·
Power Off = Quit · 창 = 화면 높이 85 % 의 4:3 · 키보드 독점 · 마우스 캡처 없음 · Settings… = §setup-novm.  패키지는
`--manager` 로 실행기 · 메뉴 항목 · VMM 을 넣고, 그 VMM 은 Ubuntu 24.04 VM 에서 HEAD · SHIP=1 로 빌드
(`tools/manager-vm-build.sh` · make-release 가 HEAD 보다 오래되면 거절).

- **§owner (2026-11-25 사용자)**: 설치 폴더는 설치한 사용자 것 — `osa-install create|install` 이 pkexec / sudo 의
  사용자 (PKEXEC_UID · SUDO_UID) 에게 넘긴다 (Unix 소유자 없는 볼륨은 그대로).  어플라이언스는 root 로 쓰므로
  appliance-init `give_back` 이 전원이 꺼지기 전 (그리고 시작 때 — 정전 뒤) root 가 쓴 파일을 폴더 주인에게 돌려준다.
  root 소유 폴더 (예전 설치) 는 건드리지 않음.

- **§linux-folder (2026-12-18 사용자: 일반적인 관행에 맞춤)**: 시스템 볼륨 = `/var/lib/os-adapter` (모든 사용자용 · libvirt · Docker 와 같은 자리 —
  사용자별 `~/.local/share` 는 부팅 메뉴에 나오는 컴퓨터 전체의 것에 안 맞고 암호화된 홈은 GRUB 이 못 읽는다) · 그 밖의 리눅스 볼륨 (ext4 · btrfs · xfs · f2fs) 의
  맨 위 = `os-adapter` · 다른 OS 와 함께 쓰는 볼륨 (NTFS · exFAT · FAT32) = `OS Adapter`.  볼륨에 이미 설치가 있으면 이름과 상관없이 그 폴더를 제안한다.
  디스크 목록은 마운트 위치 (`/`) 대신 «Ubuntu 26.04 LTS (시스템 디스크)» · 이름표 · 디스크 모델로 부르고, 그 아래에 실제 설치 폴더를 적는다.

### 설치 마법사 화면 (2026-11-24 사용자)

- **OS 네이티브 UI** — 윈도우 = 익숙한 윈도우 설치 마법사 · 리눅스 = 데스크톱 툴킷 앱.  번거롭더라도 각 OS 의 관행대로
  (Manager 모양 `ui_vmenu` 를 SDL2 로 가져오는 안은 기각).
- 도구: 윈도우 = **Inno Setup** (마법사 틀 · 프로그램 추가/제거 등록 · 언어 · 서명) + 우리 C 도우미 exe
  (ESP · `bcdedit` · BitLocker 감지 · USB 나누기) · 리눅스 = **GTK4** (C) — 화면은 일반 사용자, 시스템 고치기만 `pkexec` 도우미.
  설치 로직은 두 OS 공용 C 코어 (볼륨 판정 · 설치 폴더 · `machines.cfg` / `loader.cfg` · grub 스크립트 · USB 나누기).
- 언어 = 처음부터 **영어 + 한국어** (리눅스 gettext 카탈로그 · 윈도우 Inno 언어 파일 · 입력은 OS IME).
- ★원격 매니저는 반대로 **Manager 모양** (`ui_vmenu` · SDL2 창).  설치 마법사만 네이티브.
- **§setup-novm (2026-11-25 사용자)**: Manager ▶ Settings… 는 VM · 장치 없이 Setup 을 띄운다 (`OSA_SETUP_ONLY` + `OSA_SETUP_NOVM` ·
  `vmm_main.c` `setup_novm_main`) — 어플라이언스와 원격 매니저가 같은 길.  KVM · 게스트 RAM · 장치 모델 · 디스크 열기 없이
  머신 폴더의 SETUP.INI · TOPOLOGY.INI · BOOT.INI · CMOS 만 → re-exec 뒤 ~0.1 s.  실행 중인 머신에서 읽는 행 (PCI 목록 ·
  PIRQ · NIC MAC · Fast Forward) 은 숨김 (PCI 페이지엔 «Shown while running») · Engine · CPU Speed 는 저장만.
  Manager 와 이 Setup 은 `/dev/kvm` 을 열지 않는다.
- 참고 (사용자): Setup · Picker 는 머신 시대에 맞춘 꼴 (지금 90 년대 BIOS) · Manager 는 시대 무관 꼴.  설치기는 어느 쪽 꼴도 빌리지 않는다.

### 마법사 흐름 (2026-11-24 사용자 합의)

- ★**§ins-change — 이미 설치돼 있으면 알리고 변경할지 묻는다 (2026-12-18 사용자).**  «이미 설치되어 있습니다 (볼륨 · 폴더). 변경할까요?» → 볼륨 · 폴더 단계를 건너뛰고
  다음 선택지로.  전에는 기존 설치를 고치려 해도 볼륨 목록에서 같은 디스크를 골라야 했다.  세 설치기 모두.
  변경일 때 베어메탈의 머신 · 매체는 아무것도 안 골라진 채로 시작한다 (모두 고르면 같은 머신이 «이름 2» 로 또 복사됨) · 리눅스는 예전 GRUB 메뉴 선택을 그대로 보인다.
  «다른 곳에 설치» 는 그 설치가 부팅 메뉴에 없을 때를 위한 것 (리눅스: 이 리눅스가 만든 설치가 아닐 때만 보임).
- ★**§ins-move — 설치를 다른 디스크로 통째로 옮긴다 (2026-12-18 사용자 · 베어메탈 · 리눅스 · 윈도우 설치기).**  «이미 설치되어 있습니다» 화면의 `Move to Another Disk`.
  같은 디스크 안에서 폴더 이름만 바꾸는 기능은 없다.
  - 순서: 머신 · 디스크 · 스냅샷 · 매체 · 설정 · 사용자가 설치 폴더에 둔 파일까지 복사 → 새 디스크에서 다시 읽어 **대조** → 다 같을 때만 부팅 메뉴를 새 자리로 →
    옛 폴더를 지울지 물음 (기본 = 남김 · 지우기는 두 번 눌러야).  그 전의 실패 · 취소는 새 폴더만 지우고 옛 설치는 그대로.
  - **참조**: 설치 폴더 안을 가리키던 볼륨 · 절대 경로 → 새 폴더 기준 (`pool:` · `meta:` · 새 절대 경로) · 옛 디스크의 폴더 밖 파일 (드라이브에 꽂힌 CD · 최근 매체 · 로고 · 하드디스크 이미지)
    → 풀로 같이 가져오고 참조를 고침 (cue 의 트랙 포함) · 다른 디스크의 파일 → 그대로 (같은 컴퓨터라 계속 유효) · 이미 없던 파일 → 그대로.  패스스루 머신도 옮긴다 (가져오기와 다른 점).
    옛 디스크의 `capture_dir` 처럼 설치 폴더 밖의 폴더는 안 옮긴다.
  - 설치 id 는 그대로 · 옛 폴더의 표식은 `OSADAPTER.OLD` 로 바뀐다 (설치로 안 셈).  되옮길 때 그 폴더가 있으면 `….old` 로 비켜 둔다.
  - 그 리눅스의 `/etc/default/os-adapter` 세 줄도 고친다 (절대 경로는 그 리눅스의 fstab 으로 · fstab 에 없으면 비우고 완료 화면이 알림).
  - 거절: 그 디스크를 어느 머신이 자기 하드디스크로 쓸 때 · 자리 부족 · FAT32 에 4 GB 이상 파일 · 폴더 안의 심볼릭 링크.
  - **리눅스 설치기** (`osa-install move` · `move-forget`): 설치를 쓰고 있는 것이 있으면 거절하고 이름을 댄다 — 돌고 있는 머신 · Manager (프로세스의 `META_MOUNT`) ·
    폴더의 파일을 쓰기로 연 프로그램 · 마운트된 디스크 이미지 (`osi_folder_in_use`).  부팅 메뉴를 바꾸기 직전에 다시 보고, 복사하는 동안 폴더의 파일이 바뀌었으면 (`osi_folder_sig`) 멈춘다.
    이 리눅스의 GRUB 메뉴에 넣을지는 전의 선택 그대로 · 새 폴더 이름은 고칠 수 있다 · 취소 = 마법사가 도구의 stdin 을 닫음 (창을 닫아도 같다).
  - **윈도우 설치기** (같은 `move` 명령): 쓰고 있는지 = `osa-vmm.exe` 가 도는가 · `machines` `disks` `manager` 의 파일을 혼자 열 수 있는가 (못 열면 Restart Manager 로 이름).
    마법사가 미리 묻는다 (`--check` — 아무것도 안 씀 · `refuse<TAB>까닭<TAB>인자` 를 자기 말로) · 취소 = `--cancel-file` 이 생김 · 옛 폴더를 지울지는 끝나고 물음 (기본 = 남김).
    복사 코드는 리눅스와 같은 osi_import.c 이고 그 아래에 얇은 Win32 층 (`osi_posix_win.c`) 이 있다.
  - 코드 = `osi_move_run` (osi_import.c) · `osi_bare_move/forget` (osi_bare.c).  시험 = `import-selftest.sh` («move:») · `bm-install-qemu-test.sh` 3 · `setup-gtk-vm-test.sh` · `deb-vm-test.sh` (옮긴 설치로 부팅).
- **§menu-drift (2026-12-18 사용자가 발견)** — 부팅 메뉴의 머신 목록 = 지금 `machines/` 에 있는 것 (숨긴 것 제외).  전에는 Manager 에서 만들기 · 이름 바꾸기를 할 때만 다시 써서
  폴더째 넣은 머신이 빠졌고 설치기 · 옮기기도 옛 목록을 물려받았다.  이제 Manager 가 켜질 때와 설치 · 변경 · 옮기기 때 맞춘다 (같으면 안 씀).
- 공통: 언어 → 라이선스 고지 (GPL 몫 포함) → 용도 ① / ② / ③.
- ① 이 컴퓨터: 볼륨 (드라이브 · 마운트 지점 · FS · 남은 공간 · 못 쓰는 것은 흐리게 + 이유 = BitLocker · LUKS · 읽기 전용 ·
  네트워크 · FAT32 는 «4 GB 넘는 이미지 불가» 경고) → 설치 폴더 이름 (기본 `OS Adapter` · ★리눅스 루트 볼륨이면
  `/var/lib/os-adapter`, 바꿀 수 있음) → 부트로더 (리눅스: 이 리눅스의 GRUB 메뉴에도 넣을지 · 윈도우는 이 단계 없음) → 점검 (빠른
  시작 끌까 · Secure Boot) → 요약 → 설치 → 완료 («부팅 메뉴에 OS Adapter Manager»).
- ② 부팅 USB: USB (이동식만 · 모델 · 크기 · 지금 든 볼륨) → «이 USB 의 모든 내용이 지워진다» 경고 (모델 · 크기를 다시 보이고 확인) →
  요약 → 쓰기 (나누기 · 포맷 · GRUB · 설치 폴더) → 완료.
- ③ 번들만: 설치 찾기 (모든 볼륨의 표식 파일 `OSADAPTER.INI` · 윈도우에서 ext4 는 §ext4-find) → 설치 → 완료.  다른 OS 가 설치한 것 = §tools-only.
- 번들 (원격 매니저 등): ① 은 자동으로 같이 · ② 는 체크박스 (기본 켬).
- 윈도우 업데이트 · 일부 펌웨어가 UEFI 부팅 순서를 Windows Boot Manager 앞으로 되돌리는 일은 우분투 듀얼 부팅과 같은
  수준 (항목은 남는다) → 완료 화면 · 도움말에 «메뉴가 안 뜨면 펌웨어 부팅 메뉴에서 고르거나 순서를 되돌리라» 한 줄.

### 1 단계 — 공용 C 코어 + `osa-install`

- `src/install/` — `osi.h` (API) · `osi_core.c` (OS 무관: 설치 폴더 · 표식 · GRUB 글) · `osi_linux.c` (lsblk 볼륨 · POSIX 파일 ·
  배포판 GRUB 명령) · `osa_install.c` (명령줄).  VMM 의존 없음 (윈도우 도우미는 `osi_win.c` 를 더한다).  `make build/osa-install`.
- 표식 = 설치 폴더 맨 위 `OSADAPTER.INI` (`[install] id · version · updated`).
- 설치 폴더 만들기 = `boot.new` 에 payload 복사 → `boot` 와 맞바꿈 (실패하면 옛 boot/ 가 그대로 부팅) · 있던 설치면 id ·
  `machines.cfg` (Manager 몫) · machines/ · disks/ · manager/ 유지, 옛 boot 파일은 사라진다.  새 설치면 Manager 항목만 든 `machines.cfg`.
- 리눅스 grub.d = `/etc/grub.d/30_os-adapter` (Ubuntu 메뉴에서 리눅스 · memtest 뒤, Windows 앞) + `/etc/default/os-adapter`
  (`OSA_INSTALL_DIR`) — 스크립트가 그 폴더의 `loader.cfg` 를 내보내고 30_os-prober 와 같은 시간 규칙 (숨은 메뉴면 보이게 ·
  timeout 0 이면 10).  Ubuntu 의 `/etc/default/grub` 기본은 `GRUB_TIMEOUT_STYLE=hidden` · `GRUB_TIMEOUT=0` 이라 OS 가 리눅스 하나뿐인
  컴퓨터는 메뉴가 안 뜬다 — 그때 이 규칙이 없으면 우리 항목을 못 고른다.  Windows 가 있는 컴퓨터에선 30_os-prober 의 같은 규칙과
  겹칠 뿐 해가 없다.
- 볼륨 상태: ESP · swap · squashfs · LVM/RAID 구성원은 목록에서 뺌 · 암호화 (LUKS · BitLocker · 열린 crypt · ★그 위의 LVM 도 — 우분투 «LVM 과 암호화», 12-10) · 지원 안 하는 FS
  (xfs · LVM 위) · 이동식 (디스크의 RM · HOTPLUG · usb) · 안 붙음 · 읽기 전용 · FAT32 (4 GB 경고).  btrfs 는 아래 2 단계.
- ② USB 나누기: `osa-install disks` (통째 디스크 · 이동식 = RM · HOTPLUG · usb · 시스템 디스크 = `/` `/boot` `/boot/efi`
  `/usr` `/var` `/home` 이 붙은 디스크 — 목록에 안 냄) · `osa-install usb --device DEV --payload DIR --yes` (root) = 가드 (통째 ·
  이동식 · 시스템 아님) → 붙은 볼륨 전부 내림 → `sfdisk` GPT (ESP 64 MiB FAT32 «OSA-EFI» + 나머지 exFAT «OS Adapter») →
  설치 폴더 = exFAT 맨 위 (`osa.dir` 빈 값) → ESP `\EFI\BOOT\BOOTX64.EFI` + 옆 `grub.cfg` (메뉴 보임 · 5 초 · loader).
  §usb-busy (2026-12-27 · 실물 USB): USB 를 보여 주는 파일 관리자 창이 열려 있으면 볼륨이 안 내려간다 — 데스크톱의 내리기 (`gio mount -u`) 도
  똑같이 거절되고, 강제 (lazy) 내리기는 살아 있는 파일시스템 밑을 나누게 되므로 안 쓴다.  → 마법사가 «지우고 설치» 를 누를 때 (암호 · 지우기 전) 누가
  쓰는지 말하고 그 자리에 머문다 (`osi_drive_in_use`) · 도구의 오류에도 그 프로그램 이름 · 나누기 전에 멈췄으면 «내용은 바뀌지 않았습니다».
  페이로드 = `make install-payload` (`tools/make-payload.sh` → `build/payload/` = boot/ + `EFI/BOOTX64.EFI`: standalone GRUB 이
  `$cmdpath/grub.cfg` 를 읽음).  ★`--modules="part_gpt part_msdos fat"` 를 미리 넣어야 한다 — 없으면 `$cmdpath` 가 비어 (`(hd0)` 만
  보이고 파티션 없음) `grub>` 프롬프트에 멈춘다.  윈도우 쪽도 같은 .EFI 를 쓴다.
  시험 = `tools/usb-write-test.sh [--keep-partitions]` — 우리 커널을 QEMU 로 띄워 root 로 진짜 `osa-install usb` 를 돌리고, 대상은
  QEMU usb-storage removable (가드가 진짜 이동식으로 통과) → 그 이미지를 `IMG=… appliance/run-disk-qemu.sh` 로 부팅.
- `make-install-dir.sh` 의 `loader.cfg` · `machines.cfg` (커널 인자 포함) = 코어 호출 (`osa-install loader-cfg` ·
  `grub-cfg` · `osi_machines_cfg_text`) — 글이 한 벌.

### 2 단계 — 리눅스 패키지 (.deb · .rpm · tar)

- `tools/make-deb.sh` → `build/os-adapter_<ver>_amd64.deb` (페이로드 = `make install-payload`): `/usr/bin/osa-install` ·
  `/usr/share/os-adapter/payload/` · `/etc/grub.d/30_os-adapter` (conffile — `/etc/default/os-adapter` 가 없으면 아무것도 안 냄).
  Depends `util-linux · grub2-common | grub-common` · Recommends `dosfstools · exfatprogs` (USB 쓰기).
  postinst = 설치 폴더가 있으면 `create` 로 boot/ 새로 고침 + `grub-linux` (업데이트가 설치 폴더에 닿는 길) · 없으면 안내만 (묻지 않음).
  postrm = update-grub (항목이 패키지와 함께 사라짐) · purge 면 `/etc/default/os-adapter` 도 · 설치 폴더는 남긴다.
  `dpkg -r` 은 conffile (grub.d 스크립트) 을 남기므로 스크립트가 `osa-install` 이 없으면 아무것도 안 낸다 (memtest86+ 꼴).
- 시험 = `tools/deb-vm-test.sh` — Ubuntu 24.04 클라우드 이미지 (`build/vmtest/noble.img`) 를 QEMU+OVMF 로: cloud-init 이
  dpkg -i → create (`/var/lib/os-adapter`, 우분투 ext4 루트) → grub-linux (진짜 update-grub) → dpkg -i 다시 (업데이트) → 다음 부팅
  = 우분투 GRUB 메뉴의 «OS Adapter Manager» → Manager.
- **polkit** `org.os-adapter.install` (`/usr/share/polkit-1/actions` · exec.path = osa-install · auth_admin_keep).
- **`osa-install install`** = create + grub-linux 를 root 호출 한 번에 (마법사가 암호를 한 번만 묻게).
- **GTK4 마법사 `osa-setup`** (`src/install/osa_setup_gtk.c`): §마법사 흐름 그대로 (① 의 점검 = «보안 부팅» 페이지: 인증서를
  등록할 일이 있을 때만 나옴 — 꺼짐 · 등록 끝이면 건너뜀 · 12-21 · ② USB 는 이동식만 · 플로피 빼고 · 1 GB 미만 흐림 · 지우기 경고 확인란 · ③ = §tools-only).  목록은 코어를 링크해
  사용자 권한으로, 바꾸는 일은 `pkexec osa-install install|usb` 한 번.  영어 + 한국어 — gettext 대신 **우리 .mo 읽개** (gettext 는
  프로세스 로캘을 따라 C 로캘이면 LANGUAGE 를 무시하고, 영어 데스크톱엔 한국어 로캘이 없다).  `po/ko.po` · `po/os-adapter.pot`.
  ★글 (12-21 다시 씀 · 윈도우 설치기와 같은 말): 선택지 = 굵은 제목 + 흐린 설명 (둘 다 단추 안) · 한국어는 낱말 가운데서 안 접힘
  (`keep_words` — 한글 낀 낱말의 글자 사이에 WORD JOINER · Pango 는 한글 음절 사이 어디서나 접는다) · 도우미의 영어 출력은 «자세히» 안 ·
  실패하면 완료 페이지에 까닭 + 자세히 (예전 «앞 페이지의 로그» 는 뒤로가 꺼져 볼 수 없었다) · NTFS 볼륨이 있으면 «Windows 에서도
  관리하려면 NTFS · exFAT» (§ext4-find 의 짝) · USB 목록에 «다시 찾기».
  빌드 · 시험 = `tools/setup-gtk-vm-test.sh` (우분투 VM 에서 빌드 · Xvfb 로 페이지마다 PNG (`OSA_SETUP_SHOTS`) · 영어/한국어 ·
  ② 는 2 GB 이동식 USB 를 붙여서 · `OSA_SETUP_AUTO=install` 로 ① 실제 설치) → `build/setup-gtk/osa-setup`.
  `.deb` 은 그 바이너리 · 메뉴 항목 · 한국어 .mo 를 싣고 GTK 는 Recommends (서버 설치가 툴킷을 끌지 않게).
- **tar 묶음** `tools/make-tarball.sh` (install.sh · uninstall.sh · /usr/local) · 시험 `tools/tar-vm-test.sh`.  공용 파일 `tools/pkg/`
  (polkit · .desktop · README).
- **Secure Boot** = 프로젝트 키 (A) 로 서명한 커널 + MOK 등록 (`mokutil --import`) — [DESIGN-SELF-UPDATE.md](DESIGN-SELF-UPDATE.md)
  §Secure Boot.  시험 `tools/mok-vm-test.sh` (OVMF ms 펌웨어 · Secure Boot 켜짐).
- **.rpm** = `installer/linux/os-adapter.spec` — 파일 트리는 `tools/make-deb.sh --tree` 와 같다 (목록 한 곳) · %post 업데이트 /
  %postun ($1 = 0 일 때만) 꼴은 .deb 와 같음.  시험 `tools/rpm-vm-test.sh` (Fedora 44 클라우드 · VM 안에서 rpmbuild).
  ★**btrfs** (Fedora·openSUSE 루트): 커널 `CONFIG_BTRFS_FS=y` · appliance-init 이 btrfs 를 알아보고 최상위 서브볼륨
  (`subvolid=5`) 을 붙임 · 설치 코어는 경로 앞에 마운트된 서브볼륨 (findmnt FSROOT · Fedora `/var` = `/var` 서브볼륨) 을 붙인다.
  ★loader.cfg 의 insmod 는 `$prefix/$grub_cpu-$grub_platform/<m>.mod` 가 있을 때만 (Fedora GRUB 엔 ntfs·exfat 모듈이 없어
  화면에 error 줄이 떴다).

### 3 단계 — 윈도우

- `src/install/osi_win.c` — 코어의 윈도우 판 (osi_plat_* = UTF-8 ↔ UTF-16 Win32): 볼륨 = 드라이브 문자 (고정 · 이동식 · USB 버스면
  이동식 · 네트워크 · CD 뺌) · BitLocker = 물리 디스크로 읽은 파티션 첫 섹터의 «-FVE-FS-» (볼륨 장치는 복호화해서 준다) · GRUB UUID =
  NTFS 는 64 비트 일련번호 (FSCTL_GET_NTFS_VOLUME_DATA, %016llX) · FAT/exFAT «XXXX-XXXX» · 디스크 = PhysicalDriveN (모델 · USB · 시스템
  디스크) · ① `osi_win_boot_install` = §own-grub 의 윈도우 판 · 설치 기록 `%ProgramData%\OS Adapter\install.ini` (dest · bcd 항목) · ② `diskpart` (clean · gpt · 64 MB FAT32 + ESP id ·
  나머지 exFAT) → 설치 폴더 · ESP GRUB.  명령 `install` · `move` · `move-forget` (`--check` = 되는지만) · `there` · `uninstall` · `bitlocker` · `sb-state` · `bundle` · `find` · `volumes/disks --tsv`.
- **§own-grub 의 윈도우 판 (2026-12-18)**: ESP 의 파일 (grub.cfg · menu.cfg · next.env) 과 설치 폴더의 `BOOTESP.INI` 가 리눅스 설치기와 같은 글 (osi_core.c) 이라 어플라이언스의 맞춤 (boot-place-sync) · 다른 설치기가 그대로 알아본다.
  - 어느 ESP: 이 설치의 자리가 이미 있는 곳 → 윈도우가 쓰는 ESP.  드라이브 글자 없이 볼륨 경로로 쓴다.
  - 한 컴퓨터에 설치 하나: 고정 디스크의 모든 ESP 에서 `\EFI\OSAdapter` 를 본다 (리눅스 설치기도 이제 모든 ESP 를 본다).  다른 설치의 자리면 거절 · 그 볼륨이 컴퓨터에 없으면 (디스크를 뺐다) 바꿔 씀.
  - `there` = `here` (부팅 메뉴에 있음) · `left` (폴더만 남음 — 다시 쓰기 / 다른 폴더에 설치) · `other` (윈도우가 못 읽는 리눅스 볼륨 — ① 거절 + 그 리눅스에서 옮기라고 안내) · `none`.
  - 펌웨어 항목: `\EFI\OSAdapter\` 로 시작하는 것이 있으면 그것을 다시 씀 (겹친 것은 지움) · 없으면 `bcdedit /copy {bootmgr}` → 맨 뒤 (`/addlast`).
  - 설치 폴더의 프로그램이 설치기보다 새것이면 (자가 업데이트) 프로그램은 그대로 두고 나머지만 맞춘다.
  - 12-18 전의 설치는 «변경» 때 새 꼴이 된다.  «GRUB 맨 앞» 이었으면 Windows 가 다시 스스로 뜨므로 그 전에 BitLocker 를 한 번 중단 (§bl-guard).
  - shim 으로 뜨는 설치를 변경 · 옮길 때는 MOK 암호를 다시 묻지 않는다 (윈도우는 등록됐는지 알 수 없다).
  - **§win-real — 실기 (2026-12-26)**: 새 설치 · 변경 · 옮기기 (C: ↔ E: · 취소 · 옛 폴더 지우기) · ③ 관리 프로그램만 · 제거 · 남은 폴더에 다시 설치 · 디스크 마운트 도구 · Manager 를 봄.
    제거 뒤 펌웨어 항목 목록과 ESP 파일 해시는 설치 전과 같았다 (윈도우가 스스로 쓰는 `BOOTSTAT.DAT` 만 다름).  이때 정한 동작:
    - 제안하는 폴더: 새 설치 = 윈도우 드라이브 (여유 20 GB 이상) · 아니면 여유가 가장 많은 드라이브 · 옮기기 = 여유가 가장 많은 다른 드라이브.  새 폴더는 여유 700 MB (`OSI_PROGRAM_ROOM`) 가 없으면 거절.
    - 옮기는 중 취소: Inno 는 프로그램을 돌리는 동안 자기 창을 막는다 → 막음을 풀고, 묻는 동안 `<취소 파일>.ask` 를 두어 도우미가 답을 기다린다.
    - 제거는 먼저 `osa-install in-use` 로 본다: Manager · 마운트된 디스크 · 디스크 도구가 있으면 닫거나 해제하라고 알리고 다시 시도 (`/SILENT` 는 안 봄).
    - 박스 러너가 Manager 로 돌아갈 때 디스크 이미지 핸들을 물려주던 것 (§win-inherit · `compat.c`) — Manager 가 열려 있으면 마운트가 «사용 중» 으로 거절됐다.
  - 시험 = `tools/win-place-selftest.sh` (wine · 24 항목) · `WINE=1 tools/import-selftest.sh` (복사 · 옮기기).  이 시험이 잡은 것: 한글이 든 설치 경로를 명령줄에서 CP949 로 받아 다른 이름의 폴더에 깔던 것 (유니코드 명령줄로 고침).
- `installer/windows/os-adapter.iss` (Inno Setup 7 · `ArchitecturesAllowed=x64os` — x64compatible 은 ARM64 윈도우도 통과하는데 우리
  어플라이언스는 x86-64 라 그 PC 에선 부팅 안 됨): 용도 → ① 설치 폴더 (§win-real 의 제안 + «OS Adapter») / ② USB
  (이동식 · 시스템 아님 · 지우기 확인) → 도우미 실행 (진행 막대) · 이미 설치된 PC 면 «변경 / 다른 디스크로 옮기기» 를 물음 (§ins-change · §ins-move · 번들만 깐 PC 는 ③ 이
  골라져 있음) · 제거 = `osa-install uninstall` (ESP 폴더 · 펌웨어 항목 · install.ini · 프로그램 폴더 ·
  추가/제거 등록 지움 · 설치 폴더 남음) · 영어 + 한국어.  Inno 의 «대상 위치» 쪽은 숨김 (`DisableDirPage` — 폴더를 두 번
  묻지 않게).
- 빌드 = 호스트의 llvm-mingw (`~/opt/llvm-mingw-*`) 또는 우분투 VM 의 mingw-w64 → `build/win/osa-install.exe`.  시험 VM =
  `tools/win10-vm-build.sh` (설치 USB → UEFI ISO → 무인 설치 · Windows 10 Pro 22H2 한국어 · OVMF Secure Boot 켬 · OpenSSH) ·
  `tools/win10-vm.sh` (start · sb-off · ps · uikeys · shot).
- ★Inno 7: `NeedRestart` 는 파일 복사 직후 · `ssPostInstall` 보다 **먼저** 불린다 (Setup.Install.pas) → 도우미를
  `ssPostInstall` 에서 돌리면 «다시 시작» 이 늘 안 됨.  → 도우미 = 마지막 `[Files]` 항목의 `AfterInstall` · 실패 = 예외 →
  Inno 가 설치를 되돌림.
- **③ 번들만**: 마법사 용도 셋째 → `osa-install find` (윈도우가 읽는 볼륨 = NTFS · exFAT · FAT 의 꼭대기와 한 단계 아래 표식)
  목록에서 고르기 (없으면 안내 · 못 넘어감) → `osa-install bundle --dest` = 표식 확인 + install.ini `bcd_entry = bundle`.
  페이로드 (600 MB) 안 깜 (`Check: NeedPayload` — 그 뒤 업데이트도) · ESP · 펌웨어 항목 안 건드림 · 제거도 ESP 를 안 봄.
  리눅스 ext4 안의 설치 = §ext4-find.
- **§tools-only — ③ 을 다른 OS 가 설치한 것에 (2026-12-26 사용자)**:
  - 윈도우: 부팅 메뉴에 있는 설치 (`there` = here) 인데 이 윈도우의 install.ini 가 그 폴더의 것이 아니면, 첫 화면 «이미 설치되어 있습니다» 의 맨 위 · 기본
    선택이 «관리 프로그램만 설치» 다 (전에는 변경 · 옮기기 · 제거뿐이라 ③ 에 닿을 길이 없었다).  ③ 만 깐 윈도우의 «제거» = «관리 프로그램 제거».
  - 리눅스: 프로그램은 패키지가 이미 깔았다 → ③ 은 **이 리눅스의 Manager 가 열 폴더를 기록** 한다: `osa-install bundle` → `/etc/default/os-adapter` 에
    폴더 · 볼륨 UUID + `OSA_TOOLS_ONLY='yes'` (GRUB 메뉴 no · ESP 없음).  패키지 갱신 (`grub-linux`) · 제거 (`grub-mark-remove`) 는 이 표시를 보면 부팅 쪽을 안 건드린다.
    이 리눅스가 설치한 것이면 ③ 은 필요 없다고 알린다.  «이 컴퓨터에 설치 → 변경» 을 고르면 보통 설치가 된다 (표시가 사라짐).
  - 리눅스에서는 윈도우 드라이브가 대개 마운트되어 있지 않다: 찾기 화면이 «아직 열려 있지 않은 볼륨» 을 보이고 «볼륨을 열어서 찾기» = `udisksctl mount`
    (파일 관리자가 여는 것과 같음 · 1 GB 미만은 안 보임).  못 열면 §ro-run 의 말로 안내.  다른 리눅스의 루트 볼륨이면 그 `/var/lib/os-adapter` 도 본다.
  - 컴퓨터를 다시 켜면 그 볼륨은 또 닫혀 있다 → Manager · 디스크 도구가 `osa-install own-dir --mount` 로 UUID 를 찾아 연다.
  - **실기에서 잡은 것 (2026-12-26 · Windows 10 22H2)**:
    - **§nt-acl**: 리눅스 `ntfs3` 는 새로 만드는 것에 윗 폴더의 보안 설명자를 글자 그대로 준다 → `C:\` 바로 아래에 만든 설치 폴더는 속까지 `C:\` 의 권한
      (일반 사용자는 폴더만 만들 수 있음) 이라 Windows 의 Manager 가 «Permission denied».  → `bundle` · 설치 · 변경 때 볼륨 꼭대기와 DACL 이 같은 것만
      물려받는 권한으로 바꾼다 (`osi_win_open_to_users` · 안쪽부터 — 폴더를 먼저 고치면 그 아이들의 DACL 꼴이 바뀌어 못 알아본다).
    - **§vhd-sparse**: Windows 의 Manager 가 만든 디스크 이미지는 스파스 파일이라 디스크 도구의 마운트가 거절됐다 (C03A001A) → 여는 플래그 0x400
      (`SUPPORT_SPARSE_FILES_ANY_FS`).  이 플래그를 모르는 Windows 는 예전대로 연다.
    - ③ 만 깐 Windows 의 제거는 «관리 프로그램» 을 제거한다고 묻고 알린다 (전에는 «OS Adapter 를 제거할까요»).
  - 실기 (2026-12-26 · Ubuntu 24.04 + Windows 10): Windows 에서 설치 → Ubuntu 에서 ③ — 닫힌 `C:` 를 암호 없이 열어 찾음 · 설치 폴더 · ESP · 펌웨어 항목이
    전과 같음 · Manager 로 켠 머신이 쓴 파일이 디스크 도구로 읽힘.  거꾸로 (Ubuntu · 베어메탈 쪽 폴더에 Windows 의 ③) 도 같음.
  - ext4 · btrfs 의 폴더가 root 것이면 (베어메탈 Manager 로 설치) 고른 사용자에게 준다 (§owner).  다른 사용자의 폴더 · 읽기 전용 볼륨은 흐리게 + 이유.
- **§rm-any — «제거» 는 누가 설치했든 된다 (2026-12-26 사용자)**: 전에는 리눅스 설치기에 제거가 없었고, 윈도우 설치기는 다른 OS 가 설치한 것이면 «그 OS 에서
  제거하라» 는 안내뿐이라 베어메탈에서 설치한 것은 지울 길이 없었다.
  - 하는 일 = 부팅 메뉴에서 빼기 (ESP `EFI/OSAdapter` · 펌웨어 항목 · 폴더의 `BOOTESP.INI`).  확인을 받는다.  설치 폴더 (머신 · 디스크) 는 남긴다 → 다음에
    설치기를 켜면 «이전 설치 폴더».
  - 윈도우: 이 Windows 가 설치한 것 = 제거 프로그램 (전과 같음) · 읽히는 폴더 = `osa-install uninstall --dest` · 못 읽는 곳 (ext4 …) = `uninstall --other`
    (필요한 것은 모두 폴더 안에 있어 ESP 를 지워도 잃는 것이 없다).  이 Windows 의 `install.ini` 는 안 건드린다.  ③ 만 깐 Windows 의 «제거» 는 여전히 관리
    프로그램 제거다 — 그 뒤 설치기를 다시 켜면 OS Adapter 의 «제거» 가 나온다.
  - 리눅스: «이미 설치되어 있습니다 → 제거» = `osa-install uninstall --dest`.  이 리눅스 것이면 `grub-linux-remove` (GRUB 메뉴 · `/etc/default/os-adapter` 도) ·
    아니면 ESP 쪽만.  관리 프로그램은 패키지라 남고 화면이 그렇게 말한다.  어느 부팅 메뉴에도 없는 폴더면 «제거» 가 안 보인다.
  - 그 폴더의 볼륨이 닫혀 있으면 (윈도우의 `C:`) «이 컴퓨터에 설치» 는 설치 안 된 컴퓨터처럼 굴었다 → 펌웨어 항목이 있으면 먼저 볼륨을 열어 찾게 한다 (새로
    설치하려면 그냥 다음).
  - 다른 OS 에서 제거한 것을 그 리눅스의 패키지 갱신 (`grub-linux`) 이 되살리지 않는다: 기록된 ESP 가 열리는데 `EFI/OSAdapter` 가 없으면 그대로 둔다
    (`osi_place_gone`).  다시 넣기 = 설치기의 «변경».
  - 실기 (2026-12-26 · Ubuntu 24.04 + Windows 10): Windows 가 설치한 것을 Ubuntu 에서 · Ubuntu 가 `/var/lib` 에 설치한 것을 Windows 에서 제거 — 항목 · ESP 폴더만
    사라지고 부팅 순서와 다른 파일은 그대로.
  - 다른 리눅스의 GRUB 메뉴에 있던 항목은 부팅 때 ESP 의 `menu.cfg` 를 읽어 만들므로 저절로 사라진다.
- **§mok-win — Windows 만 있는 PC 의 Secure Boot (2026-11-25 사용자: shim 싣기 + MOK)**: 페이로드가 Ubuntu 의 MS 서명 shim
  (`shim-signed` · `.signed.latest` → `EFI/SHIMX64.EFI`) + Canonical 서명 MokManager (`EFI/MMX64.EFI`) 를 싣는다 (make-payload.sh).
  ESP `\EFI\OSAdapter\` = shimx64.efi · mmx64.efi · grubx64.efi (= 프로젝트 서명 grubx64-sb.efi — shim 의 기본 둘째 단계라 로드
  옵션 불필요) · 부팅 항목 = shimx64.efi.  등록 = mokutil 없이 펌웨어 변수 직접 (`osi_win_sb_enroll`): MokNew = X.509 서명 목록
  하나 (소유자 = shim GUID) · MokAuth = SHA-256(MokNew ‖ 암호 UCS-2) (MokManager 의 단순 해시 형식) · MokTimeout -1 + 원래 값을
  `manager\MOKTIMEOUT.TXT` (리눅스와 같은 형식 — 어플라이언스가 되돌림).  «등록됨» = MokListRT 에 인증서 (shim 으로 부팅했을 때만
  보임).  서명 안 된 커널 (개발 빌드) 이면 거절.  ★마법사는 이것을 설치 방법을 고르는 첫 화면에서 말한다 (2026-12-31 사용자 ·
  `sb-state --kernel BZIMAGE` → `unsigned` · 두 설치기): «이 컴퓨터에 설치» · «변경» · «옮기기» 는 고를 수 없고 그 자리에 이유가 나온다 — 이동식 드라이브 ·
  관리 프로그램만 · 제거는 그대로.  마법사: sb-state → 암호 쪽 (4 자 이상 · 같음 · **ASCII 만** — MokManager 는
  영문 키보드) → 암호는 {tmp} 파일로 (`--mok-password-file`, 도우미가 읽고 지움) → 안내 (펌웨어 부팅 메뉴에서 처음 고를 때 등록 ·
  MokManager 의 Reboot 뒤엔 Windows 가 뜬다).  제거 = 대기 중 요청 지움.
  - ★**우리 GRUB (사용자 11-25 결정)**: 우분투 24.04 GRUB 2.12 의 `ntfs.mod` 는 lockdown (SB) 이면 등록 안 함 (2025 «fs: Disable
    many filesystems under lockdown» · `exfat` `fat` `ext2` `btrfs` 는 그대로) 이라 SB 아래에서 NTFS 설치 폴더를 못 읽는다.  →
    Ubuntu 26.04 의 `grub2-unsigned 2.14-2ubuntu1` (NTFS 보강 들어 있음 · peimage · shim_lock) + 우리 패치 하나
    `tools/grub/osa-ntfs-under-lockdown.patch` (NTFS 만 lockdown 에서도 등록).  빌드 = `tools/grub-sb-vm-build.sh` (소스 sha256 고정 ·
    24.04 VM 에서 autogen + configure + make) → `build/grub-osa/` (grub-mkimage · 모듈 · sbat.csv) → make-payload.sh 가 이걸로
    grubx64-sb.efi.  SBAT = upstream `grub,5` + Ubuntu 줄 + `grub.osadapter,1` (우리 패치 폐기용).  대가: NTFS 해석 코드를 SB
    아래에서 다시 연다 — 위험은 우리 MOK 를 등록한 컴퓨터에 한정 · 우리가 GRUB 빌드를 유지 (2.14 갱신 따라가기).
  - **shim 을 믿지 않는 PC (윈도우 11 대비)**: 우리 shim 의 서명 = Microsoft «서드파티» UEFI CA 2011 뿐 (Ubuntu shim-signed 1.58 ·
    1.59 모두 — `dualsigned` 는 2011 CA + Canonical 키이지 2023 CA 가 아니다).  Secured-core PC (서드파티 CA 기본 꺼짐) · 2023 CA 만
    둔 PC 는 다음 시작에 조용히 Windows 로 (펌웨어가 `Access Denied` 를 내고 다음 항목으로).  → make-payload 가 shim 의 서명 CA
    이름을 `EFI/SHIMX64.CA` 로 · 도우미 `osi_win_shim_trusted` = 펌웨어 `db` 변수에 그 이름 (인증서 subject) 이 있나 ·
    `sb-state --shim-ca F` → `untrusted<TAB>CA` · `install` 은 아무것도 쓰기 전에 거절 · 마법사는 ① 에서 이유 + 해결법
    («Allow Microsoft 3rd Party UEFI CA» 켜기 · Secure Boot 끄기 · 부팅 USB).  2023 CA 로 서명된 shim 이 배포판에 나오면
    SHIMX64.EFI 만 바꾸면 된다 (CA 이름은 거기서 읽음).
- ★**§win-boot-order — BitLocker (2026-11-25 · VM 실측 · 사용자 결정 · ★«GRUB 맨 앞» 선택지는 12-18 §own-grub 로 없어졌다: 늘 «기존 순서 유지»)**: C: BitLocker (TPM 보호기 · PCR 7·11 «Secure Boot 로
  무결성») 에서 GRUB 맨 앞 → shim → GRUB → Windows 체인로드 = **«보안 부팅 정책이 예기치 않게 변경» 복구 키 요구**.  키로
  들어가면 BitLocker 가 PCR 0·2·4·11 로 GRUB 경유 경로에 다시 봉인 → 다음에 Windows 가 직접 뜰 때 **또 복구 키**.  반대로
  Windows 부트 관리자 맨 앞 + 펌웨어 한 번 부팅 (BootNext = 펌웨어 부팅 메뉴와 같은 길) 으로 GRUB 을 거친 뒤 재부팅 → Windows
  직접 · **복구 키 없음 · 재봉인 없음**.
  → 사용자 결정: 윈도우 설치기 ① 에 «부팅 메뉴» 단계 — **GRUB 맨 앞** (메뉴 맨 위 Windows · 기본) = Windows 드라이브가
  BitLocker (보호 꺼진 «장치 암호화» 포함 — 첫 MS 계정 로그인에 켜짐) 면 거부 / **기존 순서 유지** = 우리 항목은 맨 뒤 ·
  펌웨어 부팅 메뉴로 고름 · **우리 GRUB 에 Windows 항목 없음** (있으면 그걸로 위 두 번 복구) · 맨 아래 «Restart» ·
  «Firmware settings» (설치 폴더 볼륨을 못 찾아도 막다른 grub> 아님).  BitLocker 면 «유지» 를 미리 골라 둠.  그 아래 «나중에
  BitLocker 를 켤 수도 있다면 기존 순서 유지» 안내.  `osa-install bitlocker` · `install --boot-order first|keep`.
  - 설치 뒤에 BitLocker 가 켜지는 경우: 어플라이언스 (`appliance-init` bitlocker_behind_grub) — 우리 ESP grub.cfg 에 Windows
    항목 (= GRUB 맨 앞) + ESP 가 있는 디스크의 파티션에 «-FVE-FS-» → Manager 에 경고 (OSA_NOTICE · 순서가 바뀌면 복구 키 ·
    «기존 순서 유지» 로 다시 설치).  ★한계: 설치 폴더가 C: 면 BitLocker 뒤엔 GRUB 이 설치 폴더를 못 읽어 Manager 항목 자체가
    사라진다 (경고도 못 띄움).
  - 시험 VM 의 BitLocker 는 복구 암호 보호기를 먼저 (TPM 보호기만으로 다시 켜면 복구 암호 없이 잠긴다).
- ★**§bl-guard — ESP 파일이 바뀔 때 (2026-11-25 사용자 · VM 실측 · 12-18 부터는 예전 «GRUB 맨 앞» 설치를 변경 · 옮기기 · 제거할 때만)**: GRUB 경로에 봉인된 BitLocker (PCR 0·2·4·11) 는 부팅
  순서가 그대로여도 **우리 GRUB 파일만 바뀌면** 복구 키.  → 윈도우 번들 업데이트 (설치기 다시 실행 · Updating) 가
  `osa-install esp-refresh` = 페이로드의 shim · MokManager · GRUB 이 ESP 와 다를 때만 바꾸고, 그 전에 «GRUB 맨 앞» (grub.cfg 에
  Windows 항목) + Windows 드라이브 BitLocker 면 `manage-bde -protectors -disable %SystemDrive% -RebootCount 1` (Windows 가 자기 부트
  관리자 업데이트 때 하는 것) → 다음 Windows 시작이 새 경로로 다시 봉인 + 스스로 재개 · 설치기가 중단했으면 알림 한 줄.  제거
  (`uninstall`) 도 같은 대비.  «기존 순서 유지» 는 Windows 가 우리 파일을 안 거치니 대비 없음.  ★어플라이언스 자가 업데이트는
  ESP 를 안 바꾼다 (리눅스에선 BitLocker 를 중단할 수 없으니 ESP 를 바꾸게 되면 윈도우 쪽으로 미뤄야 함).
- **§luks-tpm — 리눅스 호스트의 TPM 봉인 LUKS (2026-12-10 사용자 · VM 실측 `tools/tpm-luks-vm-test.sh`)**: Ubuntu 24.04 ·
  OVMF MS 키 · Secure Boot 켬 · swtpm.  LUKS2 에 TPM2 키 셋 (`systemd-cryptenroll`) → 같은 장치의 다음 부팅 (대조) 에 PCR 같음 ·
  셋 다 열림 → 우리 설치 (서명 페이로드 · MOK 요청 · update-grub) + MokManager 등록 → Ubuntu 경로로 다시 부팅:
  | 봉인 PCR | 결과 | 까닭 |
  |---|---|---|
  | 7 (systemd 기본) | 열림 | PCR 7 그대로 — Ubuntu 경로는 우리 MOK 로 검증하는 것이 없다 |
  | 0+2+4+7 | 열림 | 펌웨어 · 옵션 ROM · shim/GRUB/커널 바이너리 그대로 |
  | 7+14 | **안 열림** (암호 입력으로 떨어짐) | PCR 14 = shim 이 재는 MOK 목록 — 우리 키가 들어갔다 |
  - PCR 8 · 9 (GRUB 명령 · 읽은 파일) 도 바뀐다 — update-grub 이면 늘 바뀌는 값이라 (커널 업데이트도) 거기 봉인하는 구성은 없다고 본다.
  - ★**경고 후 진행 (12-10 사용자 결정)**: 암호 (또는 복구 키) 슬롯은 늘 있어 잠기지는 않는다.  `osa-install install` 이 (root ·
    파일 복사 전) `osi_linux_luks_tpm_at_risk` — crypto_LUKS 마다 `cryptsetup token export` 로 토큰 하나씩: systemd-tpm2 의
    `tpm2-pcrs` · clevis 의 JWE protected 헤더 `pcr_ids`.  위험 PCR = 8 · 9 (update-grub) 늘 · 14 는 MOK 등록이 걸릴 때만.
    걸리면 `[osa-install] warning:` 한 줄씩 (장치 · 봉인 PCR · 바뀌는 PCR · 다시 봉인 명령) — 설치는 계속.  마법사는 그 줄을 모아
    완료 페이지에 «다음 시작에 암호를 한 번 묻는다 · 그 뒤 아래 명령» 으로.  조회만 = `osa-install luks-tpm`.
    다시 봉인 명령: systemd = `systemd-cryptenroll --wipe-slot=<그 키 슬롯> --tpm2-device=auto --tpm2-pcrs=<같은 PCR>` (다른 TPM
    키는 건드리지 않음) · clevis = `clevis luks regen -d DEV -s <슬롯>` (clevis 20 은 `-k` 가 없다 — 옛 바인딩이 안 풀리면 터미널에서
    LUKS 암호를 묻는다).  VM 실측: 경고는 7+14 (systemd · clevis) 만 · 7 / 0+2+4+7 은 조용 · MOK 등록 뒤 systemd 명령 그대로 →
    새 키가 TPM 만으로 열림 · clevis regen (가짜 터미널에서 암호 입력) 뒤 `clevis luks unlock` 열림.  마법사: setup-gtk-vm-test 가
    swtpm + LUKS 디스크 (PCR 7+8) 를 붙여 자동 설치 → 볼륨 페이지에 «encrypted» 흐림 · 완료 페이지에 경고 문단 + 명령 (12-10 화면 확인).
  - ★안 잰 것: Ubuntu 설치기의 «TPM 기반 전체 디스크 암호화» (snapd · secboot 봉인 — 부트 사슬은 snap 이 관리) · clevis.
  - 함정: 이미지의 **첫 부팅** 은 기준이 못 된다 (shim fallback 이 부트 항목을 쓰고 리셋 · PCR 1·2·5·7 이 다음 부팅과 다름) ·
    장치 구성 (NIC 옵션 ROM = PCR 2 · 디스크 GPT = PCR 5) 이 매 부팅 같아야 한다.

### 리눅스 배포 (2026-11-24 사용자 — 리눅스 관행에 맞춘다)

- 선례 = **memtest86+** (.deb · 본체 파일 + `/etc/grub.d/20_memtest86+` · 설치 뒤 `update-grub` · 지우면 항목도 사라짐).
- 주력 = **.deb** (뒤이어 .rpm).  패키지 = 설치 마법사 · 번들 프로그램 (`/usr/bin` · 앱 메뉴 항목) · 어플라이언스 본체
  (커널 · initramfs · 자산 → `/usr/share/os-adapter/`) · grub.d 스크립트.
- 패키지 설치 중엔 묻지 않는다 (관행).  질문 (볼륨 · USB) 은 앱 메뉴 «OS Adapter Setup» 마법사 — 윈도우 설치 마법사와 같은 화면.
  마법사가 설치 폴더를 만들고 그 자리를 설정 파일에 적고 `update-grub`.
- 업데이트 = 패키지 관리자 — 패키지 후처리가 설치 폴더의 `boot/` 를 갈아 끼운다.
- 제거 = grub.d 스크립트 빼고 `update-grub`.  설치 폴더 (머신 · 디스크) 는 사용자 데이터라 남김 — **지우는 건 사용자
  (폴더가 그 사용자 것이라 파일 관리자로 · §owner)**.  ★리눅스는 **언인스톨러 번들 없음** (2026-11-25 사용자 · 리눅스
  관행: 제거 = 패키지 관리자 · 그 제거 스크립트가 GRUB 정리 · 사용자 데이터는 안 지움 · tar 는 uninstall.sh) — README 가
  제거 방법과 «설치 폴더는 남는다» 를 알린다.  언인스톨러는 윈도우만 (Inno 의 프로그램 추가/제거 + 우리 도우미).
- 박스 러너 · 관리자의 창 = X11 먼저, 없으면 Wayland (`host/sdl_fb.c` · 2026-12-19 사용자 — PC 의 SDL 기본값에 안 맡김).  GNOME 의 Wayland 창은
  제목 표시줄을 앱이 그려야 하는데 libdecor 의 GTK 플러그인은 주 스레드가 아니면 실패한다 → .deb 가 `libdecor-0-plugin-1-cairo` 를 Recommends
  로 (12-19 사용자 확인: 제목 표시줄 나옴).  .rpm 은 안 봄 (Fedora 에서 cairo 플러그인이 어느 패키지에 있는지 모름).
- 그 밖의 배포판 = **tar 묶음** (Ventoy 꼴) — 같은 마법사가 grub.d 스크립트도 직접 넣는다.
- GRUB 명령 감지: `update-grub` (Debian 계열) · `grub2-mkconfig` (Fedora · openSUSE) · `grub-mkconfig` (Arch).  systemd-boot 만 쓰는
  배포판은 처음엔 «지원 안 함» 안내.
- Flatpak · Snap 은 안 씀 (샌드박스가 `/etc/grub.d` · ESP 를 막는다).
- Secure Boot = MOK 등록 (`mokutil --import` · 재부팅 때 MokManager 에서 한 번 확인 — VirtualBox · NVIDIA 와 같은 관행) + 커널 서명.

## 두 가지 설치 용도 — 둘 다 지원

| | ① 이 컴퓨터에 설치 | ② 이동식 드라이브에 설치 |
|---|---|---|
| 목적 | 이 컴퓨터를 구형 OS 로도 부팅 가능하게 | 어디서든 부팅되는 구형 OS 용 USB |
| 부트로더 | ESP 에 우리 GRUB + 펌웨어 부팅 항목 (맨 뒤) · 리눅스는 옵션으로 그 리눅스의 GRUB 메뉴에도 (§own-grub) | USB 의 ESP 에 새 GRUB (USB 를 새로 나누므로) — 컴퓨터의 부팅 설정은 안 건드림 |
| 파일 자리 | 호스트 파일시스템의 **설치 폴더** (NTFS · ext4 · exFAT …) | USB 의 exFAT 볼륨 최상위 = 설치 폴더 |
| 새 파티션 | **만들지 않는다** (ESP 에 GRUB 파일만) | ★**늘 USB 를 지우고 새로 나눈다** (경고 + 확인 · 2026-11-24 사용자 — 아래 §② 부팅 USB) |

## ① 이 컴퓨터에 설치

### 설치 폴더

설치기가 고른 호스트 볼륨의 폴더 하나 (예: `D:\OS Adapter\` · `/var/lib/os-adapter/`).  모든 것이 여기 산다:

```
<설치 폴더>/
  OSADAPTER.INI                     표식 (설치 id · 버전)
  boot/
    bzImage · initramfs.gz          어플라이언스 (커널 + VMM 이 든 initramfs)
    grub/loader.cfg · machines.cfg  밖의 GRUB 이 넣는 몇 줄 · 머신별 부팅 항목 (OS Adapter 가 고쳐 쓴다 — 아래 «GRUB 연동»)
    MESA/ · OSAGPU.SQF · MIDI/      dlopen 몫 · GPU 펌웨어 · SoundFont
  disks/                            공유 디스크 풀 — 하드 디스크 이미지 (`$OSA_POOL` · 아래 §머신 = 설정 · 디스크 = 공유 풀)
  machines/<머신 이름>/              머신 = 부팅 환경 하나 (사용자가 만들고 이름 붙인다) — 설정과 상태만
    SETUP.INI · TOPOLOGY.INI · BOOT.INI · MACHINE.INI · CMOS.BIN · CMOSREAL.BIN
    SNAPSHOT/                       스냅샷 (기본 자리)
    SCREENSHOT/                     스크린샷 · 동영상 캡처 (기본 자리)
  manager/                          머신 없이 띄우는 «OS Adapter Manager» 의 설정 (`MACHINES.LST` = 머신 순서 · §mach-order)
```

- 스냅샷 · 캡처의 자리는 **머신마다 옵션으로 바꿀 수 있다** (SETUP.INI `[storage] snapshot_dir` / `capture_dir` · 다른 볼륨 ·
  다른 디스크).  기본은 머신 폴더 아래.  dev-box 하니스도 이 모양이다.

### 부팅 사슬

1. 펌웨어 → ESP 의 우리 GRUB (바로 · 또는 그 리눅스의 GRUB 메뉴를 거쳐 — §own-grub).
2. GRUB 이 설치 폴더의 볼륨을 **파일시스템 UUID 로** 찾아 (`search --fs-uuid`) `boot/bzImage` · `boot/initramfs.gz` 를
   읽는다.  GRUB 의 `ntfs` · `ext2` · `exfat` 모듈은 읽기 전용이지만 부팅에는 읽기만 필요하다.
   커널 명령줄: `osa.vol=<FS UUID> osa.dir=<설치 폴더 경로> osa.machine=<머신 이름 | 비움 = Manager>`.
3. `appliance-init` 이 그 볼륨을 **쓰기로** 마운트 (`ntfs3` · `ext4` · `exfat` · `btrfs`) 하고
   `META_MOUNT` = 머신 폴더, `OSA_POOL` = 설치 폴더의 `disks/` (공유 풀) 를 넘긴다.  VMM 의 마운트 계약은 그대로
   (DESIGN-META-KERNEL-FS.md §2 — 마련한 쪽이 경로를 넘긴다).
4. 호스트 볼륨은 VMM 이 도는 동안 다른 누구도 마운트하지 않는다 (호스트 OS 는 꺼져 있다) → coherence 문제 없음.
   그 볼륨이 있는 디스크는 게스트에게 패스스루 후보로 안 보인다 (우리 부트 디스크 = `is_host_disk`).

앱 파티션은 없다.  Picker · 출력 경로 선택에 보일 우리 파티션도 없다 — `ui_picker.c` `dir_is_install_folder`: 설치 볼륨 자체는
보인다 (호스트 볼륨이고 패스스루 후보도 아니니까 · 사용자).  그 안 설치 폴더에서 `boot/` · `manager/` · `machines/` 를 숨긴다 —
이 머신 폴더는 «Machine Folder» 항목으로 연다.  `disks/` 는 남김 (사용자 이미지 · «Disk Pool» 과 같은 내용).  설치 폴더 판별 =
$OSA_INSTALL 과 장치 + inode 비교.

### §boot-place — 부팅 파일의 자리 (2026-12-17 · ★§own-grub 로 대체됨)

2026-12-18 에 §own-grub 로 바뀌었다: 커널은 늘 설치 폴더에 있고 ESP 에는 우리 GRUB 과 이름 목록만 있다.  12-17 판 설치 (커널이 ESP ·
`manager/BOOTPLACE.INI` · `boot/KERNEL`) 는 설치기 · 패키지 업그레이드 · 어플라이언스 (`boot-place-sync`) 가 커널을 폴더로 되돌려 옮긴다.

아래는 그때의 설계 (문제의 기록).

**왜.**  지금은 목록 (`machines.cfg`) · 커널 · initramfs 가 모두 설치 폴더에 있어 «GRUB 이 설치 폴더의 디스크를 읽을 수 있다» 가
전제다.  실기에서 깨졌다: 펌웨어가 평소 부팅에서 SATA 컨트롤러를 켜지 않아 (리눅스 로그 `ahci: enabling device (0000 -> 0002)`)
GRUB 의 `ls` 에 NVMe · USB 만 있었다.  F8 메뉴를 거치면 보여서 «OS Adapter» 항목으로 Manager 까지 떴다.  펌웨어의 빠른 부팅 때문으로
보이나 설정 화면은 확인하지 않았다.  설치기는 이를 검사하지도 알리지도 않는다.

**무엇을 옮기나.**  GRUB 이 읽어야 하는 것만 — 설치 폴더에는 데이터 · 머신 · 앱이 남는다.

| | 자리 | 크기 |
|---|---|---|
| 커널 `bzImage` · `initramfs.gz` (VMM · GPU 모듈이 든 지금 것 그대로) | 부팅 자리 | 12 + 15 = 27 MB |
| 머신 목록 | 부팅 자리 | 몇 KB |
| MESA · FFMPEG · MIDI · OSAGPU.SQF … | 설치 폴더 `boot/` | 약 600 MB |

★initramfs 를 «볼륨만 찾는 첫 단계» (약 1 MB) 와 나머지로 나누는 안은 **기각** (2026-12-17 사용자 — 첫 화면이 더 늦어지면 안 된다):
GPU 모듈 · VMM 이 볼륨을 붙인 뒤에야 올라온다.  통째로 두면 부팅 과정은 지금과 같고 읽는 곳만 바뀐다.

부팅 자리의 것은 사본이 아니라 **원본** 이다 (설치 폴더에 같은 파일을 두지 않는다 — 3 순위만 예외).

**어디에 두나 — 설치기가 위에서부터 고른다.  사용자에게 묻는 것은 2 순위의 동의뿐.**

1. **기존 ESP** — 컴퓨터가 기본으로 띄우는 GRUB 과 같은 디스크의 ESP, `\EFI\OSAdapter\`.  조건: 남은 자리 ≥ 두 판
   (업데이트 중 옛 판 + 새 판 ≈ 54 MB) + 우리 GRUB (이미 두는 것 ≈ 6 MB) + **다 쓰고도 남길 여유** (아래 예의).  ESP 는 펌웨어가 읽어야 해서 BitLocker · LUKS
   바깥에 있다.  Secure Boot 는 쓰기를 막지 않는다 (실행 때 서명만 본다 — 커널 서명 · MOK 는 지금과 같음).
2. **우리 파티션** — ESP 에 자리가 없고 윈도우에서 설치할 때.  동의를 받아 C: 를 128 MB 줄이고 그 자리에 FAT32 하나.
   - «우리 파티션은 없다» (2026-11-13) 의 유일한 예외 (2026-12-17 사용자 승인).
   - ESP 종류로 만들지 않는다 (일반 데이터 · 드라이브 문자 없음 · 숨김): GRUB 은 종류를 가리지 않고, 윈도우 복구 · 재설치가 ESP 둘
     사이에서 헷갈릴 걱정이 없다.  이것을 읽을 우리 GRUB 은 지금처럼 기존 ESP 에 있다.
   - 줄이기는 윈도우 자신의 기능으로만.  줄이지 못하면 (옮길 수 없는 파일 등) 아무것도 바꾸지 않고 3 순위로.  제거할 때 지우고 C: 를 다시 늘린다.
   - 리눅스 설치기에는 이 순위가 없다: 붙어 있는 ext4 는 줄일 수 없다 (우분투가 만든 ESP 는 1 GB — 실기 확인 — 라 보통 1 순위로 끝난다).
3. **설치 폴더** — 지금 방식 그대로 (커널 · initramfs 도 `boot/` 에).  같은 디스크면 켜진다.  **다른 디스크면** 설치 전에 한 줄:
   «이 디스크에 설치하면 부팅 메뉴에 안 나올 수 있습니다.  <GRUB 이 있는 디스크의 볼륨> 에 설치하는 것을 권합니다.» — 그래도 진행할 수 있다.

  부팅 USB (②) · 시험 이미지는 설치 폴더와 GRUB 이 한 매체라 3 순위 꼴 그대로.

**ESP 는 공용이다 — 지킬 것.**  UEFI 규격이 `\EFI\` 아래에 업체마다 자기 폴더를 두게 정한 자리라 나눠 쓰는 것 자체는 정상이다
(우분투도 윈도우가 만든 ESP 에 `\EFI\ubuntu` 를 둔다 · systemd-boot 꼴은 커널도 ESP 에 둔다).
- `\EFI\OSAdapter\` 안에만 쓴다.  다른 폴더 · 공용 `\EFI\BOOT` 는 읽기만.
- 꽉 채우지 않는다: ESP 에 자리가 없으면 윈도우 업데이트가 실패할 수 있다.  여유의 크기는 구현 때 정한다 (☐).
- 크기를 바꾸거나 남의 파일을 지우지 않는다.  제거하면 우리 폴더를 지운다.

**GRUB 쪽.**  호스트 GRUB 에 넣는 몇 줄 (30_os-adapter) 과 우리 GRUB 의 grub.cfg 는 부팅 자리의 FS UUID 로 찾아 목록을 `source` 한다.
커널 줄의 `osa.vol` · `osa.dir` · `osa.machine` 은 지금과 같다 — 설치 폴더는 **커널이** 찾는다 (GRUB 에 안 보이는 디스크도 된다).
부팅 자리를 못 찾으면 설치 폴더의 목록을 시도한다 (예전 설치 · 3 순위).

**업데이트 — 부팅 자리와 설치 폴더가 한 짝으로.**
- 파일 이름에 판을 넣는다 (`bzImage-<내용 해시>` …).  목록의 각 항목이 커널 · initramfs · `osa.bootdir` (`boot` | `boot.old`) 를 함께
  가리키므로, 목록 하나를 바꾸는 것이 곧 교체다.
- 순서: 설치 폴더에 새 판 준비 → 부팅 자리에 새 파일 · sync → 폴더 교체와 목록 교체.  ★이 둘은 다른 볼륨이라 한 번에 바꿀 수 없다 —
  appliance-init 이 짝 (폴더 `boot/VERSION` ↔ 명령줄의 판) 을 보고 어긋나면 맞는 쪽 (`boot` · `boot.new` · `boot.old`) 을 고른다.
- 목록 교체도 끊김에 견디게: `menu.new` 를 다 쓰고 sync → `menu.cfg` 를 `menu.prev` 로 → `menu.new` 를 `menu.cfg` 로.  GRUB 은 `menu.cfg` 가
  없으면 `menu.prev` 를 읽는다.
- 커널 · initramfs 가 그대로인 업데이트는 그 파일을 다시 쓰지 않는다.
- «이전 판» 항목 때문에 옛 판 하나는 남는다 → 부팅 자리에는 많아야 두 판 (새 판을 쓰기 전에 더 옛 판을 지운다).
- 나중에 자리가 모자라게 되면 업데이트를 하지 않고 이유를 알린다 (있던 판은 그대로 켜진다).

**머신 목록.**  원본은 여전히 머신 폴더들 (`machines/*/MACHINE.INI`) 이고 목록은 거기서 만든 것이다.
- 우리 앱으로 켠 Manager: 머신을 더하고 빼고 숨길 때 부팅 자리의 목록을 바로 다시 쓴다 (그때만 쓰기로 붙인다).
- 호스트 OS 위의 Manager: ESP 쓰기에는 관리자 권한이 필요하므로 쓰지 않는다 — **우리 앱이 다음에 켜질 때** 첫머리에서 맞춘다.  그때까지
  새 머신은 GRUB 메뉴에 없고 OS Adapter Manager 항목으로 켤 수 있다.  그 사이 지운 머신의 항목을 고르면 Manager 로 간다.

**대가.**
- 두 방식 (부팅 자리 · 설치 폴더) 을 모두 유지한다 → GRUB 의 NTFS 패치 (§mok-win) 같은 예외는 걷어낼 수 없다.
- 설치 뒤에도 ESP 에 쓴다 (목록이 바뀔 때 · 커널이 바뀌는 업데이트) — `\EFI\OSAdapter\` 안에만.

**구현 전에 잴 것 / 확인할 것.**
- ☑ 첫 화면까지의 시간 (이 절과 별개) — 12-17 새 PC · SATA 하드디스크 설치: 커널 시작 → Manager 화면 3.24 s.  컸던 것 셋을 고침:
  커널이 SATA 포트를 다 볼 때까지 /init 을 안 띄움 1.31 s (§sata-bg — SATA 는 모듈, 뒤에서 찾음) · VMM 이 이미 메모리에 있는
  라이브러리를 설치 폴더에서 다시 읽음 0.4 s (§lib-ram) · USB 입력 장치마다 50 ms 를 기다린 뒤 그림 (§evdev-late).
- ☑ ESP 에 남길 여유의 크기 = 32 MB.
- ☐ 윈도우: C: 줄이기 · 되돌리기 (BitLocker 켠 채 포함) · 숨긴 파티션에 드라이브 문자가 안 붙는지 · 큰 업데이트 뒤에도 남는지.
- ☑ 실기 (12-17 새 PC · Secure Boot 꺼짐): 평소 부팅 (F8 없이) → 우분투 GRUB → 커널은 NVMe 의 ESP → 하드디스크의 설치 폴더 → Manager 1.29 s.
- ☐ 실기에서 Secure Boot 켠 채 (VM 에서는 됨).
- ☑ 예전 설치 (모두 설치 폴더) = 설치기 · 패키지 업그레이드 때 옮김 (자체 업데이트는 아님).

### §own-grub — 모든 설치는 우리 GRUB 으로 (2026-12-18 사용자 결정 · 구현)

**구현 (리눅스)** = `src/install/osi_place.c` · `osi_core.c` (GRUB 글) · `osi_linux.c` (펌웨어 항목 · ESP 고르기) · 어플라이언스 = `appliance-init` `boot_place_sync`.
- ESP `EFI/OSAdapter/`: `grubx64.efi` (우리 GRUB · Secure Boot 면 `shimx64.efi` · `mmx64.efi` 도) · `grub.cfg` (설치 폴더를 찾아 그 메뉴) · `menu.cfg` ·
  `menu.prev` (기존 GRUB 이 읽는 이름들) · `next.env` (넘겨받는 이름 · 한 번 쓰고 지움).  설치 폴더: `manager/BOOTESP.INI` (그 ESP 의 UUID) · `boot/GRUBX64.EFI`.
- ★§boot-names (2026-12-21 사용자): **리눅스 안의 원격 관리자에서 바꾼 것도 다음 부팅에서 처음 보는 메뉴에 나와야 한다.**  원격 관리자는 일반 사용자라
  ESP 에 못 쓴다 → 패키지의 root 서비스 (`tools/pkg/os-adapter-boot.socket` · `.service`) 가 맡는다: Manager 가 `/run/os-adapter/boot-names` (FIFO) 에
  한 바이트를 쓰면 `osa-install boot-names` 가 `menu.cfg` (이름 목록) 만 다시 쓴다.  폴더와 ESP 는 root 의 `/etc/default/os-adapter` 에서만 읽고 사용자가
  보낸 글은 쓰지 않는다 · GRUB 등 다른 파일은 안 건드린다 · GRUB 글이 될 수 있는 이름 (`\\` `$` `` ` `` 제어 문자) 은 뺀다.  폴더를 감시하지 않는 까닭 =
  설치 볼륨이 나중에 마운트되면 놓친다.  Manager 를 켤 때도 한 번 부른다.  systemd 가 없는 리눅스 · 윈도우의 Manager = 예전대로 어플라이언스가 맞춘다.
- 맞추는 때 = 설치 · 패키지 갱신 · Manager 가 목록을 바꾼 직후 (어플라이언스 · 리눅스의 원격 관리자) · 어플라이언스를 켠 뒤 (뒤에서) · 전원을 끌 때.  같은 내용이면 안 쓴다.
- 우리 GRUB 도 자체 업데이트로 온다 (core 조각의 `GRUBX64.EFI` → 다음 맞춤 때 ESP 로).  shim 은 설치기만 쓴다.
- 옵션 = `osa-install install|grub-linux --grub-menu yes|no` (없으면: 할 수 있으면 켬 · 패키지 갱신은 설치 때 고른 대로 `OSA_GRUB_MENU`).  마법사 «부팅 메뉴» 쪽의 확인란.
- 못 켜는 경우 = GRUB 이 없는 리눅스 · 컴퓨터가 다른 시스템의 GRUB 으로 시작.  레거시 BIOS (ESP 없음) = 옵션이 켜져야 설치 · 그때만 기존 GRUB 이 설치 폴더를 직접 읽는다.
- ★**한 컴퓨터에 설치는 하나 (2026-12-18 사용자).**  ESP 자리를 이미 다른 OS Adapter 설치가 쓰면 무엇도 복사하기 전에 거절하고, 어느 디스크에 있는지 알린다.
  예외 = 이 리눅스의 예전 설치 · 그 설치의 볼륨이 이 컴퓨터에 없음 → 바꿔 씀.  베어메탈 설치기는 디스크 목록에서 미리 거절한다.
  여러 설치를 한 메뉴에 모으는 안 (§multi-install · `9f34a170f`) 은 실기까지 됐지만 되돌렸다: 두 설치의 머신이 섞여 혼란스럽고, 고르지 않은 설치까지 우분투 GRUB 메뉴에 나왔다.
  다시 한다면 GRUB · ESP 폴더 · 펌웨어 항목까지 설치마다 따로여야 한다.  부팅 메뉴에서 빼기 = 패키지 제거 · 설치기의 «제거» (§rm-any).
- 우리 GRUB 패치 (`tools/grub/` · `tools/grub-sb-vm-build.sh`): NTFS · 꺼진 SATA 켜기 (`ahci_start`) · `default` 가 이름을 먼저 봄 (`95 Games` 를 95 번째로
  읽던 것 · `menuhas`) · `search --quiet` · ★initramfs 를 `initrd` 명령에서 바로 읽기 — GRUB 2.14 는 커널이 달라고 할 때 읽는데 그때는 우리 AHCI 드라이버가
  이미 꺼져 있어 부팅이 멈췄다 (12-18 VM 에서 잡음 · 그 전 실기 시험은 커널이 ESP 에 있어 이 길을 안 지났다).
- 시험 = `tools/boot-place-selftest.sh` (파일) · `tools/own-grub-qemu-test.sh` (Ubuntu 의 서명된 GRUB → 우리 GRUB → 꺼진 SATA 디스크 → 커널 · 7 경우) ·
  `tools/deb-vm-test.sh` (`VIA=both`) · `tools/setup-gtk-vm-test.sh`.
- VM 결과 (12-18): 우분투 GRUB 에서 `95 Games` 를 골라 꺼진 SATA 디스크의 그 머신이 켜짐 · 펌웨어 항목 → Manager · 옵션 끔 · 제거 뒤 부팅 순서와 우분투 메뉴가 처음대로 ·
  12-17 판 설치의 전환 · 마법사로 설치.  QEMU 의 펌웨어가 아무것도 시작하지 않고 선 판이 21 번 중 2 번 (우리 코드 전 · 원인 안 봄 — 시험이 알리고 다시 켠다).
- ★실기 (12-18 · ASUS PRIME A620AM-K · Secure Boot 꺼짐 · 설치 폴더는 SATA 디스크) ✅: 12-17 판 설치를 옮긴 뒤 우분투 GRUB 에서 머신 `freedos` →
  커널 줄 `BOOT_IMAGE="(ahci3)/OS Adapter/boot/bzImage"` = 펌웨어가 안 켠 디스크를 우리 AHCI 드라이버가 읽음 (켜져 있었으면 hdN) · 넘긴 이름은 지워짐.
- ☐ Secure Boot 켠 채 · ☐ Fedora/openSUSE · ☐ ESP 가 둘이고 둘 다 `\EFI\OSAdapter` 가 있는 Secure Boot PC 에서 다른 쪽 grub.cfg 를 집을 수 있음.


**규칙 (사용자):** 이 컴퓨터에 설치하면 — 윈도우 · 리눅스 · 베어메탈 모두 — ESP 에 **우리 GRUB** 을 만들고 펌웨어 부팅 목록에
«OS Adapter» 를 더한다 (§boot-name).  **기존 우선순위는 보존한다** (맨 뒤에 더함).  **리눅스 설치기에만** «이 리눅스의 GRUB 메뉴에도 추가»
옵션이 있다.  부팅 USB 는 지금처럼 등록하지 않는다.

달라진 것:

| 전 | 바뀐 뒤 |
|---|---|
| §grub-mark: 기본 GRUB 의 주인이 아닌 OS 에서는 ① 을 거절 | 거절하지 않음.  주인이 아닌 리눅스에서는 위 옵션만 못 고름 |
| 표식 `GRUBMENU.TXT` («이미 그 메뉴에 있다») | 필요 없음 (거절이 없으니) — 아무도 안 쓰고 안 읽는다 · 남아 있으면 지운다 |
| 윈도우 «부팅 메뉴» 단계 (GRUB 맨 앞 / 기존 순서 유지 · §win-boot-order) | 단계 없음 — 늘 «기존 순서 유지» (우리 GRUB 에 Windows 항목 없음) |
| §bl-guard (GRUB 을 거쳐 뜨는 Windows 의 BitLocker 중단) | 새 설치에는 필요 없음.  이미 «GRUB 맨 앞» 으로 깐 설치의 업데이트 · 제거 동안만 남김 |
| 리눅스에서 펌웨어 항목 등록 실패 = 설치는 성공 | 옵션을 껐으면 들어갈 길이 없으므로 설치 실패 |

- §luks-tpm 경고의 PCR 8 · 9 (update-grub) 는 옵션을 켰을 때만.
- 어느 ESP: 펌웨어가 지금 기본으로 띄우는 항목의 ESP → 이 리눅스의 ESP → 설치 폴더와 같은 디스크의 ESP (USB 는 안 씀).
- 옵션의 기본값 = 켬 (12-18 제안 · 이의 없음).

**기존 GRUB 은 우리 커널을 읽지 않는다 (2026-12-18 사용자 결정):**
- 커널 · initramfs 는 모든 설치에서 **설치 폴더에만**.  ESP 에는 우리 GRUB (약 1.2 MB · Secure Boot 면 shim 과 함께 약 3 MB) + 머신 목록 (몇 KB) 만 — 윈도우가 만든 100 MB ESP 에도 들어간다.
- 리눅스 옵션 = 기존 GRUB 메뉴에 머신들이 바로 나온다.  고르면 기존 GRUB 이 그 이름을 ESP 의 파일에 적고 (`save_env`) 우리 GRUB 으로 넘긴다 (chainload) →
  우리 GRUB 이 이름을 읽어 지우고 · 꺼진 디스크를 켜고 · 메뉴 없이 그 머신을 부팅.  이름이 없으면 우리 메뉴가 뜬다.  사용자가 보는 메뉴는 하나 · 기존 GRUB 이 그대로 맨 앞.
- 기각: 조건에 따라 커널을 ESP 에 (윈도우 먼저 깔린 듀얼 부팅의 작은 ESP 에서 막힘) · 그 리눅스의 `/boot` 에 사본 (자체 업데이트가 남의 볼륨에 써야 함 · LVM · 암호화면 못 씀).
- §boot-place 의 커널 옮기기 · 짝 맞추기 · 2 순위 (C: 를 줄인 우리 파티션) 는 걷어냈다.
- VM 확인: Ubuntu 26.04 의 서명된 GRUB 그대로 → 설치 볼륨을 못 보는 상태에서 넘김 → 우리 GRUB 이 디스크를 켜고 12 MB 파일을 읽음 · 둘째 메뉴 없음 · 약 0.2 s.
  실제 커널 부팅까지 ✅ (위 시험) · ☐ Secure Boot 켠 채 넘기기.

**우리 GRUB 이 꺼진 디스크를 켠다 (2026-12-18 사용자의 생각 · VM 확인 · 실기 ☐):** 펌웨어가 안 켠 디스크는 GRUB 이 펌웨어에 연결을 시키면
(UEFI ConnectController) 보인다.
- 명령 = `connectefi pciroot` — 상류 2.14 · Ubuntu 에 없고 Red Hat 계열 패치에 있다.  `tools/grub/osa-connectefi.patch` (그 패치 + 우리 수정 둘 ·
  빌드에는 안 넣음 — 실기에서 소용이 없었다).  원래 패치 그대로면 디스크 번호 (hdN) 가 바뀐 뒤에도 옛 캐시를 보여 ext4 볼륨을 못 찾았다 → 캐시 비우기를 더함.
- VM (QEMU q35 · OVMF · ESP 는 NVMe · ext4 · NTFS 는 AHCI): OVMF 도 부팅할 디스크만 켜서 명령 없이는 AHCI 디스크가 안 보임 (24/24) · 명령 뒤 둘 다
  보이고 (24/24) 12 MB 파일을 같은 내용으로 읽음.  AHCI 컨트롤러를 일부러 끊고 띄운 판도 3/3.  QEMU 가 GRUB 의 첫 줄 전에 선 판이 둘 있었다 (원인 안 봄).
- 명령 뒤에는 `$root` · `$prefix` · `$cmdpath` 의 hdN 이 다른 디스크를 가리키므로 다시 찾는다.  `nativedisk ahci` 는 안 씀: 펌웨어 디스크 (NVMe) 가 사라진다.
- ★**실기 (12-18 · ASUS PRIME A620AM-K · 빠른 부팅) = `connectefi` 로는 안 켜짐.**  260 ms 뒤에도 디스크 없음 · 그 뒤 리눅스도 SATA 컨트롤러를 꺼진 채로 받음
  (`enabling device (0000 -> 0002)`) = 펌웨어 드라이버가 맡지 않았다 (빠른 부팅에서는 SATA 드라이버를 안 올리는 것으로 보임).
  최근 부팅 20 번: 펌웨어 ~7.4 s 인 15 번은 모두 SATA 꺼짐 · ~12 s 인 5 번은 모두 켜짐.  펌웨어 항목 (BootNext) 으로 들어간 첫 시험은 이미 켜져 있어 무효였다.
- ★**실기 (12-18 · 같은 PC · 빠른 부팅 7.4 s) = GRUB 자신의 AHCI 드라이버로 켜짐.**  디스크 안 보임 → 보임 · 설치 폴더의 6.7 MB 파일을 94 ms 에 같은 내용으로 읽음 ·
  드라이버 시작 ~1.0 s · 우리 GRUB 이 바로 우분투 커널을 띄움 (두 판) · 그 뒤 리눅스도 그 디스크를 정상으로 잡음.  (시험 빌드로 한 판 성공.)
  - 패치 = `tools/grub/osa-ahci-beside-firmware.patch`.  원래 드라이버는 시작할 때 펌웨어 디스크를 모두 끈다 (NVMe 가 사라짐) →
    EFI 에서는 끄지 않고, 펌웨어에 물어 (OpenProtocolInformation · BY_DRIVER) 맡은 드라이버가 없는 컨트롤러만 맡는다.  명령 레지스터로는 못 가림 (OVMF 는 모두 켜 둔다).
  - 첫 실기 판 (드라이버만 얹음) 은 실패: 첫 IDENTIFY 가 오류 없이 «끝났다» 는데 데이터가 안 옴 (PIO setup FIS 없음).  포트를 다시 시작하고 PxSACT 를 안 건드린 둘째
    시도가 성공.  셋 (첫 명령이 버려짐 · 포트 다시 시작 · PxSACT) 중 무엇이 들었는지는 안 가렸다 → 패치는 셋 다 덮는다 (답이 진짜일 때까지 포트를 다시 시작하며 되묻기).
  - 정리한 패치도 실기 ✅ (12-18 · 위 «구현»).  모듈은 GRUB 에 내장했고 켜는 것은 `ahci_start` 명령이다.
  - 한계: AHCI 만 — 펌웨어가 다른 종류 (NVMe 등) 의 둘째 디스크를 안 켜는 PC 는 이 드라이버로 안 된다 (그런 PC 가 있는지는 모름).  확인한 실제 컨트롤러는 하나 (AMD 1022:43eb).

- 리눅스 ESP 크기 (위 결정의 까닭): 새로 만들면 수백 MB 이상이지만 **윈도우가 먼저 깔린 컴퓨터에서는 Ubuntu 가 윈도우의 작은 ESP 를 그대로 쓴다**
  (Launchpad 2064023 · 미해결) → 커널을 ESP 에 둘 수 없다.

**베어메탈 설치기** — 아래 §bm-install.

### §bm-install — 부팅 USB 의 Manager 에서 이 컴퓨터에 설치 (2026-12-18 사용자 결정 · 구현 · VM 확인 · 실기 통과 12-27)

**결정 (사용자):**
- **부팅 USB 가 곧 설치기다.**  USB 로 켠 Manager 에 «Install on This Computer» 가 있다 (컴퓨터에 설치된 Manager · 원격 Manager 에는 없음).
  11-24 의 «Manager 는 이 컴퓨터에 설치를 갖지 않는다» 는 이것으로 바뀌었다.
- 기존 파티션 (NTFS · ext4 · exFAT · btrfs) 의 폴더에 설치하는 것이 기본.  디스크 하나를 통째로 쓰는 것은 부차적 (사용자: 통째로 지우기뿐이면 다른 OS 가
  없는 컴퓨터에서만 쓸모가 있다).
- **클론 설치**: USB 에서 만들고 설정해 둔 머신 (OS 가 깔린 디스크까지) 을 그 컴퓨터의 설치 폴더로 복사해 그대로 쓴다.
- USB 의 머신에 물리 디스크를 다는 것은 **경고만 하고 허용** (강제로 막지 않음 — USB 로 켜서 그 PC 의 옛 하드디스크를 부팅해 보는 쓰임이 있다).

- **탈부착 매체도 같이 간다** (사용자: 머신만 복사하면 깔린 게임이 찾는 CD 가 없어 못 쓰게 된다).  지금 꽂혀 있지 않은 CD · 플로피 이미지도 대상이다.

**매체의 규칙 (12-18 · 구현):**
- 머신 목록 다음에 «Media» 단계.  정해진 폴더는 없다: USB 볼륨 전체와 디스크 풀에서 이미지 파일을 확장자로 찾아, 맨 위 폴더마다 한 줄 (이미지가 있는 자리의 경로 · 개수 · 크기) 로 보이고 모두 골라져 있다.
- ★**이미지가 놓인 폴더만 가져온다 (2026-12-18 사용자)** — 그 폴더의 다른 파일은 함께 (트랙 등), 이미지가 없는 이웃 폴더 (사진 …) 는 두고 간다.
- 새 설치의 디스크 풀 아래로 폴더 구조 그대로 간다: USB 의 `GAMES/x.iso` → `disks/GAMES/x.iso` (= `pool:/GAMES/x.iso`).
  머신에 꽂혀 있던 참조도 그렇게 고쳐 쓴다.  `.cue` · `.mds` · `.ccd` 는 딸린 파일과 함께.
- 이미 같은 크기 · 시각으로 있으면 건너뛰고, 이름만 같고 내용이 다르면 폴더째 다른 이름으로 간다.

**클론 설치의 규칙 (12-18 제안 · 이의 없음):**
- 머신 목록은 모두 골라진 채로 보이고, 필요한 크기와 남은 공간을 같이 보인다.  여러 머신이 같이 쓰는 디스크는 한 번만 복사 · 한 번만 센다.
- 스냅샷도 같이 간다 (Manager 의 Clone… 과 다름 — 그쪽은 디스크를 원본과 공유하므로 뺀다).  `.osaw` 를 디스크와 함께 복사해야 스냅샷 가드가 받아들인다.
- 물리 디스크를 쓰는 머신 = 흐리게 + 이유 · 못 고름.
- USB 밖의 CD · 플로피 이미지가 꽂힌 머신 = 머신은 복사하고 그 드라이브만 비우고 알린다.
- 복사 뒤 USB 와 컴퓨터의 머신은 따로 간다.  FAT32 볼륨은 4 GB 넘는 디스크를 못 받는다.
- 같은 기능을 이미 설치된 컴퓨터에서도 쓴다 («USB 에서 머신 가져오기») — 코어 하나를 두 곳이 부른다.

**설치가 거절되는 경우:**
- 못 고르는 파티션 (흐리게 + 이유): BitLocker · LUKS · 최대 절전 / 빠른 시작으로 열린 채인 NTFS · dirty 볼륨 · LVM · RAID.
- ESP 가 없는 컴퓨터 (레거시 BIOS 로 깐 디스크뿐): 기존 파티션 설치 거절 · 부팅 USB 를 계속 쓰라고 안내 (제안).

**짜임:** 코어는 리눅스 설치기와 같은 `osa-install` (`src/install/`) · 화면은 Manager.  `lsblk` · `efibootmgr` 는 initramfs 에 싣는다.
- `osi_import.c` (머신 · 매체 복사) · `osi_bare.c` (볼륨 목록 · 설치) · `src/ui/mgr_install.c` (Manager 가 `osa-install bm-*` 를 자식 프로세스로 돌리고 탭 줄을 읽음).
- «USB 에서 켰다» = `appliance-init` 의 `OSA_FROM_USB=1` (설치 볼륨이 USB 디스크에 있을 때).
- udev 가 없는 initramfs 에서 `lsblk` 는 파일 시스템 · UUID 를 비워 둔다 → `--properties-by blkid` 를 붙인 껍데기로 싣는다 (util-linux 2.40 이상).
- 펌웨어 항목은 맨 마지막에 · 맨 뒤에 더한다.  첫 설치가 실패하거나 취소되면 설치 폴더째 지운다.  이미 있는 설치에 다시 하면 새 버전으로 올리고
  머신을 더한다 (같은 이름은 «default 2»).
- 이미 있는 설치에 더한 파일은 그 폴더의 주인 것이 된다 (root 로 남으면 그 리눅스의 박스 러너가 머신 디스크에 못 쓴다) — 취소 · 실패로 일부만 남을 때도.
- 이 컴퓨터에 다른 OS Adapter 설치가 있으면 다른 볼륨에는 거절한다 (`osi_place_check` · 목록에서 «one is installed») — 그 설치에 더하는 것만 된다.

**확인 (2026-12-18 · QEMU + OVMF):** `tools/bm-install-qemu-test.sh` (~1 분 · Manager 를 키로 조작) — NTFS 에 설치 · USB 없이 켜서 복사된 FreeDOS 머신 부팅 ·
부팅 순서 보존 · 파일 대조 · ext4 에서 취소하면 흔적 없음.  따로 본 것: ext4 설치 (파일 주인 = 그 리눅스의 사용자) · 다시 설치.  복사 코어 = `tools/import-selftest.sh`.

**실기 (2026-12-27 · 옛 PC · Windows 의 NTFS · 막대의 USBTEST 를 같이 복사):** 펌웨어 항목은 맨 뒤 하나만 · 설치본으로 부팅 · 머신의 USB 기억도 같이 옴 · 제거 (`osa-install uninstall --dest`) 뒤 그 항목만 빠지고 NTFS 검사 (`Repair-Volume -Scan`) 오류 없음.

**남은 일:** Secure Boot · 스냅샷이 딸린 머신을 복사해 실제로 불러오기 · btrfs 볼륨 · «USB 에서 머신 가져오기» (설치된 컴퓨터) · 디스크 통째 설치.

### §machine-pkg — 머신을 파일 하나로 (2026-12-21 사용자 · 구현 · 실제 PC 전)

사용자: «머신이랑 자원 묶음을 .pkg 같은 패키지 파일로 export 해서 다른 머신에서 import 로 받아올 수 있게» · «매개가 USB 가 아니라
패키지 파일일 뿐이지 지금 USB 에서 컴퓨터에 머신 클론시켜 설치하는 거랑 똑같다» · 관리자에 줄을 늘리지 않고 단축키로 여는 숨은 기능.

- Manager 목록에서 **Ctrl+E = 내보내기 · Ctrl+I = 가져오기**.  화면 어디에도 안 적는다.  리눅스 · 윈도우의 원격 관리자와 베어메탈 Manager 모두.
- 내보내기: 머신 (막대가 있던 것만 골라져 있음) → 다른 CD · 플로피 이미지 (있을 때 · 기본은 안 고름) → 폴더 → 이름 → `이름.osapkg`.
  머신의 하드 디스크 · 스냅샷 · 드라이브에 든 이미지는 늘 같이 간다.  물리 디스크를 쓰는 머신과 켜져 있는 머신은 못 내보낸다.
- 가져오기: 파일 → 머신 · 이미지 (모두 골라져 있음) → 끝.  이름이 겹치면 `이름 2`, 있는 머신은 안 건드린다 (규칙 = §bm-install 의 `osi_import.c`).
- 엔진 = `install/osi_pkg.c` (`osa-install pkg-export · pkg-list · pkg-import · pkg-clean`) · 파일 꼴은 그 머리말.  압축은 안 한다; 비어 있는
  (0 뿐인) 자리는 빠진다.  블록마다 crc 가 있어 덜 받은 · 깨진 파일은 거절한다.
- 가져오는 중의 것은 설치 폴더의 `.osapkg-import` 에 풀리고 이름만 바꿔 자리로 간다 (공간이 두 번 안 든다).  전원이 끊겨 남은 것은 다음 Manager 가 지운다.
  윈도우 (NTFS): 푸는 파일에 sparse 표시를 먼저 한다 — 안 하면 패키지에 없는 빈 곳까지 다 채운다 (12-29 실제 PC: 빈 16 GB 이미지가 19 MB 대신 16 GB · 머신 복사 `osi_import.c` 도 같이).
- 남이 준 파일로 본다: 이름 검사 · 이 컴퓨터의 파일을 가리키는 설정은 비운다 · 머신 폴더의 `OSAENV` 는 넣지도 꺼내지도 않는다.
- 파일 목록 = `ui/mgr_files.c` (Setup 의 Picker 와 별개 — 관리자는 관리자 디자인 · 사용자).  베어메탈에서는 볼륨을 읽기 전용으로 붙여 보여 주고, 거기에
  내보낼 때만 쓰기로 바꿨다가 되돌린다; 최대 절전 상태인 윈도우 · 리눅스의 볼륨에는 안 쓴다 (`osi_bare_rw_begin`).
- 점검 = `tools/import-selftest.sh` 의 §machine-pkg (`WINE=1` = 윈도우 판).

### §mgr-term — 베어메탈 Manager 의 리눅스 터미널 (2026-12-25 사용자 · 구현 · 실제 PC 전)

사용자: «어떤 호스트 장치는 인식시키는 데 드라이버 수동 설치 같은 게 필요할지도 모른다 · 자동으로 하는 건 한계가 있다 · 고급자용» ·
기존 관리자 UI 를 재사용하지 않고 검은 바탕 + 닫기 버튼이 있는 상자.

- Manager 목록에서 **Ctrl+T**.  화면 어디에도 안 적는다 (§machine-pkg 처럼).  어플라이언스에서만 (`OSA_APPLIANCE=1`); 원격 관리자에서는 아무 일도 없다.
- 닫기 = ✕ · `exit` · Ctrl+D.  닫으면 앞에서 돌던 명령도 끝난다 (SIGHUP); `&` 로 뒤에 둔 것은 남는다.  열려 있는 동안 키 · 마우스는 모두 터미널 것이다 (Ctrl+Alt 핫키는 그대로).
- 제목 줄을 끌어 옮긴다 (화면 밖으로 걸칠 수 있고 제목 줄 일부는 늘 남는다 · 열 때마다 가운데에서 시작).
- 스크롤백 2000 줄 = 휠 · Shift+PgUp/PgDn.  복사 · 붙여넣기는 없다.
- 셸 = initramfs 의 busybox ash (root) · `$OSA_INSTALL` = 설치 폴더.  구현 = `ui/ui_term.c` (pty + xterm 부분집합) · `/dev/pts` 는 appliance-init 이 붙인다.
- 루트는 RAM (initramfs) 이라 설치 폴더 밖에 넣은 것과 손으로 올린 모듈은 다시 켜면 없다 — 남길 드라이버는 §host-drivers.

### §host-drivers — 사용자의 호스트 드라이버 (2026-12-25 사용자 · 구현 · 실제 PC 전)

사용자: 매번 설치를 다시 하지 않고 영속적으로 → 설치 폴더의 `drivers/` 에 파일을 한 번 두고, 부팅은 올리기만 한다.

- `<설치 폴더>/drivers/` 의 `*.ko` (아래 폴더까지) · `drivers/firmware/` = `/lib/firmware` 와 같은 꼴 (`/lib/firmware/updates` 로 이어짐).  폴더는 사용자가 만든다.
- 엔진 = `appliance/osa-drivers.sh` (어플라이언스의 `osa-drivers`).  터미널 (§mgr-term) 에서 `osa-drivers` = 지금 올리기.  서로 기대는 모듈은 순서를 알아서 맞춘다.
- Manager 부팅 = 화면과 나란히 (안 기다림) · 부팅 메뉴에서 머신으로 바로 = 다 올라갈 때까지 (5 초까지).  폴더가 없으면 아무 일도 없다.
- 못 올린 것은 Manager 목록에 한 번 알린다 (`/run/osa-drivers.log` = 전부).  압축된 `.ko` 는 안 받는다.
- 올리는 동안 옆에 `<이름>.ko.loading` 을 둔다: 컴퓨터가 멈췄으면 다음 부팅은 그 모듈을 건너뛴다 — `.ko` 를 바꾸거나 표시를 지우거나 손으로 `osa-drivers` 를 돌릴 때까지.
- `.ko` 는 우리 커널 (`appliance/kernel/VERSION` · 같은 설정) 로 빌드한 것; 업데이트로 커널 버전이 바뀌면 건너뛰고 알린다 (새로 빌드해야 한다).
- 안 되는 것: 설치 볼륨을 읽는 데 필요한 드라이버 (볼륨이 붙은 뒤에 올린다).
- 부팅 USB 에서 컴퓨터에 설치하면 (§bm-install) USB 의 `drivers/` 도 통째로 간다 (사용자).  있는 설치에 다시 하면 같은 이름은 USB 의 것으로 바뀌고 (같이 간 커널에 맞는 것) 나머지는 남는다.  설치 폴더 옮기기도 따라간다.

### GRUB 연동

★§own-grub (위 · 2026-12-18) 가 이 절의 거절 · 부팅 순서 규칙을 바꿨다.  

- **호스트에 GRUB 이 있다** (리눅스가 깔린 컴퓨터): `/etc/grub.d/` 에 스크립트 하나를 넣고 `update-grub` —
  그 스크립트는 **ESP 의 `EFI/OSAdapter/menu.cfg` 를 `source`** 할 뿐이다 (레거시 BIOS 면 설치 폴더의 `machines.cfg`).
  ★머신 목록은 GRUB 이 **부팅 때** 그 파일에서 읽는다 → OS Adapter 안에서 머신을 만들거나 지워도 호스트의
  GRUB 설정을 다시 만들 필요가 없다 (앱이 호스트 OS 의 `update-grub` 를 돌릴 수 없으니 이게 핵심이다).
- **GRUB 이 없다** (Windows 만 있는 컴퓨터): 설치기가 ESP 에 우리 GRUB 을 깔고 UEFI 부팅 항목을 맨 뒤에 만든다.
- ★★**§boot-name (2026-12-16 사용자 결정): 컴퓨터에 설치하면 — 리눅스 · 윈도우 · 나중의 베어메탈 설치기 모두 — 그 컴퓨터의
  펌웨어에 «OS Adapter» 라는 이름의 부팅 항목을 등록한다** (Ubuntu 등과 같게).  부팅 USB 는 쓸 컴퓨터가 정해져 있지 않으니 등록하지 않는다.
  지금 상태: 윈도우 설치기 = 등록함 (`bcdedit /copy {bootmgr} /d "OS Adapter"`) · 리눅스 설치기 = 등록함 (아래) · 베어메탈 설치기 = 아직 없음.
  - 리눅스 (`osi_linux_fw_entry` · `install` · `grub-linux`): 이 리눅스의 ESP `\EFI\OSAdapter` 에 우리 GRUB + 설치 폴더를 찾는 grub.cfg 를
    두고 `efibootmgr -C` 로 항목을 만들어 **BootOrder 맨 뒤**에 더한다 — 컴퓨터가 기본으로 띄우는 것은 그대로 · 호스트 GRUB 의 항목도 그대로.
    Secure Boot 면 shim + 서명된 GRUB.  실패해도 설치는 성공이다 (호스트 GRUB 으로 들어갈 수 있다) — 이유를 한 줄 적는다.
  - 안 만드는 경우: 레거시 BIOS · ESP 를 못 찾음 · 설치 폴더가 LVM · RAID · 암호화 볼륨 (그 리눅스의 GRUB 만 닿음) · 같은 폴더를 다른
    OS Adapter 설치 (윈도우) 가 씀 (grub.cfg 첫 줄로 가린다 — 건드리지 않는다).
  - 제거 (`grub-mark-remove` = 패키지 제거 · `grub-linux-remove`): 항목과 파일을 지운다.  PCR 1 (부팅 항목 · 순서) 로 봉인한 LUKS TPM 키는
    §luks-tpm 경고에 넣었다.
  - 확인 (2026-12-16 · Ubuntu 24.04 VM · OVMF · `VIA=firmware tools/deb-vm-test.sh`): 맨 뒤에 하나 · 재설치에도 하나 · 제거 뒤 순서가
    처음과 같음 · 그 항목으로 부팅 → Manager ✅.  **아직: Secure Boot 켠 채 (서명된 릴리스 페이로드 필요) · 실기 · Fedora/openSUSE.**
- `machines.cfg` 는 OS Adapter Manager 가 쓴다 (머신 추가 · 이름 변경 · 삭제 · 숨기기 — `set default` 는 없다, §grub-order).
  ★항목 이름 = **사용자가 정한 머신 이름 그대로** (`freedos`) — 앞에 «OS Adapter - » 를 붙이지 않는다: GRUB 의 다른 운영체제와 같은 꼴 (§grub-name · 2026-12-17 사용자).
  예전 꼴로 적힌 항목은 업데이트 설치 때 이름만 남긴다.  머신 이름으로 «OS Adapter Manager» 는 못 쓴다 (Manager 항목과 같은 이름).
- ★Manager 는 GRUB 자체 설정 (대기 시간 · 기본 항목 · 테마) 을 건드리지 않는다 (사용자 2026-11-22) — GRUB 은 호스트의 것이고
  우리는 항목을 더할 뿐이다.  우리가 GRUB 을 직접 깐 경우에도 같다 (그 GRUB 도 «보통 GRUB» 이라 사용자가 다른 OS 를 더할 수 있다).

- **§grub-mark (2026-11-27 ~ 12-18 · 없어짐)** — GRUB 의 주인이 아닌 OS 에서는 ① 을 거절하고, ESP 의 `GRUBMENU.TXT` 로 «이미 그 메뉴에 있다» 를 알리던 규칙.
  §own-grub 로 모든 설치가 우리 GRUB 을 쓰면서 필요가 없어졌다.  남은 것: `osi_linux_boot_owner` (이 컴퓨터가 기본으로 띄우는 GRUB 이 이 리눅스의 것인가) —
  리눅스 설치기의 «이 리눅스의 GRUB 메뉴에도 추가» 를 고를 수 있는지 가린다.

### 호스트 볼륨을 못 쓰는 경우 — 감지하고 안내한다

| 상황 | 증상 | 처리 |
|---|---|---|
| Windows **빠른 시작 · 최대 절전** 으로 볼륨이 «열린 채» 꺼짐 | `ntfs3` 가 쓰기 마운트 거부 (`hiberfil.sys` 상태 · dirty) | 읽기 전용으로 올리고 게스트를 시작하기 전에 묻는다 (§ro-run 아래) |
| **BitLocker** (Windows 11 기기 암호화 기본) · LUKS | GRUB · 리눅스가 볼륨을 못 읽음 | 설치기가 미리 감지 → 암호화 안 된 다른 볼륨을 고르게 하거나 ② (USB) 를 권함 · Windows 드라이브면 §win-boot-order |
| NTFS **압축 · EFS 암호화** 폴더 | GRUB 이 커널 파일을 못 읽음 | 설치기가 설치 폴더의 압축 · 암호화 속성을 끈다 |
| **Secure Boot** | 서명 안 된 GRUB · 커널 거부 | 프로젝트 키 서명 + MOK 등록 (§mok-win · DESIGN-SELF-UPDATE §Secure Boot) · shim 을 믿지 않는 PC 는 설치기가 거절하고 안내 |

**§ro-run (2026-12-25 사용자)** — 호스트 볼륨이 읽기 전용이면 (`OSA_HOST_RO`) POST 뒤 · 게스트 시작 전에 멈추고 고르게 한다 (`src/host/ro_volume.c`):
- **Restart PC** — VMM 이 `/run/osa-reboot` 를 남기고 끝나면 `appliance-init` 이 끄는 대신 다시 시작한다.
- **Run, No Saving** — 게스트 하드디스크 이미지의 쓰기를 RAM (`/run/osa-ro` tmpfs) 의 덧쓰기 파일로 받는다 (§lib-cow 와 같은 길 · 볼륨에는 안 쓴다).
  게스트 재부팅 · Manager 왕복에도 남고 PC 를 끄면 사라진다.  크기 = 게스트 RAM 을 뺀 여유의 절반 (적어도 여유의 1/4) — 차면 게스트가 쓰기 오류를 본다.
  스냅샷 · 설정 · CMOS 는 여전히 저장되지 않는다.  켠 뒤 한 번만 묻고, 다음 머신 시작부터는 토스트로만 알린다.
- **Back** (Manager 에서 시작) · **Power Off** (GRUB 에서 바로 시작).

안내 문구는 «완전히 종료» 라고 하지 않는다 — 빠른 시작이 켜져 있으면 평소의 «시스템 종료» 가 곧 최대 절전이라 사용자는 이미 완전히 껐다고 안다.
할 일을 그대로 적는다 (2026-12-26 사용자): 최대 절전 = 관리자 터미널에서 `powercfg /h off` 뒤 평소처럼 종료 (최대 절전 기능도 함께 꺼진다) ·
dirty 만 남음 = `chkdsk C: /f` → Y → 윈도우로 다시 시작 → 종료.  제어판 길찾기는 안 적는다 (Windows 11 은 찾기 힘들다).
둘은 차례로 올 수 있다: 새 PC 의 Windows 11 에서 처음엔 최대 절전만 보였고, 그것을 푼 뒤 dirty 비트가 남아 있어 chkdsk 로 풀렸다
(그때 `powercfg /h off` 와 제어판을 둘 다 써서 어느 쪽이 빠른 시작을 껐는지는 모른다).

Windows 볼륨에 `hiberfil.sys` 가 있어도 마지막 종료가 깨끗했으면 `ntfs3` 쓰기 마운트가 된다 (2026-11-13 개발 기계 실측).

## ② 부팅 USB (설치기의 «이동식 드라이브에 설치»)

★(2026-11-24 사용자) **USB 는 늘 지우고 새로 나눈다** — 경고는 반드시.
까닭: UEFI 펌웨어는 FAT 볼륨에서만 부팅 파일을 읽는다 — 요즘 흔한 큰 USB (64 GB+ · 윈도우가 exFAT 로 포맷) · NTFS 한 칸 USB 는
GRUB 을 둘 FAT 칸이 없어 어차피 나누기로 간다.  살릴 수 있는 것은 FAT32 한 칸 (4 GB 이미지 제한) · ESP 가 이미 있는 USB 뿐이라,
길을 둘로 두는 것보다 나누기 하나가 쉽고 직관적이다 (Ventoy 도 첫 설치는 늘 지운다).

배치 — 설치기는 이미지를 굽지 않고 USB 크기대로 직접 나눈다 (1 단계 «② USB 나누기») — USB 에 GPT 두 칸:

```
ESP (standalone GRUB = 설치 폴더의 loader.cfg) · «OS Adapter» (exFAT — 최상위가 곧 설치 폴더: boot/ · machines/<이름>/)
```

- 컴퓨터의 부팅 설정 (NVRAM 부팅 순서 · 내장 디스크의 ESP) 은 건드리지 않는다.  사용자가 펌웨어 부팅 메뉴로 USB 를 고른다.
  그래서 메뉴에는 USB 의 제품명으로 나온다 (`UEFI: General UDisk 5.00, Partition 1`) — «OS Adapter» 라는 이름의 부팅 항목은
  **PC 에 설치할 때만** 등록한다 (2026-12-16 사용자).
- ★§one-entry (2026-12-16 사용자): 큰 칸에 GPT 속성 bit 1 (NoBlockIOProtocol = 펌웨어는 이 칸을 무시) — ASUS PRIME A620AM-K 의
  F8 메뉴가 한 USB 를 «Partition 1» · «Partition 2» 두 줄로 보였다.  GRUB 은 디스크 통째를 읽어 표를 스스로 풀므로 그대로 부팅.
  윈도우 쪽은 diskpart `gpt attributes` (실패해도 넘어감).
  확인 (12-16 실기): 그 메뉴에서 «Partition 2» 가 사라지고 «Partition 1» → GRUB → FreeDOS 머신까지 부팅.  윈도우에서 만든 USB 는 아직.
- ★GRUB 은 **리눅스 설치 때 깔리는 보통 GRUB 그대로** — 테마 · 배경 그림 없음 (2026-11-19 사용자: 세련된 모양은 Manager 몫).
  ESP 의 이동식 매체 기본 자리 `\EFI\BOOT\BOOTX64.EFI` · 설정은 데이터 칸의 `loader.cfg` 를 읽는 몇 줄.
- USB 안의 배치는 ① 의 «설치 폴더 + 머신 폴더» 그대로다: exFAT 볼륨의 최상위가 설치 폴더 (`osa.dir` = 빈 값).
  META 파티션은 없다 — GRUB 이 exFAT 에서 `boot/bzImage` 를 바로 읽는다.  ★그래서 VMM · 하니스 입장에서는 ① 과 ② 가
  같다 — 다른 것은 «설치 폴더가 어느 볼륨에 있나» 뿐 (appliance-init 의 길도 하나).
- 하니스 축 (`make new-qemu` · `tools/qrun.sh`) 의 이미지도 같은 모양이고 볼륨만 **ext4** — `tools/vol-file.sh` 가 루트 없이
  (debugfs) 그 안의 파일을 넣고 뺀다: OSAENV · TRAP · JITBUDGET · `qrun --meta-put` · `qrun meta-get` · KEEP=1 때 커널 ·
  initramfs 갈아 끼우기.
- ★§usb-same (2026-12-16 사용자): **`make usb` = 설치기의 ② 그대로** — `make install-payload` → `osa-install usb` (메뉴 보임 · 5 초 ·
  Manager 만 · USB 전체 사용).  시험용 머신은 `USB_MACHINES="a.ini b.ini"` 로 줄 때만 (Manager 가 만든 머신처럼 메뉴에 나온다 ·
  `set default` 없음).  `make usb-image` = 같은 것을 파일로 (`build/usb/os-adapter.usb.img` · QEMU 의 USB 에 씀 · 루트 없이).
  그 전에는 하니스 이미지 (메뉴 숨김 · 1 초 · 시험 머신 고정 · 2.3 GB) 를 구워 실제 USB 와 달랐다.
- 호스트 파일시스템을 못 쓰는 ① 의 경우 (BitLocker 등) 의 대체 경로도 이것이다 — 내장 디스크에 파티션을 미리 만들 필요가 없다.

## 머신 = 설정 · 디스크 = 공유 풀 (2026-11-19)

두 머신이 한 이미지를 동시에 열어 덮어쓰는 것은 아래 §잠금 · §스냅샷 가드로 막는다.  «패스스루 | 이미지 파일 통째»
([DESIGN-GUEST-DISK.md](DESIGN-GUEST-DISK.md) · 2026-11-13 동결) 는 그대로다 — 여기서 정하는 것은 이미지 파일이 «어디 살고 누가 소유하나» 뿐.

### 왜

- **실기가 그렇다.**  하드 · 게임 CD 는 PC 에서 PC 로 옮겨 다는 물건이다.  머신은 디스크를 «소유» 하지 않고 «꽂는다».
- **실제 수요가 있다.**  ① 클론 — 기존 머신에서 몇 가지만 바꾼 판 (GRUB 의 «같은 Ubuntu + Advanced 옵션» 과 같은 이치).
  디스크는 전부 또는 대부분 같다.  ② 시나리오를 옮겨 다니는 디스크 — doskit · winkit 같은 게임 디스크를 Win95 에도
  Win98 에도 단다.  실험 ini 는 이미 그렇게 쓴다 (`disk =` · `experiments/lib/`).
- **클론이 깔끔해진다.**  디스크를 머신이 소유하면 «클론 = Setup 만 복제? 디스크까지 복사?» 가 애매하다.  공유 풀이면
  머신 클론 = 설정 복사 + 디스크 공유, 디스크 복제는 따로 하는 일로 정리된다.

### 배치

```
<설치 폴더>/
  disks/                            공유 디스크 풀 — 하드 디스크 이미지의 기본 자리 (새 이미지는 여기 생긴다)
    WIN95-C.IMG · GAMES.IMG …       이름은 만들 때 사용자가 붙인다
  machines/<머신 이름>/              설정만: SETUP.INI · TOPOLOGY.INI · BOOT.INI · MACHINE.INI · CMOS*.BIN · 스냅샷 · 캡처
```

- 머신 폴더 = **Setup 에서 정하는 것 + 그 머신의 상태** (CMOS · 스냅샷 · 캡처).  하드 디스크는 «참조» 만 한다.
  머신 폴더 안에 `disks/` 는 없다.  C: 를 포함해 모든 하드 디스크 이미지가 풀에 생긴다.
- `MACHINE.INI` = `[machine] id` (UUID v4 — 머신 정체 · 이름을 바꿔도 따라감 · 클론은 새 id · 잠금 · 가드가 쓴다) +
  `[manager] boot_menu`.  Manager 가 만들 때 쓰고, 없는 머신 폴더는 VMM 이 부팅 때 만든다 (읽기 전용 볼륨이면 안 씀).
- VMM: `meta_pool_dir()` = `$OSA_POOL`, 없으면 `…/machines/<이름>` 의 `<설치 폴더>/disks` · 그 밖엔 풀 없음.
  `disk_image_host_path()` 가 `image =` (풀 이름 · `mbr:`/`gpt:` 참조 · 절대 경로) 를 푼다.
- 실행기는 `OSA_POOL` = 풀 디렉터리를 넘긴다 (appliance-init · Manager re-exec = `<설치 폴더>/disks`).  dev-box 하니스
  (ini 한 판 = 머신 하나 · `[disk.<이름>]` 실행 사본) 는 그 판의 실행 폴더 `disks/` 를 `OSA_POOL` 로 넘긴다 — VMM 입장에선 같은 길
  하나.  `make-install-dir.sh` 는 머신 폴더의 이미지를 설치 폴더 `disks/<머신>-<파일>` 로 옮기고 `image =` 를 고친다 (qrun ·
  new-qemu · usb · 하니스 Manager).
- (2026-12-30 사용자 · §media-place) **디스크 풀은 하드 디스크 이미지의 자리다** — CD · 플로피 이미지를 고르는 목록 (Setup Picker · Manager 새 머신) 은
  마지막으로 고른 이미지의 폴더에서 열리고 (둘이 한 기억 · 드라이브에 든 이미지가 다른 폴더의 것이어도), 고른 적이 없으면 설치 폴더에서 열린다.
  기억 = `manager/last-media.txt` (볼륨 참조 + 폴더 · `src/ui/media_place.c`).  하드 디스크 Picker 는 전처럼 Disk Pool 에서 열린다.
- Picker: 맨 위 **Disk Pool** 볼륨 (`pool:/…` 참조 · fs_meta 백엔드가 `META_POOL_PREFIX` 덮어쓰기로 풀 폴더를 읽는다).
  HDD Source Picker 는 풀에서 열리고 (사용자 11-19), 다른 볼륨 파일은 그 아래 볼륨 목록에서 그 볼륨 참조로 · 머신 폴더
  (`meta:`) 는 거절.

### 참조 꼴 — `TOPOLOGY.INI` `image =`

| 꼴 | 뜻 |
|---|---|
| `image = WIN95-C.IMG` | 풀 (`$OSA_POOL`) 기준 경로 — 설치 폴더 기준이라 USB 를 옮기거나 폴더째 복사해도 맞다 |
| `image = mbr:…/1:/경로` | 다른 호스트 볼륨의 파일 — 미디어와 같은 볼륨 참조 꼴 (패스스루된 디스크 위의 파일은 거절 · 미디어와 같은 규칙) |

### 이름 · 만들기

- 새 이미지 (Setup ▶ Storage ▶ Source ▶ New Disk Image… · Manager 새 머신 마법사의 «Disk Image Name» 페이지) 는 **이름을
  받는다**.  기본 제안 = `<머신 이름>-<드라이브 문자>.IMG` (`WIN95-C.IMG` · 슬롯의 IDE 순서로 C, D …) · 겹치면 `-2` 제안 ·
  직접 친 이름이 겹치면 거절.
- 자리 = 풀 · 또는 **저장용 Picker** (§save-picker — `ui_picker_open_save`: Picker 그대로이되 OK (또는 파일 목록의 Enter) 가
  «지금 보이는 폴더» 를 돌려준다 · 결과 경로가 `/` 로 끝남 · Eject 없음 · 파일 목록은 이미 있는 이름을 보여 주는 용도).
  New Disk Image… = 폴더 (Disk Pool 에서 열림 · 다른 볼륨 · 하위 폴더) → 크기 (그 볼륨의 남은 공간) → 이름 → 만들기.
  `image =` = 풀이면 풀 기준 경로 (하위 폴더 포함), 다른 볼륨이면 그 볼륨 참조 + 이름.  머신 폴더 · 읽기 전용 볼륨은 거절.
- §src-label: Source 칸 = 풀 이미지는 이름 · 다른 볼륨은 «<볼륨 라벨 (없으면 USB / Disk)>:<이름>» · 17 칸을 넘으면
  가운데를 `~` 로 줄인다 (`SCRATCH:~er-C.IMG` — 앞의 볼륨 · 끝의 이름 둘 다 보이게).  보기 모드는 전체 문자열.

### 잠금

- §pool-lock: 하드 이미지를 붙일 때 `flock` (쓰기 가능 = EX · 읽기 전용 = SH · `LOCK_NB` · 우리 프로세스 수명 · O_CLOEXEC 라
  리셋 re-exec 가 놓고 다시 잡는다).  잡혀 있으면 그 슬롯은 **붙이지 않는다** + POST 경고 · 토스트 («GAMES.IMG 를 다른 머신이
  쓰고 있다» — `.osaw` 의 open_by 이름).  Picker 의 복사 · 이름 변경 · 삭제도 다른 머신이 잡은 파일은 거절.
  어플라이언스는 한 번에 머신 하나라 실제로는 dev-box 두 판 · 박스 러너와 마운터 사고 막이.
  여러 머신을 동시에 켤 때의 규칙 (설계만) = [DESIGN-MULTI-MACHINE.md](../host/DESIGN-MULTI-MACHINE.md).

### 이미지 만들기 — 빈 곳을 모르는 볼륨에서는 미리 채운다 (§image-fill · 2026-12-17 사용자)

- exFAT · NTFS (ntfs3) · FAT 의 새 파일은 «어디까지 썼나» 만 적는다.  그 너머에 처음 쓰면 커널이 그 앞을 전부 0 으로
  채운다 — 우리 커널 실측: 8 GB 이미지의 끝에 4 KB → 8 GB 씀 (ext4 는 0).  게스트가 큰 디스크의 뒤쪽에 쓰는 순간 멈춘다.
- 그래서 만들 때 (New Machine · Setup 의 New Disk Image) 0 으로 다 채운다: 진행률 · 남은 시간 · 취소.  채운 뒤 끝에
  4 KB → 4 KB.  빈 곳을 아는 볼륨 (ext4 · btrfs · xfs · 윈도우 위 박스의 sparse 파일) 은 바로 만든다.
  ★윈도우에서는 크기를 먼저 잡지 않고 쓰면서 키운다 — 윈도우가 닫을 때 나머지를 다 채워 취소가 안 듣던 것 (12-19 · DESIGN-WINDOWS-PORT).
- 다 쓰일 때까지 이름은 `disks/.<이름>.making`, 끝나면 제 이름.  전원이 끊겨 남은 것은 어플라이언스의 Manager 가 시작할 때 지운다.
  머신 폴더는 이미지가 끝난 뒤에 만든다.
- 이 앞에 만든 이미지는 그대로다 (뒤쪽 첫 쓰기에서 채워진다).

### 스냅샷 가드 — 다른 쪽이 쓴 디스크면 복원 거절 (기본)

다른 머신 (또는 앱 밖의 OS) 이 스냅샷 뒤에 그 디스크에 썼으면, 스냅샷의 게스트 메모리 (FAT · 캐시) 와 디스크가 어긋나
파일시스템이 깨진다 — 호스트 쪽 «Windows 최대 절전 + 듀얼 부팅» 사고와 같은 모양.

- `guest/disk/disk_pool.c`.  사이드카 `<이미지>.osaw` (텍스트): `disk_id` (처음 만들 때 무작위 · 복사본은 새로) ·
  `gen` · 닫을 때 `size` · `mtime` · `open_by` (지금 연 머신 — 깨끗이 닫으면 빈 값) · `w = <from> <to> <누가> <언제> <이름>`
  (같은 쓴이의 연속 세대는 한 줄로 합침 · 16 줄).  쓰기 가능한 하드 이미지만 (읽기 전용 라이브러리 디스크는 없음).
- 세대가 오르는 때: 그 판의 첫 쓰기 (`host_blockdev_on_first_write` — 쓰기가 디스크에 닿기 «전»에 기록) ·
  열 때 `open_by` 가 비어 있는데 size/mtime 이 다르면 `external`.  `open_by` 가 남아 있으면 (강제 종료) 그 판의
  쓰기는 첫 쓰기 때 이미 세었으니 external 로 치지 않는다.
- 깨끗한 닫기 = 리셋 re-exec · 전원 끔 · 정상 exit (atexit) — 디스크 큐를 비운 뒤 size/mtime 을 적는다.
- 스냅샷 헤더 (reserved 에서 68 B · 레이아웃 그대로) = 하드 슬롯마다 `(disk_id, gen)` + 표식.  복원 때 저장 뒤
  세대에 이 머신 아닌 쓴이 (다른 머신 · external) 가 있거나, disk_id 가 다르거나 (바꿔 끼운 · 복사한 디스크),
  기록이 거기까지 안 남았으면 거절 (`EFI_SECURITY_VIOLATION`).  이 머신 자신의 세대는 보지 않는다.  옛 스냅샷 (표식 없음) ·
  이번 판에 기록이 새로 생긴 이미지 (하니스의 새 실행 사본 · 복사본) 는 판단할 근거가 없어 막지 않는다.
- UI: Snapshot Manager 의 Load = 누가 언제 썼는지 설명 모달 → «Restore Anyway?» 확인 → 강제 로드.  Quick
  Load (핫키) 는 거절만 (토스트) — 강제는 Snapshot Manager 에서.  콘솔 `load` 도 거절.
- 이미지 이름 변경은 `.osaw` 도 같이 · 삭제도 같이 지운다 · 복사는 따라가지 않는다 (새 기록).
  하니스 `run-guest-images.sh` 가 실행 사본을 새로 만들 때 `.osaw` 를 지운다.

### 클론 (Manager 머신 메뉴 ▶ Clone…)

- 이름 (기본 «<이름> 2» · 겹치면 3 …) → `mgr_clone`: 머신 폴더를 통째 복사하되 `SNAPSHOT/` · `SCREENSHOT/` · `MACHINE.INI` ·
  `disks/` · `HLOG*.TXT` · 점 파일은 뺀다.  `MACHINE.INI` = 새 id (boot_menu 는 원본 그대로).  **스냅샷은 복사하지 않는다**
  (원본의 디스크 시점에 묶여 있다).  `SETUP*.INI` 의 `snapshot_dir` · `capture_dir` 줄은 뺀다 — 두 머신이 한 스냅샷 폴더를
  쓰면 슬롯이 서로 덮인다.  machines.cfg 다시 씀.
- 디스크는 **전부 공유** (2026-11-19 사용자) — 슬롯 참조를 그대로 복사한다.  묻지 않는다.  따로 쓰고 싶으면 사용자가
  디스크를 복제하거나 새로 만들어 슬롯에 꽂는다.

### 디스크 복제 · 파일 도구 (§file-tools)

- **Setup 의 모든 Picker** (하드 이미지 · CD · 플로피 · ROM · POST BMP) 에서 **어느 볼륨이든** F5 복사 · F6 이름 변경 ·
  F8 / Del 삭제 (버튼 없음 — 상자 아래 테두리 `F1 Help` = 키 목록 모달).  Setup 의 HDD Source Picker · Manager 둘 다 같은
  Picker 라 한 곳에서 된다.  «우리 폴더 안인가» 로 막지 않는다 (사용자: 호스트 볼륨은 이미 쓴다 — 꽂은 이미지는 게스트가
  고치고 스냅샷 · 설치 폴더도 거기 산다 · 패스스루 디스크는 고를 수도 없다).  지키는 것은:
  - 쓰이는 파일: 돌고 있는 머신의 하드 · 꽂힌 플로피 / CD 는 이름 변경 · 삭제 거절, 하드 · 플로피는 복사도 거절
    (게스트가 쓰는 중 — 일관되지 않은 복사본).  Setup 안에서 자기 머신의 C: 를 복제하려면 Manager 에서 한다.  작업본의
    슬롯 · 드라이브 · ROM / BMP 설정이 가리키는 파일은 삭제 거절.
  - 이름 변경은 참조를 따라간다: 작업본 · 라이브 · 저장된 `TOPOLOGY.INI` (하드 · 미디어 `image` / `last`) 와
    `SETUP.INI` (ROM · POST BMP).  풀 이미지면 설치 폴더의 모든 머신 `TOPOLOGY.INI` · `TOPOLOGY.DEFAULTS.INI` (§pool-rename).
    확장자를 안 치면 원래 확장자.
  - 읽기 전용 볼륨 (빠른 시작 · dirty) 은 시도 전에 이유를 보인다.
  - 복사본은 원본 옆 (기본 `<원래 이름>-COPY.IMG`) · `.osaw` 는 새로 시작.  **이동은 두지 않는다** (다른 볼륨은 복사 + 지우기).

### 지우기

- 참조 = 머신의 `TOPOLOGY.INI` · `TOPOLOGY.DEFAULTS.INI` (F9 가 돌아가는 곳) 의 `[hdd.N] image =` 풀 이름 (§pool-refs ·
  `manager_create.c` `mgr_pool_users` · `mgr_machine_pool_disks`).  볼륨 참조 (`mbr:` · `gpt:`) 는 풀 이미지가 아니다.
- 디스크 지우기 (Picker F8/Del · §del-disk): 풀 이미지를 설치 폴더의 다른 머신이 하드로 쓰면 거절 + 머신 이름.  이 머신 자신은
  작업본 (pending) 이 판단한다.  하니스 판 (풀 옆에 machines/ 없음) 은 볼 머신이 없다.
- Manager ▶ Remove… = 머신 폴더만 지우고 풀의 디스크는 남는다: 그 머신의 풀 디스크 목록 (크기 · «only this machine» /
  «stays: also "…"») + «Remove the machine, keep its disks» · «Remove the machine and delete N disks» (다른 머신이 안 쓰는
  것만 · 잠긴 것은 남기고 알림).  디스크를 지우면 `.osaw` 도.

## 단계

넷 다 구현됨 — 코드 주석이 «단계 N» 으로 가리키는 구조 설명이다.

1. **머신 폴더** (2026-11-13) — VMM 이 쓰는 모든 것(설정 · CMOS · 스냅샷 · 캡처)이 한 폴더 안에서 `META_MOUNT`
   로 닿게 한다 (디스크는 풀 `OSA_POOL`).
   - `tools/make-machine-dir.sh --config INI [--keep] DIR` 가 만든다 (Makefile `machine-dir` · `print-machine-dir`).
     `--keep` = 디스크 · CMOS · 스냅샷 유지, ini 가 바뀌었을 때만 ini 몫 파일(`*.INI` · 자산 · `SNAPINIT.BIN`)을 다시 씀.
   - VMM: 부트 디스크(`OS_ADAPTER_DISK`) 없이도 저장소를 붙이고 머신 폴더를 META 볼륨으로
     올린다 · SETUP.INI `[storage] snapshot_dir` / `capture_dir` (절대 경로) 가 `/SNAPSHOT` · `/SCREENSHOT` 를 그리로 돌린다.
2. **설치 폴더 부팅** (2026-11-13) — `appliance-init` 이 `osa.vol` · `osa.dir` · `osa.machine` 으로 호스트 볼륨을 마운트.
   - **설치 폴더** = `tools/make-install-dir.sh DIR --machine NAME=INI …` — `boot/bzImage · initramfs.gz` ·
     `boot/MESA · MIDI · OSAGPU.SQF` (`tools/stage-*.sh --dir`) · `boot/grub/machines.cfg` (머신마다 menuentry) ·
     `boot/grub/loader.cfg` (밖의 GRUB 이 넣을 몇 줄: `search --fs-uuid` → `osa_root · osa_vol · osa_dir` export →
     `source machines.cfg`) · `machines/<이름>/` (머신 폴더).
   - **커널 명령줄**: `osa.vol=<FS UUID> "osa.dir=<경로>" "osa.machine=<이름>"` (+ 공통 인자).
     GRUB 이 공백 든 인자를 따옴표로 감싸므로 init 은 `"k=v"` · `k="v"` · `k=v` 셋을 다 읽는다.
   - **appliance-init**: busybox 에 blkid 가 없어 슈퍼블록에서 형식 · UUID 를 직접 읽는다 (ntfs · ext4 · exfat · vfat · btrfs —
     blkid 와 같은 꼴).  볼륨을 찾으면 **읽기 전용으로 먼저 마운트** → NTFS 의 `hiberfil.sys` 머리가
     `HIBR`/`RSTR` (Windows 최대 절전 · 빠른 시작) 이면 읽기 전용 유지 · 아니면 `remount,rw` — 실패하면 (ntfs3 의
     «Volume is dirty») 읽기 전용 유지.  읽기 전용이면 `OSA_HOST_RO=<사유>` → VMM 이 게스트 시작 전에 묻는다 (§ro-run).
     머신 폴더를 `/meta` 에 bind (META_MOUNT 계약 그대로 · OSAENV · TRAP 도 거기) · `OSA_POOL=<설치 폴더>/disks` ·
     `OSA_ASSETS=<설치 폴더>/boot` (VMM 의 MIDI·ROM 찾기 `meta_asset_root()`).  볼륨이 든 디스크 = `OS_ADAPTER_DISK`
     + `OSA_INSTALL_VOLUME` → VMM 이 그 디스크를 호스트 디스크로 숨긴다.  끄기 전에 sync + umount (볼륨을 깨끗하게).
   - **시험 디스크** = `tools/make-install-disk.sh --install DIR --out IMG --fs ntfs|ext4|exfat` — ESP (loader.cfg 를 품은
     standalone GRUB = «호스트 GRUB» 대역) + 호스트 볼륨 하나.  루트 없이: NTFS · exFAT 는 `tools/vm-fill-volume.sh`
     (우리 커널을 QEMU 로 몇 초 띄워 ntfs3 / exfat 로 복사 — 이 기계는 루프 마운트 · 비특권 FUSE · 사용자 네임스페이스가
     다 막혀 있다), ext4 는 `mkfs.ext4 -d`.  `make new-install CONFIG=<ini> [INSTALL_FS=ntfs] [NO_ASSETS=1] [KARGS=…]`.
3. **GRUB 연동 · 설치기** — 위 §설치 프로그램 · §GRUB 연동 · §② 부팅 USB.
4. **OS Adapter Manager** — 머신 없이 뜨는 화면: 머신 만들기 · 지우기 · 이름 · 디스크 이미지 만들기/고르기 · `machines.cfg` 갱신.
   - (2026-11-18 사용자) 첫 설치 = GRUB 에 **Manager 하나만**.  Manager 가 머신을 추가하면 그 머신도 GRUB 항목으로
     올라온다 (머신마다 숨김 옵션 가능).  ★그래서 `osa.machine` 빈 값 = Manager.
     설치 때 묻던 게스트 디스크 · FreeDOS 질문은 Manager 의 «새 머신» 으로 옮겨 간다.
   - (2026-11-18 사용자) 모양: Manager 는 모든 머신 위에 있으니 BIOS 스타일이 아니다 — 바닥 = SYSLINUX vesamenu
     (클론질라 부트 메뉴: 배경 그림 · 그림자 글자 · 비치는 테두리 상자 · 반투명 선택 막대).  그리기 재료 =
     `src/ui/ui_gfx.{h,c}` (임의 해상도 · 알파 · 정수 배율 글자 · PNG) · 시험 = `make build/ui-gfx-demo`.
   - 첫 화면: `OSA_MANAGER=1` 판 = `vmm_main.c` `manager_main` — KVM VM · 게스트 RAM · 장치 · POST 없이
     화면 · 입력 · present 만.  화면이 잡힌 뒤 `render_ctx_grow_ui` 로 UI 버퍼를 **출력 해상도 그대로** (글자는 정수
     배율 ≈ 세로 500 줄당 1) · `UI_MODE_MANAGER` · `src/ui/ui_manager.c` (머신 목록 = `machines/*/` 폴더 이름 ·
     `[system] ram_mb` · New Machine… · Power Off).  Enter = 그 머신 폴더를 `META_MOUNT` 로 re-exec (재부팅과 같은 길).
     배경 = `boot/ASSETS/MANAGER.PNG` (없으면 임시 그림).  `appliance-init`: `osa.machine` 빈 값 = Manager
     (`manager/` 를 /meta 로 bind · `OSA_INSTALL` · `OSA_INSTALL_LABEL`).
   - §grub-order (2026-11-19 사용자): `machines.cfg` = 숨기지 않은 머신을 Manager 목록 순서 (이름 · 대소문자 무시) 로,
     **«OS Adapter Manager» 는 맨 아래**.  `set default` 없음 → 우리 GRUB (부팅 USB) 은 첫 항목 = 첫 머신 (머신이 없으면 Manager)
     으로 부팅.  시험 이미지 (qrun · new-qemu · new-install) 만 `make-install-dir --default <머신>` / `--default-manager`
     ([install] boot = manager) 으로 `set default` (★설치기는 안 씀: 호스트 GRUB 에 source 되면 호스트의 기본 항목을 뺏는다).
   - §mach-order (2026-12-21 사용자): Manager 목록에서 **Shift+↑ / Shift+↓** = 고른 머신이 위 / 아래 머신과 자리를 바꾼다 — GRUB 메뉴도
     같은 순서.  순서 = `manager/MACHINES.LST` (한 줄에 머신 이름 하나 · 규칙 `src/config/machine_order.h` · Manager 와 설치기 공용).
     파일이 없으면 이름순, 파일에 없는 머신은 맨 뒤에 이름순.  새로 만든 머신 · 클론은 맨 끝, 이름 변경은 자리 유지.
     부팅 USB 처럼 첫 항목으로 부팅하는 곳에선 맨 위 머신이 기본 부팅 대상이 된다.
   - 돌아오기 (2026-11-18 사용자): **Manager 에서 시작한 머신만** 전원을 끄면 Manager 로 돌아온다 (`host_power_off` →
     re-exec · `OSA_FROM_MANAGER` + `OSA_MANAGER_META`).  GRUB 에서 바로 고른 머신은 그대로 꺼진다 (실기 = 전원 끔).
   - 죽었을 때 (§vmm-died · 2026-12-29 사용자): 컴퓨터를 끄는 것은 스스로 끝난 프로그램 (종료 코드 0) 뿐이다.  게스트가 더 못 가면
     (KVM 포기 등 · `vmm_main.c machine_died`) 또는 프로그램이 충돌하면 (`appliance-init` 의 반복) Manager 가 까닭을 말하며 뜬다 —
     GRUB 에서 바로 고른 머신도.  기록 = 머신 폴더의 `HOSTLOG.TXT` · `CRASH.TXT`.  Manager 가 잇달아 세 번 죽으면 그때 끈다.
   - New Machine 마법사: 이름 → 머신 클래스 (`tools/devspec.py` CLASSES) → 메모리 → 비디오 → 사운드
     (`tools/devspec.py` 카탈로그) → C: (새 이미지 → 크기 → FreeDOS | 물리 디스크 패스스루 | 없음) → 요약 · 만들기.
     `src/ui/manager_create.c` 가 머신 폴더 (SETUP.INI · TOPOLOGY.INI) 와 풀의 하드 이미지를 만들고 `machines.cfg` 를 다시 쓴다
     (Manager 항목의 커널 줄 + `osa.machine`).  ★게스트 드라이버 CD (사용자 12-08): 설치 번들 · 앱 바이너리에 넣지 않는다 — Bochs VBE ·
     Glide/GL PT · virtio-win 같은 드라이버 ISO 는 설치 안내 페이지 · GitHub 에 «지원 도구» 로 사용법과 함께 따로 배포하고, 붙이는 방법
     (Picker 등) 은 사용자 몫.  번들에 드는 게스트 쪽 것은 FreeDOS 정도.  ★FreeDOS (사용자 결정): 설치기가 이미 돈 FreeDOS 1.4 디스크
     (`boot/FREEDOS/FDOS14.OSAD` — `tools/stage-freedos.sh`, 15 MB) 의 파일을 **고른 크기 전체를 쓰는 새 C:** 로 옮겨 담고
     (2026-12-17 사용자 — 전에는 C: 가 늘 512 MB 였다 · 2 GB 까지 FAT16 · 그 위 FAT32 · `src/ui/freedos_disk.c`), FDAUTO.BAT 의
     `set BLASTER=` 줄을 그 머신의 사운드 카드로 고쳐 쓴다.  설치 결과에서
     하드웨어에 묶인 줄은 그 하나뿐이다 (FDCONFIG 는 범용 · 마우스 · CD 드라이버는 부팅마다 찾는다).
   - §new-defaults (2026-11-19 사용자) — New Machine 기본값 = 머신 클래스에서: 사용자가 시대별 하드웨어를 몰라도 기본값만으로
     맞는 머신이 되게.  `tools/devspec.py` **CLASSES** (클래스 = 보드 · CPU · 기본 메모리 · 디스크 · 비디오 카드) — 클래스를
     고르면 그 뒤 페이지의 기본값이 다시 채워지고, 기본값 옆에 «suggested - a top PII 300 PC» 표시.  Pentium II = 64 MB
     (PII 300 + i440FX = 1997-98 상급 데스크톱 · 128 MB 는 1999 PII 400+ 때 — 판매 자료가 아니라 지식 기준) · 2 GB
     (FAT16 최대) · **S3 ViRGE/DX** (1997 · 그 시대 PII 완성품의 흔한 카드 · 기본 «std» VGA 는 당시 OS 가 모르는 카드라서 —
     Windows 98 에는 드라이버가 있고 첫 Windows 95 에는 없을 수 있음).
   - 머신 메뉴: 목록에서 → = Start · Settings… · Rename… · Clone… · Hide from / Show in Boot Menu · Remove….
     Settings… = 그 머신으로 re-exec + `OSA_SETUP_ONLY` → 바로 Setup (POST 를 그리지 않음 §setup-no-post · VM 없이 §setup-novm), 나가면 (Save Changes and
     Exit · Exit Without Saving · Esc) `host_power_off` → Manager.  그 모드에선 Save Changes and Reset 을 숨기고 F10 = Save & Exit
     (재부팅하면 Setup 이 다시 뜨는 고리라).  숨김 = 머신 폴더의 `MACHINE.INI` `[manager] boot_menu = hidden` (이름을 바꿔도
     따라감) → `machines.cfg` 에서 빠짐 (Manager 목록엔 «hidden»).  Rename = 폴더 이름 (대소문자만 바꾸기 허용) · Remove = 폴더째
     (패스스루 물리 디스크는 그대로) · 셋 다 `machines.cfg` 를 다시 쓴다.
   - §vmenu — 모양과 내용 분리: 화면 문법 (배경 · 상자 · 제목 · 안내 · 줄 · 선택 막대 · 입력칸 · 힌트 · 바닥 두 줄 · 포인터) =
     `src/ui/ui_vmenu.{h,c}` — `ui_manager.c` 는 페이지마다 `ui_vmenu_screen_t` (무엇을 쓰나) 만 채운다.  그리기가 돌려주는 줄
     자리 (`ui_vmenu_layout_t`) 로 마우스가 판정한다 — 기하는 ui_vmenu 한 곳.
   - §mgr-mouse: Setup 과 같은 규칙 — 포인터가 올라간 줄 = 선택 · 왼쪽 클릭 = Enter (머신 줄의 «>» = 머신 메뉴) · 오른쪽
     클릭 = Esc · 휠 = ↑↓.  포인터 = 화살표 (글자 배율) · 마우스를 움직이기 전엔 안 그림.  커서 = input_router 의 적분 (경계 =
     Manager 화면) — 이동량은 mouse_dev 의 CPI 배율 (게스트와 같은 값) 을 따른다.  ★어플라이언스: evdev 는 /dev/input 을
     inotify 로 본다 (§evdev-hotplug) — QEMU 의 PS/2 마우스는 부팅 1~2 초 뒤에 올라와 일찍 뜨는 Manager 가 시작 때 한 번 훑기로는
     놓쳤다.  USB 장치 · 나중에 꽂은 장치도 같은 길.
   - §app-icons (2026-12-27 사용자 «A안 · 윈도우랑 리눅스 둘 다»): 프로그램 아이콘 — 옛 모니터 (Manager) · 뚜껑 연 디스크 (Disks) · 상자 + 화살표 (설치) ·
     상자 + X (제거), 공통 표식 = POST 로고의 플러그.  정본 = `resources/icons/os-adapter-*.svg` → `tools/make-icons.py` 가 .ico · hicolor PNG · X11 창 그림을 만든다
     (결과도 커밋).  24 px 이하에선 작은 플러그 (`id="detail"`) 를 뺀다.  윈도우: exe 자원 · Inno `SetupIconFile` · 앱 목록은 Manager 그림 ·
     제거 프로그램은 Inno 가 설치 아이콘을 물려주므로 설치 끝에 같은 자리에서 그림 바이트만 바꾼다 (`UninstallerIcon` — ★코드 서명을 하게 되면 서명 전에 바꿔야 한다).
     리눅스: `share/icons/hicolor` + .desktop `Icon` · `StartupWMClass` (Wayland 의 창 ↔ 메뉴 연결).  리눅스에는 제거 프로그램이 따로 없다.
   - §mgr-icons (2026-11-19 사용자): 동작 줄이 머신과 같은 줄이라 헷갈려서 — 줄 앞 아이콘 칸에 종류: 머신 = 모니터 · New
     Machine = 더하기 · Settings = 톱니 · Power Off = 전원.  아이콘은 `ui_vmenu` 가 도형 (사각 테두리 · 원호 · 막대 — 단위
     정사각형 위 «잉크인가» 함수) 으로 정의해 화면 해상도에서 안티앨리어싱 (픽셀당 4×4 표본) · 모두 같은 선 굵기 · 글자 그림자
     (Unifont 에는 컴퓨터 모양이 없고 기호마다 크기가 달라서 · 픽셀 그림은 확대 계단이 보여서 — 사용자).  아이콘은 칸의 0.8 배 ·
     동작 줄은 흐린 글자 (dim) + 옅은 그림자 — 머신보다 시선을 덜 끌게, 선택 막대가 올라간 줄만 원래 밝기 (`ui_vmenu` 줄의 soft).
     호스트 설정 = Settings ▶ **This Computer Only** (사용자 11-22 · DESIGN-SETUP-LAYOUT §4.2) · 페이지 설명 = 컴퓨터 이름 +
     «모니터 · 사운드 장치 · 화면 정책, 모든 머신이 씀».  단축키 N · H · P 는 표시 없이 동작.
   - §mgr-wording (2026-11-19 사용자): «...» 남용을 걷고 무엇을 하는지 말하는 이름 — 머신 메뉴 Start This Machine · Change Its
     Settings (Setup) · Rename It · Make a Copy (Clone) · Hide from / Show in the Boot Menu · Remove This Machine · Back to the
     Machine List (오른쪽에 짧은 보충) + 막대 아래 줄이 하는 일을 상자 위 설명 두 줄로 (높이 고정).  Guest Monitor-2 의 (auto) =
     «Monitor-1 이 쓰지 않는 첫 연결 모니터» (DESIGN-SETUP-LAYOUT §3.5 의 Auto 규칙 · Manager 와 머신 Setup 둘 다).

## 열린 질문

- 같은 컴퓨터에 OS Adapter 설치 폴더가 둘 이상일 때 (볼륨 UUID 로 구분되므로 가능은 하다) 를 지원할 것인가.
