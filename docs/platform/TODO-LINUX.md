# 리눅스에서 할 일 — 부팅 한 번에 다 한다

윈도우 세션이 리눅스 쪽에 넘기는 일의 목록이다 — 리눅스로 부팅했을 때 여기부터 본다.
짝 목록 = [DESIGN-WINDOWS-PORT.md](DESIGN-WINDOWS-PORT.md) «윈도우에서 할 일».

- ★**규칙 (사용자 12-07): 재부팅은 한 번.**  골든 · 성능 기준점 · 회귀 확인 · 대조를 모두 이 파일에 모아 두고 리눅스 부팅
  한 번에 A → B → C 순서로 끝낸다.  윈도우 세션에서 리눅스가 필요한 일이 생기면 **따로 재부팅을 청하지 말고** 여기
  알맞은 묶음에 더한다.
- ★끝낸 항목은 **지운다** (취소선 · «끝» 주석으로 남기지 않는다 — 사용자 12-08).  결과는 그 항목이 가리키는 문서에 적는다.  결과
  파일 (골든 · 로그 · 측정) 은 데이터 볼륨에 두어 윈도우가 다시 읽게 한다.
- **어느 PC**: B 만 이 PC (Ryzen 3 2200G) 여야 한다 — 윈도우 숫자가 그 PC 것이다.  A · C 는 리눅스가 도는 PC 면 된다.

## A — 먼저 · 사람 없이

1. **빌드** — `git pull` · `make pivot` (경고 없이) · `tools/glide-host/build.sh` 새로 (build/glide/src 지우고).
2. **게스트 드라이버 CD** — `tools/guestdrv/glide-pt/build.sh` (리눅스 컴파일러로 되는 것은 12-20 에 봄).  만든 `osaglide.iso` →
   라이브러리 `vmdrivers/osa-glidept.iso` · `GLIDE2X.OVL` → `doskit/OSAGLIDE/`.  (이 PC 의 라이브러리 폴더엔 윈도우에서 만든 새것이 이미 있다 — 다른 PC 는 옛것.)
3. **라이브러리 이미지** — `make lib-disks`: 폴더만 새것이고 `doskit.img` · `vmdrivers.img` 안은 옛것이다.  `winkit.img` 도 강제로 다시 —
   11-27 첫 wnew 판이 덧씌우기 없이 열었다 (바뀌었는지는 확인 안 됨).
4. **공용 코드 회귀 — 자동으로 볼 수 있는 것** (★ = 공용 동작이 바뀜):

   | 무엇 | 파일 | 볼 것 |
   |---|---|---|
   | ★§nvram-486 (12-19) — 486 계측 보드의 새 머신이 CMOS 체크섬 에러 · DISK BOOT FAILURE 없이 켜짐 | `guest/cmos/cmos.c` · `guest/machine.c` · `Makefile` | 486 실 Award 새 머신 첫 부팅 · `make new` 가 시드를 싣나 · 다른 보드의 새 머신은 예전대로 |

5. **설치 페이로드** — `make install-payload` → 윈도우 · 리눅스 설치기와 번들을 새로 (커널 · initramfs 가 들어가 윈도우에서 못 만든다).  새 로고 (12-20) 와
   12-16 뒤의 설치기 변경이 들어간다.  `tools/win-place-selftest.sh` 가 wine 쪽에서 그대로 통과하는지 한 번 (12-19 에 윈도우에서도 돌게 고침).
6. **w95 벤치 마스터** — `build/w95bench` 가 어디를 가리키는지 보고 데이터 볼륨에 둔다 (윈도우에서 못 찾음 · DESIGN-WINDOWS-PORT).

## B — 성능 · 이 PC (2200G) · 조용한 상태에서

먼저 vCPU 코어 클럭을 performance 로 (메모리 project_vcpu_core_cpufreq — 숫자가 이것에 달렸다).

- **B4 — 윈도우 ↔ 리눅스 박스 러너 1a 표** (12-19).  윈도우는 빌드 `b2a70b0a` 로 15 칸을 다 잼 — 기록
  `docs/bench/runs/20261219-1842-amd-ryzen-3-2200g-windows-box-{dos-cirrus,dos-trio64,w98,w98v,xp}` · 표 BOX-RUNNER-CHECK 맨 끝 «12-19 저녁».
  - 같은 15 칸 (idle · DOS cir · tri · w98 · w98v · xp × JIT · HV · HYBRID · `tools/box-check.sh` · 같은 마스터 `bench-20261219` — sha16 은 윈도우
    기록의 `master`) → `tools/bench-share.py record` (이름 `box-…`) → `compare <리눅스>:ours-HV_ONLY <윈도우>:ours-HV_ONLY` 로 칸마다 대조.
    큰 차이 (±15 % 넘음) 는 DESIGN-WINDOWS-PORT «윈도우에서 할 일» 로 넘긴다.
  - ★특히 Cirrus DOS HV · HYBRID — §cl-shadow 가 리눅스에서도 켜진다.  12-15 기록 `20261215-0237-…-linux-dos-cirrus` 대비 얼마나 바뀌는지와 화면이 같은지
    (7745 에서는 12-19 에 회귀 없음).

## C — 사람이 화면 앞에서 (C1)

**박스 러너 (리눅스 데스크톱)**
- ★§win-snap (12-19 · `host/sdl_fb.c` `follow_apply`) — 창을 최대화한 동안 게스트 해상도가 바뀐 뒤 풀면 창이 게스트에 맞나 · 전체 화면에서 돌아올 때도.
- 설치본의 실제 데스크톱: 이미지 마운트의 polkit 확인 창 · 파일 관리자 사이드바 · 박스 실행기의 pkexec 암호 창 (디스크 · USB 장치 Allow) · GL postfx 켠 채 창 크기 바꾸기
  (DESIGN-INSTALL-LAYOUT «남은 일» — 시험은 Xvfb 까지).

**베어메탈 (부팅 USB 또는 설치본)**
- §vm-sbar (12-08 · `ui/ui_vmenu.c` · `ui_manager.c`) — 관리자에 머신 11 개 이상일 때 스크롤 막대 · 마우스로 누르기 / 끌기.
- ★§post-late-pic (12-19 · `ui/ui_boot.c` · `fs/bmp.c`) — Setup ▸ Logo 로 USB · 다른 파티션의 24 비트 BMP 를 골라 POST 에 나오나 · 기본 로고는 처음부터.
- §mon2-row (12-07 · `ui/ui_setup.c`) — 출력 하나에서 Monitor-2 = (none) 아래 Settings 행 → CRT 를 바꾸고 핫키로 Monitor-2 를 보이면 그 값으로 그려지나.
- Setup 값 칸 짧은 이름 (12-08 · `ui/ui_setup.c`) — 값 칸 · 팝업이 안 넘치나 (ALSA 장치 이름이 길게 나오는 PC).
- **부팅 USB 를 끈 뒤 exFAT 가 깨끗한가** (12-19) — 사용자 USB 를 윈도우에 꽂으니 «이 드라이브에 문제가 있습니다»: dirty 표시만 남고 chkdsk 오류 0 (표시는 지워 둠).
  그 USB 로 켜서 Manager 에서 끄고 → 리눅스에서 부트 섹터 106 바이트의 비트 1 (0x02) 이 0 인지: `dd if=/dev/sdX2 bs=1 skip=106 count=1 | xxd`.
  1 이면 `appliance-init` 끝의 umount 가 실패하는 것 — 조용히 넘어가므로 (`2>/dev/null`) 누가 /host 를 잡는지 본다.  ★0 에서 시작할 것 (이미 1 이면 리눅스는 안 지우는 것으로 안다).
- Secure Boot 켠 채 설치본 · 부팅 USB 로 켜기 (VM 에서는 됨 · 펌웨어 설정을 바꿔야 하므로 사용자가 정할 때).

## D — 구현 (시간이 남으면)

- ☐ 리눅스 설치기: 윈도우가 있는 PC 면 설치 폴더를 공유 볼륨 (NTFS · exFAT) 에 두라고 권하기 — DESIGN-INSTALL-LAYOUT «남은 일».
- ✅ GTK 설치기 ③ «관리 프로그램만» (2026-12-26 · DESIGN-INSTALL-LAYOUT §tools-only) · «제거» (§rm-any).
- **Send Keys 메뉴** (12-19 사용자: 할 일로만) — 데스크톱이 독점 중에도 넘기지 않는 키를 우리 메뉴에서 골라 게스트로 보낸다:
  Ctrl+Alt+F1–F12 (GNOME 의 콘솔 전환 — 클릭해 잡아도 우분투가 받음을 확인 · 리눅스 게스트의 콘솔 바꾸기에 필요) · Ctrl+Alt+Delete
  (윈도우 호스트에선 앱이 가로챌 수 없다).  박스 러너용 · 공용 코드 (`driver/hotkey.c` 의 동작 · 런타임 메뉴) 라 윈도우에도 같이 걸린다.
  모양 (메뉴 항목 · 목록 · 핫키를 붙일지) 은 안 정함.

## 열린 관측 (원인 안 봄 · 다시 마주치면)

- XP xpwork HV_ONLY 19.0 (12-05) → 11.0 s (12-08) 미해명.
- genpack 첫 판에서 tcpu86s 가 한 번 일찍 죽음 (로그 덮여 원인 모름 · 다시 돌린 판은 정상).
