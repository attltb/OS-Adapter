# 윈도우 이식 — 원격 관리자 + 박스 러너

★**이 문서의 규칙 (2026-12-08 사용자)**: 위 두 절 («지금 상태» · «할 일») 이 정본이다.  일을 끝내면 그 커밋에서 할 일 줄을 **지우고**
아래 참고 절의 서술을 지금 사실로 고친다 — 결과를 덧붙이기만 하지 않는다.  날짜별 판 기록은 두지 않는다 (git log 에 있다).
윈도우에서 못 하는 일 (골든 · 공용 코드 회귀 · 같은 PC 비교) 은 [TODO-LINUX.md](TODO-LINUX.md) 에 적는다.

윈도우의 원격 관리자 = **VMM 실행 파일 하나 (`osa-vmm.exe`) 를 관리자 모드로** — 리눅스와 같다 (2026-11-25 사용자 ·
DESIGN-INSTALL-LAYOUT.md §번들).  관리자의 Start 가 같은 exe 로 머신을 돌린다 (박스 러너 · 별도 exe 없음).  VMM 전체를 윈도우에서
빌드하는 까닭: 관리자 + Setup + Picker 가 링크 의존으로 VMM 오브젝트 294 개 중 256 개를 끌어온다 (Setup 이 장치 목록 · 옵션을
장치 코드에서 직접 가져옴) — 떼어 내기는 Setup 구조를 건드리고 박스 러너에 도움이 안 된다.

## 지금 상태 (2026-12-08)

| 영역 | 상태 |
|---|---|
| 관리자 · Setup · New Machine · Remove · Rename · Clone · Picker | 됨 (Setup 저장 F10 · 한국어 · 빈칸 경로 포함).  안 본 것: 실기 |
| 엔진 | JIT (링 0 런타임 VM 기본) · WHPX HV · HYBRID · 하이퍼바이저 없으면 §soft JIT.  P4 클래스 (auto) = HYBRID |
| CPU 정확성 | 15 클래스 골든 (리눅스 KVM HV) 대조 전부 CKSUM-PASS (12-15 · 12-08 뒤 JIT 변경 · §stub-near 포함) |
| 게스트 | MS-DOS · Win98 SE · XP (i845 · virtio) · Debian · TinyCore — HV · JIT · HYBRID |
| 장치 · 백엔드 | 소리 (WASAPI 출력 · 입력) · 입력 · 패스스루 · USB 장치 패스스루 (§usb-pass · UsbDk) · 이미지 Picker · slirp · IPX 터널 · 프린터 (스풀러) · GPU postfx (드라이버 GL) · 녹화 · 듀얼 헤드 · host EDID · Glide PT · Mesa GL PT · virgl · virtio (blk · scsi · net · rng · vga · gpu 2D/3D) · Bochs/VMware SVGA · IVSHMEM plain |
| 윈도우에 없는 것 (정함) | Venus · vhost-user · IVSHMEM doorbell · NIC 브리지 · 호스트 PC 스피커 (Host PIT) · 호스트 광학 드라이브 넘기기 (리눅스 박스는 넘김 — §cd-live 2026-12-27) |
| 설치기 | 메모리 `project_windows_round_20261125` 의 «설치기 잔여» — 서명은 비용 때문에 미룸 · 나머지 검증은 컴퓨터 두 대가 생기면 (11-27 사용자) |

## 윈도우에서 할 일

12-08 뒤 리눅스 (두 PC) 변경 161 커밋을 훑어 다시 씀 (12-15).  A = 리눅스 HV 최적화의 WHPX 짝 (번역이 필요한 것) · B = 공용 코드라
윈도우에도 그대로 걸리는 것 (확인만) · C = 원래 윈도우 쪽 일.  윈도우와 무관한 변경은 맨 끝 줄.
12-18 에 12-16 05:00 – 12-18 (`1b67342de` 뒤) 의 변경을 같은 방법으로 더함 — 리눅스에서 코드로 본 것이고 **윈도우에서는 아직 안 돌렸다**.

### 순서 (12-18) — 박스 러너부터

12-18 윈도우에서 1 · 2 단계 끝: 빌드 · 링크 통과 (`5c889f24`) · wbox 한 판씩 바탕 화면까지 — DOS bench (JIT) · Win98 full (JIT) · full-p9x (HV) ·
XP xp-hd (HYBRID · JIT) · Debian a-debian-hd (JIT · HV — 로그인 · NE2000 DHCP · ping).  ★Debian 마스터 `DEBIAN12-i845` 의
`/etc/network/interfaces` 는 `enp2s10` 이라 DHCP 가 안 붙는다 — NE2000 이 02:0A → 02:01 로 옮긴 11-30 §ga8irx-wire 뒤로 이름이 `enp2s1`
(리눅스도 같음 · 시험은 게스트에서 `dhclient enp2s1`).

12-19 윈도우 XP 확인 끝 (박스 러너):
- `p4/xp-hd` — HYBRID · JIT_ONLY 부팅 (§vapic-leaf · §pmtmr-res · §tpr-ring): 로고 앞 검은 구간 HYBRID 2.1 s (로더 포함 — HAL 의 RTC 보정 3 초 없음).
  IDE 폴더 복사 (Q2 192 파일 · 54 MB) HYBRID 1.2 s · `fc /b` 같음.  Voodoo3 (§tile-split · §stretch-tiled): DH4PK 로고 줄무늬 없음 · 타이틀 커서 왕복 뒤 남은 화소 0
  (설치기는 Win9x 만 받는다 → CD 의 `Dh4pk` 폴더를 C: 로 복사해 `DH4PK.exe`).  이 마스터는 XP 기본 3dfx 드라이버라 OpenGL ICD · Glide 가 없다 (Q2 `ref_gl` 은 못 뜬다).
- `p4/xp-pv-gl` — HYBRID 부팅 · viostor 같은 폴더 복사 3.1 s · `fc /b` 같음 · Bochs VBE NT 1.0.0.5 `ddtest` 일곱 모드 (640×480 8 · 16 · 32 · 320×240×8 · 320×200×16 · 400×300×32 ·
  512×384×16) 모두 모드 전환 · 플립 60 번 1.02–1.09 s (시간은 640×480 의 8 · 16 bpp 를 뺀 다섯 모드에서 읽음) · 새 `libglide2x.dll` 로 Q2V1 `3dfxgl` 그려짐.  ★마스터에 UT 는 없다 — 첫 줄은 `edge` 시험 (0/640 → 640/640) 으로 봤다.

12-19 윈도우 Manager 새 머신 확인 끝 (박스 러너 · NTFS 설치 폴더 · P2 클래스 · JIT_ONLY):
- FreeDOS C: = 디스크 전체 (40 MB · 2 GB 는 `CHKDSK` 오류 없음 · 8 GB FAT32 는 빈 공간 8,161 MB — FreeDOS `CHKDSK` 는 FAT32 를 못 봄) · 39 MB 면 «needs a 40 MB disk» ·
  이미지는 sparse 라 바로 끝난다.  끄면 Manager 로 · `HOSTLOG.TXT` 남음 · 머신 폴더의 `OSAENV` 는 그 머신에만 (이미 있는 이름은 안 덮음).
- 다 채우는 길 (§image-fill) — 진짜 exFAT USB (32 GB · ~9 MB/s) · 8 GB + FreeDOS: 진행 표시 · 16 분 15 초에 완료 · 부팅 · 빈 공간 8,161 MB · 파일 쓰기.
  ★고친 것: 크기를 먼저 잡으면 (ftruncate) **윈도우는 파일을 닫을 때 나머지를 0 으로 다 채운다** → 취소해도 8 GB 를 끝까지 쓰고 ~15 분 동안 Manager 가
  응답 없음 (200 MB 실측: 닫기 21.9 s ↔ 쓰면서 키운 파일 0.0 s).  이제 빈 곳을 모르는 볼륨에선 쓰면서 키운다 (`image_make` · `_WIN32`) → 취소 2.7 s ·
  도중에 끝내도 2.9 s (쓰다 만 `.making` 은 남고 같은 이름으로 다시 만들면 덮인다 — 어플라이언스의 Manager 만 시작할 때 지운다).

12-19 윈도우 공용 변경 · 로고 확인 끝 (창 없이 — 아래 «창 없이 돌리기»):
- 12-15 – 12-18 공용 변경: `tcpuvif` (§vme-vif) JIT = HV 10 폼 · 갭 0 · §absent-dev 랜카드 없는 머신은 «the host network stays down», NE2000 은 slirp · virtio-net · §v3-sync-thread 는 12-18 Debian 판에서 · Debian · Win98 JIT 부팅도 12-18 · 12-19.
- 한국어 · 빈칸이 든 설치 폴더 (`…\한글 폴더\설치`): 새 머신 · 부팅 · 끄면 Manager 로 · Setup F10 (메모리 · 로고) · Picker 의 한글 이름 · Rename · Clone (새 id · 디스크는 공유).
- §whole-scale 의 CPU 길 (`POSTFX_GL=0` · `FB_SIZE=2048x1536` · Win98 1024x768 ×2): 창 그림이 게스트 화소의 2×2 복사 그대로 (다른 12 화소 = 깜빡이는 글자 커서).
- ★고친 것 (공용 — 리눅스 · 베어메탈도 같았다): Setup 의 Logo · Cert Mark 로 고른 **다른 볼륨의 그림이 POST 에 안 나왔다** — 머리 그림은 호스트 볼륨을 훑기 «전» 에 그린다.
  이제 훑은 직후 못 그린 것만 얹는다 (`ui_boot_late_pictures` · 글자는 안 움직임 · 로고가 «Scanning Host Disks» 때 나타남).  그리고 **24 비트 BMP** (그림판이 저장하는 것) 를 못 읽었다 (`fs/bmp.c` 32 비트만) → 읽음.

12-19 마우스 이동량 (§mouse-host · Win98 Trio64 `full-p9x` · JIT_ONLY · `SendInput` 상대 이동 · `MOUSE_TRACE=1` · 윈도우 «포인터 정확도 향상» 켬 · Mouse Acceleration 끔):
- **잡은 동안 = 원시값 그대로**: +1 × 100 → 100 · +20 × 25 → 500 (반대 방향도) — SDL 2.32 의 상대 모드가 Raw Input 을 쓴다.  가속이 두 번 걸리지 않으므로 `WM_INPUT` 원천은 필요 없다.
- 잡기 전 (창 위에서 움직이기만) 은 윈도우 가속을 거친 값: +1 × 100 → 56 · +20 × 25 → ~800.  호스트 커서가 보이는 때라 그대로 둔다.

12-18 바쁜 호스트 점검 (논리 CPU 마다 고정 부하 4 · DOS Cirrus · §fx-whpx 빌드): 틀린 칸 없음 → 리눅스 §fx-cpu · §rt-med 의 짝은 안 함.
Doom2 demo3 realtics (작을수록 빠름) 한가함 HYBRID 555 · JIT 535 / 바쁨 HYBRID 554 · JIT 563 · Quake demo1 바쁨 HYBRID 175.9 · JIT 198.7 fps
(한가함 171 · 188 과 같은 비) — HYBRID 는 줄곧 HV (`HYB_METER` 창 전부 HV ~1000 ms).  부하가 거의 안 듣는 까닭 = §pin-prio (vCPU 스레드 ABOVE_NORMAL).
Cirrus Doom2 HV_ONLY 는 240 s 안에 못 끝남 (바쁨 · 아래 «Cirrus 13h · 평면 창 HV» 와 같은 자리).  ★이 단락의 판은 모두 `PRESENT_PERIOD=1000000`
(화면 1 초에 한 번 — 하니스가 bench-app.sh 에서 따옴 · 사용자 조건 아님) 이었다 — 비교의 방향만 유효.

WHPX 짝 (A) 12-18: 바쁜 호스트 · virgl 펜스 · EVENT_IDX = 안 함 (아래 각 줄) · 새로 §int-mmio · §rep-mmio · §fx-whpx.

### 박스 러너 점검 — 윈도우 (12-18 · 끝: 1a · 1b · 2)

정본 = [BOX-RUNNER-CHECK.md](../cpu/BOX-RUNNER-CHECK.md) §6 «윈도우» 절 · 기록 `docs/bench/runs/20261218-*-windows-box-*`.  1a idle · 1b busy (DOS Cirrus · Trio64 ·
w98v × 세 엔진) 와 2 (HYBRID 기본 = NEW ↔ `HYB_RT_NET=0`) — **믿는 행에 ★ 없음**.  busy 값이 idle 과 같다 (§pin-prio).  2 는 판 흔들림 안 (±5 % · 한 판씩) —
윈도우에서 §rt-net 의 득실은 안 보인다.
- 길 = `tools/wbox.sh` · 장면은 `box-check.sh` 와 같음 · 바쁜 호스트 = PowerShell `Start-Process` + `ProcessorAffinity` (★Git Bash 의 `cmd //c start /b /affinity`
  는 `/b` 를 `B:/` 로 바꿔 «드라이브를 찾을 수 없음» 창이 뜬다).  ★`PRESENT_PERIOD` 는 주지 않는다 (사용자 조건 아님).
- 하니스 = **`tools/win-box-check.sh`** (run · sum · 시나리오 cir · tri · w98 · w98v · xp) + `tools/winbench/osab/win/` (fatw · osab_disk · osab_watch · busy.ps1).
  ★마스터는 데이터 디스크 `E:\OSA-enviroments\masters\bench-20261219\` (w98 · w98v · xp) — ini 가 가리키는 `build/…bench/` 자리에 없으면 하드 링크로 붙인다.
  ★12-09 마스터 (`bench-20261209\` · 그대로 둠) 는 리눅스 마스터보다 낡았다 — XP 의 bochsvid 가 12-13 WC 수정 전 · Win98 두 벌이 IDE PIO.
  12-19 에 리눅스 마스터와 같은 설정으로 다시 만듦 (아래 «12-19 마스터»).  XP 의 C: 는 NTFS 라 Quake 2 로그는 Q2.CMD 사본이 시나리오 디스크로 복사한다.
- w98 (Cirrus) 칸 끝 (12-18 · BOX-RUNNER-CHECK §6) — ☐ idle HYBRID 데운 창이 HV 의 71–85 % (두 판 다 · busy 는 ≈ HV).
  ☑ 12-19 원인 = 판정이 아니라 **계측의 1 ms 짧은 창 타이머** (§win-spin-lazy · `timer.c`).  HV_ONLY 에 `HYB_METER=1` 만 켜도 HYBRID 와 같은 수치
  (메모장 50–54 ↔ 끔 42–49) · 임시 노브 이분 (짧은 창 타이머 · 100 ms 틱 · 장치 입구 갈래) 에서 그 타이머만 끄면 돌아옴.  HV 동안 lazy 인데도
  휠이 «2 ms 이하 주기» 로 세어 §win-timer-spin 이 타이머 스레드로 코어 하나를 돌렸다 (4 코어 PC).  lazy 타이머는 그 셈에서 뺌 (윈도우만 효과 —
  플래그는 `osa_timerfd_precise` 로만 간다).  HYBRID 데운 창: 메모장 48 · 55 (전 54–60) · 계산기 79 (84–90) · 글꼴 43–46 (52–58) · HV_ONLY 는 그대로
  (46) · 7-Zip · Quake 2 흔들림 안.  판정 줄도 풀어 봄 — 셈 실수 없음 (넘어간 HV 창 = 진짜 Cirrus BLT · 화면 접근 · JIT 는 그 100 ms 에 2.5–4 배
  처리 · 화면 페이지 exit 은 HV_ONLY 에도 같은 수 · RAM 쓰기 감시 아님).  남은 차이 (계산기 79 ↔ 65) 는 판정 정책 몫 — 리눅스 정책 그대로 둠 (사용자 12-19).  판마다 `mem.log` (메모리 부족 끊김 뒤 · 원인은 못 가림 — 다시 돈 판은 여유 ≥ 2.1 GB).
- ☐ w95 — 벤치 마스터를 데이터 디스크에서 못 찾음 (리눅스 `build/w95bench` 가 어디를 가리키는지 볼 것).
- **12-19 마스터** (윈도우 ↔ 리눅스 박스 러너 대조에서 큰 차이의 원인 둘 — 둘 다 WHPX 가 아니라 이 PC 의 낡은 마스터):
  - XP (`1f24bcb30f2af591`) = 12-09 마스터 + 12-13 bochsvid.sys (`f419a931` 의 miniport · 프레임버퍼 `VIDEO_MEMORY_SPACE_P6CACHE`) — 서비스
    `ImagePath` 를 `system32\drivers\bochsvd2.sys` 로 (적재된 드라이버 파일은 덮어쓸 수 없다) · 그 부팅에서 CD-ROM 장치 설치가 한 번 돌고 정착 (다음 부팅 setupapi.log 그대로).
    옛 드라이버는 LFB 를 PTE PCD|PWT (PAT 3 = UC) 로 매핑 → win32k 의 8→32 bpp 변환 루프 (`bf87a420`) 가 화면에 UC 쓰기 · Quake 2 판 시간의 85 %.
    WC (PAT 1) 로 바꾸니 idle HV Quake 2 44.6 → 303 fps (리눅스 337) · 메모장 데운 156 → 31 ms — ★WHPX 는 게스트 PAT 의 WC 를 따른다 (B.3 의 물음 끝).
    MTRR (E0000000 부터 512 MB UC) 를 지워 봐도 그대로였다 (UC 는 PTE 쪽).
  - Win98 (`4f9514ac4413f08d`) · w98v (`aa0fe2814cbd1e35`) = 12-09 마스터 + IDE DMA 켬 — `regedit /s` 로 `Enum\ESDI\…\DMACurrentlyUsed = 01` (디스크 인스턴스 넷)
    와 `Services\Class\hdc\0001 · 0002 · 0004 · 0005` 의 `IDEDMADrive0 · 1 = 01` (★앞의 것만으론 부팅 때 ESDI_506 이 00 으로 되돌린다).
    PIO 마스터는 명령마다 한 섹터 (READ/WRITE SECTORS · multi 0) — 그 바퀴 13.5 만 명령 × (§write-bsy 200 µs + PIC 마스크 · EOI exit 여럿) 이고, 리눅스는 8259 가 커널이라
    PIC exit 이 없다.  DMA 로 HV 복사 11.9 → 1.6 s · 압축 19.1 → 5.6 · 풀기 9.9 → 2.2 · 지우기 2.0 → 0.19 (리눅스 1.2 · 3.3 · 0.65 · 0.06).
  - 만드는 법 = 마스터 사본 (`WBOX_COW=0`) 을 osab 장면 하나로 고친 뒤 그 C.IMG 를 마스터로 옮김 — 장면 · .reg = `tools/winbench/osab/scen/master/` (README).
- **DOS Trio64 Quake HV 가 리눅스의 절반이던 것** (501 ↔ 1006 fps · 12-19 · `whpx.c` §fuse-call · §fuse-dac): 타임데모 시간의 절반이 **팔레트 쓰기**
  — DOS Quake 가 링 3 (IOPL 3) 에서 «out 3c8 · 768 × out 3c9» 루프 (`movzx · mov ecx,ebx · sar eax,cl · mov edx,3c9h · out dx,al · inc edi · cmp · jle`)
  를 2 초에 ~220 번 돈다 → exit 17 만 번.  리눅스는 3C8–3C9 가 coalesced PIO 라 거의 공짜.  §whpx-fuse 를 링 3 (CPL ≤ IOPL) · `ret`/`call`/`push`
  · 위 루프의 명령으로 넓혀 루프 하나가 exit 하나 → **Trio64 HV Quake 501 → 1102 · quaked2 429 → 1137 fps** (HYBRID 1085 · 1127 · 나머지 행 그대로).
  ★처음 의심한 PIT 읽기 (DJGPP `outportb`/`inportb` 함수 · 15 만/s) 는 72 fps 제한 대기 루프 (`Host_FilterTime` · 타임데모 밖) 것이었다 — 이어도 fps 안 변함.
  VBIOS 의 INT 10h 1012h · 4F09 팔레트 적재도 `rep outsb` 로 (색당 OUT 넷 → 32 색에 하나 · `third_party/seabios/vgasrc` §dac-outs ·
  JIT · HV 화면 색 확인) — Quake 의 길은 아니었지만 모드 셋마다 1024 exit 이 9 로.
  - 같이 본 것: 게스트 RAM 이 윈도우에선 4 KB 쪽 (리눅스는 §ram-huge 2 MB).  이 PC 는 «메모리 페이지 잠금» 권한이 있는데도 큰 쪽이 8 MB 밖에
    안 나온다 (물리 메모리 조각 · 2 MB 조각 256 개 중 4 개 · 5.7 s) — 득을 못 재서 넣지 않음.
- ☐ busy HV XP 의 7-Zip b MIPS 가 두 번 터무니없이 높았다 (7978 · 40346 — 한 패스의 «KB/s 3 177 290» = 그 패스의 게스트 시간이 거의 안 감 · 판 전체 시계 비는 0.997).
  XP 의 QPC 는 PM 타이머 (24 비트 · 4.69 s 에 한 바퀴 · §pm-tmrof 의 100 ms 틱이 SCI 를 낸다) 라 한 패스 동안 캐리 하나를 놓친 꼴이다.
  12-19 다시 세 번 (그 칸 한 번 · 7-Zip 만 두 번) — 재현 안 됨 · 캐리 해제 지연 기록 (임시) 에도 부팅 때 말고는 놓침 없음.
- XP 벤치 머신 HV 부팅 루프 = **APIC_BASE 의 enable 비트가 엔진마다 달랐다** (12-19 · `whpx.c` §whpx-apicbase).  `hv_apic = off` 면
  Hyper-V 의 ApicBase 레지스터에서 enable 을 지웠는데 (lapic.c 가 APIC 인데도 «LAPIC 없음»), WHPX 는 1Bh 읽기를 우리에게 안 보내
  HV 엔진의 게스트만 «APIC 꺼짐» 을 봤다 → processr.sys (intelppm.sys) 의 APIC 검사 실패 → 전원 콜백을 남긴 채 내려감 → 바탕 화면
  직후 STOP 0xCE.  이제 그 레지스터가 lapic.c 의 값을 비추고 게스트의 1Bh 쓰기는 exit 으로 lapic.c 에.  XP HV_ONLY · HYBRID ·
  w98 HV_ONLY · HYBRID 부팅 확인.  같이 나온 것: 블루스크린이 화면 위 9 줄로 눌려 보이던 것 = DISPI 를 끌 때 줄 간격이 VBE 값으로
  남던 버그 (`vbe.c` §vbe-off-pitch) · 재생이 가끔 갈리던 것 = 헛리프 (`vcpu.c` §leaf-retry) · `rdmsr 179h` 리프 (§whpx-msr-learn) ·
  박스 판 디스크 되돌리기 = RUN_GUEST_COW 오버레이 (판당 8 GB 복사 2 분 → 1 초 · `tools/wbox.sh` 도 §wbox-cow).
- ☐ Cirrus HV 는 1b 에서 뺌 (아래 «Cirrus 13h · 평면 창 HV»).

★**벤치 기록** (12-16 사용자) — 12-15 Win98 메모장 판도 `docs/bench/runs/20261215-1800-…-w98v-notepad` 로 (`PRESENT_PERIOD=1000000` 판이라 적음).
`bench-share.py` 의 윈도우 쪽: CPU · 코어 맞음 · RAM 은 설치 용량 (8.0) 을 읽던 것을 OS 가 보는 양 (5.9 · 리눅스 MemTotal 과 같은 뜻) 으로 고침.

### A. WHPX 짝 — 리눅스 KVM 에서만 된 최적화

1. **virtio 알림 exit** (`ea00b000` — Debian dd 4k direct 의 exit 절반 · 초당 ~1.4 만): 남은 안 = `EVENT_IDX` (공용) — **12-18 안 함**: 그 판은
   요청이 늘 하나 (QD 1) 라 장치가 쉴 때마다 킥 · 인터럽트가 다 필요하다 (EVENT_IDX 는 큐가 바쁠 때만 줄임).  doorbell 스레드는
   해 보고 접음 (12-15 · 아래 «WHPX» §whpx-doorbell) · 그 준비로 넣은 잠금 · §hostw 는 남음 (DESIGN-DEVICE-LOCKING).

- **virgl 펜스 완료 — 안 함** (12-18 · 리눅스 §v3-sync-thread 의 짝): Debian HV · glmark2-es2-drm `--off-screen` 320×240 build 3 번씩 —
  지금 2 ms 확인 252 · 251 · 249 · 1 ms 255 · 253 · 255 · 기다리지 않고 도는 확인 (임시 노브 · 상한) 246 · 263 · 260.  펜스를 즉시 거둬도 안 오르니
  펜스 대기 스레드는 이길 수 없다 — 윈도우의 병목은 펜스가 아니다 (리눅스 2 ms 369 · 스레드 1521).  ★마스터 `DEBIAN12-i845` 의 윈도우 사본엔
  Mesa 가 없다 — 머신 디스크에 `glmark2-es2-drm libgl1-mesa-dri libegl1 libegl-mesa0 libgles2` 를 apt 로 (virtio-net `enp2s5` · `dhclient`).
  (§fire-now 는 윈도우에서도 듣는다 — 12-18 Debian HV · NE2000 → 10.0.2.2 ping 평균 1.00 ms · 최소 0.60 · 리눅스 0.75.)

- **Cirrus 13h · 평면 창 HV** (12-18): Cirrus 는 VRAM 이 평면 교차 한 벌이라 13h · 평면 모드의 A0000 창이 늘 덫이다 (`cirrus_gd54xx.c`
  §one-representation).  KVM 은 그 쓰기를 coalesce 해 exit 이 없고 (리눅스 2200G HV · PCPBench 2832 · Quake demo1 1001) WHPX 는 쓰기마다 exit.
  - §rep-mmio (고침 · `whpx.c` mmio_step · `WHPX_REPMMIO=0` = 예전): REP 문자열은 WinHvEmulation 이 원소 하나씩 (게스트 진입마다) 했다 → `int_mmio_exec`
    로 exit 하나에 4096 원소까지.  PCPBench (`rep movsd`) 7.4 → 31.2 fps · Win98 Cirrus HV 바탕 화면 정상.
    ★HV_ONLY 에서만: HYBRID 에선 판정기가 exit 안의 장치 일을 «JIT 도 치르는 몫» 으로 쳐 HV 를 싸게 봤다 (Cirrus PCPBench HYBRID 710 →
    254–490 · JIT 734) → 막은 뒤 710 · 667.
  - ☑ **§cl-shadow (12-19 · 사용자 승인 · `cirrus_gd54xx.c` 끝 절 · `CL_SHADOW=0` = 예전)** — Quake 의 `mov [esi+eax*4],ecx` 낱개 루프 (프레임당
    ~16 000 번 × ~9 µs) 는 exit 뒤 이어 실행으로도 못 줄였다.  «평범한 13h» (FW_M13 · 맵 모드 1 · 읽기 모드 0) 인 동안 A0000-AFFFF 를 호스트
    그림자 버퍼에 읽기·쓰기 직접 사상하고, 렌더 띠마다 · 귀선 얼림 직전 · 꺼질 때 (모양 · 은행이 바뀌는 포트 쓰기 · BLT 시작 · 스냅샷) 바뀐
    바이트만 교차 VRAM 으로 옮긴다.  HV · HYBRID 만 (JIT_ONLY 는 예전 그대로).  대가 (사용자 승인): 그림자 동안의 읽기는 래치를 안 채움 ·
    그 사이 LFB 읽기는 띠 하나만큼 늦을 수 있음.
    DOS Cirrus (윈도우 · idle · 한 판): HV Quake 6.9 → 1139 · quaked2 → 1139 · PCPBench 31 → 2693 · Heretic 10.9 → 2667 fps ·
    HYBRID Quake 185 → 1087 · Heretic 2743 · PCPBench 2653 (Trio64 HV 1102 · 2683 와 같은 줄).  화면 (PCPBench · Quake 콘솔) 정상 · 장면 전체 끝까지.
    스냅샷 (12-19 · 윈도우 · HV · Quake 13h 중 그림자 켜진 채 Quick Save → Load 세 번): 저장 때 게스트가 보던 창 (그림자) = 내보낸 뒤 VRAM =
    적재 뒤 VRAM (13h 주소 함수로 64 K 해시 · 임시 계측) · 적재 뒤 데모 끝까지 · 화면 정상.  고친 것: 저장 «전» 의 크기 어림 (진행 막대 ·
    다른 스레드) 이 그림자 쪽을 «종류 없음» FATAL 로 찍던 것 → 원래 사상으로 센다 (`cirrus_shadow_orig_hva`).  Quick Save/Load 는 기본 단축키가
    없어 KEY_PATH 지시 `qsave` · `qload` 를 더했다 (`wbox key qsave` · 단축키와 같은 요청 경로).
    ☑ 리눅스 확인 12-19 · 회귀 없음 (7745 · 빌드 29bcd7c50 · prun · SeaBIOS): vlayout HV 켬 = 끔 = JIT = 86Box · vgafuzz HV 의 13h 를 거치는 165 케이스
    모두 골든과 같음 (다른 12 행은 다른 모드이고 끔 · JIT 에서도 다름) · HV 켬 ↔ 끔 PCPBench 7200 ↔ 117 · Quake 1352 ↔ 81.5 fps · Heretic 28 ↔ 571
    realtics · HYBRID 7194 ↔ 1867 · 1235 ↔ 361 · 28 ↔ 66 · Doom2 466 ↔ 469 (HV 의 Doom2 는 둘 다 제한 시간) · 화면 · 텍스트 정상 · coalesced 링의 순서는
    코드와 화면으로 · 13h 정지 무늬의 저장 → 적재 화면 해시 같음 (HV 켬 · 끔 · HYBRID).  남음 = 2200G 박스 러너 (TODO-LINUX B4).

- **새 디스크 이미지 — exFAT · FAT** (12-17 §image-fill): 12-18 `osa_statvfs` 가 `FILE_SUPPORTS_SPARSE_FILES` 없는 볼륨에 리눅스의 `f_type`
  (FAT 4d44h · 그 밖 exFAT 2011BAB0h) 을 준다 → 만들 때 다 채움 · NTFS 는 그대로 sparse.  확인은 판별 입력까지 (이 PC: C: · E: NTFS sparse · D: FAT32 아님).
  끝까지: exFAT USB 에 8 GB (12-19 · 위 «Manager 새 머신») — «filled» 로그 · 만든 뒤 맨 끝 4 KB 쓰기 0.006 s (호스트에서 잼).

### B. 공용 변경 — 번역 없음 · 윈도우 빌드에서 확인만

4. **키가 게스트 자동 반복으로 번짐 — 12-15 §kick-once 고침 뒤로 안 보임 · 원인은 못 가름**: Debian (USB 키보드 · 소프트 반복 250 ms) 에 wbox `cmd` 로 긴 줄을 치면
   가끔 «pppp…rrrr» 였다 (떼기가 장치 큐에 ~440 ms 늦게).  그 뒤 번짐 0: 12-15 HV_ONLY ~1 400 키 · 12-20 (`v1-blk-debian`) HV_ONLY ~630 키 ·
   HYBRID + 부하 프로그램 둘 ~430 키 (`[key-lat]` 도 0).  다시 보이면 `HID_LAT=1`.
8. **XP 부팅이 한 번 아주 느렸음 — 원인 미확인**: 12-19 사용자 (`p4-xp-hd` · HYBRID) 로그온 그림 30 s · 첫 소리 ~104 s.  같은 머신을 같은 · 비슷한 조건으로 다시 켜면
   11–18 s (열 번 남짓 · 캐시 비움 · 새 오버레이 · 켜기 → 4 초 뒤 끔 → 다시 켜기 · 마우스 이동 초당 ~1000 · 다른 프로그램 셋이 CPU 를 나눠 씀).  그 판의 로그로는 못 가른다
   (느린 동안 거의 HV · 화면 60 fps 정상).  → 또 느리면 `ENGINE_LOG=1` 로 켜 둔다: `[hyb-sum]` (10 초마다 · HOSTLOG · 12-20 사용자: 기본은 끔) — 느린 판이 잡히면 다시 켜기 **전에** `HOSTLOG.TXT` 를 챙겨
   틱 수 · 섞임 · HLT · vCPU CPU · PC 부하를 보통 판과 댄다.  보통 (12-20): +10 s 틱 100 (섞임 ~65) · 바쁨 ~8.6 s 에 vCPU CPU 7.3 s · +20 s HLT 8.0 s.
7. **3DMark2000**: 이 PC 의 데이터 볼륨에 앱이 없다 (리눅스는 Win98 판의 앱 폴더 사본).  2001 SE · 03 은 XP 에서 그려짐.

13. **윈도우 설치기 — 12-16 · 12-17 변경** (`tools/win-build.sh` · 실제 설치로는 안 봄):
   - §one-entry (`osi_win.c` — 부팅 USB 의 큰 칸을 펌웨어가 무시하게 diskpart 로 표시): USB 를 만들어 펌웨어 메뉴에 한 줄만 뜨나.
   - §host-clock: 그 USB 로 부팅해 게스트 시각이 맞나 (설치 폴더에 시간대가 적히는 것은 12-19 윈도우에서 봄).
   - §grub-name (GRUB 메뉴에 머신 이름만).
   - ✅ **§own-grub 윈도우 설치기** — 12-26 실기 (Windows 10 · 우분투가 깔린 PC · DESIGN-INSTALL-LAYOUT §win-real): 펌웨어 항목 · 마법사 · 변경 · 옮기기 · 제거.  ☐ 남음 = Secure Boot · 예전 설치의 전환 · ② USB.
     새로 설치 · 변경 · 옮기기 (취소 · 쓰는 중 거절) · 제거의 파일 쪽은 12-19 윈도우에서 통과 — `tools/win-place-selftest.sh` 가 윈도우에서도 돈다 (Git Bash · 관리자 아님 · 가짜 ESP 폴더 · E: ↔ C:).
   - 설치기 문구 · 화면은 나중에 한꺼번에 (사용자 12-17).
14. **12-19 · 12-20 박스 러너 변경 — 남은 확인** (나머지는 12-19 윈도우에서 봄 → 아래 «호스트 백엔드 · 장치» 화면 · 입력):
   - ☐ §win-follow: 배율이 다른 모니터 둘 (이 PC 는 모니터 하나).  화면보다 큰 게스트는 봄 (12-19 · 창 없이 · Win98 1024x768 · 방 992x720 → 960x720).
15. **§os-preset — New Machine 의 OS 추천 구성 · 설치 매체 (12-22)** — 리눅스에서 크로스 빌드 (통과) · Wine 의 osa-vmm.exe Manager 로 본 것:
   «Set It Up for an Operating System» → MS-DOS → 플로피 → Disk Pool 의 파일 = `pool:/T.IMG` + `BOOT.INI 0x00, 0x80` · 파일 목록의 자리
   (Disk Pool — 12-30 부터 OS Adapter Folder · Downloads · Home Folder · 드라이브) · 플로피 목록이 4 MB 넘는 .img 를 뺌.  ★고친 것: 윈도우 `realpath` 는 `D:\a\b` · `D:\` 를 주어
   매체 파일이 모두 «A machine cannot reach the drive» 로 거절됐다 → `/` 로 바꿔 견주고 대소문자 무시 (`ui_manager.c` `slash_path`).
   Wine 의 드라이브엔 GPT / MBR 식별자가 없어 풀 밖 파일은 거기서 끝났다 (`[manager] media …: on volume 0 (C:), which has no GPT / MBR identity`).
   - ✅ 풀 밖 파일 (12-31 · Windows 10 · 0.8.2 설치판): 다운로드 폴더의 ISO · USB 막대의 ISO 가 `gpt:<guid>:/…` 로 적히고 TinyCore 가 CD 로 바탕 화면까지 (Linux 구성 · P4).  플로피 (A:) 는 안 봄.
   - ✅ 풀 안 .cue 묶음 (같은 날): 한 줄로 보이고 CD 부팅.

윈도우와 무관 (12-16 – 12-18): §cl-blt-order (WHPX 엔 쌓는 쓰기 링이 없다) · §kpit-win 의 커널 8254 쪽 · §dmx-nest (KVM PIT) · §avic-off (KVM 모듈) ·
§ram-huge · §a20-low (리눅스 메모리 — 윈도우의 큰 쪽은 «메모리에 페이지 잠금» 권한이 필요해 보통 사용자에겐 없다) · §noperf-coal · §multi-gpu · §sata-bg · §lib-ram ·
§evdev-late (어플라이언스) · §boot-name · §usb-same (리눅스 설치기 · make usb).

윈도우와 무관 (12-08 뒤 · 할 것 없음): §se-off (Zen 1 스택 엔진 — 어플라이언스만 · 박스 러너는 QEMU 처럼 그대로) · §vcpu-gov (어플라이언스) ·
번들 커널 6.12.121 · §kirq-pit 커널 패치 · §luks-tpm (리눅스 설치기) · §io-keep-rax (KVM 단일 PIO 의 RAX 되돌림) · §sregs-lazy (whpx 는 이미
빠른/느린 레지스터를 나눠 당긴다 — `wv_pull`) · §mask-eoi (KVM 은 레벨 핀 표로 EOI 를 알리지만 WHPX 는 표 없이
`ApicEoi` exit 가 온다 — 코드로만 확인) · §run-errno (KVM_RUN 의 errno) · IVSHMEM doorbell 즉시 발화 · vhost-user (윈도우엔 둘 다 아직 없음) · 대조 벤치 하니스 (osab · bench-app · bench-suite — 리눅스 축).

## 빌드 — `tools/win-vmm-build.sh` → `build/win/osa-vmm.exe` (+ `-debug.exe` · DLL 들)

- 리눅스 빌드의 컴파일 명령 그대로 (`make -B -n pivot` — 플래그 · 정의 · 오브젝트별 include) 에서 컴파일러만 llvm-mingw
  (`~/opt/llvm-mingw-*`) 로, 오브젝트는 `build/win-obj/`.  생성 소스 (DSL · jem · 폰트 · devspec · SeaBIOS · VBIOS · kvmvapic · DSDT) 도
  윈도우에서 만든다 (§win-gen · `PIVOT_GEN_DEPS`) — 리눅스 genpack (`tools/win-genpack.sh`) 은 골든 대조용으로만.
- 도구 = `~/opt` (`osa-win-env.sh`): llvm-mingw · SDL2 · MSYS2 ucrt64 패키지 (freetype · harfbuzz · libpng · zlib · libslirp · glib … 정적) ·
  binutils 2.47 (jem 의 GNU as) · Python 3.13 (`PYTHONUTF8=1`) · i686-elf gcc 13.2 (SeaBIOS · VBIOS · kvmvapic) · iasl 20230628 (`-O0` —
  `-O2` 판은 죽는다) · cpp/python/xxd 심.  make·sh = MSYS2.  SeaBIOS 바이트는 리눅스 (Ubuntu gcc) 와 같지 않다 — 부팅으로 확인.
- ★Git Bash 에서 MSYS2 프로그램을 바로 부르면 환경 변수가 다 빠진다 (msys 런타임 둘) → `~/opt/bin/osa-run '<명령>'` (네이티브 cmd 를
  거쳐 MSYS2 bash).  `osa-msys.cmd` 는 ASCII + CRLF 로 둘 것 (UTF-8 + LF 면 cmd 가 줄을 잘못 잘라 주석이 명령이 된다 · 12-08).
- ★함정: `timeout` 으로 끊은 빌드는 MSYS2 쪽 make 가 계속 돈다 — 다음 판과 겹쳐 `mv: cannot stat …tmp` 로 실패.  생성 단계 첫 판은
  10 분 넘게 걸리니 백그라운드로.  실행 중인 exe 는 잠겨 덮어쓸 수 없다.
- 둘째 카드 (`vga1`): 리눅스는 `ld -r` + `objcopy --redefine-syms` — COFF 엔 부분 링크가 없어 같은 이름 표 (`c1_`) 를 조각마다.
- clang 은 «선언 없는 함수» 가 오류 — 86Box 이식분 (Voodoo) 은 리눅스처럼 경고로.
- DLL (exe 옆에 복사): SDL2 · FFmpeg (8.1.4 · 우리가 빌드한 작은 판 `tools/ffmpeg-win` · LGPL-2.1 · 12-25 까지 BtbN) · x264 (GPL — 배포 조건은 설치판 때) · FLAC · ogg · `libglide2x.dll`
  (`tools/glide-host/build-win.sh` — ★`build/glide/src/openglide` 가 있으면 새 `openglide-osa.patch` 를 안 붙인다: 패치가 바뀌면 그 폴더를 치우고 `--test` = 삼각형 + §glide-yedge 첫 줄) · virglrenderer (`tools/virgl-win/build.sh`).  없으면 그 기능만 꺼진다.

## 호환 층 — `src/host/win/`

- `compat.h` (모든 오브젝트에 강제 include · 선언만 — `windows.h` 는 우리 EFI 심과 매크로가 부딪혀 VMM 소스에 안 들임) + `compat.c`
  (Win32 구현) + `include/` (mingw 에 없는 POSIX 헤더 대역).  pread/pwrite · flock = LockFileEx (강제 잠금 → EOF 너머 1 B) · mmap =
  VirtualAlloc/MapViewOfFile (PROT_NONE = 예약 · 예약 안 MAP_FIXED = 커밋 · `MAP_32BIT` = 아래 2 GB 빈자리 · 그 밖 MEM_TOP_DOWN —
  §win-low2g) · statvfs · dlopen · futex = WaitOnAddress · rename = POSIX 뜻 (CRT rename 은 대상이 있으면 실패) · fork · 신호 = ENOSYS.
- `fdemu.h` — eventfd · timerfd 를 가짜 fd 로 (이벤트 + 카운터 · 고해상도 대기 타이머 · ppoll = WaitForMultipleObjects).  read/write/close
  를 가로채므로 **쓰는 파일에만** 강제 include — 전역이면 장치 표의 `r->read(…)` 호출까지 바뀐다.
- **execv** = 같은 exe 를 지금 환경 · 표준 핸들로 새 프로세스로 띄우고 지금 것은 끝남 (관리자 ⇄ 머신 Setup ⇄ 관리자).  지금 것은 새
  것의 창이 뜬 신호 (`Local\osa-ready-<pid>`) 를 받고 끝난다 (최대 10 초 — 먼저 끝나면 새 창이 포그라운드를 못 얻는다).
- 시그널 → VEH: `compat.c` 의 sigaction = 벡터 예외 처리기 (CONTEXT ↔ ucontext · fpregs = FltSave) — §x87-silicon-trap · §vram-prot ·
  크래시 처리기 그대로.  스택 넘침이면 스택의 exe 안 주소와 되풀이 수를 남긴다.
- 호출 규약 (§jit-abi): `efi.h` 의 `JIT_ABI` (윈도우 = `sysv_abi`) 를 JIT 가 부르는 C 함수 · `mmio_read_fn`/`mmio_write_fn` ·
  `jit_driver_fn` 에.  `JIT_C_ADDR(f)` = 방출 코드에 C 주소를 넣는 유일한 길 (빠뜨리면 컴파일 오류).  `jit_call_block` asm 에 xmm0–15
  clobber.  exe 는 0x400000 고정 (§abs32 — JIT 가 C 전역을 abs32 로 굽는다).  `jit_stub2.inc` 가 RSP 아래를 읽는다 (레드 존 없음 주의).
- §va-w64: 윈도우 x64 는 다섯째 인자부터 32 비트 값을 스택 칸 아래 절반에만 쓴다 → `src/tools/va_w64.h` 가 serial_printf ·
  debug_printf 정수 인자를 넓힌다.
- 리눅스 백엔드 중 윈도우가 빼는 것 = `tools/win-vmm-build.sh` 의 `WIN_DROP` → 대부분 `src/host/win/*.c` 가 대신하고, 남은 심볼은
  `unported.c` (`tools/win-gen-unported.py` 생성 · 손대지 않음 — 처음 불릴 때 `[win] unported …` 한 줄 후 0).

## 엔진

### 결정

- **네이티브 (WSL2 아님 · 11-25)** — WSL2 안의 KVM 은 중첩 · 화면·소리가 RDP · 패스스루는 관리자 `wsl --mount`.
- **하이퍼바이저 = WHPX (11-26)** — 자기 커널 드라이버 (Hyper-V 꺼짐 전제 · 서명 · 블루스크린 위험) 는 안 간다.  VBS 가 기본인
  윈도우 11 에선 드라이버 식이 아예 안 된다.  대가 = «Windows 하이퍼바이저 플랫폼» 기능을 한 번 켜고 재부팅.
- **WHPX 는 PC 에 있으면 늘 세운다 (11-27)** — 시작 엔진과 상관없이 게스트 파티션을 세워 실행 중 엔진 전환 (JIT ↔ Host CPU ↔ Hybrid).
  기능이 꺼진 PC = §soft (JIT 만 · 기능을 요구하지 않는다).  `OSA_WHPX=0` = 안 세움 (대조축).
- **링 0 런타임 VM 기본 켬 (11-26 · 리눅스와 같음)** — `JIT_RING0=0` 이면 밖.  하이퍼바이저가 없으면 밖에서 돈다.
- 기본 엔진은 머신 (auto) 규칙 그대로 — P4 클래스 = HYBRID · 그 밖 = JIT.

### §soft — 하이퍼바이저 없는 vCPU (`src/host/vcpu_soft.c`)

JIT 은 레지스터 밖 상태 (CR2 · DR6/7 · EFER · MSR · FPU 이미지 · 스냅샷 바탕) 를 백엔드에 두고 커버리지 틈을 그 백엔드 한 스텝으로 넘긴다.
§soft = 상태만 쥔 vm_ops (KVM 과 같은 HWST 인코딩 — 스냅샷이 오간다).  고르는 법: `kvm_backend_global_init` 실패 또는 `OSA_NO_HV=1`
(리눅스 시험).  그러면 JIT_ONLY · 링 0 VM 없음 · 더티 로그 없음.  틈은 `[soft] ★★JIT 틈` 으로 멈춤 · 모르는 MSR 은 #GP(0)
(P4 에 없는 P6 색인도 — 이것이 빠져 Linux 가 3Ah 를 읽다 부팅 중 멈췄다 · 12-26).
성능 = 리눅스 «링 0 밖» (Doom2 750 realtics 대 링 0 546~557).  §soft 판에서 라이브 «HV» 는 거절.

### WHPX (`src/host/win/whpx.c` = kvm.h 의 같은 입구 · 참고 = `docs/ref/qemu-master/target/i386/whpx/whpx-all.c`)

- 런 루프가 기대하는 KVM 의미를 흉내: MMIO = WinHvEmulation 리플레이 (exit 하나에 장치 접근 하나) · REP INS/OUTS = 한 페이지 묶음을
  한 번에 옮김 (§whpx-strio-batch) · IRQ = PendingInterruption 한 칸 + 하이퍼바이저가 실제로 배달한 것을 본 뒤에만 PIC ACK (에뮬레이터가
  예외로 칸을 덮으면 ACK 없음 → IRR 이 남아 다시 들어감) · 선점 = `WHvCancelRunVirtualProcessor` (+100 ms 그물 · «실행 중» 표시 → 킥 확인
  순서 §whpx-kick).
- 완료: 단일 IN/OUT 은 exit 때 은퇴 (§whpx-io-eager — 미루면 OUT 0xB2 의 SMI 가 OUT 자리 RIP 를 저장해 RSM 뒤 무한 SMI) · MSR 은 exit 안에서 ·
  미루는 것은 문자열 IO · MMIO 리플레이뿐이고 JIT 으로 바꿀 때 · 스냅샷 안전 지점에서 `run_pending_completion` 이 끝낸다.
- **§int-mmio (12-18)**: WinHvEmulation 은 선형 주소가 4 GB 를 넘겨 도는 세그먼트 (DS base 10000000h · limit FFFFFFFFh — DOS Quake 가 VGA 창에
  씀) 의 MMIO 를 «내부 실패» 로 거절한다 (메모리 콜백 0 번) → 판이 끝났다 (Cirrus · HV · HYBRID).  거절되면 §simd-mmio 다음에 정수 MOV
  (88 89 8A 8B · C6 C7 · A0–A3) · MOVS · STOS · LODS (REP 는 4096 개씩) 를 우리가 32 비트 주소로 한다 (`simd_mmio.c` `int_mmio_exec`).
  Quake demo1 (Cirrus): HYBRID 152 · JIT 188 · HV 6.7 fps (아래 «Cirrus 13h · 평면 창 HV») · Trio64 HYBRID 504 · HV 502.
- SMM: 네이티브 없음 → smm.c 소프트웨어 길 · RSM 은 #UD exit (SMM 안일 때만 #UD 를 잡는다 — 늘 잡으면 Win9x 의 ARPL #UD 가 초당 ~400 번).
- §whpx-leaf: JIT 틈 리프 = 게스트 DR2/DR7 을 그 진입 한 번만 빌려 #DB 를 그때만 가로챔 (KVM §leaf-bound 의 짝 · 실제 틈 0 건이라 아직 안 밟힘).
- CPUID: 응답 (`cpuid_answer`) 의 APIC 비트는 실행 중 IA32_APIC_BASE enable 을 따른다 (§whpx-apic-cpuid — 빠졌을 땐 모든 HV 게스트가 APIC
  없이 PIC 모드로 돌았다).
- MSR: §whpx-mce (MC 뱅크 32 개를 KVM 처럼 — Hyper-V 는 뱅크를 #GP 로 답해 XP halmacpi 가 0x7E 무한 재부팅) · §whpx-gp-msr (AMD 호스트의
  Hyper-V 가 IA32_MISC_ENABLE 을 exit 없이 #GP 로 답함 → 보호 모드 · 페이징 꺼짐 동안만 #GP exit 을 켜 CPL 0 RDMSR/WRMSR 을 msr_emu 로 —
  안 하면 Debian 이 커널 시작 직후 트리플 폴트).
- 메모리: §whpx-hole-range (영역 구멍을 페이지 범위로 — Voodoo3 CMDFIFO 덫) · A20 별칭 (같은 호스트 메모리를 두 GPA 에) · TSC =
  `WHvX64RegisterTsc` (§tsc-mono · 오프셋 레지스터 없음 · 값을 직접 씀).
- **§r0-share — WHPX 는 프로세스당 메모리 매핑 파티션 하나** (둘째 파티션의 WHvMapGpaRange = 0x8007054f).  그래서 링 0 런타임 VM 은 게스트
  파티션의 **VP 1** (`whpx_r0_partition`) · 링 0 의 거울은 GPA = HVA + 2^46.  파티션 단위 설정 (CPUID exit 목록 · 예외 exit) 이 VP 1 에도 걸려
  링 0 루프가 CPUID 를 호스트 값으로 답한다.  게스트 파티션이 없으면 링 0 VM 은 제 파티션 (VP 0).
- 링 0 VM (`src/host/win/ring0_win.c`): 페이지 표는 47 비트를 1 GB 페이지로 항등 · GPA 는 실제 할당된 영역만 (`VirtualQuery` · 미사상
  exit 에서 붙이고 재실행) · 시스템콜 = VM 안 `syscall` → LSTAR 스텁 `out 0xF0` → 밖 스레드가 같은 NT 호출 재현 (왕복 11–14 µs) · GS = TEB
  (§wsite-decay 의 0x65 박기 → `JIT_WSEG`).  ★VM 안 `QueryPerformanceCounter` 는 멎는다 (Hyper-V 참조 TSC 페이지) → `rdtsc` + 보정값.
- §kick-once (12-10 리눅스) 의 «보낸 킥이 안 비워졌으면 또 안 보냄» 은 윈도우에서 뺀다 (`timer_timerfd.c` `_WIN32`) — 비웠다는 표시가 리눅스
  신호 드레인에만 있어, 첫 킥 뒤 모든 킥이 버려졌다 (Debian HV_ONLY 가 SeaBIOS 의 첫 BM DMA 에서 멈춤 · 100 ms 그물만 닿음).  `whpx_kick`
  자체가 `g_kick` 한 비트로 거른다.  공용 HV 런 루프 (§vm-quick · 12-10 리눅스) 는 WHPX 에서도 그대로 — XP xp-hd HV_ONLY 에서 콘솔
  `snap` → `engine jit` → `engine hv` (각각 메모장 · 그림판 열림) · 그 스냅샷을 새 판 시작에 불러와 이어짐 (12-15).
- **§whpx-fuse** (`io_fuse` · kvm.c §pit-fuse 의 짝): 단일 IN/OUT exit 뒤 8254 (40–43h) · RTC (70–71h) · 80h 의 단순 명령 (jmp $+2 · nop ·
  mov ah,al · mov al,ah · xchg · mov al,ib · mov ax,iw · pushfw+popfw · in/out ib · loop) 을 이어 실행.  WHPX 는 IO exit 에 명령 바이트를 안 준다 (`InstructionByteCount` 0) → CS:RIP 에서
  읽는다 (페이징이면 쪽마다 `WHvTranslateGva`).  Win98 p9x HV 바탕화면: `in40` exit 2 초에 1 340 → 0 · XP HV 바탕화면 (HAL 의 RTC 읽기
  `out 70h` · pushfw/popfw · `in 71h`): `in71` exit 0.  `WHPX_IO_FUSE=0` = 끔 · `WHPX_FUSE_DBG=1` (`=1k` = 커널 RIP 만 · `=p:e1` = 그 포트만
  · 못 이은 자리의 바이트도).
  실 Award (12-15): E1h (ISA 지연 포트 — KVM 은 coalesced) 도 이음 · 바이트는 RIP 앞 16 B 부터 (`out e1,al · loop $-2` 가 exit 낸 OUT 으로
  돈다) · `jcxz $+2` · `xchg bx,bx` · `mov al,bl` · `and ah,al` · `test/and/cmp al,ib` · `dec ah/bl` · `jz/jnz` (플래그 셈).  KBC 읽기 (60h ·
  64h) 는 exit 낸 IN 일 때만 출발점 — 이어 실행 중의 KBC 읽기에서 멈춘다 (폴 한 번에 exit 하나 · 실기보다 빨라지지 않음).  p65up5
  (`usb/u0-p65up5` · 빈 C:) HV 의 «PRESS A KEY TO REBOOT» 까지 16 → 10 s.  486 (`vli486sv2g` · SiS 471) 은 HV 로 못 뜬다 — 리셋 때 섀도
  attr 0x02 (ROM 읽기 · DRAM 쓰기) 라 E0000–FFFFF 가 MMIO 트랩이고 HV 는 거기서 명령을 못 가져온다 (`ffff0` · KVM 에도 그 길 없음 —
  리눅스 판은 안 봄 · 이 클래스의 정본 엔진은 JIT).
- **§fuse-call · §fuse-dac · §fuse-walk** (12-19 · §whpx-fuse 를 넓힘): 보호 모드 32 비트 코드 · 스택이면 이음이 `ret` · `call rel32` · `push` ·
  `jmp/jcc rel8` · `mov` (r32,r32 · r32,id · r,[esp+d8]) · `movzx r32,r/m8` (32 비트 ModRM · DS/SS · 한계 검사) · `inc/dec` · `add/sub/cmp r32,imm` ·
  `xor r32,r32` · `and eax,id` · `shl/shr/sar r32,cl` 을 지나 간다 (플래그는 CPU 대로 · 정의 안 된 것은 그대로).  링 3 도 CPL ≤ IOPL 이면.
  포트에 DAC 3C8 · 3C9 (레지스터뿐).  스택 쓰기는 `mem_write32` (JIT 쓰기 알림) · 한 번 돈 것은 버리지 않는다 («ret · push» 가 복귀 주소 칸을 덮음).
  ≤ 8192 명령 · ≤ 1024 IN/OUT.  쪽 걷기는 우리 손 (§fuse-walk · PAE 아님 · A/D 이미 선 항목만 · 나머지는 `WHvTranslateGva`) — `WHvTranslateGva` 는
  하이퍼콜이라 이음 하나가 ~100 µs 였다 (명령마다 30 번) · 판 안에서 쪽 4 개씩 기억.  `WHPX_FUSE_CALL=0` = 끔.
- **§vbe-dirty 짝**: `kvm_backend_vram_dirty/log` = LFB 조각만 `TrackDirtyPages` 로 매핑하고 `WHvQueryGpaRangeDirtyBitmap` (§dl-interest 와
  같은 길).  XP HV (Bochs VBE 640×480) 정지 바탕화면 10 초 600 프레임 중 ~94 % «없음» · `VBE_DIRTY_CHECK=1` 누락 0.  §vd-burst 문턱은 리눅스 값
  그대로 (바쁜 화면에서 안 잼).
- **§whpx-split** (★12-15 기본 켬 · 머신의 Setup ▶ Engine ▶ Hypervisor APIC (`[execution] hv_apic`) = Off 면 끔 — XP 실험 ini 는 다
  `hv_apic = off` (사용자 12-15: 윈도우에서 XP 는 분할 밖 · 리눅스는 그대로) · `WHPX_SPLIT=0|1` 이 이긴다 ): LAPIC 머신의 HV 엔진에서 로컬 APIC = 하이퍼바이저 xAPIC
  (`LocalApicEmulationMode` = XApic · P4 CPUID 에 x2APIC 없음).  넘김 = `Get/SetVirtualProcessorInterruptControllerState2` (4 KB 쪽의 앞
  1 KB = KVM_GET_LAPIC 과 같은 꼴) · IOAPIC/MSI = `WHvRequestInterrupt` · 8259 = `PendingEvent` ExtInt (+ HaltSuspend 풀기) · 레벨 EOI =
  `ApicEoi` exit → `ioapic_eoi`.  HLT 는 하이퍼바이저 안 — 미터의 «쉼» = 긴 진입의 벽시계 − 스레드 사이클 (`QueryThreadCycleTime` ·
  WHPX 의 런타임 계수기는 잔 시간도 센다).  VAPIC 은 끈다 (TPR 기록 짝 없음).  파티션 속성이라 머신을 알아야 해서 윈도우는 VM 전역 초기화를
  SETUP.INI 뒤로 (`vmm_main.c`).  하이퍼바이저 APIC 타이머 클럭 = 200 MHz (`WHvCapabilityCodeInterruptClockFrequency` · 이 PC).
  ★잰 것 (Debian `v1-blk-debian` · dd 4k direct 50 000 블록 · 한 부팅에 세 번 · 쉼 = 로그인 뒤 30 초 VMM 프로세스 CPU · 12-15):
  | | dd MB/s | 쉼 CPU (30 s) |
  |---|---|---|
  | HV_ONLY 끔 (두 판) | 49.7 · 52.2 · 52.0 / 50.5 · 52.0 · 52.3 | 37.98 · 38.05 |
  | HV_ONLY 켬 (두 판) | 67.0 · 69.5 · 68.4 / 68.2 · 70.2 · 69.8 | 37.70 · 37.91 |
  | HYBRID 끔 (두 판) | 36.5 · 37.4 · 35.8 / 50.0 · 50.9 · 51.6 (판정이 판마다 다름) | 38.66 · 37.47 |
  | HYBRID 켬 (두 판 · 아래 고침 뒤) | 60.0 · 66.2 · 66.8 / 64.5 · 65.8 · 67.0 | 38.02 · 38.50 |
  HYBRID + 분할은 처음에 못 떴다 (같은 파티션의 VP 1 = JIT 링 0 VM · §r0-share) — ⓘ xAPIC 에뮬이면 VP 1 이 «INIT/SIPI 대기» 로 태어나
  JIT 첫 호출이 안 돌아옴 (`JIT_ONLY` + 분할도 멈춤) → `ring0_win.c` 가 InternalActivityState 를 0 으로 · ⓘⓘ HV 구간의 SeaBIOS AP 깨우기
  («자기 빼고 모두» INIT·SIPI) 가 VP 1 을 리셋 (#GP · 실모드 코드의 포트 exit) — VP 1 의 APIC 를 꺼도 받음 → `X64ApicInitSipiExitTrap` 으로
  우리에게 오게 하고 버린다 (게스트 CPU 하나 · lapic.c 와 같음).
  XP 쪽 (분할 밖에 두는 까닭): 분할은 `VAPIC=0` (§vapic 의 TPR 기록에 짝이 없다) 이라 XP HAL 의 TPR 접근 (분할 끈 `VAPIC=0` 판에서
  `fee00080` exit 2 초에 15–17 만) 이 하이퍼바이저 안 xAPIC 에뮬로 간다 → xpwork `[hyb-meter]` busy 10.87 → 15.90 s.  KVM 식 TPR 기록
  동기는 하이퍼바이저가 VP 가 도는 중에 인터럽트를 넣으므로 IRQL 을 어길 수 있어 안 옮김.  (32 비트 2000 · 7 도 같은 HAL 꼴일 것 — 안 봄.)
  덜 본 것: 하이퍼바이저 안에서 자는 VP 를 우리 장치 타이머가 깨우는 cancel (Debian 쉼 `uhci_frame_tick` 1 kHz 로 초당 ~1 650 — 쉼 CPU 는
  위 표대로 차이 없음) · HYBRID 의 APIC 타이머 클럭 차이 (하이퍼바이저 200 MHz · `lapic.c` 는 cpu_clock 버스 — Debian HYBRID 는 돎).
- 디스크 (12-15 확인): §blk-wb — Debian `v1-blk-debian` HV_ONLY 에서 `/dev/vda` 에 64 MB 를 `oflag=direct` 로 쓰고 (395 MB/s · 게스트엔 바로
  완료) `iflag=direct` 로 읽은 sha1 이 같고 · 다시 띄운 판 (`--keep`) 에서도 같다.  읽기 전용 이미지 (`attrib +R`) = `[disk] … read-only` ·
  게스트는 WRITE DMA/SECTOR(S) 에 ABRT (I/O 오류 — «쓴 척» 안 함).
- 진단: `WHPX_STAT=1` (exit 종류별 수 · exit 자리 상위 10 · 킥 출처 `bspq=`/`kick=` 함수 주소 → `llvm-nm osa-vmm-debug.exe`) ·
  `WHPX_PROF=1` (exit 하나의 몫) · `WHPX_XBDBG` · stderr 는 `build/win/wbox/err`.
- 한계 (할 일 아님): coalesced MMIO · sync regs 없음 — exit 하나가 KVM 보다 몇 배 비싸다 (~6–10 µs).  Mode X 평면 쓰기 = MMIO exit ~3.3 만/s.

- **§whpx-doorbell — 해 보고 접음** (12-15 · 코드 없음): virtio-blk 의 modern 알림 자리를 `WHvRegisterPartitionDoorbellEvent` 로 등록하고
  스레드 하나가 이벤트를 기다려 장치 잠금 아래 `notify` 를 부름.
  - API (19045): `Length` 4 · 맞춤 플래그 0 은 E_INVALIDARG · `Length` 0 · 플래그 0 은 받음.  GPA 쓰기만 (레거시 I/O 포트 알림은 못 받음).
  - 잰 것 (`p4/v1-blk-debian` · HV_ONLY · 분할 켬 · dd 4k direct × 3): doorbell 52.4–54.7 MB/s (한 판) · 등록이 거절된 앞 빌드
    (= vCPU 가 처리) 67.5–70.2.  느려진 까닭은 안 가름 — 짐작: 요청이 하나씩이라 스레드 깨우는 지연이 아낀 exit 보다 큼.  같은 빌드에서
    끈 대조는 못 얻음 (아래 멈춤) · 큐가 깊은 부하 · HYBRID 는 안 잼.
  - ★같은 날 호스트 윈도우가 통째로 멈춤 (전원으로 재시작 · Kernel-Power 41 · 버그체크 0 · 덤프 없음).  그때 돌던 것은 doorbell 을 끈
    (`WHPX_IOEVENT=0` · 등록 0 번) 대조 판 — 로그 끝 17:36:55 (부팅 중).  앞의 두 판은 doorbell 을 등록한 채 끝났다.  원인 모름: 등록이
    하이퍼바이저에 남은 것인지 · 분할 모드인지 · PC 인지 안 가름 (이 PC 는 2026-03 에도 같은 기록 다섯 번).
  - 다시 한다면: JIT 창 안의 HV 리프 걸음 (한 명령) 이 알림 자리에 쓰면 스레드가 창 도중에 깨는 구멍 · HV → JIT 넘김에서 처리 중인 알림
    비우기도 풀어야 한다.

- **Win98 메모장 ×40 ↔ 리눅스** (12-15 · 같은 PC · `win98/xb-w98v` · `scen/w98-notepad.txt` · 새 디스크 사본 · 게스트가 잰 중앙값 ms · 시계
  호스트/게스트 0.994–1.006 · 빌드는 리눅스 판과 다름 · 리눅스는 격리 코어 · 마스터는 공유 볼륨의 12-09 판):
  | | 윈도우 | 리눅스 (12-11 · 12-13 · BENCH-COMPARISON) |
  |---|---|---|
  | HV_ONLY | 12.6 · 12.9 · 12.9 | 커널 PIT 9.4–9.8 · 커널 PIT 없이 §pit-fuse 10.3 · 11.3 · 10.7 |
  | HYBRID | 11.2 · 11.1 | 9.5 · 9.7 |
  | JIT_ONLY | 92 (· 97 `VCPU_PRIO=0`) | 73–83 |
  메모장 구간 exit (2 초에 창 ~2 번 · `WHPX_STAT=1` — 아래 «오염» 판에서 센 수): `out43` 가만있을 때 ~1 475 → ~1 760 = 창 하나에 카운터 0
  읽기 ~140 번 (§whpx-fuse 로 읽기당 exit 1 번).  exit 하나 6–10 µs 로 셈하면 ~0.8–1.4 ms — 리눅스 커널 PIT 판과의 차 ~3 ms 의 일부 (셈) ·
  나머지는 안 가름.  WHPX 에는 커널 PIT 가 없어 그 exit 은 더 못 없앤다.  하니스 · 판 기록 = `build/win/osab-win/` (커밋 안 함).
- ★**§pin-prio** (12-15 · `cpu_pin_win.c`): 고정된 vCPU 스레드는 **다른 프로그램**이 그 코어를 쓰면 옮겨 가지 못하고 그쪽 퀀텀 (2 × 15.6 ms) 을
  기다린다.  코어 하나를 꽉 쓰는 프로세스 (시험 중 남은 `find`) 가 있던 Win98 JIT_ONLY 판: HLT 대기의 5–19 % 가 16.7 ms 넘게 늦게 깸 (최대
  ~33 ms) → 페이서의 빚 상한을 넘어 탕감 → 밀린 PIT 엣지가 합쳐짐 → 게스트 시계 10–17 % 느림 (HV · HYBRID 는 §pit-reinject 가 보충해 맞음).
  같은 조건: `VCPU_PIN=0` 0.996 · `OSA_TIMER_SPIN=0` 1.161 (무관) · vCPU 우선순위 +1 (ABOVE_NORMAL) **1.008** → 기본으로.  바쁜 프로세스가
  없으면 예전 우선순위도 1.003.  `VCPU_PRIO=0` = 예전.
- ★**§pt-prio** (12-20 · `compat.c` `osa_thread_drawing`): 3D 패스스루의 그리기 스레드 (`osa-mesa` · `osa-glide`) 를 보통보다 한 단계 위로.  게스트가 호출마다
  그 스레드를 기다리는데, vCPU · 휠이 코어 둘을 갖고 남은 둘에서 다른 프로그램과 같은 우선순위로 다퉜다.  0.3 초마다 프로세스 몇 개를 띄우는 셸 루프만으로
  끊겼다 (XP · HV · Quake 2 800×600 · 2200G · 병합 전부터).  한 판 안에서 우선순위만 번갈아 바꿈 (5 초에 33 ms 넘은 장): 그대로 5–17 · 그 스레드만 +1 0 · 우리 스레드 전부 +1 0–2.
  같은 부하, 고친 빌드 ↔ `PT_PRIO=0`: OpenGL 0–1 ↔ 6–9 장 · 제한 없음 156–162 ↔ 135–139 fps · Glide 59–60 (보인 것 58–59) ↔ 55–56 (50–52) fps · JIT_ONLY 둘 다 59 (0 ↔ 0–1 장).
- ★**§r0-qpc** (12-30 · `ring0_win.c` `hv_clock_page`): 링 0 VM 안에서 `QueryPerformanceCounter` 를 부르면 영영 안 돌아왔다.  ntdll 이 읽는 Hyper-V
  시계 페이지는 하이퍼바이저 것이라, 비추기 (`WHvMapGpaRange`) 는 성공하는데 첫 읽기가 끝나지 않는다 (exit 없음 · 취소는 먹지만 다시 들어가면 같은 자리).
  우리 시계는 TSC (§win-clock) 라 안 걸렸고, winpthreads 의 시간 제한 대기가 안에서 부른다 — Voodoo 명령 큐가 꽉 찰 때 (Win98 Test Drive 6 의 로고).
  그 상태에서 앱을 끝내자 윈도우 전체가 멈춤 (버그체크 133h · 한 번; 취소를 몇 번 넣은 뒤 끝낸 판은 멀쩡).  고침: 그 자리에 0 으로 찬 페이지 → ntdll 이
  시스템콜로 간다.  `JIT_RING0=selftest` 에 줄 추가.  찾은 법: 전체 덤프 + `r0_watchdog` (R0_WD=1).
- ★**§wheel-core** (12-19 · `cpu_pin_win.c`): 타이머 휠 스레드도 코어 하나에 고정하고, 우리 다른 스레드의 **선호 코어**는 그 코어 밖으로 옮긴다.
  DOS Cirrus Doom2 HYBRID 에서 소리와 화면이 같이 50–700 ms 멈춤 (사용자가 들음 · 한 판에 몇 번 · PC 의 다른 부하에 따라 들쭉날쭉).
  WPR CPU 기록: 오디오 일꾼 (우선순위 13) 은 제때 깨워졌는데 80–180 ms 동안 «실행 가능» 으로만 머묾.  그 선호 코어 = TIME_CRITICAL 휠이
  §win-timer-spin 으로 도는 코어 (15 > 13 · 못 밀어냄) 였고, 다른 코어들은 Defender 등 (우선순위 8–9) 이 쉬지 않고 돌았다.  윈도우는 깨운
  스레드를 선호 코어 대기열에 두고 다른 코어의 낮은 스레드를 밀어내러 가지 않는다.  다른 코어는 일감이 떨어져야 가져간다.  present 틱도 같은 식.
  번갈아 돈 판: 예전 30 ms+ 끊김 25 · 10 번 (최대 186 · 238 ms) · 고침 0 · 0 · 속도 같음 (581–588 realtics).  `WIN_WHEEL_CORE=0` = 예전.
  ★측정 함정: 판 전에 PC 에 바쁜 프로세스가 없는지 본다 (시간 초과로 백그라운드로 넘어간 내 명령도).

### HYBRID 를 WHPX 에서

- **vCPU 클럭 하한 (§vcpu-uclamp 의 짝) — 필요 없음 (12-18)**: «균형 조정» 전원 구성 · 2200G · Win98 메모장 ×40 HYBRID 동안 vCPU 코어 (3) 의
  `% Processor Performance` 평균 87–88 % (일하는 표본 40 개) — 리눅스 schedutil 처럼 최저 클럭에 머물지 않는다.  vCPU 스레드의 EcoQoS 끄기
  (`SetThreadInformation(ThreadPowerThrottling)`) 를 켜고 끈 판: 중앙값 11.1 · 10.4 ↔ 11.2 · 10.7 ms · 클럭 87 ↔ 88 % → 넣지 않음.  창이 뒤로
  갔을 때 · 노트북 (절전 구성) 은 안 잼.
- **§fx-whpx (12-18)** — §rt-either · §fx-openj · §fx-eager 를 윈도우에서도 기본으로 (§kpit-win 과 같은 칸: `HYB_RT_NET=2 · OPENJ 1 · EAGER 150 µs ·
  JMIN 900 µs` — WHPX 에는 커널 8254 가 없어 그쪽 걸림돌이 처음부터 없다).  2200G · 박스 러너 · HYBRID: Cirrus Quake demo1 153 · 147 · 150 →
  171 · 168 · 175 fps (JIT_ONLY 188) · Trio64 Quake 503 · 509 → 515 · 561 · Cirrus Doom2 demo3 576 · 579 → 565 · 574 realtics · Win98 메모장 ×40
  10.9 · 11.0 → 10.9 · 11.0 ms.  노브로 예전 값: `HYB_RT_NET=1 HYB_FX_OPENJ=0 HYB_FX_EAGER_US=0 HYB_FX_JMIN_US=0`.

- 더티 조회 (`WHvQueryGpaRangeDirtyBitmap`) 는 범위에 비례 (~4.2 µs + ~45 ns/쪽) → JIT 이 볼 페이지 구간만 묶음 간격 128 로 조회
  (§dl-interest · 간격은 최적 근처 — §dl-gapstat).  `[hyb-dirty]` = 준비 (조회) · 알림 (쪽마다 JIT 처리) 으로 나눔 (§dl-split).
- **§hyb-rt (12-07 · 사용자 (d))**: HV→JIT 은 2× 창의 손해가 이어지는 창들에 쌓여 왕복 비용 C_rt (늘 잼 · 1/8 이동 평균) × 2 에 닿아야
  넘어감.  윈도우 C_rt ~0.79 ms → XP xpwork 왕복 1 555 → 587 · busy 11.8 → 10.9 s · XP 부팅 로고 지우기 HV_ONLY ~200–290 ms (줄 이동 보임)
  → HYBRID < 80 ms.  왕복이 싼 호스트 (리눅스 C_rt ~185 µs) 는 예전처럼 첫 창에서 넘어간다.  `HYB_RT=0` = 예전.
- §hyb-tpr: 썽크 길도 TPR 패치 가능 접근을 걸러 HV 추정에서 뺀다.  Voodoo 상태 폴링은 엔진과 무관하게 FIFO 스레드가 길이를 정한다
  (한 번 ~0.8 ms) — JIT 쪽 «HV 였다면» 추정은 폴링 한 번에 ~65 배 부풀어 있다 (`BNS_POLL_STATS` · `HYB_THUNK_PAGES`).
- 지금 수 (XP xpwork 150–260 s busy · 새 디스크 · `HYB_METER=1000` 창의 busy 합 · 12-15): HV_ONLY 11.72 · 11.97 · 10.87 · 11.38 (평균 11.49) ·
  HYBRID 12.51 · 11.11 · 12.13 (평균 11.92) · JIT_ONLY 29.4 s (12-08).  한 모드 안의 흔들림 (0.5–1 s) 이 두 모드 차이 (0.4 s) 보다 크다 —
  «HYBRID 가 HV_ONLY 보다 느림» 은 가를 수 없다.  (첫 HYBRID 판의 HV 구간 MMIO +7.2 만 = 거의 Voodoo3 상태 읽기 `e6000000`.)
- KVM 가정 둘: §fx-shared 의 `HYB_FX_OUT_NS` (5 µs · 리눅스 값) 는 `HYB_FX_HDL≥2` 일 때만 쓰인다 (기본 1 — 윈도우에서 판정에 안 들어감) ·
  §fx-pfwarm 의 폴트 수는 WHPX 에선 0 (KVM pf_fast 개념).

### §whpx-ramfifo — Voodoo3 CMDFIFO 를 RAM 으로 (WHPX · ★12-08 리눅스 KVM 도 기본 · `OSA_RAMFIFO=0` = 도려냄)

**왜** — WHPX 엔 coalesced MMIO 가 없어 CMDFIFO 쓰기가 dword 마다 exit (~10 µs · XP xpwork HV_ONLY busy 의 ~65 %).  리눅스 KVM 의
coalesced 링도 쓰기마다 커널 트랩이라 리눅스도 기본으로 (HV_ONLY 11.0 → 7.4 s).

**LFB 와 다른 점** — LFB 쓰기는 «내용» 만 남기고, CMDFIFO 쓰기는 «주소 X 에 썼다» 는 사건이기도 하다 (86Box `banshee_write_linear_l` →
`bcore_lfb_written`: hole counting `amin`·`amax`·`holecount` → `cmdfifo_depth_wr` · FIFO 스레드 깨움).  도려내기 모드는 고리 페이지만
선형 창에서 도려내 MMIO 로 붙인다 (`banshee_lfb_carve`).  RAM 으로 붙이면 내용은 남고 사건이 사라진다 — 그 사건을 «게스트가 칩 상태를
볼 수 있는 지점» 직전에 몰아서 되살린다.

**성립 근거** — 게스트가 엔진의 진행을 보는 길은 ① Voodoo 레지스터 읽기 ② 엔진이 그린 VRAM 을 선형 창으로 (실기에서도 먼저 idle 을
기다림 = ①) ③ 화면 (우리 표시 틱).  ∴ ①의 직전에 그사이 써진 워드를 순서대로 hole counting 에 넣으면 게스트가 읽는 값은 같다.
달라지는 것은 엔진이 일을 받는 시점뿐.  동기화는 늘 vCPU 가 멈춘 상태 (exit · JIT 의 장치 호출) 에서 — 게스트의 모든 저장이 메모리에 있다.

**표식값 (poison)** — 엔진이 고리 워드를 소비하면 (`cmdfifo_get`) 그 VRAM 워드를 `RF_POISON` 으로 덮는다 → 게스트가 다음 바퀴에 무엇을 쓰든
(같은 값을 다시 써도) 달라 보인다 (지난 내용 비교 · 페이지 더티 로그로는 «같은 값 다시 쓰기» 를 못 본다).  고리 안 · JSR 아님 · AGP 아님
인 워드만.  순서: 읽고 → 표식 → `depth_rd++` (TSO).

**동기화 (`bcore_ramfifo_sync`)** — 시작점 = 밀린 워드 0 이면 엔진의 다음 읽기 위치 (JMP 목적지) · 아니면 `amax + 4` (드라이버는 고리
중간에서도 JMP → base 를 쓴다) · 고리 끝에서 멈춤 (엔진은 JMP 로만 돈다).  빈 자리 수만큼만 보고 (JMP 로 건너뛴 꼬리 포함 계산),
표식이 아닌 워드 = 새로 써진 것 → `bcore_lfb_written(addr)`.  표식을 만나면 늘 멈춘다 — 뒤에 써진 워드를 둔 채 같은 자리가 게스트 시간
50 ms 넘게 안 메워질 때만 그 표식을 게스트 데이터로 본다 (패킷 몸을 먼저 쓰고 머리를 나중에 쓰는 구멍이 있다).
**동기화 지점** = Voodoo 레지스터 공간 읽기·쓰기 (3D LFB · 텍스처 창 포함) · I/O 리맵 포트 · BSP 타이머 1 ms · 스냅샷 저장 직전.

**켜기** — 고리가 켜지거나 base/size 가 바뀌면 고리 전체를 표식으로.  모드 = `kvm_backend_ram_cmdfifo()` · 엔진 (HV · JIT) 과 무관 —
JIT 도 같은 RAM 고리를 쓴다 (HYBRID 전환 사이에 모드가 안 바뀐다).

**엔진이 고리에 쓴 것 (12-08)** — 고리는 VRAM 이라 2D 엔진의 목적지가 거기 떨어질 수 있다 (XP 3dfx 드라이버가 S3 에서 깬 뒤 1024x4079 로
VRAM 을 지우며 고리를 덮음 → 0 이 명령 만 개 → STOP 0xEA).  블리터 목적지가 고리 안이면 `osa_rf_engine_dst` 로 범위를 표시 (그동안
동기화는 그 앞에서 멈춤) · 명령 끝에 `osa_rf_engine_settle` 이 빈 자리 중 아직 엔진 값 그대로인 워드만 표식으로 되돌린다.
남는 틈: 게스트가 엔진 값과 같은 값을 엔진이 지나간 자리에 쓰면 잃는다 · 배치의 마지막 워드가 우연히 표식값이면 다음 쓰기까지 엔진이
못 받는다 (2^-32).

**스냅샷** — 저장은 진행 중 패킷을 처음부터 다시 읽게 되돌린다 → 그 패킷에서 이미 표식으로 덮은 워드를 되살려 (되돌림 기록 · Banshee 길은
`banshee_snap_vram`) 저장하고 다시 덮는다.  불러온 뒤 `osa_rf_after_load` (빈 자리 표식 + 옛 세계의 엔진 쓰기 표시 · 구멍 시계 버림) ·
불러오기는 VRAM 을 넣기 전에 옛 FIFO · 렌더 스레드를 세운다 (`banshee_snap_load_fence`).  표식 없는 스냅샷 (도려내기 모드) 도 된다.
§snap-complete (공용 · `vcpu.c`): 스냅샷 안전 지점이 HV 의 IO/MMIO/MSR exit 바로 뒤면 명령을 먼저 은퇴시킨다 — 안 하면 불러온 레지스터 위에
옛 세계의 읽기가 끝났다 (Q2 위로 복원 8 번 중 1–4 번 오류 · XP 재시작 → 24 번 0).

## 하니스 · 실험

- **§wbox — 박스 러너 실험은 `tools/wbox.sh`** (사용자 경로 그대로: 관리자 → Start → box_prepare → re-exec).
  `wbox <ini>` = 그 머신을 ini 대로 새로 만들고 (`make-install-dir.sh --no-kernel --no-assets` → `build/win/box`) 관리자 → Start ·
  `wbox <ini> <ini> …` = 모두 넣고 목록에서 · `wbox` = 관리자만 · `--keep` = 있던 상태 그대로.  머신 이름 = ini 경로
  (`msdoskr/trio64/bench.ini` → `msdoskr-trio64-bench`).  `wbox make <이름> <ini>` · `start [<이름>] [secs]` · `shot` · `key '<지시>'` ·
  `wait <정규식>` · `stop` · `alive`.  re-exec 마다 새 프로세스라 `OSA_RUN_TAG` (이벤트 `Local\osa-shot|key-<태그>`) · `OSA_PIDFILE` 로 판을 쥔다.
  `WBOX_ENV="\$env:X='1';"` = 실행 노브 · `WBOX_INSTALL` = 다른 설치 폴더 · `WBOX_EXE` = debug exe.
  ★`wbox make <이름>` 은 그 이름의 머신을 ini 대로 다시 만든다 (C: · SETUP · CMOS 초기화) — 사용자가 쓰는 머신 이름에 쓰지 않는다.
- **§box-lib (12-08)** — `wbox <ini>` 는 그 ini 의 라이브러리 디스크도 붙인다 (`tools/win-lib-disks.sh` · wnew 와 같음): doskit · winkit =
  이미지 + `:cow` 덧씌우기 (`build/win/wbox/lib/<머신>/`) · media CD = 데이터 볼륨의 원본 폴더 (§folder-vol).  목록은 `build/win/wbox/lib/<머신>.env`
  → 관리자에 `OSA_BOX_LIB_DISKS=<머신>=<목록>;…` · `OSA_FOLDER_VOLUMES` · `OSA_MEDIA_OVERLAY_DIR` → Start 때 그 머신 몫만 `KVM_HOST_DISKS` 끝에
  (`ui_manager.c box_lib_disks` · 머신 슬롯은 identity 로 찾는다).  제품 경로 (바로가기) 엔 이 변수가 없다.
- **§wnew — 윈도우의 `make new` = `tools/wnew.sh <ini>`** (관리자 없이 VMM 을 run 폴더에 바로): `build/run/<키>/` (make-machine-dir.sh ·
  `RUN_GUEST_COW=1`) · 라이브러리 (`tools/win-lib-disks.sh`) · 로그 `<run>.log`.  `--keep` = KEEP=1 · 뒤의 `VAR=val` = 노브.  wnew 판을 wbox
  shot/key 로 몰려면 `OSA_RUN_TAG=wbox SHOT_PATH=… KEY_PATH=… OSA_PIDFILE=…` 를 노브로.
- **§folder-vol** — Picker 전용 라이브러리 (kind = media: GPT + ext4 — 윈도우가 못 읽음) 는 이미지 대신 원본 폴더 (`experiments/lib/<이름>/` →
  데이터 볼륨 정션) 를 그 볼륨으로: `config.py folder-volumes <ini>` 가 `OSA_FOLDER_VOLUMES=<guid>|<레이블>|<폴더>` 를 낸다 (GUID 는 이름에서 계산 — 구운 이미지 필요 없음) →
  fs/volume.c 가 같은 볼륨으로 등록 (`gpt:<guid>:/…` 참조 그대로 · 루트의 `__*` 숨김 · 쓰기는 덧씌우기).  차이: 마지막 굽기 뒤 폴더를
  고쳤으면 윈도우는 고친 것을 본다.  MSYS2 에 `dosfstools` 필요.
- `~/opt/bin`: `osa-run` · `wprun` (VMM 을 머신 폴더에 직접 · prun 대역) · `wtcpu` (클래스 JIT 레그) · `wtcpu-cmp` (골든 대조 · 골든 =
  데이터 볼륨 `OSA-enviroments/genpack/tcpu/*.g.log`).
- **창 없이 돌리기** (사용자 화면 · 입력을 안 건드림): `WBOX_ENV="\$env:SDL_VIDEODRIVER='dummy';"` — Manager · Setup · 게스트의 `wbox key` · `shot` 이 그대로 된다.  안 되는 것: 창 · GL · 마우스 잡기 · POST 동안의 `shot`
  (그때는 `SDL_VIDEO_DUMMY_SAVE_FRAMES=1` 이 작업 폴더에 창 그림을 프레임마다 BMP 로 쓴다 — 1 분에 2 GB · `PRESENT_PERIOD=1000000` 을 같이 주면 초당 한 장).
- `SETUP_WIDTH_CHECK=1` = Setup 들어갈 때 넘치는 이름 · 값 · 선택지를 `[setup-width]` 로 (DESIGN-SETUP-LAYOUT §2.1).
- 함정:
  - 관리자 창 위에 실제 마우스 커서가 있으면 커서가 움직일 때 목록 선택이 따라간다 — 키 조작이 덮여 엉뚱한 머신이 Start 된다.
  - 헤드리스 `key ret` 는 Win98 로그온 창에서 안 먹는다 (마우스로).  `mmove` 큰 값은 XP 가속으로 튐 — ±50 안 짧은 걸음으로.
  - wprun 키 이름: `ctrl esc` (`key ctrl esc` 는 없는 이름이라 무시).  prun/wbox `cmd` 는 255 자에서 잘린다.
  - 창 캡처: CopyFromScreen 은 화면 밖 몫이 엉뚱 · PrintWindow 는 GL 창에서 옛 그림 — 카드 그림 판정은 `SHOT_SRC=c1` 등 VMM shot 으로.
  - 사용자 판과 겹치지 않게 — 같은 exe · 같은 install 폴더를 쓴다.

## 호스트 백엔드 · 장치

- **소리**: WASAPI (`host/win/wasapi.c` · ALSA 계약 그대로 · 이벤트 구동 · 입력 포함 · `AUDIO_DEVICE=null` 시계 싱크 · `AUDIO_WAV`).
- **입력**: SDL · 원시 마우스 = Raw Input · Win · Alt+Tab 잡기 = 저수준 키보드 훅.  §win-break: Ctrl+Pause 는 «Break» (E0 46) 로 오고 SDL2 는
  ScrollLock 으로 넘긴다 → SDL 메시지 훅이 Pause 로 kbd_dev 에 넣는다 · Ctrl 을 먼저 떼면 그 뗌이 VK_PAUSE 로 온다 (9aa25af6).
  `KEYLOG=1` 은 로그로 (stderr 한 줄이 25–50 ms 라 이벤트 펌프를 막았다).
- **타이머 휠 (§win-timer-spin)**: 윈도우 대기 타이머는 기한보다 1–3 ms 늦게 깬다 → 주기 ≤ 2 ms 인 게스트 시계 엔트리가 살아 있는 동안 휠
  스레드는 잠들지 않고 시계를 돌며 기다린다 (`OSA_TIMER_SPIN=0` = 끔 · `TIMER_LAT=1`).  휠 스레드 = `THREAD_PRIORITY_TIME_CRITICAL`.
  §pin-order: vCPU 고정은 나머지 스레드를 먼저 그 코어에서 빼고 묶는다 (반대면 부팅 전 2–5 s 검은 화면).  큰 페이지 (§win-huge): 권한은 잡지만
  이 PC 는 물리 메모리 조각남으로 2 MB 하나 넘게 실패 → 4 KB.
  ★§win-spin-late (12-30): 1–3 ms 늦어도 되는 짧은 타이머는 `timer_set_nospin` 으로 헛돌기에서 뺀다 — SB16 스트림 1 ms 눈금 (블록 ≥ 8 ms 일 때만 ·
  `SB16_SPIN=1` = 예전) · Hybrid 의 판정 1 ms 창 (`HYB_FX_SPIN=1` = 예전).  소리가 나는 동안 늘 코어 하나를 TIME_CRITICAL 로 돌려, 4 코어 PC 에선
  Voodoo 스레드 셋이 남은 두 코어에 몰렸다 (JIT_ONLY 는 게스트 타이머를 vCPU 가 발화해 안 걸렸다).  Win98 Test Drive 6 출발선 (Ryzen 3 2200G ·
  같은 주행에서 번갈아): Hybrid 18.7 → 27.3 · JIT_ONLY 26–28 새 그림/s · 소리 구멍 0 · 잃은 블록 IRQ 0 (`SELFCHECK=1`).  Super Tetris (Win98 · Hybrid · 예전에 소리가 깨졌던 곳) = 사용자가 들어 보고 문제 없음.  도스: Heretic · PCPBench 같음 ·
  Quake 1 000 → 1 050.  CT5880 (XP) 의 1 ms 눈금은 그대로 — BM98 은 헛돌기를 꺼도 19–20 이라 원인이 아니다.
  ★§wheel-vcpu (2027-01-01 · `compat.c` · `jit_plan_run.inc` `wheel_watch_arm`): Hybrid 가 JIT 으로 도는 동안은 헛돌지 않는다 — 어차피 쉬지 않는 vCPU 가
  사이클 예산을 «남은 시간의 3/4» 으로 걸어 1 ms 마감 전에 여섯 번쯤 C 로 돌아와 시계를 보고, 때가 되면 자고 있는 휠을 깨운다.  3 ms 이어서 JIT 이면
  맡고, HLT · HV 로 갈 때 돌려준다.  주기 0.5 ms 미만 (도스 게임의 IRQ0 샘플 DAC) 은 예전처럼 헛돈다.  `WHEEL_VCPU=0` = 예전.
  까닭: 게임이 켠 PIT 1 ms 때문에 휠이 코어 하나를 다 써 Voodoo 스레드 셋이 두 코어에 몰렸다 (JIT_ONLY 는 vCPU 가 마감을 쥐어 안 걸렸다).
  Win98 Quake II (Voodoo2 · 윈도우 10 · Ryzen 3 2200G · 4 코어 · timedemo): Hybrid 끔 28.8–30.0 → 켬 54.0–54.4 fps · JIT_ONLY 55.4–56.2.

  ★§late-tick (2027-01-01 · `audio.c` · `audio_out.c` `aout_backlog` · `compat.c` `osa_thread_sound`): 같은 장면에서 소리가 끊겼다 — HDMI 로 녹음한 441 Hz 톤에
  45 초 동안 구멍 48–84 곳 (80–190 ms) · 장치가 바닥난 것 32 번.  소리 틱 (4 ms) 이 3D 카드의 그리기 스레드 셋에 밀려 최대 65 ms 늦었고, 늦은 틱은 4 ms 분만
  쓰고 나머지를 버려 여유분 (80 ms) 이 늦을 때마다 깎였다.  이제 ① 늦은 틱은 그 사이 게스트가 만든 소리를 바로 넘긴다 (모든 플랫폼 · `AUDIO_LATE=0` = 예전) ② 윈도우에서 소리
  스레드는 가장 높은 우선순위 (타이머 휠과 같음 · `SOUND_PRIO=0` = 예전).  구멍 48 → 0 (둘 다 켬 두 번 · 하나씩만 켜도 0) · fps 그대로.  리눅스에서 코어를 일부러 채운 판: 17 → 0.
  ★재는 법: 게스트의 `SNDREC32 /play` 로 톤 · 저쪽 HDMI 를 녹음.  ALSA `null` 출력으로 재면 안 된다 — 대기량을 늘 0 으로 답해 0.22 초마다 9 ms 가 빈다 (시험 출력에서만).
  대가 (`TIMER_LAT=1` · 2 초에 ~6 700 번): 50 µs 넘게 늦은 넘김 0 → ~6 % · 0.5 ms 넘게 0 → ~1 %.
- **디스크**: 이미지 = 파일 · 패스스루 (§win-box) = 관리자 Start → `osa-install box-check` (osa-disks 가 붙인 이미지는 떼고) → 디스크마다 UAC 로
  `osa-install open-disk` (★Start 마다 묻는다) → 도우미가 볼륨을 FSCTL_LOCK_VOLUME + DISMOUNT (열린 파일 있으면 거절 · 윈도우가 든 디스크는 늘
  거절) · 핸들을 관리자에 상속 복제 → `KVM_HOST_DISKS=\\.\PhysicalDriveN:h=…:v=…` → 관리자로 돌아오면 닫아 볼륨이 돌아간다.  ★리눅스와 다른 정책
  (11-26 사용자): 드라이브 문자 붙은 볼륨을 거절하지 않고 잠그고 내린다.  Setup 의 이 컴퓨터 디스크 목록 = 읽기 권한 없이 식별값만 (§win-pick).
- **Picker** (§win-picker): 호스트 볼륨 = 드라이브 문자 볼륨 (식별값은 리눅스와 같은 파티션 GUID / MBR 서명+번호 · 패스스루 디스크는 뺌) ·
  파일 접근 = `host/win/posix_host_win.c`.
- **네트워크**: slirp (MSYS2 libslirp + glib 정적 · WSAPoll · 깨우기 = 루프백 UDP) · IPX 터널 (§win-tunnel).  브리지 없음.
- **USB 장치 패스스루** (§usb-pass · 2026-12-26 사용자: «원도우 쪽도 할 수 있는 만큼은») — 공용 `usb_host.c` 가 부르는 usbfs (열기 · URB · 회수 · 리셋) 를
  `host/win/usbfs_win.c` 가 **UsbDk** 로 해 준다 (Red Hat/Daynix 필터 드라이버 · QEMU · SPICE 가 쓰는 것 · Apache 2.0 · 마지막 판 1.0.22, 2020-03).
  - 드라이버: 공식 서명된 MSI 를 고쳐 만들지 않고 앱 폴더에 함께 싣고 (`tools/usbdk/VERSION` = 주소 + SHA-256 고정), **Setup 에서 장치를 골라 Install 을 눌렀을 때만**
    깐다 (UAC 한 번).  설치 순간 이 PC 의 USB 가 전부 몇 초 끊긴다 (키보드 · 마우스 포함) → 창에 적는다.  그 뒤로는 관리자 권한 없이 쓴다.
    앱을 지워도 UsbDk 는 남는다 — 다른 프로그램도 쓸 수 있고 «설치된 앱» 에 제 항목 (UsbDk Runtime Libraries) 이 있다.
  - 목록 · 서술자는 허브 ioctl 로 읽으므로 드라이버 없이도 보인다.  넘긴 동안 장치 관리자에는 «UsbDk device» 로 보인다.
  - ★**지킴이 (§usb-keep)**: 장치마다 작은 프로세스 (`osa-vmm.exe --usb-keep`) 가 장치를 잡고 러너는 그 핸들의 사본으로 전송한다.  UsbDk 1.0.22 는 «잡은
    프로세스가 마지막으로 닫을 때» 만 장치를 돌려준다 (`NotifyRedirectorRemovalStarted` 의 pid 비교).  전송이 걸린 채 러너가 죽으면 마지막 닫기가 다른 프로세스에서
    일어나 장치가 UsbDk 에 남고, 다시 꽂아도 못 쓴다 (error 183 · PC 재시작까지).  지킴이는 파이프가 끊기면 전송을 멈추고 돌려준 뒤 끝난다.
    «작업 끝내기» 가 자식까지 끝내므로 지킴이는 종료 요청을 거부한다 (러너가 끝나면 1 초 안에 스스로 끝남).
  - UsbDk 의 제어 장치는 한 번에 한 호출자만 받는다 (나머지는 «접근 거부») → 장치를 차례로 넘긴다.
  - 한계 (UsbDk 의 것): 첫 구성만 (SET_CONFIGURATION 으로 다른 구성 못 고름) · 포트 리셋 없음 (파이프만 되돌림 — 리셋해야 살아나는 장치는 다시 꽂아야 함).
  - 확인 (Windows 11 Pro 26300 VM · Secure Boot 켬 · 일반 권한 Manager · 가상 장치 · 하이퍼바이저 없는 JIT · Debian 12 게스트): Install (UAC 거절 → 다시 → 재부팅 없이
    설치) · Not Now · 웹캠 640x480 + 마이크 + FTDI 시리얼 동시 30 초에 빠지거나 틀린 프레임 · 표본 · 줄 0 · 웹캠 뽑기/꽂기 (저절로 다시 붙음) · 셋 다 흐르는 중에 포트를 (none) 으로 → 윈도우에서 바로 씀 → 켠 채로 다시 넘김 (12-27) · 셋 다 흐르는 중에
    전원 끄기 · 러너 강제 종료 · `taskkill /IM` → 0.5~1.6 초에 윈도우로.  
    **실기 (12-27 · 옛 PC · Windows 10 22H2 · 하이퍼바이저 켜짐 · 설치기로 깐 것)**: 캐논 LiDE 300 (75 · 150 dpi 스캔) + 아이리버 HD720P 웹캠
    (MJPEG 1280x720 30 fps · YUYV · 마이크) 을 함께 — 스캔 · 녹음 온전, 영상 600 장에 빠진 번호 1 (원인 미상). 셋 다 흐르는 중 `taskkill /F /IM` → 지킴이는 거부하고
    2.5 초에 둘 다 윈도우로. 스캔 도중 죽인 뒤 첫 스캔은 시한을 넘겼고 다음 스캔은 됨 (스캐너가 앞 작업을 붙들고 있던 것으로 보임 · 미확정).
    앱 제거 → 드라이버 · 머신은 남음 → 재설치 → 묻지 않고 넘김 · UsbDk 제거 → 흔적 없음. 드라이버 설치 때 USB 는 1.5 초씩 두 번 끊긴다.
    그 순간에 그린 포트 줄이 «Not here» 로 남던 것 고침 (usb_allow_tick st 3).
    **미확인: 포트 리셋이 필요한 장치 (펌웨어를 올리는 스캐너 · DFU).**
- **프린터** (§win-prt): 윈도우 스풀러 (`win:<이름>`) — PWG raster 를 페이지마다 GDI StretchDIBits (드라이버 있는 어떤 프린터든).
  `OSA_PRT_WIN_OUTPUT=<파일>` = 시험.  Setup 문구는 `_WIN32` 판.  진짜 프린터는 안 봄.
- **화면**: SDL · GPU postfx = 드라이버의 데스크톱 GL 3.3 core + `GL_ARB_ES3_compatibility` 로 ES 3.0 셰이더 그대로 (§win-gles — AMD 엔
  WGL ES 프로필이 없어 SDL 의 ES 경로 = ANGLE 은 실패) · 함수 포인터 = `host/win/gles_win.c`.  창 크기 = 관리자 Settings ▸ This Computer
  Only ▸ Window Size (§remote-win · Follow Guest).  듀얼 헤드 = 둘째 창을 다른 디스플레이에.  SETUP.INI 의 Stretch · AA · CRT 는 SDL 창이
  늦게 서도 그 값 (§sdl-policy).
- **배율 화면 (§win-dpi)**: per-monitor v2 DPI 인식을 SDL 힌트로 켠다 (`sdl_fb.c` · 매니페스트엔 없음) — 창 크기 · 마우스 좌표가 실제 픽셀.  없으면
  150 % 에서 720x400 게스트가 x1 창을 윈도우가 1.5 배로 늘린 흐린 그림 (두 색 글자가 24 색) · 지금은 x2 그대로 (두 색).
- **따라가는 창 (§win-follow · §win-snap)**: 붙인 창 (Win+←/→ · 스냅) 은 SDL 에 보통 창이라 `IsWindowArranged` 로 알아보고 최대화처럼 둔다.  풀린 뒤
  250 ms 기다렸다 맞춘다 — 바로 맞추면 윈도우의 «예전 크기로 복원» 이 뒤에 와서 덮는다 (붙임 · 최대화 · 전체 화면 셋 다 풀면 맞음).
- **키보드 잡기 (§kbd-grab)**: 잡은 동안 Win · Alt+Tab · Alt+F4 는 게스트로.  ★Alt+F4 는 SDL 이 잡기와 무관하게 스스로 «창 닫기» 로 바꿔 머신이
  꺼졌다 → 잡은 동안만 `SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4`.  Ctrl+Alt+Delete · Win+L 은 윈도우가 안 넘긴다 → TODO-LINUX D «Send Keys 메뉴».
- **host EDID** (§host-mon · `host_edid_win.c`): SDL2 디스플레이 순서 · EDID = `HKLM\…\Enum\DISPLAY\<hwid>\<instance>\Device Parameters\EDID`.
  Monitor-2 의 host EDID 는 안 봄.
- **녹화** (§win-vidcap): avlib.c 가 FFmpeg DLL 을 LoadLibrary.
- **Glide PT · Mesa GL PT** (§egl-wgl · `src/host/win/egl_wgl.{h,c}`): 같은 EGL 소스를 WGL 위에서 — 디스플레이 = 숨은 창 · pbuffer =
  WGL_ARB_pbuffer 이중 버퍼 · GetProcAddress = wglGetProcAddress → opengl32.dll.  Glide 호스트 = openglide «unix» 판 + 윈도우 분기 (`C_USE_OSA`
  가드 — 윈도우 헤더가 `WIN32` 를 다시 정의).  게스트 폴더의 원본 3dfx `GLIDE2X.DLL` 은 이름을 바꿔야 우리 것이 실린다.
- **virgl** (`host/virgl.c` 윈도우 갈래 · `host/win/virgl_wgl.c`): WGL 컨텍스트를 콜백으로 · 펜스 2 ms poll · 읽어 오기 표시 · Venus 끔
  (사용자 12-06).  virglrenderer 에 우리 패치 둘 (`~/opt/dl/virgl-pkgbuild/osa-00{1,2}-*.patch`): core 프로필의 `GL_ALIASED_POINT_SIZE_RANGE`
  오류가 손님 컨텍스트 탓으로 돌던 것 · 새 FBO 를 완전성 검사 없이 읽으면 AMD 드라이버가 INVALID_OPERATION.
- **IVSHMEM plain** (`src/host/win/shmem_win.c`): 이름 있는 페이지 파일 섹션 `Local\<ivshmem_name>` (VMM 이 핸들을 쥐는 동안만 산다).
- **박스에서 안 쓰는 설정** (§box-baremetal · 11-26 사용자): 머신 폴더는 베어메탈 부팅과 같이 쓰므로 값은 저장 · 편집되고 박스 러너만 안 쓴다 —
  Setup 오른쪽 칸 위에 «Bare metal only.» (호스트 PIT → 믹서 · NIC Bridge → NAT 는 실행 쪽 대체).  윈도우 러너만 못 하는 것 (IVSHMEM
  doorbell 행) 은 «Linux only.».

## 열린 관측 (할 일 아님 — 다시 마주치면 여기서 시작)

- **XP 반가상 부팅의 1024×768 검은 구간이 길다** (12-19 · `p4/xp-pv-gl` 사본 · HYBRID · 시험용 플로피 · UT CD 를 더한 머신): 두 부팅 다 바탕화면 앞 8.8 · 11.3 s 검다 —
  같은 날 `p4/xp-hd` (Voodoo3 · IDE) 는 HYBRID 1.2 s · JIT_ONLY 4.0 s.  원인 · 리눅스 값은 안 쟀다.
- 12-19 한 번: PC 를 11 분 넘게 안 쓴 채 Win98 을 켜니 창이 1 분 넘게 흰색 (VMM shot 은 정상 · GPU postfx).  키 하나를 넣은 뒤 정상이었고 그 뒤 판들에선
  안 나옴.  꺼진 모니터 탓인지 안 가림.
- XP 는 IDE CD 를 PIO 로 쓴다 = 실기 동작 (atapi.sys 가 MODE SENSE 쪽 2A 에 CD-R/RW · DVD 비트가 있어야 DMA 허용 — 읽기 전용 CD-ROM 은 PIO).
  DVD-ROM 드라이브는 쪽 2A 에 DVD 읽기 비트를 준다 (§dvd-caps).  XP 가 하드 디스크에 UDMA 5 를 알려도 MWDMA 2 를 고르는 까닭은 안 봄.
- 마스터 Debian 이미지의 NIC 이름 `enp2s5` ≠ `/etc/network/interfaces` 의 `enp2s10` — DHCP 가 안 선다 (손으로 주소).
