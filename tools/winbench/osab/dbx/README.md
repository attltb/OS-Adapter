# DOSBox-X 축 (osab `dbx`) — Win98 SE

`tools/winbench/osab/osab-run.sh dbx w98 <시나리오> <출력>` — 대조 벤치의 다섯 번째 축 (12-14).  DOS 축의 DOSBox 처럼
«성능 고점» 참조 (dynamic_x86 · cycles=max).  설정 틀 = `w98.conf.in` (osab-run 이 C: · 시나리오 디스크 경로를 채운다).

## 같은 것 · 다른 것

- 같은 것: 한글 Win98 SE OEM (같은 CD · 같은 제품키) · FAT32 4 GiB C: · 128 MB · 1024×768×16 · SB16 (220 · IRQ 5 · DMA 1/5) ·
  patcher9x (tlb · speed) · osab · 7ZA · Quake 2 · 설치 원본 CAB · 자동 로그온 · 화면 보호기 끔 · 시작 프로그램
  (환영 · TaskMonitor 뺌) · 디스크 = 보호 모드 IDE 드라이버 (ESDI_506) · 시나리오 디스크 = 프라이머리 슬레이브.
- 다른 것: 마스터가 다르다 (DOSBox-X 에서 처음부터 설치 — 아래) · 카드 = S3 Trio32/64 (Cirrus 없음) · 칩셋 없음 (DOSBox-X IDE ·
  ISA PnP) · 플로피 두 대는 실모드 (IOS.LOG 의 unit 00 · 01) · CPU = DOSBox-X pentium_ii ·
  `C:\WINDOWS\HELP` 파일 213 개 (기본 마스터 216 — 파일 복사 · 7-Zip 압축 일감이 조금 작다 · 첫 판 12-14 에서 확인).
- osab.exe = pentium-mmx · GUI 빌드 (osab.c 머리말).  12-09 마스터 (w98 · w98v · xp) 에는 앞선 i686 빌드가 들어 있다 — 재는 코드는 같고
  숫자를 찍는 법만 다르다.

## 왜 처음부터 설치했나 (12-14)

기본 마스터 (`w98-master.img` · 우리 기계에서 설치) 를 그대로 띄우면: Cirrus 드라이버로 화면이 안 켜진 채 멈추고 (안전 모드를 한 번
거치면 S3 로 바뀐다), 새 하드웨어 설치 중 DOSBox-X 가 무작위로 segfault (`Normal_Loop → CallBack_Handlers[n] = NULL` · 부팅 10 s 에도),
normal 코어에선 치명적 오류 06 뒤 멈춤.  같은 DOSBox-X 로 처음부터 설치한 판은 설치 · 판 모두 멀쩡했다.

## DOSBox-X 2026.08.31 에서 찾은 것

- dynamic 코어 (dynamic_x86 · dynamic_nodhfpu · auto) 가 FCOMI · FUCOMI · FCMOV 를 잘못 돌린다 → i686 빌드 osab 의 OUT.TXT 숫자가
  깨졌다 (`t=E2804.3` · nan).  normal 코어는 맞다.  측정 앱 (7ZA · quake2 · ref_soft · gamex86) 에는 그 명령이 0 개.
- `imgmount a -bootcd d` 로 CD 부팅하면 Win98 CD 메뉴에서 2 를 고른 뒤 #UD 무한 고리 → El Torito 플로피를 꺼내 A: 로 부팅한다.
- `int13fakeio` · `int13fakev86io` 를 끄면 ESDI_506 이 붙지 않아 모든 디스크가 MS-DOS 호환 모드 (IOS.LOG «ESDI trap handler not called»).
- SIGTERM 은 확인 창을 띄우고 디스크를 쥔다 → 끌 땐 -9 (osab-run 이 그렇게 한다).  게스트가 끄면 스스로 나간다.

## 만든 법 (손 · 약 1 시간)

1. 빈 4 GiB raw (`truncate -s 4294967296`) · CD 의 El Torito 부팅 플로피를 꺼냄 (부팅 카탈로그 → 1.44 MB) ·
   설정 = `w98.conf.in` 의 [autoexec] 앞부분 + `imgmount 2 <c> -t hdd -fs none -size 512,63,255,522 -ide 1m` ·
   `imgmount d <ko_win98_se_oem.iso> -t iso -ide 2m` · `imgmount a <eltorito.img> -t floppy` · `boot a:` (코어 dynamic_x86).
2. CD 메뉴 2 → 1 (Setup) → 파티션 구성 → 대용량 디스크 예 → 재시작 (메뉴에서 다시 2 · 1) → 포맷 → 표준 설치 · 구성 요소 목록에서
   다국어 지원 · 바탕 화면 테마 켬 → 이름 user · 제품키 (기존 설치와 같은 키) → 암호 빈칸.  이후 재부팅은 메뉴 기본값 (하드 디스크).
3. 끈 뒤 손질 (mtools): `tools/p9x-master.sh <img> <img2>` · 기본 마스터에서 `BENCH/` · `WINDOWS/OSAB.EXE` (이 osab.exe) ·
   `WINDOWS/OPTIONS/CABS/` 복사 · WIN.INI `run=C:\WINDOWS\OSAB.EXE`.
4. osab 로 레지스트리: `PREP.REG` (자동 로그온 · 화면 보호기 · SourcePath) → `prep2.txt` (`PREP2.REG` 화면 1024×768×16 +
   Run 의 Welcome · TaskMonitor regdel).  시나리오 디스크에 넣는 법 = 시나리오 옆 `w98-extra/`.
5. 확인 부팅: 새 하드웨어 · 재시작 창 없음 · 1024×768 · IOS.LOG 에 «ESDI trap» 없음.  → `build/w98bench/w98-master-dbx.img` +
   `.stamp` (`dosbox-x=<snap 판 rev>` 를 osab-run 이 확인) · 보관본 `experiments/masters/bench-20261209/`.

가르기 노브: `OSAB_DBX_SET="키=값;…"` (설정 틀 줄 바꿈) · `OSAB_DBXMASTER=<img>` · `OSAB_DBX_BIN=<실행 파일>` (`dosbox-x-direct.sh` =
snap 래퍼 없이) · `OSAB_DBX_AUDIO=dummy` · `OSAB_NOPIN=1`.
