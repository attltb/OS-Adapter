# DESIGN — 헤드리스 디버그 인프라 (여섯 기둥)

Claude가 직접 돌리는 디버그 인프라의 설계 근거.  사용법(명령·노브)은 `DEBUG-INFRA.md`가 정본이고,
이 문서는 «왜 이 모양인가» 를 담는다.  코드 주석이 «기둥 N» 으로 이 문서를 인용한다.

## 0. 원칙

- `DEBUG-INFRA.md §0.1` 3대 원칙(되돌릴 수 있는 수정만 · 테스트 통과를 위해 설계를 포기하지 않음 ·
  원인 파악 뒤 수정)과 fidelity/navigate 2모드는 그대로다.
- navigate(상태 재현/비교)는 **인앱 게스트 스냅샷**으로 한다.  호스트 상태까지 재현하는 호스트-스냅샷
  인프라는 두지 않는다.
- **스코프 = Claude 자신의 헤드리스/자동 디버그.** 사용자의 테스트는 `make new` / `new-drm` /
  `new-qemu` / `usb`(실기) 같은 인터랙티브 프레임워크로 한다.
- ★**철칙: Claude가 스스로 돌릴 수 없는 방법은 후보가 되지 못한다.** Claude의 환경은 비대화형 —
  NOPASSWD sudo 없음, 디스플레이 없음(SDL dummy), 실디스크 접근 불가.  root·대화형 입력·실하드웨어를
  요구하는 경로는 «사용자 프레임워크로 검증» 또는 «범위 외» 다.

## 1. dev-box vs appliance — 역할 분담

| | **appliance** | **dev-box** |
|---|---|---|
| 사용자 진입 | `make new-qemu` | `make new` / `make new-drm` |
| **Claude 헤드리스** | **`tools/qrun.sh`** | **`tools/prun.sh`** |
| 모델 | 앱의 자체 커널이 QEMU VM 안에서 부팅 (OVMF→GRUB→커널→VMM→SeaBIOS) | 앱을 dev 호스트에 직접 (nested 회피) |
| 디스크 | 모든 디스크가 VM 안 = 완전 격리 | dev 커널 경유 → 기둥 5의 스테이징으로 격리 |
| 속도 | 느림 (nested-KVM + 풀 부팅체인) | 빠름 |
| 키 입력 | QMP `send-key` | `KEY_PATH` 파일 + SIGUSR2 → `kbd_dev` 재생 |
| 관찰 | QMP `screendump` + serial | composite 덤프(SIGUSR1) + stdout |
| 쓰임 | **디스크 토폴로지가 본질인 검증**: 멀티디스크·FDISK·포맷·hot-plug·런타임 볼륨 마운트·library 볼륨 안의 CD/플로피 | **빠른 반복**: CPU/장치/렌더/오디오/로직 + 단순 디스크 |

## 2. 여섯 기둥

### 기둥 1 — 헤드리스 런 하니스 (`prun` / `qrun`)

사용자 make 타깃에 대응하는 헤드리스 하니스 한 쌍.  ini → 이미지 빌드 → detached 실행 → 전체 로그 보존 →
산출물 회수 → env 노브 전달.  `prun once`는 경계 있는 한 판(부팅+캡처), `prun start`는 상호작용용 상주 런.
qrun은 `appliance/run-disk-qemu.sh` 헤드리스 분기 위의 래퍼(`-display none` + QMP 소켓 + `SNAPSHOT` overlay).

### 기둥 2 — 런타임 제어 = 키-구동 디버그 콘솔

**제어채널은 호스트 소켓이 아니라 앱 안의 키-구동 콘솔이다.** Ctrl+Alt+B로 콘솔(`UI_MODE_CONSOLE`,
`src/ui/ui_console.c`)을 열고 모든 명령을 키 입력 텍스트 라인으로 받는다.  출력은 화면(여분 로그 모니터와 같은 로그 화면) + serial/stdout
미러(Claude는 텍스트로 직독).

근거 — **보편성**: 키는 실기(호스트 채널 0)·`make new`·prun·qrun 모두에서 동작하는 유일한 공통 채널이다.

구현 형태: Memory Viewer를 본뜬 Layer 3 UI 모드.  UI 모드면 키가 게스트 대신 UI로 라우팅되고(중첩 블로킹
루프가 아니라 present 워커가 계속 펌프), 게스트 정지는 핫키→호스트앱 pause 패턴을 재사용한다.  파서는
앱 안에 있으므로 하니스는 **텍스트 키스트로크만 전달**한다.

명령(정본 = `ui_console.c` 디스패치): `help` · `log [name [on|off]]|all` · `echo` · `regs` · `mem` · `lin` ·
`poke` · `out` · `inb` · `setreg` · `snap` · `load` · `autoflush` · `keysnap` · `srt` · `i8042` · `mg` · `drag` ·
`blkdump` · `shot` · `engine` · `ff` · `rec` · `log-class` · `cont`.

| | 열기 | 명령 | 닫기 |
|---|---|---|---|
| prun | `prun open` | `prun cmd "<text>"` | `prun cont` |
| qrun | `qrun open` | `qrun cmd "<text>"` | `qrun cont` |

★★**콘솔이 열려 있을 때만 명령이 명령이다.** 전달된 키는 그냥 키스트로크라, `open` 없이 `cmd`를 보내면 글자가
**게스트로 샌다**.  순서: `open` → `cmd …` → `cont`.  키 버스트 뒤에는 결과를 읽기 전에 정착을 기다린다
(스캔코드 큐는 주입보다 천천히 드레인 — 에코 지연이지 손실이 아니다).

`checkpoint_break`는 testcpu/TEST-mode gap-halt + env 노브 무장 훅으로만 남는다.

### 기둥 3 — 헤드리스 스크린샷

- **qrun**: QMP `screendump` (PNG).
- **prun**: `SHOT_PATH` 설정 시 VMM이 SIGUSR1에 `composite_surface`(최종 합성 프레임)를 P6 PPM으로 atomic write
  (`.tmp` → rename), `prun shot`이 PNG로 바꾼다.  컴포지터 동시쓰기로 작은 tear가 있을 수 있다 (디버그용엔 무방).

### 기둥 4 — 헤드리스 입력 주입

prun = `KEY_PATH` + SIGUSR2 → `kbd_dev_key_down/up` 재생 (`open` = Ctrl+Alt+B chord, `cmd` = 텍스트+Enter, 그 밖에
`key`/`hold`/`alt`/`ctrl`/`click`/`mmove`/`drag`/`keysnap`/`peek`/`poke` 등 — `prun.sh` 머리 주석).  qrun = QMP
`send-key`.  QMP send-key는 tap만 믿는다 — hold가 필요한 게임플레이는 사용자 입력.

### 기둥 5 — 디스크 격리 (양방향)

**ⓐ 안쪽 — 앱은 ini가 붙인 디스크만 본다.** `disk_enum.c`: dev-box는 `KVM_HOST_DISKS` 명시 리스트만 등록하고,
env가 아예 없으면 `/sys/block` 워크(= appliance).  ★가드: dev 하니스는 `KVM_HOST_DISKS`를 반드시 «설정» 한다
— 빠뜨리면 dev 실디스크가 유입된다.  그래서 `config.py kvm-host-disks`는 빈 줄 대신 `none`을 낸다.

**ⓑ 바깥쪽 — ini가 붙인 디스크가 호스트로 새지 않는다.**
- **prun = META 는 머신 폴더.**  마운트를 아예 안 한다: ini 의 머신 폴더 `build/run-headless/<ini>/` 를 `META_MOUNT` 로 넘기고 산출물(snapshot/screenshot/devlog)은
  그 안에 plain 파일로 남는다 (다음 열 때 리셋).  loop·mount·udisksctl·root가 0이라 데스크톱 자동마운트·
  polkit 창이 생길 여지가 없다.
- **qrun = VM 내부 완전 격리.**
- 런타임 볼륨 마운트(`posix_host.c pxh_partition_acquire` — 커널 파티션 노드 + root `mount()`)는 dev-box의
  file-backed 이미지에서 «not mountable»로 우아하게 실패한다.  그 시나리오(library 볼륨 안의 CD/플로피 포함)는
  qrun이 커버한다 — prun은 그런 ini에 경고를 찍는다.

### 기둥 6 — 실행 라이프사이클

런마다 짧은 경로 핸들 디렉터리(`$OSA_RUN_DIR/<slot>/`, 기본 `/tmp/osa-run`, → `pid` · `sock`(<108 B) · `log` ·
`kind`)가 **단일 진실원**이다 (`tools/osa-runlib.sh`, prun·qrun 공유).

| 명령 | 동작 |
|---|---|
| `start` | (필요시 빌드) → setsid로 detached 구동, pidfile = **진짜 그룹리더 PID**, 즉시 반환 |
| `status` | `kill -0 $(cat pid)` + 로그 부팅단계 파싱 |
| `stop` | 프로세스그룹 kill (`kill -- -$pgid`) — 멱등, 고아 0 (nested qemu까지) |
| `wait <re> <s>` | 로그 마커 / 사망 / 타임아웃까지 블록 |
| `orphans` | `/proc/*/comm` 스캔 |

신뢰성을 만드는 기법:
1. pidfile = `setsid bash -c 'echo $$ > pid; exec …'` (`$!`는 setsid fork 부모라 틀린 PID다).
2. setsid 프로세스그룹 + 그룹 kill → 스크립트+qemu+스레드 전부 reap.
3. liveness = `kill -0`, 고아 스캔 = `/proc/*/comm` — 명령줄 self-match 불가 (`pgrep`/`pkill -f` 금지).
4. 짧은 소켓경로, 큰 `KVM_RUN_SECS`(상호작용용 유지, `start` 기본 3600).
5. `stop`은 소켓을 지우고 stale `*.ovmf-vars`를 쓸어낸다 (SIGKILL이 run-disk-qemu의 EXIT trap을 우회하므로).

**규율:** liveness는 pidfile로만 · `pkill -f` 금지 · VM 종료를 Bash 도구 타임아웃에 맡기지 않는다 · start 전에
status, 끝나면 stop (슬롯당 런 1개) · 키 버스트 뒤 정착 대기.
