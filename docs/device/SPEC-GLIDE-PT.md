# OSA Glide PT over IVSHMEM — 규약 (X2)

정본 = 이 문서.  배경 · 결정 = [DESIGN-PARAVIRT-DEVICES.md](DESIGN-PARAVIRT-DEVICES.md) §8.6 · §8.7 (G1).
게스트 Glide 래퍼 (qemu-3dfx 포크) 와 호스트 (우리 VMM 안 · 또는 다른 VMM 옆 데몬) 사이의 약속이다.
**qemu-3dfx 4776869 의 함수 번호 (FEnum) · 인자 꼴 · FIFO 꼴은 그대로** 두고, 바뀌는 것은 ① 운반 (고정 물리 주소 → IVSHMEM BAR) ·
② 레지스터 넷 → 우편함 하나 · ③ 판 확인 (커밋 도장 → 규약 판) 셋뿐이다.

## 1. 장치

- PCI **IVSHMEM 1AF4:1110** (QEMU `ivshmem-doorbell` 과 같은 장치).  BAR0 = 레지스터 256 B · BAR1 = MSI-X (안 씀) · BAR2 = 공유 메모리.
- **게스트는 장치를 BAR2 머리의 마법수로 고른다** (§2) — 서브시스템 ID 로 고르지 않는다 (QEMU 본선 장치는 서브시스템이 늘 1AF4:1100).
  BAR2 가 여럿이면 (예: Host Connection 과 Glide PT 를 같이 꽂음) 마법수가 맞는 첫 장치.
- 우리 VMM 은 Glide PT 몫의 IVSHMEM 에 **서브시스템 1AF4:4750** ('GP' · ★잠정) 을 준다 — Windows 가 INF 로 사용자용 IVSHMEM 과 구분해
  드라이버를 붙일 수 있게 (DESIGN §8.7.3 의 1).
- BAR2 크기 **256 MB** (Glide 2.x · 3.x 는 아래 64 MB · OpenGL 은 §8).  Glide 래퍼는 48 MB 이상이면 붙는다.  32 비트 클래스에선 32 비트 prefetchable BAR (§bar32).
- 인터럽트는 쓰지 않는다 (MSI-X 벡터 0 개로 둬도 된다).  완료는 공유 메모리 회전 (§3).

## 2. BAR2 배치

| 오프셋 | 크기 | 이름 | 내용 (qemu-3dfx 대응) |
|---|---|---|---|
| 0x0000000 | 4 KB | **머리** | 아래 표 |
| 0x0100000 | 3 MB | FIFO + 데이터 | `GLIDE_FIFO_BASE` · `GRSHM_SIZE` — `mfifo[0]` = FIFO 쓰기 첨자 · `mfifo[1]` = (게스트 전용) · `pt[1..]` = `mfifo[2..]` 인자 칸 · `mdata = &mfifo[MAX_FIFO]` · 끝 256 KB = 3DF 버퍼 (`MAX_3DF`) |
| 0x0400000 | 2 MB | LFB | `GLIDE_LFB_BASE` · `GRLFB_SIZE` |
| 0x0600000 | 3 MB | 공유 LFB | `GLIDE_LFB_BASE + GRLFB_SIZE` · `SHLFB_SIZE` (One-copy 모드의 면) |
| 0x1000000 | 32 MB | MBUFO | `MBUFO_BASE` · `MBUFO_SIZE` (호스트 버퍼 창 — `grLfbLock` 의 `lfbPtr` 오프셋 기준) |
| 0x3000000 | 16 MB | (예약) | — |
| 0x4000000 | ~64 MB | OpenGL FIFO + 데이터 | §8 |
| 0x8000000 | 32 MB | OpenGL FBTM | §8 |
| 0xC000000 | 32 MB | OpenGL 창 프레임 | §8 §win |
| 0xE000000 | 32 MB | OpenGL 버퍼 객체의 자리 | §8 §bufslot |

**머리** (리틀 엔디언 · u32 · 호스트가 쓰는 칸은 게스트가 읽기만):

| 오프셋 | 이름 | 누가 | 뜻 |
|---|---|---|---|
| 0x000 | `magic[2]` | 호스트 | `"OSAG"` `"LIDE"` (0x4741534F · 0x4544494C) |
| 0x008 | `proto` | 호스트 | 규약 판 = **1**.  래퍼는 자기 판과 같지 않으면 적재 거절 (`DllMain` FALSE) |
| 0x00C | `host_peer` | 호스트 | 초인종을 받을 IVSHMEM 피어 ID (데몬 = 서버가 준 ID · 우리 VMM = 0) |
| 0x010 | `flags` | 호스트 | bit 0 `INLINE` = 초인종 쓰기가 돌아오기 전에 호스트가 이미 끝냄 (우리 VMM) — 게스트는 회전 없이 확인만 |
| 0x014 | `fbram_mb` | 호스트 | 보고할 프레임버퍼 MB (§5 — 참고용) |
| 0x020 | `host_id[8]` | 호스트 | 사람용 문자열 (빌드 · 호스트 종류) — 판 확인에 쓰지 않음 |
| 0x100 | `seq` | 게스트 | 우편함 요청 번호 (보낼 때마다 +1) |
| 0x104 | `op` | 게스트 | 1 = `WRITE_READ` · 2 = `READ` |
| 0x108 | `reg` | 게스트 | 0xFC0 · 0xFBC · 0xFB8 · 0xFB0 (qemu-3dfx MMIO 오프셋 그대로) |
| 0x10C | `val` | 게스트 | 쓸 값 |
| 0x110 | `ret` | 호스트 | 읽은 값 |
| 0x114 | `done_seq` | 호스트 | 끝낸 요청 번호 — `ret` 를 쓴 **뒤** 쓴다 |

## 3. 호출 — 우편함 + 초인종

qemu-3dfx 래퍼의 MMIO 접근 넷을 이렇게 바꾼다:

| qemu-3dfx | 이 규약 |
|---|---|
| `*pt0 = F; r = *pt0;` (0xFC0 — 쌓인 FIFO 실행 → F 실행 → 반환값) | `pt_call(WRITE_READ, 0xFC0, F)` → `ret` |
| `ptm[0xFBC>>2] = v; r = ptm[0xFBC>>2];` (DLL 적재 · 해제 · 판 코드) | `pt_call(WRITE_READ, 0xFBC, v)` |
| `w = ptm[0xFB8>>2]` (창 준비 상태 · `grSstWinOpen` 뒤 회전) | `pt_call(READ, 0xFB8, 0)` |
| `ft[0] = n` (0xFB0 — 텍스처 · 설정 버퍼 길이) | `pt_call(WRITE_READ, 0xFB0, n)` (`ret` 무시) |

`pt_call` (게스트):
1. `reg` · `val` · `op` 를 쓰고 `seq` 를 +1 해 쓴다 (쓰기 순서 보장 — x86 저장 순서로 충분 · 컴파일러 장벽).
2. BAR0 `Doorbell` (0x0C) 에 `(host_peer << 16) | 0` 을 쓴다.
3. `done_seq == seq` 까지 기다린다: `flags.INLINE` 이면 한 번 확인 (이미 같아야 함) · 아니면 짧게 회전 (~2,000 회 `pause`) 뒤 `Sleep(0)` 을 끼워 회전.
4. `ret` 를 읽는다.

호스트 (초인종을 받으면): `seq` 를 읽고 `op` 에 따라 qemu-3dfx 의 `glidept_write(reg, val)` 다음 `glidept_read(reg)` (READ 는 읽기만) 를 실행 →
`ret` 쓰기 → 저장 장벽 → `done_seq = seq`.  같은 `seq` 가 다시 오면 (중복 초인종) 실행하지 않는다.

- 우편함은 **하나** — 한 번에 한 호출.  qemu-3dfx 도 프로세스 하나 · 컨텍스트 하나다 (`refcnt`).  다른 프로세스가 동시에 Glide 를 열면 래퍼가 거절.
- FIFO 에 쌓는 호출 (`FIFO_GRFUNC`) 은 공유 메모리 쓰기뿐 — 초인종 없음 (G0b: Q2 의 초인종 = 프레임당 2 회).

## 4. 판 확인

- 래퍼 적재 (`DLL_PROCESS_ATTACH`): 장치 찾기 → BAR 사상 → `magic` · `proto` 확인 → 0xFBC 적재 코드 (`0xA0243` 등) 를 `pt_call`.
- qemu-3dfx 의 커밋 도장 (`rev_` 를 공유 LFB 끝에 써서 호스트가 대조) 은 **쓰지 않는다** — 래퍼는 도장 자리를 비워 두고 호스트는 대조하지 않는다.

## 5. 호스트 동작 (qemu-3dfx 대비 바뀌는 것)

- LFB 는 **One-copy (공유 LFB)** 만 — 다른 VMM 에선 호스트 버퍼를 게스트 물리에 붙이는 Zero-copy · LFB 접근 트랩이 없다.  우리 VMM 은 Zero-copy 도
  할 수 있지만 규약은 One-copy 를 기본으로 한다.
- 보고하는 하드웨어: `grSstQueryHardware` 의 `fbRam` 은 **2 또는 4** (Voodoo 1 시절 MiniGL 이 이 둘만 안다 · DESIGN §8.7.4) — `fbram_mb` 칸에 보인다.
- 스냅샷: 장치가 활성 (DLL 적재됨) 이면 저장 거절.

## 6. 게스트 쪽 사상 (래퍼가 BAR 를 찾고 붙이는 법)

| 게스트 | 찾기 | 사상 |
|---|---|---|
| Win9x | 우리 VxD `OSAPT.VXD` (동적 적재 `CreateFile("\\\\.\\OSAPT.VXD")`) 가 PCI 설정 공간 (CF8h/CFCh · 모든 버스) 에서 1AF4:1110 을 찾고 BAR2 마법수를 본다 | VxD 가 `_PageReserve(PR_SHARED)` + `_PageCommitPhys(PC_INCR · PC_USER · PC_WRITEABLE)` 로 공유 영역에 붙인다 — 같은 물리 범위는 늘 같은 주소 (프로세스 사이 «이미 열림» 검사가 이것에 기댄다) · 풀지 않는다 |
| NT (2000 · XP · 2003) | 우리 WDM 함수 드라이버 `osapt.sys` (`tools/guestdrv/glide-pt/nt/osapt.c` · 같은 `OSAPT.INF` 의 `.NT` 절이 서브시스템 1AF4:4750 에 붙임) — START_DEVICE 의 자원에서 BAR0 · BAR2 | `\\.\OSAPT` · `\Device\PhysicalMemory` 섹션의 뷰를 **부른 프로세스에** (`ZwMapViewOfSection` — 프로세스가 끝나면 OS 가 뗌) · BAR0 쪽은 캐시 없음 · 자기 BAR 범위 밖은 거절 |
| DOS | `GLIDE2X.OVL` (qemu-3dfx OVL 포크 · `tools/guestdrv/glide-pt/ovl/`) 가 PCI 설정 공간 (CF8h/CFCh · 모든 버스 · VxD 와 같은 길) 에서 1AF4:1110 + BAR2 마법수 | DPMI 0800h — **구역마다 따로** (머리 4 KB · FIFO · LFB · 공유 LFB · MBUFO) · 64 MB 한 창은 DOS/4GW + EMM386 (VCPI) 이 거절 |

9x `DeviceIoControl` (G2 구현 · `tools/guestdrv/glide-pt/vxd/osapt.c`):

| 코드 | 이름 | 들어감 → 나옴 |
|---|---|---|
| 0x4F00 | VER | → `u32 1` |
| 0x4F01 | FIND | → `{ u32 bar0, bar2, bar2_size, bus<<8 · dev<<3 · fn }` (16 B) · 못 찾으면 오류 0x4F 와 (24 B 버퍼면) 진단 `{ 본 수, bar0, bar2, command, size, 첫 낱말 }` |
| 0x4F02 | MAP | `{ u32 phys (4 KB 정렬), len }` → `{ u32 선형 }` — BAR0 은 256 B 라 래퍼가 그 쪽을 붙이고 쪽 안 위치를 더한다 |
| 0x4F03 | UNMAP | 아무것도 안 함 (창은 세션 동안 남음) |

NT `DeviceIoControl` (G6 · METHOD_BUFFERED · `CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800+n)`): VER 0x800 · FIND 0x801 (16 B 같은 꼴) · MAP 0x802
(`{ phys, len }` → `{ 선형 }` · 프로세스마다 다른 주소) · UNMAP 0x803 (`{ 선형 }` — 래퍼가 DLL 을 내릴 때 · 안 그러면 다시 실을 때마다 64 MB 주소가 샌다).
래퍼의 «다른 프로세스가 쓰는 중» 표시는 9x = 주인의 사상 주소 (모든 프로세스에서 같음) · NT = `0x80000000 | 주인 PID` (그 프로세스가 살아 있을 때만 유효).
GLIDE2X.DLL 은 하나 — 실릴 때 `GetVersion` 으로 VxD / sys 를 고른다.

★**9x 는 INF 가 함수를 맡아야 한다** — 맡은 드라이버가 없으면 Win98 이 장치를 꺼 BAR0 · BAR2 · command 를 0 으로 쓴다
(G4 진단: `seen 1, bar0 0, bar2 0, cmd 0`).  `OSAPT.INF` (System 클래스 · `PCI\VEN_1AF4&DEV_1110&SUBSYS_47501AF4` ·
드라이버 없음 = MACHINE.INF 의 NO_DRV 꼴) 가 그 일을 하고, 같은 INF 가 `OSAPT.VXD` · `GLIDE2X.DLL` 을 `SYSTEM` 에 복사한다.
VxD 는 그래도 memory decode 가 꺼져 있으면 켠다 (펌웨어 배정을 믿는 보조).

**XP 설치** = 같은 CD 의 `OSASETUP.EXE` — XP 는 이 함수를 먼저 스스로 machine.inf 의 «드라이버 없음» (PCI 메모리 컨트롤러 05 00 ·
«표준 시스템 장치») 에 묶어서 새 하드웨어 마법사가 뜨지 않는다.  OSASETUP 은 장치 관리자 «드라이버 업데이트» (devcon update) 와 같은 일
(`UpdateDriverForPlugAndPlayDevices` · INSTALLFLAG_FORCE · `/q` = 성공 상자 없음).
래퍼 · 설치기는 msvcrt mingw (llvm-mingw 는 UCRT 판 — XP 에 없는 api-ms-win-crt-* 를 부른다) · osapt.sys 는 llvm-mingw (ntoskrnl 만).

**9x 설치** = `osaglide.iso` (`tools/guestdrv/glide-pt/build.sh` 산출 · 라이브러리 `vmdrivers` 의 `osa-glidept.iso`) 를 CD 에 넣고
Win98 이 띄우는 새 하드웨어 마법사 («PCI 표준 RAM 컨트롤러») 에서 «CD-ROM 드라이브 검색».  래퍼 파일 판은 2.99 — 3Dfx 의 어떤 Glide 2.x (마지막 2.60) 보다 높아 Voodoo 드라이버가
깔렸던 기계에서도 «버전 충돌» 없이 덮어쓴다 (게임이 보는 Glide 판은 `grGlideGetVersion` 의 것).
★Voodoo 2 드라이버가 깔렸던 기계는 그 드라이버의 시작 항목 (`Run\Voodoo2 = rundll32 3dfxv2ps.dll,UpdateRegSettings`) 이 부팅마다
원본 `GLIDE3X.DLL` 을 불러 «glide2x.dll expected Voodoo^2, none detected» 를 띄운다 — 카드를 뺀 실기와 같은 현상이라 우리가
지우지 않는다 (그 드라이버를 제거하면 사라진다).

**호스트 라이브러리** (어플라이언스) = `tools/stage-glide.sh` 가 설치 폴더의 `boot/GLIDE` 에 `libglide2x.so` 와 닫힘을 싣고
(MESA 에 있는 것은 빼고 · OpenGLide LGPL-2.1 사본 동행) `appliance-init` 이 LD_LIBRARY_PATH 에 올린다.  OpenGLide 의 폴더는
`$TMPDIR` · `/tmp` · `/run` 중 쓸 수 있는 곳 (어플라이언스엔 /tmp 가 없다).
**윈도우 호스트** = `tools/glide-host/build-win.sh` → `libglide2x.dll` (같은 소스 · 같은 패치 · EGL 호출은 `src/host/win/egl_wgl.c` 로 WGL ·
exe 옆에) · Mesa GL PT 도 같은 `mesapt_cntx.c` 가 egl_wgl 위에서 (WGL pbuffer).
확인된 호스트: 리눅스 (radeonsi · qrun llvmpipe) · 윈도우 — Win98 Q2V1 (3dfxgl) · Q2 OpenGL (전체 화면 · 창).  리눅스 시험 판 =
`experiments/ini/tmp/x2-w98-q2lx.ini` (커밋 안 함 · Win98 SE + Q2V1 · WIN.INI `run=` 로 고름) — Q2 OpenGL 은 §sg-snap (페이지 통째 알림 무한 재귀) 의 장면.

**Glide 3.x** (G6) = `GLIDE3X.DLL` (qemu-3dfx `gl301dll.c` 포크) — 같은 장치 · 같은 VxD/sys · 같은 규약.  0xFBC 적재 코드 (§4 · Glide 3 은 `0xA0301`)
가 호스트에게 Glide 3 임을 알리고, 호스트는 Glide 2 와 같은 `libglide2x.so` 의 glide3 경로 (`wrap3x_*` · 꼭짓점 배치) 를 쓴다.
같은 INF 가 GLIDE3X.DLL 도 SYSTEM / system32 에 깐다.  파일 판 3.99 (3Dfx 의 3.x 보다 높게 — 2.99 와 같은 까닭).

래퍼가 붙지 못하면 그 까닭을 프로그램 폴더의 `GLIDEPT.LOG` 에 쓴다 (게임은 «3D 카드 없음» 으로만 보이므로).

**DOS** (G6) = `GLIDE2X.OVL` (DOS/4GW LE DLL · Open Watcom) — 같은 장치 · 같은 규약.  CD 의 `DOS\GLIDE2X.OVL` 을 게임 폴더의 원본 위에
복사한다 (DOS Glide 게임은 자기 폴더의 OVL 을 싣는다).  드라이버 없음 (DPMI 0800h).  «다른 프로세스가 쓰는 중» 검사는 없다 — DOS 는
프로그램 하나이고, grGlideShutdown 없이 죽은 게임이 다음 부팅까지 장치를 잠그면 안 된다.  붙지 못한 까닭은 현재 폴더의 `GLIDEPT.LOG`
와 포트 E9h (디버그 콘솔) 에 쓴다.  MS-DOS 6.22 (SeaBIOS · EMM386) 의 GTA 3dfx 데모 — JIT_ONLY · HV_ONLY 확인.
★호스트 OpenGLide 는 555 LFB 쓰기의 비트 15 를 1555 의 A 로 읽어 비트 15 = 0 인 픽셀을 모두 버렸다 (GTA 의 HUD 가 안 보임) —
`tools/glide-host/openglide-osa.patch` 가 고친다 (555 는 알파 없음 · 1555 만 A).

## 7. 열린 것

- 서브시스템 ID 1AF4:4750 은 우리 소유 번호가 아니다 (잠정).
- 3DMark03 의 «No suitable display mode was found» — §8 «평평한 감마 램프» 고침 전 판에서 두 번 · 그 뒤 재현 안 됨 · 원인 모름 (모드 열거 · 캡은 정상).
- Win98 SE 디스플레이 등록 정보의 «3dfx V2-1000» 탭에서 대화 상자가 멈춤 — Voodoo2 카드 없이 3dfx 드라이버만 남은 구성에서만 그렇고, 카드가 있으면 정상 (2026-12-16) (`control desk.cpl,,3` 으로 설정 탭에 바로 열면 피함).
- 3DMark2000 첫 실행이 시스템 DirectDraw 로 떨어져 «DX7 가속기 필요» 가 한 번 — 재시작 뒤 정상 · 까닭 안 봄 (후보: Win9x 는 이미 올라온 같은
  이름 DLL 을 경로와 무관히 나눠 쓴다).
- OpenGL 창 모드: 실제 앞 버퍼 앱 (wined3d DirectDraw 창 · 3DMark 창 모드) · 성능 (창 프레임마다 읽기 + GDI 복사) 안 잼.
- GL 프로그램 여럿 동시 = 프로세스마다 채널 · 호스트 문맥 (안 C) — 필요해지면.

## 8. OpenGL (Mesa GL PT)

qemu-3dfx 의 Mesa GL 패스스루 (`mesapt`) 를 **같은 장치** 에 얹었다 (사용자 12-04: «Glide PT 장치를 넓힘»).  함수 번호 (FEnum) ·
인자 · FIFO 꼴은 qemu-3dfx 4776869 그대로이고, 바뀌는 것은 Glide 와 같은 셋 (운반 · 레지스터 → 우편함 · 판 확인) 이다.

| 무엇 | 값 |
|---|---|
| BAR2 | **256 MB** (Glide 만 쓰는 래퍼는 아래 64 MB 만 본다 — 그대로 돈다) |
| 머리 `flags` | bit 1 `MESA` = 이 호스트가 OpenGL 을 한다 (OPENGL32.DLL 은 없으면 적재 거절) · bit 2 `VBL` = `m_vbl` 을 센다 |
| 우편함 | 머리 **0x180** `m_seq` · 0x184 `m_op` · 0x188 `m_reg` · 0x18C `m_val` · 0x190 `m_ret` · 0x194 `m_done_seq` — §3 과 같은 꼴 |
| 0x198 `m_screen` | 게스트가 레지스터 호출마다 쓴다: 화면 크기 `(높이 << 16) \| 너비` — 호스트 기본 프레임버퍼 크기 |
| 0x19C `m_client` | §win · 게스트가 스왑 · `glFlush` · `glFinish` 앞에 쓴다: 그리는 창의 클라이언트 영역 `(높이 << 16) \| 너비` (0 = 모름) · 비트 31 = §win-full (맨 앞 창이고 화면 전체를 덮음) · 너비 1 · 높이 0 = §win-min (창이 최소화됨) |
| 0x1A0 `m_wframe` | §win · 호스트가 창 프레임을 0xC000000 에 두면 `(높이 << 16) \| 너비` · 게스트가 그리고 0 을 쓴다 |
| 0x1A4 `m_owner` | 게스트끼리만 · OpenGL 채널을 쓰는 **한** 프로세스의 PID (0 = 비었음) · 호스트는 SOFT 리셋 때 0 으로만 만든다 |
| 0x1A8 `m_vbl` | §vbl · 호스트가 게스트 화면의 귀선마다 +1 (그 프레임의 그림을 내보낸 뒤) |
| 0x1AC `m_refused` | 게스트 → 호스트 · 두 번째 OpenGL 프로그램이 거절됐으면 1 · 호스트가 알림을 띄우고 0 을 쓴다 (모르는 호스트는 무시 · 2026-12-28) |
| 초인종 | BAR0 Doorbell 에 `(host_peer << 16) \| 1` — **벡터 1** = OpenGL 우편함 (0 = Glide) |
| FIFO + 데이터 | 0x4000000 · `MGLSHM_SIZE` (~64 MB) |
| FBTM | 0x8000000 · `MGLFBT_SIZE` (32 MB) — 텍스처 · 버퍼 객체 (One-copy: `glMapBuffer` 는 여기를 준다) |
| MBUFO | 없음 (Zero-copy 안 함 — 호스트 `MGLUpdateGuestBufo` = 0) |
| 레지스터 | qemu-3dfx MMIO 오프셋 그대로: 0xFC0 호출 · 0xFBC DLL 적재 (`0xA0320`) · 해제 (`0xD0320`) · 0xFB8 창 준비 · 0x0FC FIFO 비우기 · 0xFFC–0xFD8 wgl* (값 `MESAGL_MAGIC`) |

- 게스트 = `OPENGL32.DLL` (`tools/guestdrv/glide-pt/mesa/` — qemu-3dfx `wrapgl32.c` 에서 `fork.py` 가 만든다 · 내보내기 2977 개 원본과 같음).
  `SYSTEM` 에 깔지 않는다 — **게임 EXE 옆에 복사** (qemu-3dfx 와 같음 · 시스템 것을 바꾸면 다른 모든 프로그램의 OpenGL 이 이리 온다).
  CD 의 `OPENGL\OPENGL32.DLL`.  게임별 설정 = EXE 옆 `wrapgl32.ext` (qemu-3dfx 그대로 — 예: 옛 id 엔진은 `ExtensionsYear,2000`:
  긴 GL_EXTENSIONS 가 엔진의 버퍼를 넘친다).  붙지 못한 까닭은 `GLIDEPT.LOG` (`opengl32:` 줄).
- 호스트 = `src/guest/glidept/mesapt_exec.c` (qemu-3dfx `mesapt_mm.c` 에서 QEMU 를 걷음) + `qmesa/` (원본 파일) + `mesapt_cntx.c`
  (EGL 백엔드 — GLX 창 대신 **게스트 화면 크기의 EGL pbuffer** 가 게스트의 기본 프레임버퍼).  자기 스레드 `osa-mesa` (Glide 와 따로).
- 화면: `wglSwapBuffers` 때 pbuffer 를 읽어 두 프레임 중 하나에 (디스플레이가 앞 프레임을 가져간 뒤에만) · 컨텍스트가 그리는 동안
  VGA 자리에 보인다 (Glide 와 같은 «패스스루» 꼴).  감마 (WGL_3DFX_gamma_control) 는 읽을 때 적용.  언제 보이고 언제 거두는지는 §9.
- **§win 창 모드 (2026-12-06 사용자 «2 번»)**: 화면 모드가 DLL 적재 때 그대로인 프로그램 (= 창 · 판정은 모드만으로 — 창은 첫 스왑 전엔
  모른다) 은 VGA 를 덮지 않는다.  스왑 (과 앞 버퍼 프로그램의 `glFlush` · `glFinish`) 때 게스트가 창의 클라이언트 크기를 `m_client` 에 쓰고,
  호스트는 면의 왼쪽 아래 그 크기 (= 프로그램의 뷰포트) 를 0xC000000 에 **아래 줄부터 BGRX** (= 아래→위 DIB) 로 읽어 `m_wframe` 에 크기를
  쓴다 (감마 적용).  게스트 `osaWinPost` 가 `SetDIBitsToDevice` 로 그 창 DC 에 그린다 — 게스트 자신의 그리기라서 위에 겹친 창 · 색 깊이
  (16 · 32 bpp) · 카드의 VRAM 배치 · 게스트 안 화면 캡처가 모두 게스트 몫이다 (실기 ICD 가 데스크톱 프레임버퍼에 그리는 것과 같은 자리).
  게스트 쪽 = `osa_mesa.h` `osaWinPre` · `osaWinPost` + `fork.py` 3b (wglSwapBuffers · glFlush · glFinish) · OPENGL32 는 gdi32 를 링크.
  데스크톱 모드 그대로 전체 화면인 프로그램은 §win-full.  확인: XP SP3 (std · 32 bpp) · Win98 SE (Cirrus · 24 · 16 bpp) 의
  Q2 창 · GLFRONT — 겹친 창 그대로 · 창을 옮기면 따라감 · `picture ->` 전환 0.
- **앞 버퍼 프로그램** (단일 버퍼 픽셀 포맷 · 스왑 없이 GL_FRONT 에 그리고 `glFlush` — wined3d 의 DirectDraw 주 표면이 그렇다): 실기와
  qemu-3dfx (GLX 창) 에선 앞 버퍼가 곧 화면이지만 우리 pbuffer 는 스왑 때만 읽는다.  그래서 컨텍스트가 **첫 스왑 전** 이고 기본
  프레임버퍼에 그리는 중이면 `glFlush` · `glFinish` 를 내보내기로 본다 (그때 그리는 버퍼를 읽음 · 화면 복귀 타이머도 미룸 ·
  `MGLFlushFront`).  시험 = `tools/guesttest/glfront` GLFRONT.EXE.
- **§pt-hold (2026-12-06 사용자 «1 번»)**: 화면 모드를 바꾼 프로그램 (전체 화면) 이면 표시 타이머 · 컨텍스트 삭제로는 VGA 로 돌아가지
  않고 마지막 3D 프레임을 둔다 — 게스트가 다른 모드를 걸 때 (바탕화면 복귀) · 새 컨텍스트 · DLL 해제에서 끝남.  까닭: qemu-3dfx 의
  표시 타이머 (`DispTimerMS` 2000) 는 3DMark2000 이 다음 장면을 싣는 동안 VGA 로 돌아가 그린 적 없는 VRAM (쓰레기) 을 보였다.  창
  프로그램은 원본 규칙 (삭제 = 즉시 · 조용함 = 타이머) — 3DMark2000 런처가 시작 때 컨텍스트를 잠깐 만들었다 지우므로.  모드 신호 = VGA
  프레임 끝마다 래스터 크기 · CR13 · CR1B · VBE DISPI, 3 프레임 같아야 바뀐 것으로 (`glidept_vga_mode`).
  (모드 전환 직후 ~2 초의 화면은 게스트 몫이다: XP Bochs VBE 드라이버는 DISPI ENABLE 에 NOCLEARMEM 없이 써 검정 · Win98 은 회색.)
- ★**OpenGL 프로그램은 한 번에 하나 (2026-12-06 사용자 «A»)**.  메일박스 · FIFO · 호스트 GL 문맥이 하나뿐인데 qemu-3dfx 는 두 번째
  프로세스를 같이 쓰게 붙였다 → 잠금 없는 메일박스 경주로 진 쪽이 영원히 기다린다.  DLL 적재 때 `m_owner` 를 lock cmpxchg 로 잡는다
  (`osaClaim`) — 살아 있는 다른 주인이면 매핑을 거두고 적재 거절 (9x «OPENGL32.DLL 파일을 시작할 수 없습니다» · XP 0xc0000142 · 사유는
  GLIDEPT.LOG) · 죽은 주인 (작업 끝내기) 은 넘겨받음 · 떠날 때 놓음 (`osaRelease`).  Windows 의 말은 파일이 깨진 것처럼 들리므로
  거절하는 쪽이 `m_refused` 를 세우고 우리 앱이 «OpenGL: another program is using it - close that one first» 를 띄운다.  SOFT 리셋 (9x 재시작의 8042 · 92 · CF9 RCPU=0) 은
  장치를 두므로 호스트가 `m_owner` 를 비운다 (`[glidept] soft reset — the OpenGL owner … freed`) — 9x PID 는 비튼 주소라 다음 부팅의 산
  프로세스와 겹칠 수 있다.  ★거절 사유 GLIDEPT.LOG 는 현재 폴더에 쓴다 — 쓰기 금지 매체에서 띄우면 Windows 쓰기 금지 대화 상자가 먼저 뜬다.
- **§bo-shadow — 버퍼 map 은 GL 에서 되읽지 않는다 (2026-12-20 · `qmesa/mesapt_shadow.c`)**: One-copy 라 게스트가 받는 것은 버퍼의
  사본이고, 게스트가 안 쓴 바이트도 flush 때 그대로 돌아가야 하므로 (wined3d 는 잠근 범위를 통째로 flush) map 전에 내용을 채워야 한다.
  원본은 map 마다 GL 에서 되읽었다 → UNSYNCHRONIZED 인데도 GPU 를 기다리고, 그래픽 메모리 읽기는 ~100 MB/s.  이제 첫 map 때 한 번만 읽고
  그 뒤의 쓰기 (glBufferData · SubData · flush · unmap) 를 따라가는 사본에서 채운다.  GPU 가 쓸 수 있는 버퍼 (픽셀 팩 · transform feedback ·
  SSBO …) 는 예전 길 · glCopyBufferSubData · Named/Clear 계열 · 둘째 컨텍스트면 통째로 끈다 (`buffer shadow off: …`).
  `MESAPT_BOSHADOW=0` 끔 · `=2` map 마다 GL 내용과 대조 (3DMark03 데모 1.6 만 번 · 다름 0).
  3DMark03 데모 (윈도우 · `tmp/xp-3dm03` · HV_ONLY · Vega 8 · 800×600): 편대 비행 21~23 → 44~52 fps · 연기 · 격추 1~14 → 31~56 fps
  (가장 긴 프레임 1.3 s → 67 ms).
- **§vbl — 스왑 간격은 게스트 화면의 귀선을 기다린다 (2026-12-20)**: `wglSwapIntervalEXT(n)` 이면 DLL 이 스왑 **앞에서** 앞 프레임이 나간 뒤 `m_vbl` 이
  n 만큼 갈 때까지 기다린다 (`osaVblWait` · 200 ms 면 포기 — 화면 꺼짐 · 모드 전환).  앞에서 기다리므로 화면보다 느린 프로그램은 안 묶이고 (반으로 안
  떨어짐) 안 보인 채 덮이는 프레임도 없다.  부른 적 없거나 0 이면 안 기다린다.  플래그 bit 2 가 없는 호스트 (`osa-glided`) 에선 qemu-3dfx 의
  `GetTickCount` 제한 그대로 — XP 에서 ~15.6 ms 눈금이라 빈 장면도 56 fps 에 묶인다.  옛 DLL 도 새 호스트에서 예전대로 돈다.
  확인 (윈도우 · HV_ONLY): XP 3DMark03 데모 56 → 59~60 fps · 가장 긴 프레임 19 ms (`tmp/xp-3dm03`) · Win98 SE Q2 OpenGL 60 fps (`tmp/x2-w98-win`).
- **§vbl · Glide** — `grBufferSwap(n)` 도 같다 (GLIDE · GLIDE2X · GLIDE3X.DLL · DOS OVL · `wrapper/osa_vbl.h`).  기다리는 것은 Voodoo 자기 주사율이 아니라 **게스트
  VGA 의 귀선**이다 — Glide 그림도 거기서 나간다 (DOS 글자 모드면 70 Hz).  호스트는 화면이 달라고 한 장을 기다리는 호출보다 **먼저** 읽는다 (`thread_main`) — 스왑이
  앞서면 그 장이 덮여 60 장 중 7 장이 안 보였다.  확인 (윈도우 · HV_ONLY): Q2 `3dfxgl` XP 55 (화면엔 51) → 59 (59) · Win98 SE 60 (60) · Glide 3 `g3tri` XP 60 ·
  DOS GTA 3dfx 데모는 전후 모두 23 (게임 자신의 속도).  GLIDE.DLL (2.1.1) 은 빌드 · 내보내기 대조까지 (돌린 게임 없음).
- 윈도우 PC 에서 DLL 넷 · DOS OVL 만 다시 만들기 = `tools/guestdrv/glide-pt/build-win.sh <지금 CD>` (CD 의 나머지는 그대로 둔다).
- 진단: 프레임이 오는 동안 5 초마다 `[mesapt] … swaps/s …` (가장 긴 프레임이 호스트 GL 안이었나 밖 — 게스트 · 넘김 — 이었나) + `map read-back` (되읽기) 줄 (§mpt-rate).
- 진단: `MESAPT_STATS=1` — 5 초마다 호출 수 · 프레임 수 · 많이 부른 FEnum · 그 밖의 레지스터 (`[mesapt] stats`).
- 판 확인: qemu-3dfx 의 커밋 도장 대조 없음 (§4 와 같음).  qemu-3dfx 의 **컨텍스트 차단 목록** (`ASSERT_ATTEST` — 게스트 디버그 문자열의
  SHA-1 이 목록에 있으면 컨텍스트 거절) 은 우리 포크에 없다.
- 스냅샷: OpenGL DLL 이 적재돼 있으면 거절 (§5 와 같음).
- **Direct3D (wine9x)**: D3D7/8/9 → wine9x → 우리 OPENGL32.  ★**공개 wine9x 1.7.55.45 바이너리는 SSE2 를 쓴다** — SSE 없는 90s 머신
  (펜티엄 II) 에선 «잘못된 명령» 으로 죽는다.  (사용자 12-04: «우리가 빌드해서 CD 에 싣자») 소스 = `third_party/wine9x` (README.osa.md ·
  바꾼 것 없음) · `build.sh` 가 `config.mk-sample` 그대로 (`-march=pentium2` · pthread9x · nocrt) 빌드해 (SSE 명령이 하나라도 있으면 실패)
  CD 의 **`D3D\`** 에 싣는다: DDRAW.DLL (`ddraw_98` 스위처) · WINEDD · WINED3D · D3D8 · WINED8 · D3D9 · WINED9 · README.TXT ·
  **`D3D\XP\`** (NT 계열 스위처 셋 `d3d8_xp` · `d3d9_xp` · `ddraw_xp` 를 같은 이름으로 — 2000/XP 는 `D3D\*.DLL` 을 복사한 뒤 `D3D\XP\*.DLL`
  을 덮어쓴다).  쓰는 법 = 게임 EXE 옆에 `D3D\*.DLL` + `OPENGL\OPENGL32.DLL` 복사 (시스템 파일은 안 건드림).  게스트에 DX9 런타임 필요.
  - 그려진 것: Win98 SE — Q2 OpenGL · 3DMark2000 (D3D7) · 3DMark2001 SE (D3D8) · 3DMark03 3.1.3 (D3D9 · 네 장면) · XP SP3 (HV_ONLY · std +
    Bochs VBE 1024×768×32) — 같은 셋.
  - 3DMark2001 SE 설치기의 «텍스처 변환» 은 InstallShield 엔진 (`Program Files\Common Files\InstallShield\Engine\6\Intel 32\IKERNEL.EXE`)
    프로세스가 D3D8 을 LoadLibrary 하므로 **그 폴더** 에 D3D8 · WINED8 · WINED3D · OPENGL32 를 미리 두어야 변환된다.
  - 3DMark03 은 **32 bpp 화면 모드** 가 있어야 한다 — Cirrus GD5446 Win98 드라이버는 24 bpp 까지라 게임 테스트를 못 돌림 → `std` 카드 +
    vmdisp9x.  3DMark03 3.6.0 (UL 사이트판) 은 SI3.dll 이 서브시스템 5.0 이라 Win98 에서 안 뜬다.
  - ★**평평한 감마 램프는 거절** (`mesapt_cntx.c` wglSetDeviceGammaRamp3DFX): wine9x 의 스왑체인이 0 으로 지운 «원래 램프» 를 해제 때
    `SetDeviceGammaRamp` 로 되돌려 호스트 감마표가 전부 0 이 됐다 (3DMark03 의 모든 프레임이 검정).  한 채널이 전부 같은 값이면 램프가
    아니라고 보고 거절 (현재 램프 유지 — Windows GDI 도 그렇게 먼 램프는 거절).
- ★Q2 폴더에 `wrapgl32.ext` (`ExtensionsYear,2000`) 가 없으면 Q2 가 확장 문자열에서 죽는다 (라이브러리 Q2V1 원본엔 없음).
- 호스트 OpenGLid.ini 는 OpenGLide 자신의 `Version=` 이 있어야 읽힌다 (없으면 기본값 fbRam 8 로 다시 써서 3dfxgl 이 소프트웨어로 떨어짐) — 판 문자열이 고정된 openglide 커밋에 묶여 있다.

### §win-full — 바탕 화면 해상도 그대로의 전체 화면 (2026-12-20 · B3)

화면 모드가 안 바뀌니 창으로 읽혀, 스왑마다 호스트가 프레임을 읽고 게스트가 GDI 로 그렸다 (Quake 2 276 fps ↔ 모드를 바꾸는 판 651).
이제 게스트가 스왑 · 플러시 앞에 `m_client` 비트 31 로 «이 창이 맨 앞이고 클라이언트 영역이 화면 전체» 를 알리면 전체 화면처럼 덮는다.

- 다른 창이 앞에 오면 다음 스왑부터 (활성 메시지가 오면 바로) §win 창 길.  표시 타이머 · 문맥 삭제 때 거두는 것은 그대로.
- 덮는 동안에도 1 초에 한 번은 §win 길로 게스트 창에 그린다 — 덮개가 걷힐 때 (긴 로딩 · 강제 종료) 안 그린 창이 안 보이게.
- 새 OPENGL32.DLL 이 있어야 한다 (옛 DLL = 예전처럼 창 길).  `osa-glided` 는 비트를 안 본다 — 그 VMM 화면 안에 그리는 그대로.
- 확인 (XP · HV_ONLY · Quake 2): Win+R 실행 창 · Alt+Tab 복귀 · 종료 · 강제 종료 · 640×480 창 모드.

### §win-min — 최소화된 프로그램은 화면을 덮지 않는다 (2026-12-20)

화면 모드를 바꾼 게임 (Quake 2 800×600 · 바탕 1024×768) 이 최소화된 뒤에도 스왑을 계속하면, 활성 메시지로 거둔 3D 그림을 다음 스왑이 다시 얹어 바탕 화면을 가렸다.
이제 게스트가 스왑 · 플러시 앞에 그 창 (또는 그 부모) 이 최소화됐는지 보고 `m_client` = 1 (너비 1 · 높이 0) 로 알린다 — 0 은 «모름» 이라 따로 둔다.  그동안 호스트는 VGA 를 보인다.

- 새 OPENGL32.DLL 이 있어야 한다 (옛 DLL = 예전처럼 덮음 · 새 DLL + 옛 호스트도 예전 그대로).
- 확인 (윈도우 호스트 · XP · HV_ONLY · Quake 2 800×600): 옛 DLL 로 재현 → 새 DLL 은 Alt+Tab 에 바탕 화면 · 다시 Alt+Tab 에 게임.  리눅스 호스트 (새 PC) 도 같음: 옛 DLL 재현 · 새 DLL 통과.
  윈도우 호스트에서 더 봄: XP 1024×768 (바탕 화면과 같은 해상도) Alt+Tab 왕복 · XP 640×480 창 위에 명령 창 겹침 · Win98 800×600 Alt+Tab 왕복 — 정상.

### §bufslot — 버퍼 객체의 자리 (2026-12-20 · B3)

One-copy 의 `glMapBufferRange` 는 매핑 때마다 버퍼 **전체**를 먼저 읽어 왔다 (qemu-3dfx 그대로 — 게임이 안 쓴 바이트를 지키려고).
wine9x 는 정점 · 색인 버퍼를 NOOVERWRITE 로 프레임에 수십 번 매핑한다 — 3DMark03 폭격기 장면에서 55 번 × 약 770 KB.
이제 통째로 매핑되는 정점 · 색인 버퍼는 BAR2 0xE000000 (32 MB) 에 자리를 갖고 내용이 매핑 사이에 남는다.

- 자리가 버퍼와 같은 동안은 다시 안 읽는다.  매핑 말고 버퍼를 쓰는 호출 (`glBufferData` · `glBufferSubData` · 복사 …) 이 오면 버린다.
- GPU 가 쓸 수 있는 대상 (팩 · 변환 피드백 …) 에 묶인 적 있는 버퍼 · 일부만 매핑 · PERSISTENT 는 자리를 안 준다.
- **§bo-shadow 와 나눠 맡는다** (두 PC 가 같은 날 따로 만든 것을 합침): 자리를 못 받는 매핑 (일부만 · 16 MB 넘음 · `glMapBuffer`) 과 자리의 첫 채우기는 §bo-shadow 의
  사본에서 — 자리가 있는 동안 그 버퍼의 사본은 버린다 (`bsh_slotted` · 같은 내용을 두 벌 따라가지 않게).
- 게스트 DLL 은 그대로다 (호스트가 준 오프셋을 FBTM 에 더한다).  끄기 = `MESAPT_BUFSLOT=0`.

### 성능 (2026-12-20 · B3)

계기 = `MESAPT_TRACE=<파일>` — 스왑마다 한 줄 (간격 · 호스트 몫 · 호출 수 · 읽어 오기 · 가장 긴 호출 · 매핑 채우기).
조건 = Ryzen 7 PRO 7745 · ★게스트 OpenGL 은 **CPU 내장 그래픽** (raphael_mendocino) 에서 돈다 — 이 PC 의 RX 9060 XT 가 아니다 (우리 · QEMU 축 모두 · 로그의 `[mesapt] AMD …` 줄) · governor powersave · 헤드리스 (dummy · CPU postfx) · XP · i845 · std · HV_ONLY · 판마다 1 번.

| 장면 | 앞 | §bufslot |
|---|---|---|
| 3DMark03 데모 150~220 초 · 25 ms 넘는 프레임 | 329 / 3844 | 1 / 4091 |
| 같은 구간 · 프레임당 호스트 시간 | 7.20 ms | 2.74 ms |
| Quake 2 timedemo 1024×768 · 바탕 화면도 1024×768 (창 경로 — 스왑마다 읽음) | 276 fps | 278 fps |
| Quake 2 timedemo 1024×768 · 바탕 화면 800×600 (전체 화면 경로) | 651 fps | 639 fps |

§win-full 뒤 (governor performance · 판마다 1 번): Quake 2 바탕 화면 1024×768 = 654 fps · 800×600 = 655 fps.

#### 축별 대조 (XP SP3 · governor performance · 판마다 1 번 · 표시한 것만 2 번)

QEMU = 11.1.4 KVM (`-cpu host` · 512 MB · virtio-blk · std VGA) + `osa-glided` — ★우리 PT 의 실행부와 같은 코드라 «PT 가 옳다» 의 독립 증거가 아니라
VMM 몫의 대조다.  wine = 10.0 으로 호스트에서 바로 (계보가 다른 축).  우리 · QEMU 모두 헤드리스이고, 화면 후처리 몫을 빼려고 우리는
`PRESENT_PERIOD=1000000` (괄호 = 기본 조건).

| Quake 2 timedemo | 우리 HV_ONLY | 우리 JIT_ONLY | QEMU-KVM | wine |
|---|---|---|---|---|
| 1024×768 전체 화면 (바탕 800×600) | 688 (648) fps | (231) | 734 · 화면 켬 755 | 765 · 763 (창) |
| gl_mode 4 창 (바탕 1024×768) | 361 (323) | — | 428 · 화면 켬 395 | — |

3DMark03 데모 (800×600 · 프레임 제한 끔 `ContextVsyncOff,1`) — 20 초 구간의 fps:

| 구간 | 우리 · 앞 (2 판) | 우리 · §bell-spin | QEMU-KVM (2 판) | wine + 같은 wine9x | wine 자체 D3D9 |
|---|---|---|---|---|---|
| 100~120 s | 416 · 413 | 425 | 463 · 460 | 2069 | 366 |
| 120~140 | 1402 · 1389 | 1506 | 1627 · 1633 | 110 | 112 |
| 140~160 | 462 · 459 | 540 | 605 · 601 | 96 | 38 |
| 160~180 | 382 · 377 | 462 | 525 · 527 | 23 | 20 |
| 180~200 | 794 · 786 | 1052 | 1174 · 1174 | 19 | 28 |
| 200~220 | 1148 · 1139 | 1354 | 1421 · 1418 | 44 | 67 |

- 기본 조건 (수직 동기) 의 HV_ONLY 는 데모 처음부터 225 초까지 60 fps (20 초 뒤로 25 ms 넘는 프레임 12 개).  JIT_ONLY 는 30~40 초부터 대체로 55~58 fps ·
  무거운 장면 41~49 fps · 로딩이 낀 첫 40 초 18~28 fps.
- 0~100 초는 세 VM 축이 ±4 % 안이다.  wine 은 이 앱의 상한이 **아니다**: 120 초 뒤의 장면에서 게스트보다도 느리다 (32 비트 앱을 64 비트로 돌리는 «실험적
  wow64» 판이라 버퍼 매핑이 의심되지만 확인 안 함).  Quake 2 에서만 상한으로 읽는다.
- 창 경로의 차이 = 게스트가 화면 메모리에 그리는 몫이다.  화면이 «바뀐 페이지» 를 거둔 뒤의 첫 쓰기마다 폴트가 나고, 우리는 초당 60 번 · QEMU 는
  화면을 켜면 33 번이다 (느린 프레임의 수가 그대로 60 · 33).  안 고침.
- 남은 5~12 % (3DMark03 무거운 장면) 의 원인 (12-20 · HV_ONLY · 창 없는 판 · 동기 · 화면 내보내기 제한 끔 · 우리 조건마다 한 판 · QEMU 두 판):

  | 본편 구간 (초) | 우리 (위 표의 조건) | + glthread | + 잠들기 전 3 ms 지켜봄 | QEMU | QEMU · glthread 끔 |
  |---|---|---|---|---|---|
  | 100–120 | 420 | 436 | 444 | 459 · 463 | 442 |
  | 120–140 | 1493 | 1531 | 1579 | 1608 · 1627 | 1555 |
  | 140–160 | 545 | 558 | 573 | 605 · 605 | 583 |
  | 160–180 | 463 | 475 | 482 | 520 · 525 | 506 |

  - ① **Mesa 의 glthread 가 우리 쪽만 꺼져 있었다** (2.5~4 % · 양쪽에서 켜고 꺼 봐도 같은 크기).  Mesa 는 `sched_getaffinity(getpid())` — «주 스레드» 의
    코어 수 — 를 세는데 우리 주 스레드는 코어 하나에 묶인 vCPU 다 → «CPU 1 개» → 끔.  ★창 없는 판 (`SDL_VIDEODRIVER=dummy`) 만의 일이다: 창이
    있으면 화면 컨텍스트가 묶기 전에 Mesa 를 깨운다 (Xvfb 에서 16 개로 셈 확인).  어플라이언스 (KMS) 는 안 봤다.  **창 없는 3D 측정은 `mesa_glthread=true` 로.**
  - ② vCPU 가 50 µs 넘는 호출에서 잠든다 (1.5~3 %).  QEMU 축의 게스트는 우편함을 보며 돌아 안 잠든다.  `MESAPT_SPIN_US=3000` 의 대가 = osa-mesa 코어 68 → 91 %.
  - ③ ①② 를 맞추면 호스트 OpenGL 일은 QEMU 와 같고 (프레임당 ±12 µs), 남는 것은 게스트 쪽이다: 초인종이 많은 장면 (프레임당 30~58 번) 에서 호출당
    2.3~2.9 µs 로 고르다 — 초인종이 사용자 공간까지 나왔다 오는 값 (QEMU 는 ioeventfd 로 커널에서 끝남) → **고침: 아래 §bell-ioev**.
    100–120 초 (프레임당 8 번) 의 90 µs 는 이것으로 설명되지 않는다 — 미상.
  - ✗ 원인 아님: 게스트 RAM 의 2 MB 연결 (510 MB 전부 2 MB 로 합쳐도 구간마다 +1 % 안) · vCPU 코어 고르기 · 짝 논리 코어 비우기 · 보이는 CPU.
  기각: 보이는 CPU (QEMU 를 Pentium 4 로 꾸며도 같음).

### §bell-spin — 초인종 하나에 스레드 두 번 깨우기 (2026-12-20 · B3)

프레임당 빠져나오는 횟수는 QEMU 와 같은데 (55~150 번) 초인종 (3DMark03 에서 프레임당 10~50 번) 의 값이 달랐다: QEMU 는 게스트가 우편함을 보며
돌고, 우리는 vCPU 스레드가 OpenGL 스레드를 깨우고 잤다가 다시 깨어났다.  이제 두 쪽이 자기 전에 최대 50 µs 서로를 지켜본다 — 무거운 장면
+17~32 %.  (HV 엔진은 이제 §bell-ioev — 이 절은 JIT 엔진의 길.)  OpenGL 호출이 없을 때는 안 돈다.  `MESAPT_SPIN_US=<n>` (0 = 예전) · CPU 4 개 미만인 호스트는 끔.

### §bell-ioev — HV 엔진의 초인종을 커널 안에서 끝냄 (2026-12-20 · B3)

KVM 위에서 도는 게스트의 벡터 1 초인종은 KVM 이 eventfd 로 바꾼다 (`KVM_IOEVENTFD` · 값 1 만).  우리 프로그램으로 나오지 않고 게스트는
계속 돈다: 완료는 게스트 DLL 이 `m_done_seq` 를 보며 기다린다 — osa-glided 와 같은 길이라 **DLL 은 안 바뀐다** (옛 DLL 도 됨).
OpenGL 스레드는 `m_seq ≠ m_done_seq` 를 «할 일» 로 보고, 호출 뒤 50 µs 는 헤더를 지켜보다 eventfd 에서 잔다.

- 긴 호출 동안 게스트 CPU 가 안 묶인다 — 인터럽트 · 다른 프로그램이 돈다 (§rtc-owed 의 보충도 이 길에선 필요 없다).  대가: 기다리는 동안 게스트가
  돌므로 vCPU 코어는 100 % (QEMU 와 같음).
- JIT 엔진 · ioeventfd 를 거절하는 커널 · 윈도우 호스트 = 예전처럼 초인종 쓰기가 끝날 때 일도 끝나 있다.  Glide (벡터 0) 도 그대로.
- 노브 `MESAPT_IOEV=0` = HV 에서도 예전 길.

3DMark03 본편 fps (XP · HV_ONLY · 창 없는 판 · 동기 · 화면 내보내기 제한 끔 · `mesa_glthread=true` · 우리 한 판씩 · QEMU 두 판):

| 구간 (초) | 앞 | §bell-ioev | QEMU-KVM + osa-glided |
|---|---|---|---|
| 100–120 | 436 | 449 | 459 · 463 |
| 120–140 | 1531 | 1642 | 1608 · 1627 |
| 140–160 | 558 | 657 | 605 · 605 |
| 160–180 | 475 | 564 | 520 · 525 |
| 180–200 | 1065 | 1338 | 1174 |
| 200–220 | — | 1458 | 1421 |

Quake 2 timedemo (XP): 전체 화면 640×480 (`gl_mode 3` · 바탕 1024×768) HV 808 (`MESAPT_IOEV=0`) → 867 · HYBRID 870 · JIT 267 · 800×600 창 360 → 434 fps.  Windows 시계 100.1 % (제한 끔 · 기본 조건
둘 다) · 기본 조건 (수직 동기) 60 fps 그대로.  Win98 SE (8259 머신 · 옛 DLL · HV) Quake 2 화면 확인.  안 본 것: 어플라이언스.

### 두 PC 의 것을 합친 뒤 (2026-12-20 · `b2b8d3dec` · 새 DLL · XP · HV_ONLY · 판마다 1 번)

- 3DMark03 (위 표와 같은 조건): 100–120 초 461 · 120–140 1661 · 140–160 656 · 160–180 569 fps — 합치기 전 (449 · 1642 · 657 · 564) 과 같다.
- 3DMark03 기본 조건 (수직 동기) · `MESAPT_BUFSLOT=0 MESAPT_BOSHADOW=2`: 125 초까지 60 fps · 대조 1.2 만 번 다름 0.
- Quake 2 `gl_mode 3`: HV 862 · JIT 265 fps (앞 867 · 267) · `gl_mode 6` (1024×768 · 바탕 800×600): HV 739 · JIT 240.
- Glide (`3dfxgl` · 간격 1): 59.4 fps · 읽어 오기도 초당 58~59 (안 보인 채 덮인 장 없음).

### §vbl · §rtc-owed — 수직 동기 프로그램의 프레임 간격 (2026-12-20 · B3)

3DMark03 데모 (XP · HV_ONLY) 의 프레임이 16.7 ms 가 아니라 15~18 ms 를 오갔다 (약 58 fps).  원인 둘과 고친 것:

1. **프레임 제한이 Windows 시계 눈금에 묶였다.**  스왑 간격 1 을 청하면 래퍼가 `swapFps = 0xFE` (254 fps 제한) 을 걸고 `GetTickCount` 로
   기다렸다 — 그 값은 15.6 ms 마다만 바뀐다.  → **§vbl** (위 · §8): 두 PC 가 같은 날 따로 고쳐서,
   합치며 스왑 앞에서 기다리는 쪽 (`osaVblWait` · 플래그 bit 2) 하나만 남겼다.  아래 표는 합치기 전의 방식 (스왑 뒤에 기다림) 으로 잰 것이다.
2. **그 시계가 늦게 갔다.**  초인종이 vCPU 를 붙잡는 동안 (프레임당 2~3 ms) RTC 1024 Hz 인터럽트가 겹쳐 사라졌다.  → **§rtc-owed**
   (`cmos.c`): 붙잡힌 동안 놓친 틱을 세어 두었다가 반 주기 자리에 하나씩 보충한다 (많아야 1 초 치).

| 같은 데모 · 판마다 1 번 | 전 | 뒤 |
|---|---|---|
| Windows 시계 ÷ 호스트 시계 (마지막 10 초 · 그 앞 10 초) | 92.1 · 94.5 % | 100.2 · 100.3 % |
| 데모 20 초 뒤의 구간: fps · 중앙 · p99 | 58 · 17.2 · 33.1 ms | 60 · 16.9 · 19.0 ms |

Quake 2 timedemo 1024×768 (HV_ONLY): `gl_swapinterval 0` = 652.6 · `1` = 59.4 fps.  JIT_ONLY 는 3DMark03 이 뜨고 도는 것만 봤다.

**윈도우 호스트 (같은 날 · Ryzen 3 2200G · 박스 러너 · 합친 판)** — 거기선 §rtc-owed 만으로 모자랐다: 3D 중 XP 시계 89~96 %.  RTC 콜백은 작업자
스레드에서 돌고, 작업자가 늦는 동안 온 발화는 하나로 합쳐진다 (윈도우는 스레드를 10~25 ms 씩 세워 두는 일이 있다 — 10 초에 10240 번일 콜백이 8600 번).
→ 콜백 수가 아니라 **기한** 으로 틱을 세고, 합쳐진 틱도 빚에 넣는다: 전달 10 초에 10113~10272 번 · 시계 81 초에 0.5 초 안 (HV) · 135 초에 0.1 초 (JIT).

| 윈도우 호스트 · 60 Hz | 결과 |
|---|---|
| XP HV · 3DMark03 데모 800×600 | 무거운 비행기 장면 49~59 fps (합치기 전 34~57) · 나머지 59 · 옛 DLL + 새 호스트도 됨 |
| 같은 데모 · `MESAPT_BUFSLOT=0 MESAPT_BOSHADOW=2` | 매핑 16,000 번 대조 · 다름 0 |
| XP HV · Quake 2 OpenGL 1024×768 (§win-full) | 59 fps · 다른 창이 앞에 오면 바탕 화면 · Alt+Tab 으로 돌아옴 |
| XP JIT · Quake 2 OpenGL 800×600 | 59 fps |
| XP HV · Quake 2 Glide 800×600 | 59 fps · 화면에 보인 것 59 |
| Win98 SE HV · Quake 2 OpenGL 1024×768 · Glide 800×600 | 60 · 60 fps |

**리눅스 호스트 전후 비교 (같은 날 · Ryzen 7 PRO 7745 · 창 없음 · XP HV_ONLY · Quake 2 800×600 `+map demo1` · 각자 커밋의 DLL · 둘 다 내장 GPU (`PT_GPU=0`) · 번갈아 2 판씩)** — 회귀 없음:

| 구간 | `f5534caf` (합치기 전) | `bbd2eaef` |
|---|---|---|
| 조용함 20 초: fps · 33 ms 넘은 장 | 59.8 · 59.6 · 2 · 4 장 | 59.6 · 59.6 · 4 · 4 장 |
| 0.3 초마다 프로세스 둘 | 59.9 · 59.7 · 1 · 3 장 | 59.8 · 59.8 · 2 · 2 장 |
| 제한 없음 | 821 · 820 fps | 892 · 898 fps (모니터 카드 960 · 한 판) |
| timedemo 640×480 (한 판씩) | HV 791 · JIT 268 | HV 837 · JIT 265 |

XP 시계 (3DMark03 중 · HV): 기본 · `MESAPT_IOEV=0` 둘 다 100.1~100.2 %.  JIT 은 안 잼.

**윈도우 호스트 전후 비교 (같은 날 · Ryzen 3 2200G · 같은 조건과 자 · 숨은 데스크톱 · 옛 → 새 → 새 → 옛)** — 회귀 안 보임:

| 구간 (5 초 줄마다 33 ms 넘은 장) | `f5534caf` | `bbd2eaef` |
|---|---|---|
| 조용함 | 59 fps · 1 1 1 2 2 / 1 0 2 2 0 | 59 fps · 두 판 모두 0 |
| 부하 | 51~58 fps (한 줄 34) · 5 12 18 16 14 14 / 6 20 35 4 18 13 | 54~58 fps · 2 12 9 11 10 13 / 2 11 13 12 12 9 |
| 제한 없음 | 122~127 fps | 125~129 fps |

윈도우에서 부하 중 끊기는 것은 합치기 전부터 있었다 (리눅스의 새 PC 에선 같은 부하에 안 끊긴다) · 까닭과 수정 = §pt-prio (DESIGN-WINDOWS-PORT) — 위 표는 그 전의 값.  늘 조용함 → 부하 순서로 쟀고, 호스트 표시 쪽에서 버려진 장은 이 자로 안 보인다.

**리눅스에서 남는 33 ms 넘는 장 = XP 가 병렬 포트를 물어보는 것** — 부팅 뒤 한동안 5.06 초마다 커널 스레드 하나가 포트 0x379 (LPT1 상태) 를 읽으며 35 ms 쯤씩 두 번 헛돌고
(`HV_RIPSAMP` · 늦은 장의 표본 거의 전부), 그동안 게임이 못 돈다.  합치기 전에도 있고 3DMark03 에서도 같다.  얼마 뒤 스스로 멈춘다 → 프레임 간격은 로그온 1 분 뒤부터 잰다.
LPT 를 끄면 (`parallel_enabled = off` · §lpt-en 뒤) 없어진다: 같은 판에서 33 ms 넘은 장 5 초마다 1 → 0 (켠 판과 한 판씩).  드라이버 이름은 안 봄 (parport.sys 로 짐작).
§lpt-en: 그전엔 i845 에서 LPT 를 꺼도 게스트에 있다고 알렸다 — SeaBIOS 가 LPC_EN 의 LPT 비트를 늘 켰고 DSDT 의 `_STA` 가 그것을 읽는다.  이제 378h 에 포트가 있을 때만 켠다 (`pciinit.c`).

## 9. 화면 규칙 (호스트가 지킬 것 · 2026-12-06 사용자)

장치 규격이 정하는 것은 **무엇을 · 언제 게스트 화면 대신 보이는가** 까지다.  그것을 **어떻게** 띄우는지 (창 · 합성 · 스케일링 ·
다른 VMM 의 화면) 는 호스트 구현의 몫이다 — 장치는 다른 VMM 의 화면 방식에 관여하지 않는다.

- **화면 모드** = 호스트가 아는 게스트 표시 모드.  게스트 VGA 를 보는 호스트 (우리 VMM) 는 VGA 레지스터 서명 (3 프레임 머문 것 —
  모드 설정 도중을 «바뀜» 으로 읽지 않는다) · VGA 를 못 보는 호스트 (다른 VMM 옆 데몬) 는 `m_screen` (게스트가 레지스터 호출마다 —
  DLL 적재 포함 — 쓰는 화면 크기).  **기준 모드** = OpenGL DLL 적재 (0xFBC `0xA0320`) 때의 화면 모드 (= 데스크톱).
- **Glide** — 늘 전체 화면 (Voodoo 의 패스스루 릴레이): `grSstWinOpen` 부터 `grSstWinClose` (또는 DLL 해제) 까지 장치 그림이 게스트
  화면을 대신한다 (게스트가 `grSstControl` 로 끄고 켜는 동안은 그대로 따름).  그림 = 스왑 뒤의 앞 버퍼 · Glide 해상도.
- **OpenGL · 전체 화면** (화면 모드 ≠ 기준): 문맥이 그리는 동안 스왑 (과 §8 앞 버퍼 프로그램의 `glFlush` · `glFinish`) 마다의 기본
  프레임버퍼 (`m_screen` 크기 · 감마 적용) 가 게스트 화면을 대신한다.  **거두는 때 (§pt-hold)** = 화면 모드가 다시 바뀔 때 · 다른 문맥이
  그릴 때 · DLL 해제 — GL 호출이 끊겨도 (장면 싣기) 표시 타이머로 거두지 않는다 (거두면 그린 적 없는 VGA 메모리가 보인다).
- **OpenGL · 창** (화면 모드 = 기준): 호스트는 게스트 화면을 **덮지 않는다**.  §8 §win 대로 프레임을 0xC000000 에 돌려주고
  (`m_client` 크기 · 아래 줄부터 BGRX · 감마 적용) `m_wframe` 에 크기를 쓰면 게스트가 그 창에 그린다.  데스크톱 모드 그대로 전체 화면인
  프로그램은 맨 앞에서 화면 전체를 덮는 동안 우리 VMM 에선 위의 «전체 화면» 처럼 덮는다 (§win-full · 2026-12-20).  그래서 창 모드 프로그램은 호스트에 화면 자리가 없어도 (다른 VMM) 게스트 화면 안에 보인다.
- 한 호스트에 그림이 둘이면 Glide 가 이긴다.

호스트 구현 (규격 아님):

| 호스트 | «게스트 화면 대신» 을 띄우는 법 |
|---|---|
| 우리 VMM | VGA 그림 자리 (`glidept_scanout`) — 머신의 모니터 · Scaling 설정 · 창 크기 (§win-size) 그대로 |
| `osa-glided` (다른 VMM 옆) | 자기 창 «OS Adapter 3D» (자기 모니터 출력이 있는 카드처럼) — 전체 화면 프로그램만 · 창 모드 프로그램은 §win 으로 그 VMM 화면 안 |

### §pt-gpu — 그래픽카드가 둘인 PC 에서 어느 카드로 그리나 (2026-12-20)

창 없는 EGL 은 카드를 지정하지 않으면 Mesa 가 `drmGetDevices` 목록의 첫 카드를 연다 — 성능 · 모니터와 무관한 순서다.  새 PC (Ryzen 7 PRO 7745 + RX 9060 XT) 에서는
CPU 내장 그래픽이었다.  이제 모니터가 연결된 카드 → 부팅 화면을 맡은 카드 순으로 고른다 (`src/host/egl_card.h` · OpenGL 과 Glide 라이브러리가 같이 씀).
카드가 하나 · 모니터 없음 · 그 카드가 안 열림 = 예전 길.  윈도우는 안 바뀜.  노브 `PT_GPU`.

XP · HV_ONLY · 같은 빌드에서 `PT_GPU` 로 견줌 · 창 없음 · 제한 끔 · `mesa_glthread=true` · 한 판씩:

| | 내장 | RX 9060 XT |
|---|---|---|
| 3DMark03 0–20 · 20–40 · 40–60 초 | 1353 · 1203 · 905 | 4312 · 3493 · 3170 |
| 60–80 · 80–100 | 984 · 1632 | 3161 · 5724 |
| 100–120 · 120–140 · 140–160 · 160–180 (CPU 가 한계) | 455 · 1669 · 656 · 566 | 467 · 1902 · 686 · 596 |
| Quake 2 640×480 · 1024×768 | 861 · 739 (합친 빌드 · glthread 안 줌) | 894 · 860 |

화면 · postfx 와 한 카드를 나눠 쓰는 값 (X11 창 1440×1080 · GPU postfx · 화면은 늘 RX 9060 XT · 3DMark03 처음 60 초 · 화면 3000 장씩 · 한 판씩):

| 조건 | 3D fps | 화면 한 장 만들기 중앙 · p99 | 25 ms 넘은 간격 |
|---|---|---|---|
| 3D = 내장 · 제한 끔 | 1146 | 0.34 · 0.94 ms | 27 |
| 3D = 9060 XT · 제한 끔 | 3632 | 0.28 · 0.67 ms | 38 |
| 3D = 9060 XT · 제한 끔 · CRT + AA | 3640 | 0.28 · 0.66 ms | 47 |
| 3D = 9060 XT · 기본 (수직 동기) | 59 | 0.26 · 0.46 ms | 38 |

- 카드를 꽉 채워도 화면 한 장의 값은 안 늘었다.  스왑의 읽어 오기도 4.32 → 0.42 ms (내장은 GPU 를 기다린 시간이 든다).
- 25 ms 넘은 간격은 모두 32~33 ms (한 장 건너뜀) 이고 ~17 초마다 몰려서 나온다.  3D 가 다른 카드에 있어도, 60 fps 로 놀아도 같다 → 카드 나눠 쓰기 탓이 아니다.
  원인 (12-20) = SDL 창의 표시 격자 (`present_grid_due` · 16666 µs) 와 게스트 화면 (59.94 Hz · 16683 µs) 의 어긋남: ~16 초마다 게시와 슬롯이 겹치고, 그때 1 ms 폴링의
  흔들림 때문에 슬롯이 빈 채 지나가기를 되풀이해 한 번에 12~17 장을 건너뛴다.  확인: `PRESENT_PERIOD=16500` → 예측대로 1.50 초마다 · `=0` (격자 없음) → 2400 장에 0.
  패스스루와 무관한 박스 러너 (SDL 창) 공통이고, 베어메탈은 page-flip 이벤트를 쓰므로 이 격자가 없다.  고침 = §slot-grace (DESIGN-LINUX-KVM-PIVOT §5.4.1).
- 안 본 것: 어플라이언스 (KMS) · NVIDIA 전용 드라이버 · virtio-gpu 3D (virglrenderer) 가 고르는 카드.
