# 디버그 인프라

> **이 문서의 독자는 Claude(개발 에이전트) 자신이다.** 매 세션 시작 시 먼저 읽고,
> 디버깅 작업을 여기 정리된 인프라 위에서 수행한다. **새 임시 도구를 만들기 전에
> 먼저 여기 이미 있는 것을 쓴다.**
>
> 인프라의 *설계 근거·결정*은 [docs/debug/DESIGN-DEBUG-PIVOT.md](docs/debug/DESIGN-DEBUG-PIVOT.md)
> (6기둥)에 있고, **이 문서는 그 결과물의 *사용법 참조***다.

---

## 0. 절대 원칙 (이 셋은 무조건 지킨다)

이 세 원칙은 모든 디버깅 결정의 상위 규약이다. 인프라 사용 편의보다 먼저 지킨다.
충돌 시 편의가 아니라 원칙이 이긴다.

### 원칙 1 — 항상 되돌릴 수 있는 수정만 한다

에이전트 혼자 하는 수정이 길어지면 너무 멀리 가버려 원상복구가 어려워진다. 막으려면:

- **모든 변경은 되돌리기 쉬운 형태로.** 같은 함수를 한 번에 여러 곳 갈아엎지 않는다.
  한 가설 검증을 위한 최소 변경만 하고, 검증 후 의미 없으면 즉시 되돌린다. 의미
  있으면 그 변경만 따로 커밋한다.
- **진전이 있는 상태에서 작업이 길어지면 중간에 스스로 커밋한다.** 실패 시도가
  포함돼도 괜찮다 — 실패 내역이 git history에 남는 게 "수십 개 변경이 엉킨 단일
  작업 트리"보다 훨씬 낫다. 커밋 메시지에 "실패한 가설"도 명시한다.
- **`CHECKPOINT()` 같은 흐름 무영향 추가는 마음껏.** 나중에 일괄 제거 가능하고
  `DEBUG_MODE == 0`에서 자동으로 사라진다. "이게 필요할까"를 미리 따지지 말고 박는다.
- 반대로 **장치 동작·핸들러 본체 등 흐름에 영향을 주는 코드를 수정하기 전에는**
  그 변경이 어떤 가설을 검증하는지, 무슨 결과가 나오면 되돌릴지를 미리 명확히 한다.
  그 결정이 안 돼 있으면 수정하지 않는다.

### 원칙 2 — 당장의 테스트를 위해 설계 원칙·목표를 포기하지 않는다

OS Adapter의 목적은 *특정 한 OS를 부팅시키는 게 아니라* OS 가 기대하는 당대 PC를 온전히
재현해 **그 시대에 돌아가던 모든 OS가 돌아가게** 하는 것이다 (CLAUDE.md — 모든 시대의 OS). 이에 어긋나는 수정은 받지
않는다:

- **장치 분리 원칙 절대 유지.** 모든 가상 장치는 실제 HW처럼 I/O 포트·MMIO·DMA로만
  통신한다. 어떤 테스트를 통과시키려고도 이걸 우회하지 않는다. BIOS가 장치 내부
  상태를 직접 건드리거나 장치가 BIOS 함수를 직접 호출하는 변경은 *나중에 반드시
  문제가 된다.*
- **특정 OS 기준의 우선순위 금지.** "FreeDOS만 일단", "Win95에 필요한 것만" 같은
  사고 금지. 장치/BIOS는 HW 표준과 SeaBIOS/IBM BIOS Listing 기준으로 본다.
- **이미 메모리에 남은 설계 원칙들**(F000 사용·BIOS↔장치 분리·호스트→게스트 호출
  방향 등)은 디버깅 중에도 그대로 적용된다.
- **사소한 방향 수정도 보고 후 진행한다.** 작은 부분이라도 마음대로 하지 말고
  반드시 알리고 동의를 구한다.

### 원칙 3 — 원인을 파악한 뒤에 수정한다

> *"이유는 모르겠지만 이렇게 바꾸니까 됐다"* — 이건 해결이 아니다.

목적은 당장의 테스트 통과가 아니라 **버그를 찾아 고치는 것**이다. 매 수정마다:

- **재현되는 정확한 조건을 먼저 좁힌다.** 어떤 시나리오·입력·시점인가. (이게 본
  인프라 — regs/mem/스냅샷 — 의 핵심 용도다.)
- **원인을 끝까지 추적한다.** "여기서 값이 이상하다"에서 멈추지 말고 "왜 이상한
  값이 거기 들어갔나"로 한 단계 더 거슬러간다.
- **왜 우리 가상 장치가 실제 당시 컴퓨터처럼 작동하지 않는지** 조사한다.
  Bochs/DOSBox/SeaBIOS/IBM BIOS Listing/Intel SDM 등 레퍼런스와 대조한다(§9). 우리가
  표준에서 벗어났는지, 표준 자체를 잘못 이해했는지 식별한다.
- **그 다음에** 원칙에 맞게 고친다. "바꿨더니 됐다"가 아니라 "여기가 표준에 맞지
  않게 X였고 Y로 고치니 표준대로 동작하므로 당연히 통과한다"의 형태여야 한다.
- 여전히 원인을 모르겠으면 보고한다. 추측으로 수정하지 않는다.

관련 메모리: `feedback_correctness_not_test_passing` · `feedback_no_premature_bug_close` ·
`feedback_realhw_is_the_target_not_qemu` · `feedback_why_question_means_explain_not_fix`.

---

## 1. 현재 구조

우리 앱은 **thin Linux + KVM 어플라이언스**다. 두 가지
실행 형태가 있고, 각각 **사용자 인터랙티브 진입**과 **Claude 헤드리스 카운터파트**가
대칭으로 짝지어진다:

| | 사용자 인터랙티브 | Claude 헤드리스 | 성격 |
|---|---|---|---|
| **dev-box** | `make new` / `make new-drm` | **`tools/prun.sh`** | 네이티브 Linux 프로세스 `build/kvm-vmm`. **빠른 반복**(CPU/device/렌더/오디오/로직 + 단순 디스크). |
| **appliance** | `make new-qemu` | **`tools/qrun.sh`** | 어플라이언스 커널을 QEMU(nested-KVM)로 부팅. **디스크 토폴로지 충실**(완전 격리, 단 nested 느림). 런타임 볼륨마운트 검증은 여기. |
| **설치 폴더** | `make new-install` | (없음 — `IMG=… appliance/run-disk-qemu.sh`) | 같은 어플라이언스를 «호스트 NTFS/ext4/exFAT 볼륨 안의 설치 폴더» 에서 부팅 (docs/platform/DESIGN-INSTALL-LAYOUT.md 단계 2).  `INSTALL_FS=` · `KARGS="kvm_run_secs=N"` · `NO_ASSETS=1`.  설치 경로 · 호스트 볼륨 마운트 · 읽기 전용 처리 검증은 여기. |
| 실기(USB) | `make usb USB=/dev/sdX [USB_MACHINES="a.ini …"]` · `make usb-image` (파일로) | 원격 조작 장비 (NanoKVM · 릴레이) | 베어메탈. 설치기의 «부팅 USB 만들기» 와 같은 것 (GRUB 메뉴 5 초 · Manager). |

★**스코프 철칙**: 이 인프라는 **Claude 자신이 직접 돌리는** 헤드리스/자동 도구다.
Claude 환경은 비대화형(NOPASSWD sudo 없음·디스플레이 없음·실디스크 접근 불가)이라
**root·대화형·실HW를 요구하는 방법은 후보가 아니다**. `make new*`/`usb`는 사용자
테스트용으로 별개.

- 빌드 = `make pivot` (→ `build/kvm-vmm`) · DRM 판 `make pivot-drm`.
- 설계 근거 전체는 [docs/debug/DESIGN-DEBUG-PIVOT.md](docs/debug/DESIGN-DEBUG-PIVOT.md) 참조.

---

## 2. 두 하니스 — `prun` (dev-box) vs `qrun` (appliance)

둘 다 같은 `experiments/*.ini` 정본 하나에서 출발하고, 같은 라이프사이클 코어
(`tools/osa-runlib.sh`)를 공유하며, **명령 표면이 대칭**이다. 차이는 전송과 디스크 충실도뿐.

| | prun (dev-box) | qrun (appliance) |
|---|---|---|
| 디스크 | META = ini 의 **머신 폴더** `build/run-headless/<ini 경로>/` (그냥 디렉터리 — loop/mount/udisksctl/root 0 → Thunar/polkit 0 · docs/platform/DESIGN-INSTALL-LAYOUT.md) · 게스트 디스크 = 그 안의 `disks/` | VM 내부 완전 격리 (nested QEMU) — 이미지 = ESP + ext4 설치 볼륨 (최상위 = 설치 폴더 · 머신 폴더가 `disks/` 째 그 안, DESIGN-INSTALL-LAYOUT.md ②) · 안의 파일은 `tools/vol-file.sh` 로 넣고 뺀다 |
| 입력 전송 | `KEY_PATH` 파일 + **SIGUSR2** → VMM이 `kbd_dev_key_down/up` 재생 | **QMP `send-key`** |
| `VAR=val` 전달 | VMM이 네이티브 프로세스라 **프로세스 env 그대로** | VMM이 게스트 **안**이라 META의 `::/OSAENV` → `appliance-init`이 export (`KVM_*`/`OSA_*`만) |
| 스크린샷 | raw composite-surface 덤프 (SIGUSR1 → PPM → PNG) | **QMP `screendump`** (PNG) |
| 디스크 시작 상태 | **열 때 리셋**(머신 폴더를 지우고 다시 만듦 · `OSA_KEEP=1` 이면 그대로) | **열 때 리셋** |
| 속도 | 빠름 | 느림(nested) |
| 상향 네트워크 | 호스트(dev-box)의 스택 — 공짜 | **어플라이언스 Linux 자신이 잡는다** (e1000e + 백그라운드 udhcpc, `00273c25`).  로그의 `[init] … net: eth0 ip=…` 가 그 판정.  `OSA_NO_NET=1` 로 링크 없는 기계 재현.  ★**실기에서는 `[init]` 출력이 어디에도 안 남는다** — 콘솔은 fbcon unbind 로 사라지고 VMM 의 kmsg 덤프는 t≈2.5 s 한 번뿐이라 DHCP 가 끝나기 전이다.  그래서 `net_bringup` 이 **머신 폴더(`/meta`)에 `NETINIT.TXT`** 를 쓴다(전원을 내린 뒤 USB 를 꽂아 읽는다; 인터페이스·드라이버·캐리어·DHCP·NIC dmesg 발췌가 한 파일에).  ★게스트가 «인터넷이 안 된다» 고 할 때 **이 줄부터** 봐라 — libslirp 이 DHCP·ARP 는 자기가 답해서 게스트는 멀쩡해 보인다 |
| CD·자산 볼륨(`cd media:/…` · `picker`) | **ini 에 미리 넣은 것은 붙는다** (§folder-vol 4ecea65a9 · 11-27) — picker 전용 자산(`media` 등)은 원본 폴더 (`tools/assets.py dir <이름>`) 를 폴더 볼륨으로 열어 (구운 이미지 없어도 됨 · `make new` 도 같음) `secondary_master = cd media:/…` 가 그대로 실린다.  ★**라이브 교체 (Setup picker 로 판 중에 바꿔 끼우기) 는 안 된다** · 미리 넣은 파일이 없으면 뜨지 않고 구하는 법을 말한다 (Picker 에서 고르기만 하는 라이브러리는 빼고 뜬다) | 붙는다 · 라이브 교체도 된다 |
| 쓸 때 | 기본. CPU/장치/렌더/오디오/로직 반복 | 디스크-토폴로지-민감·런타임 볼륨마운트 검증 |

원칙: 디스크 토폴로지에 민감하지 않은 모든 빠른 반복은 `prun`. 디스크가 본질인
작업만 `qrun`.

★**디스크는 «열 때 리셋» 이 규약이다**(Makefile §KEEP).  세 하니스 모두 ini 가 선언한
상태에서 시작하고, `KEEP=1` 일 때만 있는 그대로 연다.  스냅샷 재개가 **자기가 기억하는 것보다
앞서 나간 디스크** 위로 가면 게스트가 다른 분기를 탄다 — 그래서 재현 스냅샷은 **찍고 바로 종료**한다
(그 뒤 게스트가 돈 만큼 디스크만 앞서 나간다).

★**§run-keep (2026-10-30)** — `make new`(KEEP 없음)는 리셋 전에 `tools/run-keep.sh` 를 부른다: 이전 판 머신 폴더에
사용자 스냅샷(`SNAPSHOT/SNAPnnn.BIN`)이 있으면 그 폴더(설정 · CMOS · 스냅샷 · `disks/`) · 라이브러리 덧씌우기(`.lib`) · 로그를
`build/run/kept/<키>-<시각>/` (`run/` · `run.lib/` · `run.log`) 로 옮긴다(복사 아님 · 최근 5 판).
`tools/make-repro.sh --run …/run --from <ini> --name <이름>` 로 repro 가 된다.
판 로그는 `build/run/<ini 경로>.log`, 이전 판들은 `<ini 경로>.logs/<끝난 시각>.log`(최근 20).  `make new-qemu`/qrun 엔 아직 없다.

---

## 3. 빠른 시작 (cheat sheet)

핸들은 `/tmp/osa-run/<slot>/{pid,log,sock,kind,stage,key,shot.ppm}` (기본 slot=`default`,
`OSA_SLOT`로 변경). 라이프사이클은 **setsid 그룹리더 pidfile + `kill -- -$pgid` +
`/proc/*/comm` 고아스캔**으로 고아 0 보장 (`pgrep`/`pkill -f` 금지=이름잘림·self-kill).

```bash
# ── dev-box (prun) ────────────────────────────────────────────────
tools/prun.sh start experiments/ini/freedos/default.ini [VAR=val ...]  # 빌드+스테이징+detached 기동
tools/prun.sh status                       # alive? 부팅 stage? (kill -0 + 로그 파싱)
tools/prun.sh wait "set VGA mode 13" 120   # 마커/사망/타임아웃까지 블록
tools/prun.sh shot out.png                 # raw composite → PNG
tools/prun.sh open                          # Ctrl+Alt+B → 디버그 콘솔 열기 (먼저!)
tools/prun.sh cmd "regs"                    # 콘솔 명령 1줄 + Enter (콘솔 열린 뒤에만)
tools/prun.sh cont                          # "cont" → 콘솔 닫고 재개
tools/prun.sh stop                          # 그룹 kill, 고아 0, 멱등
tools/prun.sh orphans                       # /proc-comm 고아 스캔
tools/prun.sh once experiments/x.ini 15     # 한 번 부팅+캡처(영속 핸들 없음)
# 직접 주입 directive (콘솔과 무관 — 게스트로 바로 간다. 콘솔 open 불필요):
tools/prun.sh key enter                     # 명명 키 1개 (down/up/left/right/enter/esc) — 아이콘 내비
tools/prun.sh click [dx dy]                 # 헤드리스 좌클릭 (mouse_dev→i8042 aux, INT33h 경로)
tools/prun.sh peek <hexaddr> [len]          # 게스트 물리 메모리 읽기 (실행모드 무관, HV vs JIT 값 대조)
tools/prun.sh keysnap enter                 # 키 주입 후 SNAPDBG.BIN 저장 — 인터랙티브 단계를 스냅샷에 baking (§8)

# ── appliance (qrun) ──────────────────────────────────────────────
tools/qrun.sh start experiments/ini/freedos/default.ini [VAR=val ...]  # 빌드+기동 (VAR=val → VMM env)
tools/qrun.sh start <ini> --no-build [VAR=val ...]   # make 생략 — 이 ini 의 마지막 전체 start 가 남긴
                                            # <appliance>.pristine.img 를 복사해 띄운다 (실측 69 s → 5 s).
                                            # 노브만 바꾸는 반복(JIT_BUDGET 이분)용.  ini 가 사본보다 새로우면 거절,
                                            # 이때 준 TRAP= 은 META 에 안 닿는다 (빌드가 굽는 것)
tools/qrun.sh start <ini> --meta-put=<file> … # 띄우기 전에 <file> 을 /meta/<basename> 으로 (JIT_REPLAY=/meta/x.rr)
tools/qrun.sh start <ini> … KVM_RUN_SECS=N   # N 초 뒤 VMM 이 스스로 끝남 → init 이 sync 후 poweroff.
                                            # /meta 에 쓴 파일(JIT_RECORD)을 남기려면 이것으로 끝낸다 — stop 은 페이지 캐시째 죽인다
tools/qrun.sh meta-get <ini> <name> [dir]    # 끝난 판의 /meta/<name> 을 꺼낸다
tools/qrun.sh wait "set VGA mode 13" 180
tools/qrun.sh shot out.png                  # QMP screendump → PNG
tools/qrun.sh keys ctrl alt b               # QMP send-key (여러 개 = chord)
tools/qrun.sh type "regs"                   # 문자당 한 tap
tools/qrun.sh open / cmd "regs" / cont      # 콘솔 구동 편의 (prun과 동일 표면)
tools/qrun.sh stop
```

★**함정 — 헤드리스 키 구동 시 결과 읽기 전 정착 대기 필수.** 키 큐는 페이싱돼서
버스트 직후 읽으면 큐 미드레인으로 부분만 보인다(드롭 오인). `cmd`는 VMM의 `[key]`
ack를 기다리고 반환한다.

---

## 4. 키-구동 디버그 콘솔 (런타임 제어의 keystone)

제어 채널은 **호스트 소켓이 아니라 게스트-측 키-구동 콘솔**이다 — 소켓은
bare-metal 불가라 보편성에서 탈락, 키는 전 환경(베어메탈/make/prun/qrun) 보편이고
드롭0 실측. 핫키로 앱 안에 콘솔을 열고 **모든 명령을 키 입력으로** 받는다.

- **열기**: `Ctrl+Alt+B` → `UI_MODE_CONSOLE` 진입(게스트 일시정지). 닫기: `cont`.
- **화면** (2026-12-30 사용자): 여분 로그 모니터와 **같은 화면** — 호스트 로그 + 맨 아래 `>` 입력 줄.  모니터의 원래 해상도 그대로이고 그동안
  머신의 렌더러(합성 · 배율 · AA · CRT · 덧그림)는 돌지 않는다 (`src/render/logscreen.h` · `logcon.h`).  게스트 Monitor-2 는 멈춘 그림 그대로.
  로그 모니터에도 같은 `>` 줄이 늘 있다: 콘솔이 닫혀 있으면 흐리게 여는 키만, 열리면 치는 글자까지 같다.
  `PgUp`/`PgDn` = 지난 로그(그동안 화면은 멈춰 있음) · `End` = 맨 끝 · `↑`/`↓` = 이전 명령.
- **출력**: **호스트 로그 링의 라이브 tail**(소스별 색구분:
  입력=노랑/출력=마젠타/`0x402`=녹/`0xE9`=청/HV=회색) + serial/stdout 미러(Claude 직독).
  덤프 명령·장치 로그가 콘솔에 자동 표시되고, 콘솔 I/O도 Host Log 앱에 보인다(단일 store).
- 구현: `src/ui/ui_console.c` (라인에디터 + 스캔코드→ASCII + 텍스트 파서) · 화면 = `src/render/logscreen.c`.

### 명령셋

| 명령 | 동작 |
|---|---|
| `help` | 명령 목록 |
| `hist events [n]` · `hist events <종류> [n]` · `hist events sum` | **사건 기록** (§hist · 늘 켜짐 · 종류마다 최근 512 · `src/tools/hist.h`) — `video` 화면 크기 · `sound` 소리 끊김 · SB 재생 형식 · `timer` 게스트 IRQ0 속도 · `disk` 50 ms 넘거나 실패한 요청 · `late` 호스트가 20 ms 넘게 늦게 돌려줌 · `state` 일시정지 · 스냅샷 · 디스크 교체 · 속도 · `fault` 게스트 프로그램 오류 (★JIT 엔진이 돌 때만 · OS 가 평소에 쓰는 폴트는 뺌).  2 초 안에 되풀이된 같은 일은 한 줄에 횟수로 |
| `hist engine [n]` · `hist engine sum` | **엔진 전환 기록** (§hist · 늘 켜짐 · 최근 4096 번 · 로그에는 안 나감) — 언제 · 어느 쪽으로 · 까닭 · 판정에 쓴 수치 · 직전 엔진에 머문 시간 · 그 0.1 초에 가장 많이 쓴 장치 자리.  손으로 바꾼 것도 든다 (`by hand`).  `sum` = 까닭별 횟수 · 엔진별 시간 |
| `hist load [n]` | Hybrid 의 0.1 초 기록 (최근 100) — 바쁨 · HLT · exit · 장치 접근 |
| `hist save` | 남아 있는 것 전부를 머신 폴더의 `HIST-<날짜>-<시각>.TXT` 로 |
| `regs` | 게스트 레지스터 (AX/BX/.. + 세그먼트 + EIP/EFLAGS) |
| `mem <gpa> [len]` | 게스트 물리 메모리 덤프 (hex) |
| `poke <gpa> <hex>` | 게스트 메모리 쓰기 |
| `out <port> <hex>` | **게스트 I/O 버스에 쓰기** — 그 포트에 등록된 핸들러로, 게스트 OUT 이 가는 바로 그 자리.  바이트를 여러 개 이어 쓰면 같은 포트에 순서대로 나간다(super I/O 언락 `out 3f0 8787` 처럼).  콘솔이 게스트를 정지시킨 상태라 명령 사이에 게스트가 끼어들지 않는다 |
| `inb <port> [n]` | 그 읽기 쌍.  ★**`--` 는 「아무도 디코드 안 함」**이고 `ff` 는 「읽었더니 0xFF」다 — 재배치·모드 게이트 검사에서 그 구분이 판정 전부다 |
| `setreg <r> <hex>` | 게스트 레지스터 쓰기 |
| `log` | **전체 debug_printf 클래스 + on/off 목록** (§6) |
| `log <name>` | 한 클래스 토글 |
| `log <name> on\|off` / `log all on\|off` | 설정 |
| `snap` | 디버그 스냅샷 → `/SNAPSHOT/SNAPDBG.BIN` (§7) |
| `load <slot>` | 슬롯(0~63, 255 = SNAPINIT.BIN)을 UI 와 같은 진입점으로 로드 — 헤드리스는 `prun open` → `prun cmd "load 1"` → `prun cont` |
| `keysnap <enter\|esc\|tab\|space\|HH>` | 스캔코드를 **게스트 i8042 큐**에 넣고 그 상태로 SNAPDBG 저장.  인터랙티브 트리거를 스냅샷에 baking(§8.1) — 콘솔이 게스트를 정지시킨 상태라 매 재개가 동일한 pending 키에서 출발한다.  ★qrun 에서 쓸 수 있는 유일한 baking 수단(`vmm_test.c` 의 동명 기능은 `KEY_PATH` 파일 채널 전용이라 어플라이언스에선 못 쓴다) |
| `autoflush [on\|off]` | 시리얼 로그 링을 감기기 **전에** `/HLOG###.TXT` 세그먼트로 배출(기본 off).  클래스 로깅을 켜면 링 128KB 가 수 초에 감겨 정작 보려던 앞부분이 사라진다 — 그때 켠다.  런치 시 무장은 `LOG_AUTOFLUSH=1`.  읽기: `cat HLOG*.TXT` |
| `i8042` | i8042 이벤트 링 덤프 |
| `ff [2\|4\|8\|off]` (`fastforward`) | Fast Forward ×N (빨리 감기 · 코드 이름 turbo) — 인자 없으면 Setup 의 Rate 로 토글 · 게스트 시간이 벽시계의 N 배 (DESIGN-SETUP-LAYOUT §3.6).  `cont` 뒤 vCPU 가 적용 (`[fast-forward]` 로그).  정본 `docs/cpu/DESIGN-PACER.md` §10 |
| `echo <text>` | 에코 (전달 확인용) |
| `cont` | 재개 (콘솔 닫기) |

### 헤드리스 구동 — 둘 다 *입력 전달*만 한다 (파서가 앱 안)

```bash
tools/prun.sh open ; tools/prun.sh cmd "log opl" ; tools/prun.sh cmd "regs" ; tools/prun.sh cont
tools/qrun.sh open ; tools/qrun.sh cmd "log opl" ; tools/qrun.sh cmd "regs" ; tools/qrun.sh cont
```

★★**제약 — 콘솔이 *이미 열린 상태에서만* 명령이 유효하다**(아무 때나 되는 게 아니다).
전달된 키는 그냥 키스트로크라, **콘솔(또는 다른 키보드 소비자)이 활성 입력 sink일
때만** 명령으로 처리된다. 순서: `open`(한 번) → `cmd …`(여러 번) → `cont`. `open`
없이 `cmd`를 보내면 글자가 **게스트로 새서** 엉뚱하게 동작한다.

---

## 5. 빌드타임 + 런타임 노브

### 컴파일타임 (`src/tools/debug/config.h`)

| 매크로 | 기본 | 의미 |
|---|---|---|
| `DEBUG_MODE` | `1` | 0이면 debug_printf·CHECKPOINT·콘솔 클래스 getter가 전부 컴파일 아웃 |
| `DEBUG_EXEC_MODE` | `DEBUG_EXEC_JIT` | 게스트 CPU 모델 기본값. `DEBUG_EXEC_JIT`(JIT_ONLY) / `DEBUG_EXEC_HYPERVISOR`(HV_ONLY).  실행 노브 `CPU=` 가 덮는다 |
| (런타임) `JIT_BLKRING=1` — TRAP `ring`·`dump` · 부팅 때 `DBG_CLASSES=IRQ0` 는 스스로 켠다; 수동 Ctrl+Alt+A·콘솔 `blkdump` 는 이것으로 미리 | — | JIT **블록-시작 트레이스 링**(guest linear + CS + SP + EAX/ECX/EDX, 20 B × 2²⁰). 기록은 **블록 머리의 스텁 호출**(번역기가 `mov esi,lin ; call [스텁]` 11 B 를 굽는다 — 노브 없으면 0 바이트) — 체인 안의 블록도 한 줄씩 잡힌다. ★블록 안 되돌기(S6-a) 회전은 목적지가 첫 명령이든 아니든 머리 앞으로 안 돌아오므로 **회전은 안 잡히고 그 블록의 진입 한 줄만** 남는다 — 회전마다 잡으려면 착지(hoff[k])에도 스텁 호출을 두면 되지만 안 한다(블록 안 루프는 trivial, 링만 덮인다). 스텁은 플래그·집 불변(mov/lea/movzx/jrcxz 뿐, BENCH sink 동일 확인). 비용 ≈ +30 %(BENCH 6.26 → 8.07 s). 덤프=`/BLKRING.BIN`(freeze 번들·chk `blkdump`). |
| `DEBUG_IRQEV` | `0` | IRQ/PIC/IRET **타임라인 링** → `/IRQEV.BIN`. 인터럽트 전달·EOI·재주입 순서 추적 |
| `DEBUG_DEVLOG` | `0` | TSC-스탬프 **장치-이벤트 통합 링**(guest/debug/devlog) |
| `DEBUG_FREEZE` | `1` | device-wedge/host-hang 자동 캡처 → freeze 번들(FZ*_BLK.BIN 등) |

dev-box(`make new`)는 JIT 전체를 링크하고 CPU 모델을 **런타임 선택**한다.  testcpu 캠페인은 빌드와
무관하다 — 레그마다 `TEST_ENGINE` 이 엔진을 정하고 §no-undef 는 저절로 켜진다 (`tools/testcpu-pivot-campaign.sh` 머리).

★**헤더 의존성 미추적**: kvm-dev Makefile은 `.h` 의존성을 추적하지 않는다.
`config.h` 토글만 바꾸면 `.o`가 stale → 기능이 런타임에 안 나타난다. 처방=`rm` 후 강제 빌드.

### 런타임 env 노브 (prun이 대부분 자동 설정)

`prun start`가 자동으로 거는 것: `META_MOUNT`(ini 의 머신 폴더 · 부트 이미지 `OS_ADAPTER_DISK` 는 없다) ·
`OSA_POOL`(그 판 폴더의 `disks/` — 게스트 C: = `disks/C.IMG`) ·
`KVM_HOST_DISKS` · `KVM_RUN_SECS=3600` · `SHOT_PATH` · `KEY_PATH`.  머신 폴더 자리는
`make print-machine-dir CONFIG=<ini> RUN_ROOT=build/run-headless`.
추가로 직접 걸 만한 것:

| 노브 | 용도 |
|---|---|
| `KVM_RUN_SECS=N` | 자동 종료 윈도(persistent는 3600 기본) |
| `DBG_CLASSES=KWEDGE` | i8042 **입력 막힘** 감시 — 게스트는 도는데 스캔코드가 ~3 s 안 읽히면 PIC·i8042 링 덤프(`[kbd-wedge]`).  완전 정지는 상시 `§anomaly-dump` 가 본다 |
| `NET_PCAP=<path>` | 게스트 NIC 의 **프레임 덤프** — libpcap savefile(EN10MB)이라 Wireshark 가 그대로 연다.  탭은 `host_net_tx`(게스트→호스트) + `cb_send_packet`(SLIRP→게스트) = «슬립이 본 전선».  ★RX 를 `host_net_poll` 이 아니라 그 자리에서 찍는 이유: 호스트 링이 차서 떨어진 프레임은 poll 에 영영 안 나타나므로, 「호스트가 안 보냈다」와 「우리가 떨어뜨렸다」가 구분이 안 된다.  레코드마다 flush 하므로 **런이 도는 중에도 열린다** |
| `DBG_CLASSES=NET` | 카드/백엔드 **카운터 요약**을 2초마다.  `[NE2K] in=/ok=/tx= \| drop stop=/full=/runt=/filt= \| irq rx=/tx= edge=/fall= \| wrap= burst_max=` + `[slirp] tx=/rx=/delivered=`.  ★`edge`/`fall` 은 **선의 전이**지 `set_irq()` 호출 횟수가 아니다 — 둘을 안 가르면 「32번 assert 했는데 인터럽트 2개」의 범인이 장치인지 아래 계층인지 못 가른다 |
| `NET_POLL_US=N` | NIC RX 폴 주기(µs, 100~1,000,000 클램프).  **기본 10000** |
| `NET_TRACE=N[,<file>]` | NIC **포트 접근 스트림** N 개를 `[NE2K-T] <op> p<page> +<off> = <val>` 로.  페이지 번호가 핵심이다 — 같은 오프셋이 페이지마다 다른 레지스터라 페이지 없이는 못 읽는다.  8/16/32비트 네 경로 전부에 걸린다.  ★★**축 대조 캡처는 반드시 `NET_TRACE=N,<file>` 로 파일에 빼라**: 시리얼로 내보내면 호스트 로그 링(128 KB)이 감겨 **조용히 줄이 빠진다**(실측: PROM 읽기 32줄이 7줄만, 그것도 한 줄 걸러 — 그걸 「stride 2배 장치 버그」로 읽을 뻔했다).  파일 경로는 VMM 이 프로세스인 **prun 축에서만** 의미가 있다(qrun 은 VMM 이 어플라이언스 VM 안이라 파일이 거기 남는다).  86Box 쪽 짝은 `OSA86_NE2KTRACE=N`(`tools/86box-patches/osa-ne2k-trace.patch`) — **같은 형식**이라 그대로 diff 된다 |
| `TEST_ENGINE=<모드>,<엔진>[,옵션…]` | TESTCPU 오라클(차분 검증기) 무장 — 대조는 **엔진** 끼리, 엔진은 **필수**(없으면 멈춤).  `cksum,engine=HV\|JIT`(한 레그를 한 엔진으로: HV → CPU 모델 HV_ONLY = 골든 · JIT → JIT_ONLY + test-mode) · `sweep[:N],test=HV\|JIT,ref=HV\|JIT`(markverify, 기본 N=8).  옵션 `count=N` · `only=<조각>` · `gap-skip`.  시작 때 파싱, 첫 BREAK 에서 적용(`vmm_test.c`).  빌드(`config.h`)와 무관하다 |
| ★`JIT_RING0=0` | JIT 실행 그릇 (docs/cpu/DESIGN-JIT-RING0.md) — **기본 = 링 0 런타임 VM 안 + 게스트 선형 창**(gs 접두 꼬리 · VM 안 #PF).  `JIT_RING0=0` = VM 밖 평범한 프로세스(창 없음 · 대조축, VM 을 못 세우면 ★★ 뒤 저절로 이 판).  `JIT_RING0=selftest` = VM 자체 시험만 돌고 끝.  캠페인·벤치의 대조는 `EXTRA_KNOBS="JIT_RING0=0"` |
| `CPU=HV_ONLY\|JIT_ONLY\|HYBRID` | vcpu 의 CPU 모델 (재빌드 없이 — 기본 = `config.h` `DEBUG_EXEC_MODE` · HYBRID = docs/cpu/DESIGN-HYBRID.md).  로그 `[exec-mode] guest runs on: <모델> (<출처>)` |
| ★`TEST_ENGINE=…,only=<태그 조각>` | **그 조각을 품은 폼만** 돌린다 (부분문자열, 최대 8자).  `shld` → 3 폼 · 전체 177 폼.  실측 150 s+ → **6 s**.  ★필터가 하나도 안 맞으면 `★FILTER-MATCHED-NOTHING` 을 찍는다 — 오타가 «깨끗한 통과» 로 안 읽히게.  ★**부분문자열이다** — `divb` 는 `idivb` 에도 걸린다(일부러: `32` 로 32비트 폼 전부를 고를 수 있다).  그래서 엔진이 폼마다 **돌기 «전»** 에 `[testcpu] run <태그>` 를 찍는다: 스윕의 완료 줄(`[testcpu_diff]`)은 폼이 끝나야 나오므로, 폼이 멎으면 그 줄이 없어 **어느 폼인지조차 안 남는다** |
| ★`OSA_KEEP=1` (prun) | 픽스처 이미지를 **매 판 다시 굽지 않는다**.  「열 때 리셋」이 기본값이고 이건 오라클 반복 전용 — 실측 한 판 19 s → 11 s (`start` 13.6 s 중 대부분이 이미지 재생성이고 게스트 자체는 6 s) |
| `SELFTEST=<이름>[:<초>][,…]` | 호스트 기능 셀프테스트 선택기(`vmm_test.c` §selftest 표) — input·ui·setup·memview·exec·hostlog·picker·snapui·gallery·shot·net·reset·pwrbtn·snap-paused·snap-save0·snap-autoload (타이머, 기본 8 s) + snap·ports-snap·fs (부팅 전; fs 는 파일 기반 볼륨을 SKIP — 마운트할 파티션 노드가 없다).  모르는 이름은 목록을 찍고 멈춘다.  `,dump=<접두어>` 를 더하면 화면 테스트(ui·setup·memview·exec·hostlog·snapui)가 판정 순간의 hypervisor_surface 를 `<접두어><이름>.ppm` 으로 남긴다.  한 판 러너 = `tools/pivot-run.sh <ini> <이름> [초] [마커]` |
| `SNAP_SLOW_MS_PER_MB=<n>` | 스냅샷 저장 · 로드 I/O 를 1 MB 마다 n ms 늦춘다 (진행 콜백이 걸린 UI 저장 · 로드만) — 느린 디스크 흉내 · Esc 취소 시험용 (DESIGN-SNAPSHOT-UX §Esc 취소) |
| `SELFTEST=ports-snap` | COM/LPT/super-I/O **스냅샷 왕복** 자가검사(게스트 부팅 전 1회).  칩을 몰아 COM1 을 0x3E8 로 옮기고 ECP 를 켠 뒤 save → 전원투입 배치로 되돌림 → load.  ★판정의 이빨은 음성 쪽이다(복원 후 0x3F8 은 죽어 있고 0x778 은 살아 있어야 한다).  super I/O 가 있는 머신(p65up5 = `system_bios = real`)에서만 의미가 있고, 없으면 SKIP 을 찍는다 |
| `tools/usb-fake.py cam\|mic <소켓> [--sine] [--ppm N]` | 어플라이언스 (QEMU `usb-redir`) 에 꽂는 흉내 장치 — 고속 UVC 웹캠 (프레임마다 번호 · 합계) · 전속 UAC1 마이크 (번호 램프).  유실을 셀 수 있다.  정본 `docs/device/DESIGN-P4-CLASS.md` U9a |
| `tools/com-host-test.py [VAR=val …]` | COM1 ↔ 호스트 시리얼 포트 (가상 단말) 를 **선의 양끝에서** 판정 (~40 초).  `peer <소켓\|tty> [초]` = 어플라이언스 (QEMU 의 usb-serial · 16550) 의 맞은편.  정본 `docs/device/DESIGN-SERIAL-LPT.md` §9.4 |

### ★★스윕이 폼에서 얼면 — 폴트 계약부터

JIT 은 자기 폴트를 스스로 낸다 (거절 → `jit_raise_fault(vec, err)` 로 «예약» → bail → `jit_deliver_pending` 이
IVT / PM·V86 게이트로 전달).  «예약된 폴트 없는 bail» 은 **커버리지 갭**이고 오라클은 갭에서 얼린다 (의도된 정책 —
run.c §gap-skip).  그래서 폴트를 내는 폼이 얼면 «폴트가 갭으로 둔갑» 했는지부터 본다 — DSL 이관이 호출자의
폴트 계약을 빠뜨리면 이렇게 된다 ([[copy_the_rule_not_its_paraphrase]]).

**얼었을 때의 진단 절차** (호스트가 죽은 게 «아니다» — 아래가 다 먹는다):
①마지막 로그 ②**핫키(Ctrl+Alt+B)·스크린샷**으로 호스트 생존 확인 ③콘솔 `regs` 로
멈춘 CS:IP ④`peek <lin>` 으로 그 자리 명령 바이트.
★워치독의 `= host-side wedge` 는 「BSP 하트비트가 멈췄고 kick 이 안 먹었다」는
**워치독의 판정 문구**이지 「VMM 이 죽었다」가 아니다 — 하트비트는 런 루프가
호스트-이벤트 드레인에 닿아야 갱신된다.  `/proc` 의 `state=R` 100% 도 **판별력이 없다**
(JIT 축에서는 정상 실행 중인 게스트도 그렇게 보인다).

**JIT 이분·결정성·스냅샷 노브** (실제-앱 JIT 버그 추적용 — 워크플로는 §8):

| 노브 | 용도 |
|---|---|
| `JIT_BUDGET=N` | 게스트 명령 **정확히 N개를 JIT으로 실행 후 영구 HV 핸드오프**. HV가 정상 완료하면 부패는 N *이후*, 멈추면 N *이전/AT* — N을 이진탐색해 발산 명령 국소화. ★2026-09-21 §xcount 모델: 번역기가 **명령마다 브릿지**(RCX 대피 → `[budget_left]` 적재 → `jrcxz` → `lea` 1 감소 → 복구, 플래그·집 불변)를 굽고 0 이면 그 명령 «앞» 에서 깨끗이 나온다.  **블록도 체인도 안 끊는다** — 게스트가 도는 코드는 JIT 단독과 같고(속도만 ~35 % 느림) 좌표계가 같다. |
| `JIT_RECORD=<파일>` | 비결정 입력(IRQ 배달 gcount·ISA DMA·포트/장치 읽기값·RDTSC/RDMSR)을 파일에 적는다 — **버그가 재현된 판 하나를 결정적으로 되풀이하기 위한 기록**.  §8.1 ★윈도우 (§win-jrr 12-07): 파일 사상이 파일 길이만큼이라 공유 뷰 대신 꼬리를 메모리에 두고 64 KB · 0.5 s 마다 덧붙인다 — 기록은 확인, 윈도우 재생은 아직 안 해 봄.  S3 깨움이면 깬 이미지는 `<파일>.wake` 에 따로 적고 넘김 파일을 남긴다 (`[S3] carry kept for a replay`). |
| `S3_WAKE_CPU=JIT_ONLY\|HV_ONLY\|HYBRID` | (진단) S3 에서 깬 이미지만 그 엔진으로 — 잠들기 전 · 깬 뒤 어느 쪽 엔진이 깨뜨리나 가르기 (`[S3] wake image engine:`) |
| `JIT_REPLAY=<파일>` | 그 기록을 되풀이 — 기록된 IRQ 만 그 gcount 에, 읽기값은 기록값으로.  어긋나면 `[jit-rr] DESYNC` + exit 3, 파일이 끝나거나 `JIT_BUDGET` 핸드오프면 라이브로.  §8.1·8.2 |
| `JIT_GCOUNT=1` | **정확한 게스트 명령 수**(§xcount 브릿지)만 무장 — `[rate]`·`[interp-gap] gcount=`·`irqev`·ip-snap 의 gcount 가 정확값이 된다.  노브 없으면 브릿지 0 바이트이고 그때의 gcount 는 **커밋 인덱스 합**(블록 안 되돌기 루프를 못 셈 — 실측 예산 2 G 가 1.39 G 로 찍혔다).  TRAP(`icount`·`eip`)·`JIT_RECORD`/`REPLAY`·예산은 자동 무장 |
| `TRAP=icount:<N>/snap` | 정확히 N 번째 게스트 명령 «앞» 에서 SNAPDBG.BIN 저장 후 계속 — 발산 직전 안전지점을 더 가까이 재캡처(§8).  `snap+exit` 면 뜨고 끝낸다 (DESIGN-TRAP) |
| `TRAP=eip:<cs>:<ip>[:<after>]/snap` | 게스트가 CS:IP 명령에 닿으면(그리고 gcount≥after) 그 명령 «앞» 에서 SNAPDBG 저장 — 특정 지점 상태 캡처.  `/con` 이면 콘솔 |
| `JIT_NOTLB=1` | 소프트 TLB 우회(매 접근 페이지워크).  캐시된 변환이 스테일인지 격리한다 — V86 모니터가 페이지를 리맵하는 축에서 유용 |
| `JIT_STATS=<대상>[:<초>][,…]` | JIT 계측을 **대상마다** 켜고 주기(초, 기본 10)를 따로 준다 — `boot`(부팅 한 번: §dsl-* 족·§jasm·§jlink-selftest…) · `fire`(조각 발화 이정표) · `core`(built/C진입·miss·충돌) · `link`(§link·§edge·§inblock) · `inval`(§exact-inval·§imm-patch·스탬프 간격·재번역 시간) · `res`(§res·§insn-bound·§slow-census·§blk-const) · `mem`(§mem-stat 한 줄·TLB 비우기) · `flags`(§fcls) · `term`(블록 종결·block-breakers) · `ring0`(링 0 VM 의 «밖» 시스템콜·exit·KVM 통계 `[ring0] Δ…` — 전에는 5 초마다 늘 찍혔다; JIT 계수는 안 켠다) · `all`.  예 `link:5,inval:30`.  모르는 대상은 멈춘다. |
| `RESET_FREEZE=1` | 게스트가 요청한 리셋 (i8042 FE · CF9 · 92h) 을 **버리고** 기록만 (`[reset] RESET_FREEZE`) — 블루스크린·패닉 화면이 자동 재시작으로 사라지기 전에 읽는다 (11-30 XP STOP 0xEA 를 이것으로 읽음) |
| `STUB2_WHY=<n>` | JIT §stub2 느린 입구가 «태그 없음» 일 때 그 TLB 항목 (lin · frame · valid · fast · region …) 을 65536 번째마다 n 줄 — 등록 안 된 MMIO 를 폴링하는 폭주를 찾는다 (frame 이 어느 BAR 인지) |
| `EHCI_TRACE=1` | USB 2.0 카드 EHCI 레지스터 읽기 600 · 쓰기 300 줄 — OS 가 BAR 를 처음 옮긴 뒤부터 (펌웨어 몫은 건너뜀) |
| `HYB_RT=0` · `HYB_RT_M_X100=200` | §hyb-rt (12-07) — HYBRID 의 HV→JIT 을 «2× 창의 손해가 왕복 비용 C_rt × m 만큼 쌓여야» 로 (C_rt 는 늘 잼 · `[hyb-rt]` 줄 = 왕복 수 · 평균 · 배운 C_rt · 보류한 창).  `HYB_RT=0` = 예전 (첫 창에서 넘어감). |
| `DL_GAP_STATS=1` | §dl-gapstat (12-07 · WHPX) — 더티 조회 한 번의 시간 (범위 크기별) · 관심 쪽을 묶음 간격별로 묶었다면의 호출·범위 → `[dl-gap]` 10 s 마다. |
| `BNS_POLL_STATS=1` | Voodoo (banshee) 상태 폴링 한 번 (bit 9 켜짐 → 꺼짐) 의 길이 · 읽기 수를 엔진별로 — 10 s 마다 `[bns-poll] HV|JIT 폴링 N 번 · 합 · 평균 µs (읽기 n 번) · 최대 | 구간 분포` (12-07). |
| `HID_LAT=1` | USB HID 키보드: 스캔코드가 장치 큐에 들어온 때 → 게스트 IN 이 보고로 가져간 때 (µs) · 그 사이 IN 폴링 간격 · 키마다 `[hid-lat]` 한 줄 · 드레인이 게이트 · 잠금을 20 ms 넘게 기다리면 한 줄 · wbox 주입기 (`cmd` 등) 의 누름 · 잠 · 뗌 중 하나가 길면 `[key-lat]` (§hid-lat 12-07 — 키 번짐 «pppp…» 이 «게스트가 안 조름» 인지 «늦게 처리» 인지) |
| `ENGINE_LOG=1` | §engine-log (12-20 사용자) — 세 엔진이 되풀이해 찍는 보고 줄 (기본 끔): JIT 페이서 `[pace]` · `[pace-g]` · `[pace-max]` · `[pace-cat]` (2 초마다) · `[jit] §stub2 느린 입구 까닭` · 10 배마다의 이정표 (`§win0: 창 자리` · `§prc-k` · `[x87] §silicon-trap`) · HV `[kvm] §pit-fuse` · `[whpx] §whpx-fuse` · `§fuse-call` · HYBRID `[hybrid] … c_exit 실측` · `§noperf-cost` · `[hyb-sum]` (10 초마다 요약: 틱 · 섞임 · HLT · vCPU CPU · PC 부하 · exit · 전환 — «왜 이 판만 느렸나»).  켤 때 한 번 찍는 줄 · 엔진이 바뀐 까닭 · 경고는 늘 남는다 |
| `SMI_LOG=1` | §smi-log (12-20 사용자) — SMI 마다의 줄 (기본 끔): `[PIIX3] SMI# triggered` · `[smi] #N — guest at …` · `[SMM] entering/leaving`.  SMI 의 번호 · 자리를 찾을 때 켠다 (그 번호로 `TRAP=smi:N/…` — TRAP 은 이 노브와 무관하게 선다) |
| `HYB_THUNK_PAGES=1` (+ `HYB_METER=1`) | JIT 장치 썽크가 «HV 였다면 exit» 로 센 접근을 페이지별로 — 10 s 마다 `[hyb-thunk-pg] … 합 N · <페이지>:<수> …` 상위 8 (12-07 · 썽크 길은 `[hyb-meter]` 의 mm 주소 내역에 안 나온다).  굽기 전에 켜야 한다 (부팅 노브). |
| `R0_PROF=1` (+ `JIT_STATS=ring0:<초>`) | ★링 0 VM «안» 의 표본기 (§r0-prof · 2026-11-29) — perf 는 안을 `KVM_RUN` 하나로 보고 `cycles:G` 도 게스트 RIP 를 못 준다.  1 ms 마다 시그널로 `KVM_RUN` 을 세워 안의 RIP 를 세고, ring0 보고마다 상위 20 `[r0prof] <rip> <수> (<천분율>)` — `addr2line -f -e build/kvm-vmm <rip>` 로 읽는다 (낸 코드·스텁 주소는 안 풀린다).  링 0 판의 «어디서 시간을 쓰나» 는 이것으로 — `JIT_RING0=0` 판은 경로가 달라 같은 장면이 안 나올 수 있다 (TinyCore 창 폴트 폭주가 그랬다). |
| `HV_RIPSAMP=<파일>` | HV 축의 게스트 실행 위치 표본 (§hv-ripsamp · 2026-12-20) — 시그널이 `KVM_RUN` 을 세울 때마다 한 줄: 호스트 ms · eip · esp · 명령 16 바이트 · 스택 48 칸 · `it=` (NT 의 InterruptTime · 100 ns — 게스트 시계 속도 대조).  킥 자리에 치우친 표본이라 비율은 어림 |
| `MESAPT_IOEV=0` | OpenGL PT 의 초인종을 HV 엔진에서도 우리 프로그램까지 나오게 (§bell-ioev 끔 · 대조용).  창 없는 3D 측정엔 `mesa_glthread=true` 도 준다 — 안 주면 Mesa 가 묶인 주 스레드를 보고 «CPU 1 개» 로 세어 작업 스레드를 끈다 (2026-12-20) |
| `PT_GPU=/dev/dri/renderD<n>` · `PT_GPU=0` | §pt-gpu — OpenGL · Glide 패스스루가 그릴 카드를 지정 · `0` = 예전 (Mesa 가 목록의 첫 카드).  기본 = 모니터가 연결된 카드 (로그 `§pt-gpu: drawing on …`) |
| `PT_PRIO=<n>` | §pt-prio — 윈도우에서 3D 패스스루 그리기 스레드 (`osa-mesa` · `osa-glide`) 의 우선순위 (기본 1 = 보통보다 한 단계 위 · 0 = 예전) |
| `PRESENT_GRACE_US=<us>` | §slot-grace — SDL 창의 빈 표시 슬롯을 열어 두는 시간 (기본 3000 · 0 = 예전) |
| `MESAPT_TRACE=<파일>` | OpenGL PT 의 스왑마다 시간 내역 한 줄 (SPEC-GLIDE-PT §8 성능) · QEMU 옆의 `osa-glided` 도 같은 꼴로 쓴다 |
| `MESAPT_SPIN_US=<n>` | §bell-spin — 초인종 양쪽이 자기 전에 지켜보는 시간 (기본 50 · 0 = 예전) |
| `LOG_AUTOFLUSH=1` | 위 콘솔 `autoflush` 의 런치-시 무장.  `make new`(DEV_RUN_ENV)와 qrun(OSAENV) 둘 다 전달한다 |
| `TRAP=lfb:<n>/snap` | **장치 사건에 스냅샷** — Cirrus LFB/BitBLT 창이 **n 번째로 (재)매핑될 때** `/SNAPSHOT/SNAPDBG.BIN` 저장.  `n` 이 중요하다: BAR0 는 SeaBIOS PCI init 이 잡으므로 **#1 은 POST** 고, 노리는 건 디스플레이 드라이버가 일으키는 **재배치**(로그의 `unmapped … apertures trapped … mapped` 3연)다 — 먼저 그냥 돌려 `[VBE] LFB slot mapped … — map #n` 에서 n 을 읽고 무장해라.  ★`snap` 은 찍고 **멈추지 않는다**(게스트 계속 진행) — 멈추려면 `snap+con`([[feedback_snapshot_then_quit_immediately]]) |

---

### ★★두 레그의 «구현 종류» 가 다르면 미정의 플래그 비트가 갈린다 — `JIT_NO_UNDEFINED`

SWEEP 은 **미정의 마스크를 안 보낸다** (`testcpu_engine.h`: «no undef mask is sent — every difference is reported»).
한쪽이 C 겹이고 한쪽이 **네이티브**면 미정의 비트에 C 의 공식 vs 실리콘이 들어가 **거짓 실패**가 난다
(실측 SHLD/SHRD: 끄면 18 폼 MISMATCH 180 · 전부 rflags 의 AF|OF, 켜면 0).  §no-undef 갈래는 실리콘을 재현하는 공식이다.
실행 노브 `JIT_NO_UNDEFINED` 이고 markverify·test-mode 가 무장되면 저절로 켜진다.

★판정 절차 (구현 종류가 갈리는 이관에서): ① 차이가 «어느 필드·어느 비트» 인지 센다 — `fld=` 와 `xor=` 를 uniq -c.
미정의 비트 밖으로 새면 진짜 결함이다.  ② **C ↔ C 대조**를 먼저 돌린다 — 그게 깨끗하면 갈림은 «네이티브 vs 소프트» 다.

### ★★`TEST_ENGINE=sweep:1` 은 «플래그 비트» 규칙에 너무 얇다 (2026-08-31 실측)

스윕의 케이스 수는 폼마다 `NSPECIAL_SWEEP` + N 이다.  `sweep:1` 이면 랜덤이 **한
판**이라 특정 플래그 비트가 한 번도 1 이 안 될 수 있다.

실측: LAHF 의 마스크에서 **CF 를 빼는 변종**(0xD5 → 0xD4)이 `sweep:1` 에서
**통과했다**.  같은 변종이 `sweep:40` 에서는 미스 23 을 낸다.  이 판이 그물의
구멍이라는 뜻은 아니다 — 씨앗이 그 비트를 안 흔들었을 뿐이고, 그래서 그 판의
「0 미스」는 **그 비트에 대해 아무 말도 안 한다**.

★규약: **플래그를 건드리는 셰이프는 `sweep:40` 이상으로 본다.**  `sweep:1` 은
「경로가 살아 있나」를 싸게 보는 용도이지 판정이 아니다.
★그리고 이 사실은 변종 없이는 안 보인다 — [[feedback_mutate_your_verifier_to_prove_it_bites]]
의 그 자리다 (통과가 「대상이 옳다」와 「씨앗이 안 흔들었다」를 구별 못 한다).

### ★★TESTCPU 픽스처는 `make` 가 안 따라온다 — 표를 고쳤으면 **다시 구워라** (2026-08-31)

`tools/gen-testcpu.py` 로 폼을 더하고 `tools/tests/cpu/real/testcpu_table.inc` 를 다시
만들어도, **게스트 `.COM` 은 안 따라온다.**  `build/fixtures/testcpu-rm.img` 로 가는
`make` 규칙이 **없다** — 그 이미지는 `tools/build-testcpu-fixture.sh` 만 만든다.
`prun` 은 `make $(IMG)` 를 부르는데 그 타깃이 픽스처를 알지 못하므로 조용히 낡은
`.COM` 이 돈다.

실측: 폼 다섯을 더한 직후 두 판이 **아홉 폼짜리 표를 두고 네 폼만** 돌았다.  실패
모양이 「필터가 안 맞았다」도 아니고 「테스트가 실패했다」도 아니라 **그냥 폼이 적게
나오는 것**이라 알아채기 어렵다.

```sh
bash tools/build-testcpu-fixture.sh          # 표를 고쳤으면 반드시
```

★`OSA_KEEP=1` 은 여기에 더해 «이미지 재생성» 까지 건너뛴다 — 오라클 반복용이니
**표를 고친 첫 판은 `OSA_KEEP` 없이** 돌려라.

## 6. 클래스별 디버그 로그 (`debug_printf`)

게스트 hot-path 진단은 timeout FP를 피하려고 `debug_printf`를 쓴다(`tsc_pause`로
가상시간 동결 → 출력이 게스트 타이밍을 교란하지 않음). 클래스별 게이트(기본 전부 off) — 전체 목록은 콘솔 `log` (이름 표 = `src/tools/debug/debug_printf.c`).

- **런타임 토글 = 콘솔 `log` 명령**(§4): `log`로 벡터 전체 확인, `log opl`로 토글,
  `log all off`로 일괄. 리빌드 불필요.
- ★**POST 구간은 콘솔이 못 닿는다** — 키를 칠 수 있을 땐 이미 지나갔다. 그 구간엔
  **`DBG_CLASSES=IO,PCI`** 환경변수로 시작 전에 무장한다(vmm_main 이 게스트가
  돌기 전에 파싱). `debug_printf.c` 기본값 표를 고치지 않는다 (계측 잔류 사고의 상습 원인).
- `IO` = **모든** in/out 을 `[CS:IP] outb(port, val)` 로 (86Box `ENABLE_IO_LOG` 형식에
  맞춰 둠 → 두 로그를 바로 diff). 초당 수만 줄이라 짧은 구간에만.
- ★**연속 동일 줄은 양축이 같은 규칙으로 접힌다**. 86Box
  (`pclog_ex` → `*** N repeats ***`) 와 같은 문구로 접는다(`src/tools/serial.c`,
  `LOG_REPEATS=0` 으로 끔). 두 가지가 이걸로 닫힌다:
  - **줄 수는 활동량이 아니다.** 실측: 오라클의 Award POST 로그 1.65M 줄을 펼치면
    **3억 2749만 사건**, 우리 5.0M 줄은 500만 사건이었다 — 한쪽만 접힌 채 줄 수를
    비교하면 200배를 틀린다.
  - **마커를 안 읽는 도구는 사건을 잃는다.** `tools/io-axis-diff.py` 는 이제 양축의
    마커를 **런 길이**로 실어 두고(튜플 마지막 필드), 횟수가 필요한 모드는 그걸로
    가중한다. 정렬(align)은 접힌 채로 비교하는 게 옳다 — 같은 폴링 루프를 몇 바퀴
    돌았나는 다른 코드 경로가 아니다.
- ★**대조는 `phase` 부터** (2026-08-12): `tools/io-axis-diff.py phase <ours> <orcl>` 가
  ①양축 로그의 **정체**(우리 `[axis]` 줄 = 빌드·머신·RAM·디스크 / 오라클 = 86Box 가
  찍는 에뮬레이터 경로 + cfg, 바이너리 mtime 포함)와 ②**포트 0x80 POST 코드열**·0xE1
  체크포인트를 나란히 찍고 ③**공통 창**을 계산한다. 다른 모드(`align`/`pci`/`atapi`/
  `stat`)는 그 창으로 **자동으로 잘라** 놓고 시작한다(`--full` 로 끔).
  이유는 실측이다: 처녀 CMOS 노브 하나 때문에 우리는 F1 대기, 오라클은 POST 완주
  상태였고 그대로 뜬 PCI 갭이 27 → 474 로 부풀었다. 「같은 국면인가」는 눈이 아니라
  도구가 답해야 한다.
- `pci` 모드 = PCI config 접근을 `(BDF, reg, 폭) → 관측된 값 집합`으로 접어 diff.
  실 BIOS 축의 갭 표(36 → 27 → 22)가 이 모드의 산출물이다. 생 스트림 diff 로는
  이 층이 안 보인다 — 같은 레지스터를 두 축이 다른 횟수로 읽어도 답이 같을 수 있고,
  그 반대도 마찬가지다.
- ★**qrun 의 IO 로그는 문자를 흘린다 — 부재를 증거로 쓰지 마라.** 어플라이언스
  시리얼이 이 볼륨을 못 받아 **문자 단위로 유실**된다(실측 2026-08-12: 67,663 줄에
  262줄, ≈0.4%. 끼어드는 게 아니라 빠진다 — `[IO ]` → `[O ]`/`[IO]`). 같은 실행을
  prun 으로 뜨면 5,077 줄에 0건이라 손실은 전송 경로에 있다. 한 줄만 놓쳐도 그
  ATAPI 패킷이 통째로 사라져 「오라클엔 있는 읽기가 우리엔 없다」로 보인다 —
  실제로 그렇게 읽었다가 원본을 열어 보고 뒤집었다. 파서는 깨진 태그를 받아 주고
  (`tools/io-axis-diff.py`), 「한쪽에만 없다」는 항상 **원본 줄을 열어** 확인해라.
- 새 클래스 추가: `debug_printf.h`의 `dbg_class_t`에 `DBG_CLS_COUNT` 앞에 append +
  `debug_printf.c`의 이름 테이블.
- `042`(i8042 PS/2)는 다른 트레이스에 섞여 시끄러워 기본 off — 입력 추적 시만 켠다.

---

## 7. 스냅샷 기반 오프라인 검증 (`snap` + `snap_inspect.py`)

**용도**: 정지 시점의 정확한 게스트 상태(RAM/CPU/장치)를 호스트 파일로 빼내 오프라인
분석. 스냅샷 v2 엔진이 `guest_pages[]`/EPT extent/모듈 TLV를 byte-identical 직렬화하므로
Memory Viewer(`mv_read8`)와 **동일 경로·동일 값**.

### 워크플로우

```bash
# 1) 콘솔에서 디버그 스냅샷 (사용자 슬롯 64개와 무관, slot_id=0xFF, overwrite)
tools/prun.sh open ; tools/prun.sh cmd "snap"
#    → /SNAPSHOT/SNAPDBG.BIN

# 2) prun 의 META 는 머신 폴더라 파일이 바로 거기 있다 — export 불필요:
SNAP="$(cat /tmp/osa-run/default/stage)/SNAPSHOT/SNAPDBG.BIN"

# 3) 오프라인 분석 (tools/snap_inspect.py — 여전히 유효한 정본 분석기)
tools/snap_inspect.py info  "$SNAP"            # 헤더 + 모듈 + EPT 요약
tools/snap_inspect.py regs  "$SNAP"            # RIP/CS:IP/GPR/seg/CR/IDTR
tools/snap_inspect.py mem   "$SNAP" 0x46C 16   # 게스트 시점 (GPA, EPT-translated)
tools/snap_inspect.py ram   "$SNAP" 0x46C 16   # host MAIN 버퍼 raw (선형 offset)
tools/snap_inspect.py vram  "$SNAP" 0x18000 64 # VGA VRAM (8MB 전체)
tools/snap_inspect.py ept   "$SNAP" --gpa 0x100# 특정 GPA가 어느 extent
tools/snap_inspect.py mod   "$SNAP" pic        # 장치 모듈 payload hex
```

- `mem GPA` = 게스트 CPU가 본 값(EPT 적용) / `ram OFFSET` = host MAIN 버퍼 raw /
  `vram` = 진짜 VRAM. MAIN extent는 GPA 1:1이라 `mem 0x46C`==`ram 0x46C`.
- **커버리지**: MAIN/UNMP/VGAR 디코드됨. device-TLV 안(SBIO/VBIOS/PRD0..F)은
  placeholder(`0xDD`)+경고 — 필요 시 디바이스별 디코더 추가(`build/snap_layout.json`).
- qrun(어플라이언스)은 스냅샷이 VM 이미지의 설치 볼륨 안에 있어 `tools/vol-file.sh` 로 꺼낸다 →
  prun 의 머신 폴더 직독이 1차 경로.
- **정적 image 직접 분석**(라이브 세션 불요): 저장된 install image / user save slot도
  `snap_inspect.py`로 바로 읽는다.

메모리: [[feedback_nested_memory_inspection]](정본 3경로) 참조.

---

## 8. JIT 버그 이분 — 실제-앱 시나리오 (`JIT_RECORD`/`JIT_REPLAY` + `JIT_BUDGET`)

**언제**: 앱이 **HV에선 정상인데 JIT(체이닝 실행)에선 탈선**하는 버그. "HV 정상 / JIT 발산"은
우리 JIT 결함 신호다(단, "HV와 다름"≠"JIT 틀림" — HW도 erratum 가능,
[[feedback_dont_debug_transition_with_transition_dependent_tools]] · 어느 쪽이 옳은지는 별도 근거로 — 예: 실행 시점의 게스트 메모리 바이트).

**★★우선순위 (2026-09-24, 사용자 지시)**: JIT 과 HV 가 갈리면 BLKRING·폴트 로그·wwatch·옛 커밋 대조를
꺼내기 **전에** 이 절(재생 위의 이분)부터 고려한다.
- **주 용도 = 구현 버그** — JIT 의 특정 명령·특정 케이스가 미구현이거나 오구현이라 갈리는 부류.
  결정적이므로 **발생 지점 가까운 스냅샷에서** 기록을 시작하면 재생 한 판이 짧다.
- **최종 수단으로도 통한다** — 타이밍에 기대는 버그는 이 방법이 유리한 케이스가 아니지만, 스냅샷이
  버그를 가리면(로드가 번역 캐시·호스트 상태를 비운다) **콜드부트부터 기록**하는 수밖에 없고 그래도
  된다.  실측: 한글 Win3.1 + Trio64 1152 재부팅 크래시(`7a05bfab`) — 스냅샷 로드는 늘 «치료» 였고
  계측을 넣으면 치료 경계가 밀려 사흘 헛돌았는데, 기록 1 판 + 재생 ~35 판으로 원인 명령까지 갔다.
  기록 판의 ~35 % 감속에도 첫 판에 재현됐다.

**★순서 = 기록 한 판 → 재생 여러 판 → 재생 위에서 이분.**  라이브 판의 JIT 레그는 IRQ 가 떨어지는
자리(와 게스트가 읽는 시각·입력 값)가 매 판 달라 같은 N 이 다른 명령에 떨어진다.  `JIT_RECORD` 로 버그가 재현된 판을 한 번
적으면, `JIT_REPLAY` 는 그 판의 JIT 레그를 **명령 단위로 똑같이** 되돌린다 — 이분은 결정적이
되고 발산 명령까지 곧장 좁혀진다 (§8.1).  재생이 끝나면(파일 소진 · 예산 핸드오프) 라이브로 돌아간다.

### 8.1. 결정적 재현 = 기록 한 판, 재생 여러 판

```bash
tools/prun.sh once <ini> <secs> JIT_RECORD=/path/bug.rr     # 버그가 날 때까지 — 난 판의 파일을 남긴다
tools/prun.sh once <ini> <secs> JIT_REPLAY=/path/bug.rr     # 같은 판이 명령 단위로 되풀이된다
```

- **무엇을 적나** (`src/guest/debug/jitrr.h`): 비결정 입력의 닫힌 집합 — ① 배달된 IRQ(gcount ·
  벡터 · 배달 자리 CS:IP), ② ISA DMA 가 RAM 에 쓴 바이트(gcount), ③ 게스트가 **읽어서** 보는 값 —
  모든 포트 IN(JIT·VM·문자열 원소), 장치 MMIO 읽기(핸들러로 간 것 — «그 접근의 권한 R/W 가 없으면
  장치» 한 규칙, `mmio.c region_for`), RDTSC·RDMSR, ④ 동기 BMDMA 섹터의 체크섬.
- **재생은** 장치를 그대로 돌리되 ③ 은 기록값으로 덮고, 라이브 IRQ 는 배달하지 않으며(PIC 에 쌓일
  뿐), 기록된 IRQ 를 **그 gcount** 에 민다 — 예산 스케줄러가 트랩 큐와 재생 큐의 min 을 겨눈다
  (`run.c §sched`).  HLT 는 기다리지 않는다(깨운 IRQ 가 바로 그 gcount 에 있다).  그래서 재생은
  대개 기록보다 빠르다.
- **어긋나면 멈춘다**: 읽기의 종류·포트·주소, IRQ 의 CS:IP·gcount·앞선 읽기 수가 기록과 다르면
  `[jit-rr] DESYNC …` 를 찍고 `exit 3`.  원인은 거의 늘 **시작 상태**다 — 같은 ini/스냅샷, **같은
  빌드**(REP·bail 의 계수는 번역에 달렸다), 같은 디스크 내용(PIO 읽기는 덮지만 BMDMA 는 이미지를
  읽는다 — 체크섬이 잡는다).  사용자 이미지면 사본에서 기록하고 재생 전에 되돌린다.
- **확인 판(기록이 믿을 만한가)**: `tools/jit-rr-check.sh <ini> <secs> <N> [outdir] [VAR=VAL …]` —
  기록 판과 재생 판에 같은 `TRAP=icount:N/snap+exit` 를 걸어 두 SNAPDBG 의 게스트 RAM 전부·CPU
  레지스터를 대조한다 (같으면 PASS).  2026-09-24: FreeDOS 부팅 6 억 명령(IRQ 253·IN 45 만) ·
  `tcpuirqp`(PM IRQ)·`tcpuirqv`(V86 IRQ) cksum 3 억 명령 — 셋 다 RAM 128 MB·레지스터 일치.  다른 것은 재생이 일부러 라이브로 둔
  장치의 시간 상태뿐이다(PIT 위상·ACPI PM 타이머·CMOS 시계·i8042 호스트 입력·PIC 의 대기 비트).
  ★그래서 **재생 중 뜬 스냅샷**은 그 장치 시간 상태가 기록 판과 다르다 — 게스트 RAM·CPU 는 같다.
- **파일**: 공유 mmap 이라 기록 판이 `_exit`(prun 의 SIGALRM 감시견)·크래시·SIGKILL 로 죽어도 마지막
  레코드까지 남는다(머리의 «확정 길이»).  꼬리가 잘린 파일은 거기까지 재생하고 라이브로 간다.
  크기는 대개 IN 수에 비례한다 — 같은 값 반복(0x3DA 스핀)은 접히고, 값이 매번 바뀌는 폴링이 크기를
  정한다.  실측(2026-09-24): FreeDOS 부팅 ≈ 70 KB/s · Win3.1 Trio64 부팅 적재 구간 ≈ 1.2 MB/s(ATA
  PIO 데이터 `0x1f0`) · 데스크톱 대기 ≈ 160 KB/s(PIT `0x40`·PIC `0x20` 폴링) — 120 초 28 MB.
- **비용**: 기록·재생 둘 다 정확 계수 브릿지(§xcount, ~35 %)를 무장한다.  기록 판은 느려진 만큼 타이밍
  민감한 버그의 재현 확률이 달라질 수 있다 — 안 나면 몇 판 더.
- 어플라이언스: GRUB cmdline `osaenv.JIT_RECORD=/meta/bug.rr` (META 에 쓴다).

**인터랙티브 트리거(키·클릭)가 필요한 버그 — 입력째 기록한다.**  기록은 게스트가 **읽는** 입력
(i8042 포트 `0x60`·`0x64` 읽기값과 IRQ1/IRQ12 배달 자리)을 담으므로, 키를 주입하며 돈 판을 기록하면
재생은 키 주입 없이 같은 입력을 같은 명령에서 되풀이한다 — 트리거를 스냅샷에 구울 필요가 없다.
- ★**이분 하한 = 마지막 사용자 입력의 gcount.**  그 앞에서 HV 로 넘기면(§8.2) HV 레그는 라이브라
  남은 키가 안 들어가고, «정상» 이 «버그 없음» 이 아니라 «시나리오를 안 밟음» 이 된다.
- 그 gcount 는 `tools/jit-rr-scan.py <file.rr> [--port 0x60] [--last N]` 로 뽑는다 — `port 0x60` IN 레코드의
  **직전 A 사건(IRQ/DMA) gcount** 를 붙여 주는 근사값이다 (형식 정본 = `src/guest/debug/jitrr.c` 의 `R_*` ·
  `rec_len`; 집계 IRQ·읽기값 수가 재생 로그의 `[jit-rr] replay …` 줄과 같으면 파서가 형식과 맞다).  2026-09-24 실측: Alt `38` · R `13/93` ·
  Alt 뗌 `b8` 뒤에 재부팅의 키보드 리셋 `fa aa 00` 이 이어져 하한이 한눈에 섰다.

기록 시작점을 트리거 바로 앞에 두고 싶으면 트리거를 **스냅샷에 baking**한다 (재생은 그 스냅샷에서 시작한 기록 판을 되풀이한다 — 기록과 같은
시작점이어야 한다):

1. HV로 스냅샷 로드 → 트리거 직전 화면 확인 → `prun keysnap enter`(키 주입 후 SNAPDBG 저장).
   **HV로 캡처**해야 한다(게스트가 실제 목표상태에 도달; JIT은 캡처 전에 탈선). §7로 SNAPDBG를
   `snapshots/NAME-initial.bin`으로 추출 → `initial_state=`로 가리키는 .ini
   (`tools/make-repro.sh` 또는 기존 .ini 복사).
2. **양방향 검증(반드시)**: JIT-resume 탈선 **AND** HV-resume 정상. HV 확인은 재빌드 없이
   `JIT_BUDGET=1`(1명령 후 HV = 사실상 그 지점부터 HV)로.

**★qrun 축 (2026-10-25)** — `qrun start <ini> --no-build --meta-put=<x.rr> JIT_REPLAY=/meta/x.rr …` · 기록은 `JIT_RECORD=/meta/x.rr
KVM_RUN_SECS=N` 으로 스스로 끝나게 한 뒤 `qrun meta-get <ini> x.rr` (stop 은 게스트 페이지 캐시째 죽인다).  META 여유가 기록
(64 MB 단위)보다 작으면 `NO_GPU=1` 로 굽고 사본에서 `OSAGPU.SQF` 를 지운다.  예: `bench-results/20261024-tb35-hang/*.sh`.
**★재생이 갈리면 먼저 의심할 것 (같은 날 실측 넷)**:
- 장치 읽기가 기록 훅(`region_read`)을 안 지나는 길 — 장치 직행 썽크.  자격 게이트 `jit_dev_direct_ok()` 를 안 보는 자리가
  있으면 기록 판에서 «같은 자리가 잎·썽크를 오가» 읽기 수가 갈린다 (§stub2 비창 꼬리 · §win-site devx/dk).
  DESYNC 줄 뒤의 backtrace 가 그 읽기를 낸 호스트 경로다.
- 노브가 실행 기구를 바꾸는가 — `JIT_NOTLB` 는 링크 드라이버를 끈다.
- 형식 v2 는 IRQ 마다 레지스터 해시를 대조한다 — 갈림이 «다음 IRQ» 에서 잡힌다.
- 두 구성(예 `JIT_RING0=0` 기록 → 기본 재생)을 같은 입력으로 맞대면 첫 갈림이 «구성 차이» 의 첫 발현이다.  정상 판·나쁜 판
  기록 둘은 `bench-results/20261024-tb35-hang/rrdiff.py` 로 엔터 같은 원점에서 입력 흐름을 맞댄다 · 블록 열은 `TRAP=icount:N/ring+exit` → `/BLKicount.BIN`.
- ★HV 레그와 JIT 의 A20 차이: JIT 은 비트 20 전체를 마스킹, HV 는 HMA 창만 랩한다 (kvm.c §a20-hma).  게이트를 닫은 보호 모드 코드가 1 MB 위 홀수 메가바이트를 만지면 두 축이 갈린다.

### 8.2. 이분 (`JIT_REPLAY=<파일> JIT_BUDGET=N`)

N개를 JIT으로 실행 후 HV로 넘긴다. HV가 정상 완료면 발산은 **N 이후**, 탈선하면 **N AT/이전**.
N을 이진탐색해 발산 명령을 국소화. 결과 판정은 스크린샷(정상 화면 vs 탈선/UAE) 또는 로그 마커.
★재생 위에서 돌린다: 처음 N 명령은 기록 판 그대로 결정적이고, 핸드오프에서 재생이 끝나(`[jit-rr]
replay 끝 (JIT_BUDGET 핸드오프)`) HV 레그는 라이브로 돈다.  HV 레그의 판정이 타이밍에 기대는
버그라면 그 N 을 두세 번 — JIT 레그 쪽의 흔들림은 더는 없다.

★★**모델 (§xcount)**: 예산은 «명령마다의 브릿지» 다.  번역기가 명령마다 §irq-window 모양의
브릿지를 굽고(§ibridge: RCX 대피 → `[budget_left]` 적재 → `jrcxz DO_EXIT` → `lea rcx,[rcx-1]`
→ 저장 → 복구; 플래그·집 불변, DO_EXIT 은 IRQ 창의 나가는 길과 같은 깨끗한 side-exit), run.c 가
`budget_left == 0` 을 보고 영구 HV 로 넘긴다.  **블록 크기 캡·캐시 거절·체인 끊기·블록마다 서비스는
전부 없다** — 예산 판의 게스트는 JIT 단독과 «같은 코드» 를 «같은 좌표계» 로 돌고(브릿지 비용으로
~35 % 느릴 뿐), 그래서 «N 이후/이전» 이 성립한다.
★gcount 의 REP: 문자열 조각의 `again`(조각 머리로 되돌기)은 브릿지를 안 지나서,
무장된 판에서는 `again` 이 스스로 한 번 깎는다 (§xcount-again) — REP 는 «되돌기 한 바퀴 = 1» 이다.  예산·`TRAP=icount` 의 좌표도 이 규칙이다.  핸드오프 로그 `[jit-budget] N guest insns
reached … (commit-count n=…)` 의 앞 수가 정확값(브릿지), 뒤 `n=` 이 커밋 인덱스 합이다 — 둘의 차가 블록 안
되돌기 루프의 몫이다.

### 8.3. ★★주의점 (안 지키면 헛발산을 쫓는다)

- **재생 판의 `first-HV CS:IP` 는 같은 N 이면 늘 같다** — 다르면 재생이 어긋난 것이다(DESYNC 가
  못 잡은 입력이 있다는 뜻 — 도구 결함으로 다룬다, [[feedback_verifier_failure_implies_product_bug]]).
  ★재생 없이(라이브) 돌린 이분은 흔들린다: IRQ 가 매 판 다른 자리에 떨어져 같은 N 이
  다른 명령에 착지한다.
- ★**이분 전에 재생을 여러 판 돌려 한 번도 안 갈리는지 본다** — 한 판 통과로는 결정성이 아니다 (2026-12-18 XP:
  첫 재생 한 판은 끝까지 맞았는데 이분 판 13 중 5 가 같은 자리에서 갈렸다).  갈린 판은 핸드오프 전에 VMM 이 끝나므로
  (`DESYNC` → 종료) «리셋 없음 = OK» 판정이면 거짓 OK 가 된다 — 판정 스크립트가 핸드오프 줄 없는 판을 무효로 쳐야 한다.
  그때 원인 = **헛리프** (vcpu.c §leaf-retry): 틈 명령 (WHPX 의 `rdmsr 179h`) 의 한 명령 리프가 다른 스레드의 kick 으로
  명령을 밟기 전에 나오면 JIT 이 그 명령을 브릿지에서 다시 세어 gcount 가 «시도 수» 가 됐다.  지금은 정확 계수 판에서
  그 자리에서 다시 밟는다 (`LEAF_RETRY=0` = 예전 길).  수정 뒤 새 기록 + 재생 6 판 모두 끝까지 일치.
  리눅스 확인 (12-19 · 7745): JIT_ONLY 는 리프가 0 개라 (rdmsr 를 JIT 이 처리) 원래 안 생긴다 — 재생 Win98 3/3 · XP 3/3 일치.  리프를 억지로
  만든 계측본 (XP) 은 켬 4/4 일치 · `LEAF_RETRY=0` 3/3 갈림.  §budget-replay (budget 0 의 핸드오프는 gcount 가 N 에 닿았을 때만): `JIT_BUDGET=N` 이
  N 에서 정확히 넘어감 (XP 1.5 G 2/2 · Win98 2.5 G 7/7 · first-HV 같음).  ☐ 단 옛 조건도 리눅스에선 같은 자리라 «이른 핸드오프» 는 재현 못 함 —
  그 고침의 효과는 윈도우 기록만 있다.
  둘째 원인 (12-19 · Win98 cirrus) = **호스트 시계로 바뀌는 장치 영역** (vbe.c §untrap-replay): REP 는 «조각마다 한 명령» 으로 세는데,
  BLT 뒤 LFB 가로채기를 2 ms 늦게 푸는 동안 (§cl-lazy-untrap) 은 벌크 쓰기가 없어 `rep movsd` 15 개가 14, 풀린 뒤엔 1 로 세였다.
  지금은 기록/재생 판에서 바로 푼다 (전 7/7 갈림 → 후 7/7 일치).  ★그 전에 뜬 cirrus 기록은 새 빌드의 재생과 안 맞을 수 있다 (시험 안 함) — 새로 기록한다.
  찾은 법: 블록 링 (`TRAP=icount:N/ring+exit`) 의 SP 칸에 `budget_left` 하위 16 비트를 적어 판끼리 블록마다 gcount 를 맞댔다.
- **근접 재캡처는 이제 속도용이다**: 기록이 길어 재생 한 판이 오래 걸리면 `TRAP=icount:G/snap+exit`
  로 발산 앞 지점의 스냅샷을 떠 새 원점으로 삼는다.  ★그 스냅샷에서는 **새로 기록**해야 한다 — 옛
  파일의 좌표는 옛 원점에서 센다.  재생 중 뜬 스냅샷의 장치 시간 상태(PIT·CMOS·PIC 대기 비트)는
  기록 판과 다르다(§8.1) — 새 기록이 그 상태에서 다시 시작하므로 문제는 아니다.
  - **새 스냅샷 = 재검증 필수**: 그 지점이 **여전히 HV 정상 / JIT 탈선**인지 다시 확인.
- **판정 마커가 발산의 lagging proxy일 수 있다**: 크래시 화면(UAE/모드전환/DOS 복귀)은 발산 명령보다
  **한참 뒤**에 뜬다(부패→#GP→예외처리→모드전환→프롬프트 체인). 그 마커로 잰 "경계"는 실제 발산보다
  뒤 = **발산이 아니라 회복 지점을 잰 것**. 재캡처 목표는 마커가 아니라 그 앞의 발산에 둔다.
  ★마커 자체도 «앱의 정상 흐름» 과 겹칠 수 있다 — Quake 는 VID 초기화에서 12→3→13 을 지나므로
  「모드 3 이 떴다」는 GPF 가 아니고 「모드 13 «뒤의» 모드 3」 이어야 GPF 다 (2026-09-21 오판 실측).
- ★**폴트 로그의 «특이한 폴트» 를 표지로 삼기 전에 정상 판에도 있는지 봐라.**  Win31kr 크래시에서
  `#UD at 0117:b240` 과 `INT 28h #GP at 0117:82bc` 폭풍을 이틀 동안 «프록시멀 트리거» 로 쫓았는데, 재생
  로그에 `JIT_RATE_MS` 의 `[rate] gcount=` 를 끼워 보니 **정상인 첫 부팅에서도 같은 단계에** 났다
  (Windows 기동·유휴의 정상 경로).  판정은 HV 레그 **화면**(오류창 픽셀)으로 했다.
- ★**경계가 나오면 핸드오프 아티팩트부터 가른다.**  `JIT_BUDGET` 경계의 첫 HV 상태는 예산 브릿지의
  side-exit 를 거친다 — side-exit 가 상태를 덜 되썼으면 경계는 도구가 만든 것이다.  가르는 법: 같은 N 의
  `TRAP=icount:N/snap+exit`(역시 side-exit 경유) 와, 그 명령 **다음** 명령에 건 `TRAP=eip:cs:ip:after/snap+exit`
  (그 사이는 side-exit 없이 JIT 이 연달아 돈다) 의 결과를 견준다.  Win31kr 에서는 둘 다 CX=FFFF 였고
  `rep movsw` 뒤 SI/DI 증가량(0x1FFFE)이 JIT 자신이 그 값으로 돌았음을 보였다 — 도구가 아니었다.
- **스냅샷 *상태* 검증은 로그가 아니라 화면/메모리로**: post-crash 지점서 뜬 스냅샷은 크래시가 **이미
  과거**라 resume해도 전환 마커가 **재발화 안 함** → 로그-마커 검증이 JIT·HV 둘 다 "정상"으로 **오판**
  (§8.1 양방향 검증이 헛통과). 반드시 `prun shot`→PNG(Claude는 Read로 봄)로 **화면 상태**(정상 앱 화면
  vs 크래시/DOS 프롬프트)를 확인. 단 *라이브* 런의 크래시 검출은 로그 마커 OK — 스냅샷 *상태*만 화면 필요.
- **재생 중 게스트는 멈추지 않는다**: 라이브 IRQ 는 안 가지만 기록된 IRQ 가 그 자리에 온다 — IRQ 를
  얼려 결정성을 얻는 방식과 달리 IRQ 를 기다리는 게스트가 서 버리는 일이 없고, 발산 경계가 멀어도 된다.
- ★**HV 축의 감시자 둘은 JIT 레그에서만 판정한다** (2026-09-21 수정): vcpu.c 의 no-progress
  가드(«12만 반복 ≤32 RIP + 주입 0»)와 BLKRING 의 wedge tick(«링 전진 없음»)은 반복/링이 JIT
  블록이라는 전제라, VM 레그(핸드오프 뒤·`CPU=HV_ONLY`)에선 늘 참이 돼 HIMEM 부팅을 세우고
  핸드오프 직후 20 MB 덤프를 떴다.  같은 부류가 또 나오면 «그 감시자가 JIT 레그의 사실을 VM 레그에
  묻고 있는가» 부터.

### 8.4. ★★함정 — 도구가 버그를 가릴 수 있다

- **노브를 걸었을 때 게스트가 다른 코드를 도는지 의심하라.**  사용자 지시: 「이분 노드가 죽거나 최적화
  라운드 이후 오작동하면 그것부터 살려내라」.  판별법: 같은 스냅샷에서 JIT 단독의 크래시 좌표(로그 gcount)와
  예산 판의 착지 좌표를 견줘라 — 자릿수가 다르면 도구부터.
- **hot-loop / block-boundary 아티팩트**: 발산이 hot loop 안이면 BLKRING 트레일 비교가 **다른
  iteration을 비교**한다. ★링의 한 줄은 «블록 진입» 이다(2026-09-21 스텁 모델 — 체인 안 블록도
  한 줄씩). 블록 안 되돌기(S6-a)는 목적지가 어느 명령이든 머리 앞으로 안 돌아오므로 회전은 안
  잡히고 진입 한 줄만 남는다.
  블록-*시작*만 기록하므로 같은 명령을 다른 경계로 쪼갠 것도 "다름"으로 보인다.
  → 실제 이벤트(문제의 store/write)를 앵커로 잡고(mem_write 훅/watch), 트레일-diff는 그 앵커 경로에만.
- **발산 carrier가 레지스터가 아닐 수 있다**: 레지스터는 재수렴하는데 **메모리 값·비-아키텍처 상태**만
  어긋난 채 남을 수 있다(이번: IRET 프레임의 V86 복귀 IP / 지난 전환버그: KVM `vcpu_events`).
  "첫 레지스터 발산"이 근본원인이 아닐 수 있음 — [[feedback_reduce_variables_before_concluding]].
- **성급한 결론·기우제 금지**: 유력 가설도 **causal test 전엔 단정 금지**. 증상만 없애는 편의적 수정은
  기우제다 — **경계가 실제 뭘 하는지 이해한 뒤** 고쳐라 ([[feedback_correctness_not_test_passing]]).

### 8.5. 보조 계측 = 임시, 커밋 금지

조사 중 심는 계측(BLKRING intra-chain·mem_write write-watchpoint·CS:IP register-trace·derail-catch 등)은
**근본원인 확정+수정 후 전부 제거**하고 나서 수정만 명시 stage 커밋. 정리 대상은 **계측만** —
`keysnap`·BLKRING·IRQEV·ip-snap 같은 **재사용 인프라는 유지**한다.

---

## 9. 오라클 축 (관찰 비교)

증상이 우리 에뮬에서 나왔을 때, **독립 대조 축**들이 있다. 모두 같은
`experiments/*.ini` 정본에서 출발해 자기 형식으로만 번역한다(러너별 옵션을 정본에
끼우지 않음).

| 축 | 타겟 | 용도 | 커맨드/위치 |
|---|---|---|---|
| **우리 에뮬** | prun / qrun | 증상 재현·계측 | §2~7 |
| **DOSBox Staging** | `docs/ref/dosbox-staging-master` | **장치 충실도 오라클**(1급). "당시 PC는 어떻게 동작했나" | 소스 grep + 런타임 |
| **Bochs** | `docs/ref/bochs-master`(소스) / `tools/bochs/`(빌드) | BIOS·장치 구현 코드 읽기 + 런타임 갈림 추적 | `make new-bochs`, `tools/brun.sh` |
| **QEMU 네이티브** | SeaBIOS + QEMU 장치 | "우리 버그냐 게스트/이미지 한계냐" A/B | `make new-dos`, `make new-dos-dev` |
| **86Box** | `tools/86box/`(소스빌드, gitignored) | **실기급 오라클**(사이클정확). 우리+QEMU+Bochs가 *공유*하는 결함 판정 + 정답 write/VRAM 캡처 | `make new-86box`, `tools/86run.sh`(헤드리스 `key`/`vramdump`). 정본 `docs/oracle/ORACLE-86BOX.md` |

- **"우리 버그인가?"** → QEMU 네이티브. 같은 이미지로 네이티브 부팅 → 거기서도
  재현되면 게스트/이미지 특성(종결), 안 되면 우리 버그 확정.
- **"어디서 실제 HW와 갈라지나?"** → DOSBox/Bochs. 같은 상태에서 양쪽 장치 내부
  경로에 같은 포맷 로그 심어 diff. (PoP SB16 음악 갭은 DOSBox 대조로 device 갭
  2건 확정 = [[project_device_fidelity_gaps_vs_dosbox]].)
- **세 축 충돌 시**: Bochs는 "완전 참조" 아님 — 우리·Bochs 둘 다 실패하고 네이티브만
  성공하면 Bochs 미구현 동작일 수 있으니 QEMU/DOSBox 구현까지 따라간다.
- **"우리+QEMU+Bochs 셋 다 같은 착각"** → 86Box. 가상화 계열 셋이 *공유*하는 그래픽
  결함은 서로 대조해도 못 거른다. 86Box는 사이클정확 실기급이라 **재현되면 authentic,
  안 되면 우리+QEMU+Bochs 공유 결함이고 86Box가 정답 레퍼런스**. 소스빌드라 정답
  write스트림/VRAM을 계측 캡처(`vramdump`)까지 가능. ※ 상류 86Box 엔 세이브스테이트가
  없고, 우리 트리의 86Box 에 SNP2 호환 save/load 를 넣었다 (docs/platform/DESIGN-86BOX-SNAPSHOT.md). 정본
  `docs/oracle/ORACLE-86BOX.md`, [[reference_86box_oracle]].
- 기준은 항상 **"올바른 동작"**(정본/Bochs/DOSBox/SDM), 테스트 통과용 수정 금지
  ([[feedback_correctness_not_test_passing]]). 실기가 최종 타겟
  ([[feedback_realhw_is_the_target_not_qemu]]).

정본 위치: [[reference_external_sources]].

---

## 10. 중단점 + `checkpoint_break` (현황)

- **`checkpoint_break()`** (`src/host/vmm_test.c`): **TESTCPU 오라클 / JIT test-mode
  gap halt**(markverify) + **env 노브 무장점**으로만 쓰는 halt 훅.
  일반 헤드리스/인터랙티브 실행에서는 즉시 반환한다.
- **게스트/호스트 중단점** (`breakpoint.{c,h}` / `host_breakpoint.{c,h}` + `CHECKPOINT(src,local,name)`
  매크로): 코드는 있으나 **미링크**다 (bp-HIT → 콘솔 진입 재배선 = cross-thread 핸드오프가 필요해 보류).
  지점 정지는 `TRAP=eip:…/con` · HV 축 DR 은 `TRAP=hwatch|hrwatch|hexec` (docs/debug/DESIGN-TRAP.md) 가 맡는다.
- 엔진 전환(HV↔JIT) 시 핸드오프 후 환경을 명시 제공한다 ([[feedback_mode_transition_provides_environment]]).

---

## 11. 안전 규약 (이걸 깨면 인프라가 무력화된다)

1. **디스크 격리 유지.** prun=META 는 머신 폴더(loop/mount/root 0), qrun=VM 내부
   완전격리. 앱이 실험 ini가 붙이는 것 외 디스크를 보지 않고, 붙인 디스크가 호스트로
   새지 않아야 한다 ([[project_pivot_target_parity_invariant]]).
2. **헤드리스 = 디스플레이/TTY 의존 0.** prun은 `SDL_VIDEODRIVER=dummy`. 관찰은
   serial/stdout + 스크린샷(prun raw / qrun QMP)뿐.
3. **모든 출력은 핸들 로그로.** detached 프로세스의 stdout은 `$H/log`로 회수된다.
4. **세션 cleanup = `stop`.** 그룹 kill + 고아스캔으로 고아 0. 같은 slot 재기동 전
   반드시 `stop`(슬롯 재사용 race 주의 — stale 로그를 새 run으로 오인하지 말 것).
5. **사용자 인터랙티브 세션과 충돌 금지.** 사용자가 `make new`로 구동 중이면 내
   빌드/실행이 공유자원 충돌로 세션을 끊을 수 있다 — 환경만 준비하고 넘긴다
   ([[feedback_dont_collide_with_user_interactive_session]]).
6. **상업 게임 바이너리 commit 금지.** `git add -A`/`.` 금지, 명시 stage만
   ([[feedback_copyright_safety_in_commits]]).

---

### 11.1. 디스크에 쓰는 양 (§disk-wear · 2027-01-01)

개발 PC 가 20 시간에 416 GB 를 SSD 에 썼다.  거의 다 «매번 통째로 다시 만드는» 파일이었다.  규칙:

- **판의 게스트 디스크** = 앞 판의 사본을 두고 **달라진 4 KB 만** 고쳐 쓴다 (`osad.py` `refresh` — 전 바이트 비교 · 켜진 머신이 쥔 파일은 새 파일로).
  그래서 「판마다 새 디스크」는 그대로이고 XP 판 하나가 1.5 GB → 수 MB 다.
- **쓰고 버릴 큰 폴더** = `W=$(tools/scratch.sh NAME MB $$)` + `trap 'rm -rf "$W"' EXIT` — 메모리에 자리가 있으면 `/dev/shm`, 없으면 `build/`.
  `/tmp` 도 메모리다: 수백 MB 를 남겨 두지 않는다 (스왑 파일도 같은 SSD).
- **시험 VM 의 버릴 디스크** = `cache=unsafe`, 끝나면 바로 지운다 · 패키지는 `tools/vm-base.sh` 바탕에 한 번만.
- **내용물 폴더** (build/payload) = 바뀐 파일만 (`rsync --checksum`).
- 재는 법: `awk '$3=="nvme0n1"{print $10*512/1e6 " MB"}' /proc/diskstats` 를 `sync` 뒤 앞뒤로.

## 12. 함정 (실수하기 쉬운 것들)

- ★**`prun`·`qrun` 의 run 이미지는 `build/run-headless/` 다** (`tools/osa-runlib.sh` 가 `RUN_ROOT` 를 내보낸다 · `make new` 는 `build/run/`).  같은 ini 를 돌려도 사용자 판의 이미지를 다시 만들지 않는다 — VMM 은 리셋 때 re-exec 로 이미지를 경로로 다시 열어, 바뀐 파일이 다음 재부팅에 먹힌다 (2026-11-07 설치를 되돌림).  바이너리 `build/kvm-vmm` 과 코어 3 은 여전히 함께 쓴다 — 판·빌드 전에 사용자 판이 도는지 본다.  headless 판을 마스터로 올릴 땐 `promote-master.sh --img`.
- ★**`prun shot` 은 자기 tear 를 만든다.**  `shot_dump_tick` 은 100 ms 자기 워커에서
  `composite_surface` 를 **락 없이** 읽는다 — 컴포지터가 쓰는 중에 떨어지면
  **화면에 없던 가로 밴드**가 파일에만 남는다(코드 주석이 원래 그렇게 적어 두고
  있다).  2026-08-17 에 그 밴드를 게스트 찢김 회귀로 보고했다가 사용자가 직접
  돌려 보고 잡아 줬다.  **「게스트가 찢겼나」를 물을 땐 `SHOT_SRC=published`**
  — `guest_present_current()`(완성된 published 프레임)를 찍으므로 구조적으로
  tear 가 없다.  UI 오버레이는 안 나온다.
- ★**진동(vibration)은 로그로 못 잡는다 — 무조건 눈으로 본다** (사용자).
  프레임 «사이» 에만 있어서 스크린샷 한 장으로도, `DBG_CLASSES=SCROLL` 세 축으로도
  판정한 적이 없다.  그 로그는 **분석 도구이지 판정자가 아니다**.
  판정법: 화면 **좌/우 끝**에 잘못된 이미지가 있는지.
- ★**데모/게임 재현은 목표 장면이 «몇 초» 뿐일 수 있다** — 재개 후 십수 초면 다른 장면이다.
  샷은 `Load complete` 직후에 몰아서 찍는다.
- **느린 환경에서 스크린샷만으로 진척 단정 금지.** 정착 대기 후 판단([[feedback_slow_env_screenshot_part_id]]).
- **버그 성급히 닫지 마.** 다른 시나리오 측정으로 닫기 무효. freeze≠느림, flaky=더 팔
  이유 ([[feedback_no_premature_bug_close]]).
- **슬롯 재사용 race**: `start` 직후 `wait`가 옛 로그의 마커를 즉시 매칭할 수 있다
  (alive=no인데 match=1). 신규 로그가 자리잡은 뒤 판단.
- **헤더 토글 후 `.o` stale**(§5): 기능이 런타임에 안 나오면 `rm` 강제빌드.
- **질문엔 그 부분만 답하고 멈춤** — 지시 없이 추측성 후속작업 금지
  ([[feedback_why_question_means_explain_not_fix]]).

---

## 13. 세션 시작 시 체크리스트

1. **§0 절대 원칙 3개를 다시 읽는다.** 인프라 사용법보다 이게 먼저다.
2. 이 문서 나머지를 훑는다 — 특히 §1 구조, §2 두 하니스, §4 콘솔, §8 JIT 이분(실제-앱 JIT 버그 시), §9 오라클.
   ★JIT 과 HV 가 갈리는 증상이면 다른 도구보다 **§8 (JIT_REPLAY 위 JIT_BUDGET 이분)을 먼저** 고려한다.
3. `git status`로 작업 트리가 깨끗한지 확인. 안 깨끗하면 무엇이 남았는지 파악 후 시작(원칙 1).
4. `make pivot` — 빌드가 깨지지 않았는지 확인.
5. 디버깅이면: `config.h`의 `DEBUG_MODE`/`DEBUG_EXEC_MODE`가 의도와 맞는지 확인 후
   `tools/prun.sh start <ini>` (디스크 민감 작업이면 `tools/qrun.sh`).
6. 작업이 길어지면 진전 단위로 중간 커밋(원칙 1). 실패 가설 커밋도 OK.
7. 작업 끝나면 `prun/qrun stop` → `orphans`로 고아 0 확인.
8. 새 디버그 도구를 만들기 전에 위 인프라와 [tools/INDEX.md](tools/INDEX.md) (무엇을 할 때 어느 도구) 로 풀리는지 먼저 검토한다. 풀리지 않는
   경우에만 인프라를 확장하고 **그것도 이 문서에 반영**한다.
