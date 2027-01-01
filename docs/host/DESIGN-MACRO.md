# Input & Output Macro — Design Doc

> Tools ▶ Input & Output Macro.  감지된 사건(트리거)에 반응해 게스트에 입력을 넣거나 호스트로 소리 · 로그 · 파일 등을
> 내보내는 규칙 엔진.  2026-12-28 사용자 구상 + 정리 · 1~4 단계 구현 (§9).
> ★UI 는 **Layer 3 앱 «Input & Output Macro»** 가 중심이다 (§11 · 2026-12-28 사용자) — 스크립트를 읽고 고치는 편집기가
> 첫 화면이고, Setup 의 Tools 페이지는 입구와 설정만 둔다.  §9 의 Setup 행들은 그 앱이 들어서기 전의 구현이다.
> 확정 (2026-12-28 사용자): 스크립트 = Lua (§mac-lua) · 시간 = 게스트 시간 (§mac-gtime) · 매크로 상태는 스냅샷과 무관 (§mac-snap).
> Setup 배치 정본은 [DESIGN-SETUP-LAYOUT.md](DESIGN-SETUP-LAYOUT.md) · 위젯 · 핫키 · Tools 앱은
> [DESIGN-HYPERVISOR-UI.md](DESIGN-HYPERVISOR-UI.md).

## 0. 왜

- 단순 반복 작업 (OS 설치 마법사 · 게임 시작 절차 · 같은 메뉴 고르기) 을 사용자가 직접 매크로로 만든다.
- 지금 사건을 감지해 로그를 내는 곳은 전부 하드코딩이다.  이것을 **이름 붙은 이벤트** 로 열면 사용자가 자기
  디버깅 도구 (이 사건이 나면 멈춤 · 소리 · 스크린샷 · 기록) 를 직접 만들 수 있다.
- 실용성은 **화면 감지** 에 달려 있다 — 게스트가 무엇을 띄웠는지 알아야 다음 입력을 정할 수 있다.

## 1. 참고한 것 (prior art)

| 분야 | 사례 | 가져온 것 |
|---|---|---|
| VM 자동화 | **openQA** (openSUSE OS 설치 자동 시험) | 멈춘 화면에서 영역을 골라 기준 화면 («needle») 을 만든다 · `assert_screen` / `wait_screen_change` / `type_string` 같은 **순서형** 스크립트 |
| 에뮬레이터 스크립트 | BizHawk · FCEUX · MAME 의 **Lua** | 프레임 콜백 · 메모리 읽기 · 입력 주입 — 이 분야 사실상 표준 언어 |
| 데스크톱 매크로 | AutoHotkey | 핫키 트리거 · 픽셀 색 / 이미지 찾기 (개념만 · 언어는 따르지 않음) |
| 홈 자동화 | Home Assistant | **Trigger → Condition → Action** 3 단 · 규칙별 **mode** (single · restart · queued · parallel) |
| 대화형 자동화 | `expect` | «이 글이 나오면 → 이걸 친다» 를 위에서 아래로 |

결론: 사용자 구상 (이벤트 + 스크립트 액션 + 변수 · 분기 · 호출) 위에 두 가지를 얹는다 —
① 액션은 콜백 묶음이 아니라 **기다릴 수 있는 순서형 스크립트** (openQA · expect) ·
② 규칙마다 **mode** (Home Assistant).

## 2. 모델 — 규칙 = 트리거 + 조건 + 액션

```
rule "설치 마법사 다음"
  trigger:   appears(image("WIZ_NEXT"))      -- 영역이 기준과 같아지는 순간 (§5.1)
  condition: vars.install_phase == 2
  mode:      single
  action:
      press("Enter")
      wait_appears(image("COPYING"), 600)    -- 게스트 시간 600 초까지
      vars.install_phase = 3
```

- **트리거는 에지** 다 — 상태가 «되는 순간» 한 번.  상태가 이어지는 동안 거듭 발동하지 않는다 (폭주 방지).
  레벨이 필요한 경우는 조건 (`condition`) 이나 스크립트 안의 `wait_*` 로 쓴다.
- **mode** — 이 규칙의 액션이 아직 돌고 있을 때 트리거가 또 오면:
  `single` (버림 · 기본) · `restart` (돌던 것을 끊고 새로) · `queued` (끝난 뒤 차례로) · `parallel` (동시에).
- 단순 액션 (키 하나 · 소리 하나 · 로그 한 줄) 은 **UI 폼으로** 만든다.  저장은 같은 스크립트 꼴이라 폼으로 만든
  규칙을 나중에 스크립트로 열어 고칠 수 있다 — 코드를 안 쓰는 사용자와 쓰는 사용자가 한 바탕을 쓴다.

## 3. 스크립트 언어 — Lua 내장 (§mac-lua · 2026-12-28 사용자 확정)

- Lua 5.4 · 약 250 KB · MIT.  `third_party/lua` 로 번들.
- **샌드박스**: `io` · `os` · `package` · `debug` · `load` (바이트코드) 를 열지 않는다.  우리 API (§6) 만 연다.
  파일 쓰기는 머신 폴더 `macros/out/` 아래로만 (§6 `write_file`).
- **코루틴이 핵심** — 액션 하나가 코루틴 하나다.  `wait_*` · `sleep` 은 코루틴을 내려놓고 (yield) 엔진이 조건이
  찼을 때 되살린다.  그래서 «치고 → 기다리고 → 치고» 를 막힘 없이 위에서 아래로 쓴다.
- 변수: `vars` (규칙끼리 공유 · 머신 실행 동안) · `persist` (머신 폴더에 저장 · 다음 부팅에도 남음).
- 호출: `invoke("규칙이름")` (그 규칙의 액션을 트리거 없이 실행 · 조건은 거침) · `emit("이름", 값…)` (사용자 이벤트를
  내서 그것을 트리거로 쓰는 규칙을 깨움).
- 실행 한도: 코루틴이 yield 없이 오래 돌면 (명령 수 훅) 끊고 Macro 로그에 남긴다 — 매크로 하나가 엔진을 멈추지 않게.
- 다른 안: 자작 DSL (결국 Lua 를 다시 만듦) · Python (크고 샌드박스가 어렵다) · QuickJS (가능하나 이 분야 관례 아님).

## 4. 시간 기준 — 게스트 시간 (§mac-gtime · 2026-12-28 사용자 확정)

- `sleep` · 타임아웃 · 키 입력 간격 · 타이머 트리거는 **게스트 시간** (`src/tools/gtime.h` 의 G) 으로 잰다.
  JIT · HV · 페이서 · 일시정지로 게스트 속도가 바뀌어도 같은 매크로가 같은 게스트 순간에 같은 일을 한다.
  게스트가 멈추면 (일시정지 · Setup · 스냅샷 진행) 매크로 시간도 멈춘다.
- 호스트 시간이 필요한 일 (실제 3 분 뒤 알림 등) 은 별도 함수 `host_sleep` · `host_timer` 로만.

## 5. 트리거 원천

### 5.1 화면 — 픽셀 데이터 + 스크립트 (§mac-needle · 2026-12-28 사용자 정정)

★**화면 조건 = 픽셀 데이터와 그것을 참조하는 스크립트** 다.  «보이면 · 바뀌면 · 어딘가 있으면» 같은 **뜻은 스크립트가**
정한다 (어느 함수를 부르나 · 그 인자).  픽셀 데이터는 작으면 스크립트 안에 그대로 쓰고, 크면 파일 (`.REF`) 로 뺀다 —
큰 것을 다루려고 나눌 뿐 둘은 같은 값이다.  고르기 화면 (기준 화면 편집기) 은 그 코드와 파일을 만들어 주는
**생성 헬퍼** 이고 (§11.4) 조건을 «정의» 하지 않는다.

**픽셀 데이터 = `image` 값** — 영역 묶음 (영역마다 위치 · 크기 · 픽셀) + (선택) 떠 온 그림 크기:

```lua
local NEXT = image("WIZ_NEXT")                       -- MACRO/SCREEN/WIZ_NEXT.REF
local DOT  = image{ x = 312, y = 200, w = 3, h = 1, "ffffff 000000 ffffff" }          -- 영역 하나
local MARK = image{ frame = {640, 480},                                               -- 영역 여럿
                    { x = 10, y = 10, w = 2, h = 1, "ff0000 ff0000" },
                    { x = 30, y = 10, w = 1, h = 1, "00ff00" } }
```

- 위치는 데이터에 들어 있다 (떠 온 자리) — 쓰는 쪽이 `at = {x, y}` 로 옮길 수 있다 (영역 묶음의 왼쪽 위 기준).
- `frame` 이 있으면 그 크기의 게스트 그림에서만 맞는다 (파일은 늘 갖고 있다 · 인라인은 쓰지 않으면 크기 무관).
- 픽셀 = `rrggbb` 를 공백으로 (줄 바꿈 자유) · 영역 픽셀 수만큼.

**뜻 = 함수** (opts = `{ tolerance = %, at = {x, y}, search = {x, y, w, h} }`):

| | 트리거 (가장자리 — 그렇게 «되는» 순간 한 번) | 기다림 (수준 — 이미 그러면 바로) | 지금 |
|---|---|---|---|
| 보인다 | `appears(img[, opts])` | `wait_appears(img[, t][, opts])` | `matches(img[, opts])` |
| 그 모습에서 벗어난다 | `changes(img[, opts])` | `wait_changes(img[, t][, opts])` | `not matches(…)` |
| 범위 안 어딘가에 있다 | `appears(img, { search = … })` → ev.dx · ev.dy | `wait_appears(img, t, { search = … })` → true, dx, dy | `find(img[, opts])` → dx, dy / nil |

- `tolerance` = 다른 픽셀이 영역 픽셀의 몇 % 까지 괜찮은가 (기본 0).  `search` 를 주면 위치가 움직여도 찾는다
  (`{}` 또는 `"all"` = 그림 전체) — 떠 온 자리부터 본다.
- 비교 대상 = **게시된 게스트 프레임** — 호스트 확대 · postfx 이전, 게스트 해상도 좌표 (§9.2 구현 그대로).
  그래서 «정확히 같은 색» 비교가 실제로 성립한다.
- 엔진은 게시 seq 가 바뀌었고 그것을 보는 트리거나 기다림이 있을 때만 본다 — 쓰는 규칙이 없으면 비용 0.
- 저장: `MACRO/SCREEN/NAME.REF` (엔진이 읽는 픽셀 데이터) + `NAME.PNG` (생성 헬퍼가 다시 고를 때 쓰는 전체 그림 · 사람용).
  **`.INI` 는 없다** — 그것이 담던 when · tolerance · search 는 스크립트로 간다.
- 1~4 단계의 `screen("NAME")` · `wait_screen` · `screen_match` · `screen_find` 와 INI 의 `when` 은 이 꼴로 **바꾼다** —
  쓰는 것은 시험 파일뿐이라 예전 꼴은 남기지 않는다.

### 5.2 텍스트 모드 글자 (§mac-text)

- 텍스트 모드 화면 버퍼에서 문자열 (선택: 정규식 · 위치 · 색 속성) 을 찾는다 — `text_match("Press any key")` ·
  `wait_text(...)`.
- DOS 시절 OS 에는 픽셀보다 튼튼하고 싸다.  편집기가 필요 없어 **1 단계에서 먼저** 낸다.

### 5.3 이름 붙은 이벤트 지점 (§mac-events)

- 지금 하드코딩으로 로그를 내는 사건을 **이름 + 필드가 있는 이벤트 지점** 으로 등록한다 (Linux tracepoint 꼴).
  예: `disk.read{drive, lba, count}` · `vga.mode_set{mode}` · `cpu.triple_fault` · `snapshot.loaded` · `cd.changed{drive}`.
- **구독자가 없으면 비용 0** — 지점마다 «구독 있음» 플래그 하나만 보고 지나간다.
- 로그 출력도 이 지점의 구독자 하나가 된다 — 하드코딩 로그는 점차 «기본 규칙» 으로 바뀐다.
- 한꺼번에 옮기지 않는다.  쓸모 있는 것부터 하나씩 등록한다 (3 단계).
- 기존 `CHECKPOINT()` · 중단점 인프라 (`src/tools/debug/breakpoint.c` · `host_breakpoint.c`) 는 이 지점의 원천으로
  잇는다 — 새 감시 장치를 따로 만들지 않는다.
- → 구현된 첫 묶음 · 실제 API: §9.3.

### 5.4 그 밖

| 트리거 | 내용 |
|---|---|
| `hotkey` | 호스트 핫키 (Tools ▶ Hotkey Bindings 에 «Macro» 분류로 나온다) |
| `timer` | 게스트 시간 주기 / 한 번 |
| `machine` | 전원 켬 · POST 끝 · 부트 섹터 진입 · 게스트 HLT 로 멈춤 · 리셋 |
| `mem_watch` · `io_watch` | 메모리 · 포트 읽기/쓰기 감시 (중단점 인프라 재사용 · 4 단계) |
| `event` | `emit` 이 낸 사용자 이벤트 |
| (선택) `guest_port` | 게스트 프로그램이 직접 이벤트를 내는 백도어 포트 — 기본 꺼짐 |

## 6. 액션 API

| 분류 | 함수 |
|---|---|
| 입력 | `type_text("dir\n")` · `press("Alt+F4")` · `key_down/up` · `mouse_move(x, y)` · `click(btn)` |
| 기다림 | `wait_screen(name, t)` · `wait_text(s, t)` · `wait_event(name, t)` · `sleep(t)` — 타임아웃이면 `nil` |
| 호스트 출력 | `log(s)` · `toast(s)` · `beep()` · `play("x.wav")` · `screenshot()` · `video_start/stop()` · `write_file(name, s)` |
| 머신 | `pause()` · `resume()` · `snapshot_save/load(name)` · `cd_insert(drive, path)` · `reset()` |
| 흐름 | `invoke(rule)` · `emit(name, …)` · `vars` · `persist` |
| 읽기 | `screen_pixel(x, y)` · `screen_text(row, col, n)` · `mem_read(addr, n)` · `video_mode()` |

입력 주입:

- **실제 게스트 장치 경로로** 넣는다 — 키는 `kbd_dev` 의 스캔코드 큐 (`src/driver/kbd_dev.h`) · 마우스는 PS/2 · USB
  HID 와 같은 길.  게스트는 실제 키보드와 구별하지 못한다.  어느 게스트 키보드로 갈지는 §in-sink 의 sink 를 따른다.
- 키 사이 간격은 게스트 시간 (기본값 있음 · `type_text(s, gap)`).  ★이름이 `type` 이 아닌 까닭: Lua 기본 함수 `type` 을 가린다.  옛 게스트의 키 버퍼가 넘치지 않게.
- **매크로가 넣은 키는 호스트 핫키를 일으키지 않는다** — 스캔코드 큐로만 간다 (`kbd_dev_key_down` 의 콜백 · 핫키
  라우터를 거치지 않는 주입 길을 둔다).  매크로가 Ctrl+Alt 를 쳐서 우리 UI 가 열리는 일이 없게.

## 7. 실행 위치 · 안전장치

- **Lua 엔진은 vCPU 스레드 밖, 매크로 스레드 하나** 에서 돈다.  트리거 원천은 사건을 큐에 넣기만 한다 — 매크로가
  무거워도 게스트는 느려지지 않는다.
- 예외 — **«발동하면 게스트 즉시 멈춤»** 옵션 (`pause_on_fire`): 원천이 그 자리에서 게스트를 세운 뒤 큐에 넣는다.
  디버깅용 중단점 자리다.
- **킬 스위치** — 핫키 하나로 모든 규칙을 끄고 돌던 액션을 끊는다 (Tools ▶ Hotkey Bindings 의 Macro 분류).
- **Macro 화면** = Layer 3 앱 (§11): 스크립트 편집 · 규칙 목록 (켬/끔 · 발동 횟수 · 마지막 발동 게스트 시각 · 오류) ·
  화면 조건 · 매크로 로그.  매크로 자신의 로그는 Host Log 에도 들어간다.
- 저장: 머신 폴더의 `MACRO/` (SNAPSHOT/ · SCREENSHOT/ 와 같은 꼴) — 규칙은 텍스트 (`*.lua`) · 기준 화면은 §5.1.  diff 가 되고 머신과 함께 옮겨진다.
  여러 머신이 쓰는 공용 라이브러리는 설치 폴더 쪽 (`macros/` 공용 · 위치는 1 단계 때
  [DESIGN-INSTALL-LAYOUT.md](../platform/DESIGN-INSTALL-LAYOUT.md) 와 맞춰 정함).

## 8. 스냅샷과 무관 (§mac-snap · 2026-12-28 사용자 확정)

- 매크로 상태 (`vars` · 돌던 코루틴) 는 **스냅샷에 싣지 않는다.**  스냅샷을 불러오면 돌던 액션은 끊기고 `vars` 는
  그대로, `snapshot.loaded` 이벤트가 난다 — 필요한 규칙은 그걸로 상태를 다시 맞춘다.
- 까닭: 돌던 코루틴까지 저장하려면 Lua 상태 직렬화가 필요하다 (크다).  되돌리는 쪽이 꼭 필요한 장면이 나오면 다시 본다.

## 9. 단계

1. **뼈대** — 규칙 엔진 · Lua · 게스트 시간 기다림 · 트리거 (`hotkey` · `timer` · `machine` · §5.2 텍스트) ·
   액션 (입력 · `log` · `toast` · `beep/play` · `screenshot`) · Macro 화면 (목록 · 켬/끔 · 오류) · 킬 스위치.
   DOS 설치 · 게임 시작 자동화는 이것만으로 대부분 된다.
2. **기준 화면 편집기** (§5.1 `changed` · `equals` · 오차).
3. **이벤트 지점** (§5.3) — 기존 로그 사건을 쓸모 순으로 하나씩.
4. 입력 녹화 → 스크립트 변환 · `mem_watch` / `io_watch` · `found` 매치 · (선택) `guest_port`.
5. **매크로 앱** (§11) — 스크립트 편집기를 중심으로 UI 를 Setup 밖으로 옮긴다.  순서는 §11.7.

### 9.1 1 단계 구현 (2026-12-28 · `src/tools/macro.c` · Lua 5.4.7 = `third_party/lua/`)

- **파일**: `MACRO/*.LUA` 가 규칙을 담는다.  `MACRO/OFF.TXT` = Setup 에서 끈 규칙 이름 (줄마다 · ★§11.13 에서 없앰 — 이제 `file` 줄만) ·
  `MACRO/PERSIST.TXT` = `persist` 표 (Lua 리터럴).  `MACRO/` 에 .LUA 가 없으면 엔진 스레드 자체가 없다 (§absent-dev).
- **규칙**: `rule{ name=…, on=<트리거> | {트리거…}, when=function(ev) … end, mode="single"|"restart"|"queued"|"parallel",
  run=function(ev) … end }` · `on` 없는 규칙은 `invoke` 로만 돈다.
- **트리거**: `hotkey("Ctrl+Alt+X")` · `text("C:\\>", {row=, col=, nocase=})` (0.1 s 게스트 시간마다 VGA 텍스트 페이지 ·
  나타나는 가장자리에서 한 번) · `every(s)` · `after(s)` · `machine("start"|"snapshot_loaded")` · `event(name)`.
- **액션**: 위 표 중 1 단계에 든 것 = `log`/`print` · `toast` · `beep(hz, ms)` · `play("X.WAV")` (MACRO/ 안) · `screenshot()` ·
  `guest_time()` · `press(chord[, hold])` · `type_text(s[, gap])` (US 배열 ASCII) · `key_down/up` · `mouse_move` · `mouse_button` ·
  `click` · `sleep` (게스트 시간) · `host_sleep` · `wait_text(s[, t][, opts])` · `wait_event(name[, t])` · `screen_size()` ·
  `screen_text(row, col, n)` · `invoke(name, …)` · `emit(name, …)` · `vars` · `persist`.
- **안전장치**: 샌드박스 (base · table · string · math · utf8 만 — 파일 · OS · `load` 없음) · 메모리 64 MB ·
  한 번 깨어 1 천만 명령 넘게 안 기다리면 그 규칙을 오류로 끊음 · 매크로가 잡은 키는 끝날 때 놓음 ·
  사용자가 호스트 키보드로 수식키를 누르고 있는 동안 (규칙을 부른 핫키 화음) 매크로 키를 2 s 까지 미룸 ·
  바인딩된 핫키와 규칙 `hotkey` 가 같은 화음이면 바인딩이 이김.
- **Setup**: Tools ▶ Input & Output Macro (Hotkey Bindings 위) — Run Macros (켬/끔 · SETUP.INI `[macro] enabled`) ·
  Reload Macros · Stop Running Actions · Folder · Rules (규칙마다 On / Off / Running / Error · 오른쪽 도움말에 파일 ·
  트리거 · 발동 횟수 · 마지막 게스트 시각 · 오류 · 못 읽은 파일 행은 Enter 로 오류 전문).
- **킬 스위치** `macro_stop` 은 실행 중에만 (저장 안 됨) · Setup 의 Run Macros 는 저장된다.
- **알려진 한계**: 텍스트 매치는 바이트 그대로 (CP437 · 한글 패턴은 안 맞음) · 웜 리셋은 VMM 을 다시 띄우므로
  `vars` 가 사라지고 `machine("start")` 가 다시 난다 · Setup 이 열린 동안 목록은 들어올 때의 값.
- 확인 (FreeDOS · prun · JIT): 위 트리거 여섯 · 입력 · 기다림 · 스크린샷 · persist · 예산 초과 · 문법 오류 표시 ·
  킬 스위치 · Setup 켬/끔 · OFF.TXT · Reload · 폴더 없을 때 스레드 0.

### 9.2 2 단계 구현 — 기준 화면 편집기 (2026-12-28 · `src/ui/ui_mscreen.c` · `src/tools/macro_screen.c`)

> ★§5.1 정정 (2026-12-28 사용자) 으로 바뀜 (✅ §11.9 — 아래는 기록): 이름 · when · 오차 · INI · Setup 행 · `screen()` 류 함수.  비교 · 찾기 ·
> REF · 고르기 화면 자체는 남는다 (§11.4 생성 헬퍼로).

- **들어가는 길 셋**: Setup ▶ Tools ▶ Input & Output Macro ▶ «New Screen Condition...» (Setup 이 열릴 때의 그림) ·
  조건 행 팝업의 «Pick Areas Again...» (그 조건의 PNG 위에서 다시) · 핫키 `macro_screen` «New Screen Condition»
  (게스트에서 바로 · 기본 바인딩 없음 · 게스트는 편집하는 동안 멈춘다).
- **편집기** (`UI_MODE_MSCREEN` · 합성기 뒤 그리기 · 게스트 해상도 그대로): 그림을 1/4 밝기로 · 고른 영역은 원래 밝기 +
  노란 틀 · 끄는 중인 영역은 청록 틀 · 맞은편 구석에 확대경 (15 px × 6) · 위 (포인터가 위에 있으면 아래) 상태 줄 = 좌표 ·
  영역 수 · 끄는 크기 · 도움말.  마우스 = 끌기 사각형 · 클릭 1 px · 영역 클릭 = 빼기 · 오른쪽 = 끌기 취소 또는 나가기.
  키 = 화살표 (Shift 10 px) · Space 누름/뗌 · Backspace/Delete 마지막 영역 빼기 · Enter → 이름 (A-Z 0-9 _ - · 16 자 ·
  대문자로) → 같은 이름이 있으면 바꿀지 → **Appear** (고른 대로 다시 보이면) / **Change** (고른 모습에서 벗어나면) / Back · Esc.
  영역은 16 개까지.
- **파일** (머신 폴더 `MACRO/SCREEN/`): `NAME.INI` (사람이 읽는 `when` · `tolerance` · `frame` · `area` 줄) ·
  `NAME.REF` (엔진이 읽는 이진: 머리 `OSAMSCR1` · 그림 크기 · 영역 · 영역 픽셀) · `NAME.PNG` (전체 그림 — 사람용 · 다시 고르기용).
  ★엔진은 PNG 를 풀지 않는다 — lodepng 의 메모리 판이 하나뿐이라 (UI 스레드 것) 엔진 스레드는 REF 만 읽는다.
- **비교** = 게시된 게스트 프레임 (`guest_present_peek` · seq 를 앞뒤로 확인해 찢어진 판은 버림) · 게스트 해상도 좌표 ·
  크기가 다른 프레임이면 «안 맞음».  다른 픽셀 수 ≤ 영역 픽셀의 tolerance % 이면 **appears** 가 성립 · **changes** 는 그 반대.
  엔진은 게시 seq 가 바뀌었고 그것을 보는 트리거나 기다림이 있을 때만 본다 (§absent-dev — 없으면 비용 0).
- **Lua**: 트리거 `screen("NAME")` (성립하는 가장자리에서 한 번) · `wait_screen(name[, t])` → true / 시간이 다하면 false
  (수준으로 — 이미 성립이면 바로) · `screen_match(name)` · `screen_pixel(x, y)` → r, g, b.  조건은 처음 쓸 때 읽고 32 개까지 둔다.
  아직 없는 (또는 지워진) 조건을 트리거로 쓰는 규칙은 불러지되 Error 로 보이고 성립하지 않는다 — 편집기가 그 이름으로
  저장하면 오류가 걷히고 그대로 동작한다.  `wait_screen` · `screen_match` 에 없는 이름은 그 규칙의 오류.
- **Setup 행**: 규칙 아래 «Screen Conditions» — New Screen Condition... · 조건마다 한 행 (Appears · Appears ~N% · Changes ·
  Changes >N%) · 팝업 = 정확히 · 2 % · 10 % · 아무 픽셀 · 10 % 넘게 · Pick Areas Again... · Delete... (확인).
  저장 · 바꿈 · 지움은 엔진이 바로 다시 읽는다 (`macro_screen_changed`).
- **알려진 한계**: 텍스트 모드의 깜빡이는 커서가 영역에 들면 그 영역은 깜빡임마다 바뀐다 (커서 칸을 빼고 고를 것) ·
  게스트 GPU 가 직접 내보내는 그림 (virgl · 외부 scanout) 은 CPU 게시 프레임에 없을 수 있다 · 편집기가 보이는 것은 게스트
  그림이지 그 위의 우리 UI 가 아니다 · 320×200 같은 작은 그림엔 확대경이 없고 상태 줄이 짧다 ·
  위치가 움직이는 대상 (`found`) 은 4 단계.
- 확인 (FreeDOS · prun · JIT): 핫키와 Setup 두 길로 만들기 · 키보드와 마우스로 영역 고르기 · 이름 · Appear/Change ·
  INI/REF/PNG · 다시 고르기 · 오차 바꾸기 · 지우기 (확인 · 규칙 Error) · 다시 만들기 (Error 걷힘) · `screen` 트리거 ·
  `wait_screen` (성립 · 시간 초과) · `screen_match` · `screen_pixel`.

### 9.3 3 단계 구현 — 이름 붙은 이벤트 지점 (2026-12-28 · `src/tools/evpoint.h/.c`)

- **지점 = 이름 + 필드** (`evpoint.c` 의 표 · 이름엔 점이 있다 — 스크립트의 `emit` 이름엔 없다, 그래서 둘이 안 섞인다):

  | 지점 | 필드 | 원천 |
  |---|---|---|
  | `video.mode` | width, height | 게시되는 게스트 그림의 크기가 바뀜 (`render_ctx.c` 게시) — 텍스트/그래픽 여부는 `screen_size()` (그래픽이면 nil) |
  | `disk.read` · `disk.write` | drive, lba, count | 게스트 디스크 섹터 (`disk.c` — 비동기 작업자 · 직접 읽기/쓰기 · read_past_writes).  drive = 우리 슬롯의 BIOS 번호 (0x00 A: · 0x80 첫 하드 디스크 슬롯) — ★게스트의 드라이브 글자와 다를 수 있다 (부팅 순서가 0x81 을 C: 로 세우면) |
  | `com.line` | port, text | 게스트가 COM 포트로 내보낸 한 줄 (`com.c` · 루프백 제외 · CR 버림 · LF 또는 120 자에서 끊음 · 장치가 안 꽂혀도 남) |
  | `speaker.on` | hz | PC 스피커가 일정한 음을 시작 (`pcspk.c` — 두 스피커 비트 + 사각파 카운트가 갖춰진 순간 · 순서 무관 · 음이 바뀌면 다시) |

- **비용**: 지점마다 `g_evp_on[p]` 한 바이트 — 켜진 규칙의 트리거이거나 액션이 기다리거나 모으는 동안만 엔진이 올린다.
  그 밖엔 원천이 로드 하나 · 안 탄 분기 하나로 지나간다 (`video.mode` 만 크기 둘을 늘 비교한다).  켜진 동안 `evp_fire` 는
  엔진 큐 (256) 에 넣기만 하고 깨우지 않는다 (엔진이 몇 ms 마다 본다) · 가득 차면 버리고 센다 (`[macro] N VMM events dropped`).
- **Lua**: 트리거 `event("disk.write")` (ev.drive · ev.lba · ev.count · ev[1]… · ev.time = 게스트 초) ·
  `wait_event("disk.write"[, t])` → true, drive, lba, count / 시간이 다하면 nil · `events()` → 지점 목록 (한 줄씩 · 필드 · 설명) ·
  ★`watch_event("disk.write", …)` — 이 액션이 그 순간부터 그 사건을 모은다.  다음 `wait_event` 는 모은 것 (가장 오래된 것) 부터
  바로 돌려준다.  까닭: 사건은 «상태» 가 아니라 «순간» 이라, `type_text("copy …\n")` 뒤의 `wait_event` 는 이미 지나간 쓰기를
  못 본다 (실측: 놓침).  화면 조건 · 텍스트는 수준이라 이 문제가 없다.  모으기는 액션이 끝나면 끝 (16 개 · 넘치면 오래된 것부터).
  openQA `wait_serial` 의 «지난번 읽은 데부터» 와 같은 생각.
- **이름 검사**: 점이 있는데 없는 지점이면 (`event("disk.reed")`) 그 파일의 오류로 목록과 함께 · `emit` 으로 지점 이름을 낼 수 없다.
- 예 — 디스크가 2 초 조용해질 때까지: `while wait_event("disk.write", 2) do end`.
- **아직 없는 것**: `cd.changed` (넣기 · 꺼내기 길이 UI · 게스트 · virtio-scsi 로 흩어져 있다) · `snapshot.saved` · 리셋 · 전원 끔
  (VMM 이 다시 뜨거나 끝나므로 그 뒤 액션이 돌 데가 없다 — 웜 리셋 뒤엔 `machine("start")` 가 다시 난다) · 로그를
  지점의 구독자로 바꾸는 일 (§5.3 «점차») · `pause_on_fire` (§7).
- 확인 (FreeDOS · prun · JIT): `events()` · 이름 오타 오류 · 부팅 중 `video.mode` 720×400 · `disk.write` (watch 없이 놓침 → watch 로 받음 ·
  조용해짐 기다리기) · `com.line` (`echo … > COM1`) · `speaker.on` (Ctrl+G 삑 900 Hz).  실행 중 모드 전환은 이 FreeDOS 에
  도구가 없어 못 함.

### 9.4 4 단계 구현 (2026-12-28)

**입력 녹화 → 스크립트 (§mac-rec · `src/tools/macro_rec.c`)**

- 시작/멈춤: ~~Setup 의 «Record Input» / «Stop Recording» 행 · 핫키 `macro_record` · `MACRO/RECn.LUA`~~ — ★§11.14 에서 바뀜:
  편집기의 Insert ▶ Record Input 이 녹화 모드를 열고 메뉴 핫키가 끝내며, 줄은 Insert Code 상자로 캐럿 자리에 들어간다.
- 적는 것 = **게스트가 받은 것만**: 키는 `kbd_dev_key_down/up` 이 게스트 sink 로 보낼 때 (호스트 UI 가 받는 키 · 매크로의
  `kbd_dev_inject` 는 아님), 마우스는 `mouse_dev_report` 가 게스트 것일 때 (매크로 엔진 스레드의 보고는 뺌 —
  `g_macro_rec_self`).  시각은 게스트 시간.  꺼져 있으면 원천은 바이트 하나 보고 지나간다.
- 적은 것은 이런 줄이 된다 (처음엔 `MACRO/RECn.LUA` 의 트리거 없는 규칙이었다 — §11.14 부터 편집기 캐럿 자리):

  | 적힌 것 | 쓰는 것 |
  |---|---|
  | Ctrl/Alt/Win 없이 친 글자 | `type_text("…")` (0.6 s 넘게 쉬면 나눔) |
  | 수식키와 함께 · 홀로 친 키 | `press("ctrl+c")` · `press("f3")` · 0.25 s 넘게 누른 키는 `press("left", 0.60)` |
  | 다른 입력 동안 누르고 있던 키 | `key_down("…")` … `key_up("…")` |
  | 마우스 | `mouse_path{ dx, dy, ms, … }` (10 ms 묶음 — 게스트 마우스가 그보다 잘게 못 읽는다) · `mouse_button(b, down)` · `mouse_wheel(n)` |
  | 사이 시간 | `sleep(s)` (20 ms 미만은 버림 · 첫 입력 앞 대기는 없음) |

- 녹화를 시작·멈춘 화음은 뺀다 (앞: 누른 적 없는 키의 뗌 · 뒤: 떼지 않은 키의 누름).  키 반복 (누르고 있을 때 호스트가
  다시 보내는 make) 은 뺀다 — 재생은 키를 누르고 있을 뿐이다.
- 새 Lua: `mouse_path{…}` · `mouse_wheel(n)` (둘 다 키와 같은 시간 큐 · 끝날 때까지 기다림).

**found — 위치가 움직이는 대상 (§mac-found · `macro_screen.c` `mscr_find`)** — ★§5.1 정정 뒤엔 `search` 인자 (찾기 코드는 그대로)

- 화면 조건의 세 번째 종류: 편집기의 Appear / Change / **Find** (Esc = 그림으로 돌아가기) · Setup 팝업 «Found - anywhere,
  exactly» · «Found - 2% may differ» · INI `when = found` + `search = x,y,w,h` (기본 = 그림 전체 · 사람이 좁힐 수 있다 ·
  다시 골라도 유지).
- 고른 영역들을 한 그림으로 보고 (경계 상자 기준 상대 위치), 찾는 범위 안 어디서든 그렇게 보이면 성립.  고른 자리부터
  본다 — 안 움직였으면 한 번 비교.  못 찾으면 범위 전체를 훑는다 (오차 0 이면 위치마다 대개 픽셀 하나에서 끝남).
- Lua: `screen_find(name)` → x, y (경계 상자 왼쪽 위) / nil — 어느 종류의 조건에나 · `screen("NAME")` 트리거의 ev.x · ev.y ·
  `wait_screen` → true, x, y.  트리거는 «어딘가에 나타남» 의 가장자리 (움직이기만 하면 다시 나지 않는다).
- 확인: «C:\>» 프롬프트를 Find 로 → cls 전 (0, 387) · 뒤 (0, 3).

**메모리 (§mac-mem) — 표본 방식**

- `mem_read(addr, n)` (문자열) · `mem_byte/word/dword(addr)` · 트리거 `mem(addr, n)` (바뀔 때마다 · ev.addr · ev.bytes ·
  ev.old · ev.value = 앞 4 바이트 LE) · `wait_mem(addr, n[, t])` → true, 새 바이트 / nil.  주소 = 게스트 **물리** 주소
  숫자 또는 `"SSSS:OOOO"` (실모드 seg*16+off).  RAM 과 그 위 매핑된 범위 (ROM · LFB) 만 — 장치 레지스터 읽기 금지 ·
  A0000–BFFFF (VGA 창) 은 카드 메모리라 거절 (`screen_text` · `screen_pixel` 로).
- ★감시는 **표본** 이다: 엔진이 한 바퀴 (게스트 시간 몇 ms) 마다 비교한다.  그 사이 바뀌었다 돌아온 값은 못 본다.
  설계 (§5.4) 는 «중단점 인프라 재사용» 이었으나 (내 결정) 매크로에는 표본이 맞다 — 두 엔진 (HV · JIT) 에서 같고 게스트를
  늦추지 않는다.  쓰기 순간을 잡는 트랩은 디버깅용 `pause_on_fire` 와 함께 나중.
- 확인: BIOS 틱 (0040:006C) 증가를 `wait_mem` 이 받음 · 키보드 상태 바이트 (0040:0017) 의 Ctrl+Alt · Shift 변화가 `mem` 트리거로.

**포트 (§mac-io) — 이벤트 지점 `io.out` · `io.in` {port, value, size}**

- 원천 = `ioport_dispatch` (JIT · VM · 문자열 원소 모두의 한 입구) — 디스패치 뒤라 `in` 은 게스트가 받은 값.  지켜보는 포트만
  (`g_evp_io_port` 비트맵 · 엔진이 세움) · 아무도 안 보면 바이트 둘 읽고 지나간다.
- Lua: 트리거 `io(port[, "in"])` (기본 "out") · `wait_io(port[, "in"|"out"][, t])` → true, value, size / nil.
  `event("io.out")` 처럼 포트 없는 이름은 오류 (모든 포트는 홍수).
- ★커널이 처리하는 포트는 안 보인다 — HV 엔진에서 커널 irqchip 이 맡은 PIC · PIT (CLAUDE.md §irqchip) 등.
- 확인: `echo hi>COM1` 의 0x3F8 쓰기 (h · i · CR · LF) · 0x60 키보드 읽기 · `wait_io(0x60, "in")` 이 키 하나를 받음.
- **guest_port (§5.4 선택) 는 만들지 않았다** — 게스트가 아무 빈 포트에 한 바이트 쓰는 것을 `io(port)` 가 이미 받는다.
  문자열을 내는 백도어가 필요해지면 그때.

## 10. 열린 질문 (사용자 결정)

- 공용 매크로 라이브러리 위치 (§7).
- 앱 바로 열기 핫키 `macro_app` 의 기본 바인딩 (§11.1 — 안: 다른 매크로 핫키처럼 없음).
- ~~Manager 에서의 편집~~ — 보류 (2026-12-28 사용자): 지금은 **매크로는 머신마다** (머신 폴더 `MACRO/`) · Manager 편집은 크로스-머신 매크로를 전제하는 일이라 그때 함께.
- ~~Setup 의 자리~~ — 정함 (2026-12-28 사용자 «Tools 탭에 하위 페이지 하나»): §9.1.
- ~~킬 스위치의 기본 바인딩~~ — 정함 (2026-12-28 사용자): 기본 키 없음.
- ~~New Screen Condition · Record Input 의 기본 바인딩~~ — 정함 (2026-12-28 사용자): 둘 다 기본 키 없음.

## 11. 매크로 앱 — Layer 3 «Input & Output Macro» (§mac-app · 2026-12-28 사용자 · 설계)

**왜 (사용자 지적 2026-12-28)**: 화면을 보고 갈라지는 매크로는 결국 스크립트를 짜야 한다 — 녹화는 시간대로 되풀이하는
일까지만 된다.  그런데 1~4 단계는 스크립트를 앱 안에서 **읽을 수도 고칠 수도 없었다** (바깥 편집기 → Reload ·
베어메탈에는 바깥 편집기가 없다).  또 규칙 · 화면 조건처럼 끝없이 늘어나는 목록을 Setup 폼 줄로 늘어놓았다.
DESIGN-HYPERVISOR-UI 의 분리 규칙 («내용을 본다 · 다룬다 → Layer 3 앱 · 값을 설정한다 → 폼») 대로 앱으로 옮긴다 —
Host Log · Execution State · Screenshot Gallery 와 같은 꼴이다.

### 11.1 들어가는 길 · Setup 에 남는 것

- Setup ▶ Tools ▶ Input & Output Macro 페이지 = **설정과 입구만**:

  | 행 | 종류 | |
  |---|---|---|
  | Run Macros | Setting (라이브) | 켬/끔 (SETUP.INI `[macro] enabled`) — 그대로 |
  | **Open Macro Editor** | **App** | 이 앱 |
  | Stop Running Actions | 동작 | 그대로 (킬 스위치와 같은 일) |
  | Folder | 표시 | `MACRO/` |

  ★③ 에서 Reload 행을 뺌 (§11.12 — 앱의 F5 · 저장이 다시 읽음) · §11.14 에서 Status · Record Input 행을 뺌 (설정과 진입점만 — 사용자).
  Rules 목록 · Screen Conditions 목록 · Record Input · New Screen Condition 행은 **Setup 에서 뺀다** (규칙 → Rules 보기 · 나머지 → 편집기의 생성 헬퍼 §11.4).
- 핫키 `macro_app` «Open Macro Editor» — 게스트에서 바로 앱으로 (갤러리의 `open_gallery` 와 같은 꼴 · 기본 바인딩은 §10).
  `macro_stop` 은 그대로 (게스트에서 바로 하는 일이라).  ★`macro_screen` (§11.10) · `macro_record` (§11.14) 는 없앴다 — 헬퍼는 편집기 안에서만.
- 앱이 열린 동안 게스트는 멈춘다 (Setup 과 같음).  **F9 = 저장하고 게스트로** — 앱과 Setup 을 함께 닫고 게스트를 잇는다.
  고치기 → F9 → 지켜보기 → 핫키로 다시 앱, 이 고리가 스크립트 작업의 기본 흐름이다.

### 11.2 앱의 꼴 — 보기 셋

Layer 3 공통 쉘 (메뉴바 · 상태줄 · Esc / Alt-X).  위쪽 보더 왼쪽 `═<보기>═` 가 지금 보기이고 **F2 · Ctrl+Tab** (★F2 = Insert 가 되어 **F6** · §11.12) 으로
돌린다 (View 메뉴에서도):

| 보기 | 내용 |
|---|---|
| **Scripts** (첫 화면) | 왼쪽 = `MACRO/*.LUA` 목록 (파일마다 규칙 수 · 오류 표시) · 오른쪽 = 편집기 (§11.3) |
| **Rules** | 읽힌 규칙 표 — 이름 · 파일:줄 · 트리거 요약 · 상태 (On / Off / Running / Error) · 발동 수 · 마지막 게스트 시각 |
| **Log** | 매크로 로그 — `log`/`print` · 발동 · 오류 · 녹화 시작/끝 (머신이 돌기 시작한 뒤 · 게스트 시각과 함께) |

화면 조건의 갤러리는 따로 없다 — 조건은 스크립트 안의 코드이고, 픽셀 파일은 생성 헬퍼 (§11.4) 가 만든다.
파일 정리 (안 쓰이는 `.REF` 찾기 · 지우기) 는 File ▶ Images… 대화상자 하나 (§11.6).

```
 F_ile  E_dit  S_earch  R_un  I_nsert  V_iew              Input & Output Macro
╔═Scripts═══════════╤══INSTALL.LUA ═ modified ═════════════════════ 12:5 ═╗
║▶INSTALL.LUA    3  │  7  local NEXT = image("WIZ_NEXT")                  ▲
║ GAMES.LUA      2  │  8                                                  ▒
║ REC1.LUA       1  │  9  rule{ name = "next", on = appears(NEXT),        ▓
║ BROKEN.LUA   err  │ 10    run = function(ev)                            ▒
║                   │ 11      press("enter")                              ▒
║                   │ 12      if wait_appears(image("COPYING"), 600) then ▒
║                   │ 13        vars.phase = 3                            ▒
║                   │ 14      else toast("copy did not start") end        ▒
║                   │ 15    end }                                         ▼
╚═══════════════════╧═══════════════════════════════════════════════════════╝
 F1 Help  F2 View  Ctrl+S Save  Ctrl+P Pick  Ctrl+Space Insert  F9 Save & Run  Esc Exit
```

(★처음 그림이다 — 실제 꼴은 §11.8 · §11.10: 목록이 첫 화면 · 헬퍼는 F2 Insert 메뉴 하나로.)

### 11.3 Scripts — 편집기

- 여러 줄 텍스트 편집 (EDIT · Turbo Pascal IDE 꼴): 줄 번호 · 가로 스크롤 · 선택 (Shift+화살표 · 마우스) · 잘라내기/복사/
  붙여넣기 (앱 안 클립보드) · 되돌리기 (Ctrl+Z / Ctrl+Y) · 찾기 · 바꾸기 (F3 · Ctrl+H) · 줄로 가기 (Ctrl+G).
- Lua 색 — 키워드 · 문자열 · 주석 · 숫자, 그리고 **우리 API 이름** (`wait_appears` · `press` …) 과 `image("…")` 의 이름
  (파일이 없으면 빨강 — 규칙이 Error 가 될 그 경우를 쓰는 자리에서 보인다).
- **저장 (Ctrl+S) = 그 파일을 다시 읽음.**  문법 오류 · 규칙 오류는 그 줄을 빨간 바탕으로, 문구는 상태줄에 · 파일 목록에 `err`.
  저장하지 않고 나가면 묻는다 (Save · Discard · Cancel).
- 새 파일 (File ▶ New · 이름 묻기 · 빈 `rule{}` 틀로 시작) · 이름 바꾸기 · 지우기 (확인).  파일 이름은 8.3 대문자
  (머신 폴더 관례 · 게스트가 같은 폴더를 볼 수도 있다).
- 글자 = UTF-8 (Lua 문자열 그대로 · 화면 글꼴이 못 그리는 글자는 `?`).  바깥에서 고친 파일은 F5 로 다시 읽는다.
- **Insert (F2 — §11.10 · ★§11.11 의 Insert 창 · 네 분류 · 빈칸으로 넓힘)** — 화면에서 떠 오는 헬퍼 (§11.4) 와 같은 자리에, 커서 자리에 끼워 넣는 목록:
  - API — 함수 이름 + 인자 자리 (`wait_appears(img, 10)`) · 고르는 동안 오른쪽에 한 줄 설명 (F1 = 그 함수 도움말).
  - 이미 있는 픽셀 파일 — `image("…")`.
  - 이벤트 지점 — `event("disk.write")` + 필드 이름 (`ev.lba`).
  - 키 이름 — `press("…")` 에 쓰는 이름 (`ctrl+alt+del` · `f3` · 한/영 `hangul` · 한자 `hanja` …).
  - 새 규칙 틀 — 트리거 종류를 고르면 `rule{ name=, on=…, run=function(ev) end }`.

### 11.4 생성 헬퍼 — 화면에서 집어 와서 코드로 (§mac-pick)

편집기 안에서 **F2 Insert 메뉴** 로 부르고 (헬퍼마다 단축키를 두지 않는다 — §11.10), 결과는 늘 **커서 자리에 들어가는 코드**
(+ 필요하면 보조 파일) 다 — 넣기 전에 **Insert Code 상자** 가 그 코드를 보여 주고 한 번 더 Enter 로 넣는다.  고르는 그림 =
앱을 열 때 멈춰 둔 게스트 그림 (게스트 해상도 · 1~4 단계의 고르기 화면 — 어둡게 깔기 · 확대경 · 영역 틀 — 그대로).

| 헬퍼 | 부르기 | 고르는 것 | 들어가는 것 |
|---|---|---|---|
| **Image from Screen** | Insert ▶ Image from Screen... | 영역 여럿 (끌기 · 클릭 · 빼기) → 이름 | `image("NAME")` + `MACRO/SCREEN/NAME.REF` · `.PNG` — 픽셀이 적으면 (기본 64 개 이하) 마지막에 «Inline» 을 고를 수 있다 → `image{ x=…, y=…, w=…, h=…, "…" }` (파일 없음) |
| 다시 뜨기 | 커서가 `image("NAME")` 위 (또는 `image{…}` 안) 에서 같은 항목 — «(edit this one)» 으로 보인다 | 그 PNG 와 영역이 다시 열림 | 같은 `.REF` 를 덮어씀 · 코드는 그대로 (인라인 위면 그 표를 새로 씀) |
| **Pick Point** | Insert ▶ Point | 점 하나 | `312, 200` (좌표) — `mouse_move(…)` · `at = {…}` 에 쓰는 것 |
| **Pick Color** | Insert ▶ Color | 점 하나 | `image{ x=312, y=200, w=1, h=1, "ffffff" }` |
| **Pick Text** (텍스트 모드) | Insert ▶ Text | 글자 칸 끌기 | `wait_text("C:\\>", { row = 24, col = 0 })` |
| **Record Input** | Insert ▶ Record Input (§11.14) | 녹화 모드 — 게스트가 돌고 메뉴 핫키로 끝 (§9.4) | 캐럿 자리에 녹화한 줄들 |

- ~~게스트에서 바로 (`macro_screen` 핫키)~~ — ★없앴다 (2026-12-28 사용자 · §11.10): 매크로를 «만들» 때만 쓰는 고급자 기능이라
  게스트를 돌리는 중에 부를 필요가 없다.  잠깐 지나가는 화면은 `macro_app` 핫키로 앱을 열면 그 순간 그림이 멈춰 있다.
- 녹화는 §11.14 의 녹화 모드 — 끝나면 저절로 편집기의 Insert Code 상자로 돌아온다.
- 헬퍼는 **뜻을 고르지 않는다** (보이면 / 바뀌면 / 찾기 · 오차) — 그것은 넣은 코드를 쓰는 함수와 인자다 (§5.1).

### 11.5 Rules · Log

- **Rules**: Enter = 그 규칙의 줄로 Scripts 편집기 · ~~Space = 켬/끔~~ (★§11.13 — 스크립트의 `off = true`) · R = Run Now (앱을 닫으면 돈다) ·
  오류 행은 아래 칸에 오류 전문.  트리거 없는 규칙 (녹화 · `invoke` 전용) 은 «Run Now only».
- **Log**: Host Log 뷰어와 같은 스크롤 · 찾기.  줄 = 게스트 시각 · 규칙 · 글.  오류 줄에서 Enter = 그 파일 · 줄로.
  버퍼는 머신이 도는 동안 (Host Log 와 같은 수명) · 내보내기 X.

### 11.6 범위 밖 · 나중

- File ▶ Images… — 픽셀 파일 목록 · 썸네일 · 어느 스크립트가 쓰나 · 안 쓰이는 것 지우기.  필수가 아니라 마지막.
- 머신이 돌지 않을 때 (Manager) 의 편집 · 크로스-머신 매크로 — 보류 (§10).  매크로는 머신마다.
- 폼으로 만드는 단순 규칙 (§2 «UI 폼») — ★§11.11 의 Insert (분류 · 빈칸) 가 그 자리를 맡는다.
- 디버거 같은 한 줄씩 실행 · 중단점 — 없음 (Log 와 오류 줄로).

### 11.7 순서 (5 단계)

1. **앱 쉘 + Scripts 편집기** — 목록 · 편집 · 저장 = 다시 읽기 · 오류 줄 · F9 · Setup 페이지를 §11.1 꼴로 (여러 줄 편집 위젯은
   지금 UI 에 없다 — 새로 만든다).  ✅ §11.8 (Setup 의 옛 행들은 대신할 것이 들어설 때 뺀다).
2. **§5.1 꼴로 화면 API 바꾸기 + Pick Image** — `image` 값 (파일 · 인라인) · `appears` / `changes` / `wait_*` / `matches` / `find` ·
   INI 와 `screen()` 류 제거 · 고르기 화면을 헬퍼로 (뜻 고르는 모달 빼기 · 끝나면 커서에) · `macro_screen` 핫키를 앱 경유로.
   ✅ §11.9 · 부르는 꼴은 §11.10 으로 고침.
3. **Rules · Log** — Setup 의 규칙 목록을 옮김 · 매크로 로그 버퍼.  ✅ §11.12.
4. **Insert 창 + 네 분류 + 빈칸 (§11.11)** — 규칙 · 조건 · 작업 (루프 · 조건절 포함) · 데이터 · 빈칸 색칠과 «빈칸 위 F2» ·
   데이터 분류의 Point · Color · Text from Screen · 작업 분류의 녹화한 입력 · 이름 색칠.  ✅ §11.15 — ★남음: Point · Color · Text
   from Screen 헬퍼 (Point 는 받을 API 가 아직 없다 — mouse_move 는 상대 이동 · Color 는 1 픽셀 Image 로 된다) · 이름 색칠.
5. (마지막) File ▶ Images….  ✅ §11.16.

### 11.8 5 단계 ① 구현 — 앱 쉘 + Scripts 편집기 (2026-12-28 · `src/ui/ui_macroapp.c`)

- **들어가는 길**: Setup ▶ Tools ▶ Input & Output Macro ▶ «Open Macro Editor...» (머신이 돌 때) · 핫키 `macro_app`
  «Open Macro Editor» (기본 바인딩 없음 · 게스트에서 바로 · Esc 는 게스트로).  `UI_MODE_MACROAPP` — 다른 Layer 3 앱과 같은 꼴.
- **화면**: 메뉴 File (New · Save · Rename · Delete · Read Folder Again · Exit) · Edit · Search · Run (Save & Return to Guest ·
  Stop Running Actions · Keys) — F10 · Alt+글자 · 마우스.  왼쪽 = `MACRO/*.LUA` (규칙 수 · 오류면 `err`) · 오른쪽 = 편집기 ·
  위 보더 = 파일 이름 · «modified» · 줄:칸 · 아래 보더 = 커서 줄의 오류 (없으면 첫 오류 · 줄 없는 오류).
- **편집기**: 줄 번호 · Lua 색 (키워드 · 문자열 · 주석 · 숫자 · 우리 API 이름 — `macro_api_name`) · 여러 줄 긴 주석/문자열 ·
  선택 (Shift · 마우스 끌기) · 앱 안 클립보드 · 되돌리기 2000 단계 (글자 치기는 한 단계로 묶음) · 찾기 (대소문자 무시 · 되감김) ·
  모두 바꾸기 (한 단계) · 줄로 가기 · Enter 는 들여쓰기 유지 · Tab = 2 칸 · 선택에 Tab / Shift+Tab = 들여/내어쓰기 · F6 = 목록 ↔ 글.
- **저장 (Ctrl+S) = 파일 쓰기 + `macro_reload`** (모든 스크립트를 다시 읽음 — 돌던 액션은 끝남).  오류 줄 = 엔진의 규칙 · 파일
  오류 문구에서 «NAME.LUA:줄:» 을 찾아 빨간 줄로.  CR LF 파일은 읽을 때 LF 로.  1 MB 까지 (엔진의 한도).
- **화면 배치 고침 (2026-12-28 사용자 · 직접 써 보고)**: 편집기가 화면 폭을 다 쓴다 (줄 번호 5 칸 + 글 73 칸).  파일 목록은
  늘 붙어 있지 않고 **F6 · File ▶ Open... 으로 여는 판** (글 위에 겹침 · Enter 로 열고 닫힘 · Esc · 바깥 클릭으로 닫힘).
  긴 줄은 **자동 줄 바꿈** (Host Log 처럼 · 공백 뒤에서 · 이어지는 행은 줄 번호 자리에 `·`) — 가로로 밀리는 일이 없어
  가로 스크롤바가 필요 없다.  위/아래 이동 · PgUp/PgDn · 스크롤바는 보이는 행 단위, Home/End 는 줄 단위.  줄 바꿈은 끄는
  선택지를 두지 않는다 (끄면 가로 스크롤 문제가 돌아온다).  §11.2 의 그림 (목록이 늘 왼쪽) 은 이것으로 바뀐다.
- **목록이 먼저 (2026-12-28 사용자)**: 첫 화면 = Scripts 목록 (이름 · 규칙 수 · 상태 = OK 또는 첫 오류) — 편집기가 맨 위 파일
  하나만 보여 주면 «그것 하나뿐» 으로 착각하기 쉽다.  Enter (또는 고른 줄을 다시 클릭) = 그 스크립트의 편집기 · 편집기의
  Esc = (바뀌었으면 묻고) 목록으로 · 목록의 Esc = 앱을 나감.  목록에서 Ins = 새로 · Del = 지움 · 다시 열면 커서가 있던 자리.
  위의 «F6 판» 은 이것으로 대신한다.  메뉴 핫키로 바뀐 채 나갔으면 다음에 그 편집기로 곧장 돌아온다.
- **파일별 On/Off (2026-12-28 사용자 · 특정 상황에서만 돌릴 매크로 묶음)**: 목록의 On/Off 열 · Space · 그 열 클릭 ·
  File ▶ On / Off.  꺼진 스크립트는 엔진이 **아예 읽지 않는다** (규칙 목록에도 없음 · 문법 검사도 안 함 · 편집은 됨).
  기록 = `MACRO/OFF.TXT` 의 `file NAME.LUA` 줄 (★§11.13 뒤엔 이 줄만 — 규칙 끄기는 스크립트의 `off = true`).  파일 이름은 안 바꾼다 (다른 OS 에서 꺼내도 그대로).
- 한 번에 한 파일.  바꾼 채 다른 파일 · 나가기 · 다시 읽기 → Save / Don't Save / Cancel.  나갔다 다시 들어오면 (바꾸지 않았으면)
  파일을 다시 읽는다 — 바깥에서 고친 것이 보인다.
- **F9** = 바꾼 것을 저장하고 게스트로 (Setup 도 닫음).
- 알려진 한계: 글자 입력은 US 배열 스캔코드 · Caps Lock 은 안 봄 (Host Log 의 찾기와 같음) · 한글 등은 보이기만 (입력 X).
- ★§11.1 과 다른 점 (이 단계만): Setup 페이지의 Rules 목록 · Screen Conditions (→ ② 에서 뺌) · Record Input · Reload 는 **아직 남겨 둔다** —
  그것을 대신할 앱 쪽 (Rules 보기 ③ · 헬퍼 ② ④) 이 들어설 때 하나씩 뺀다.  Status 줄도 그때.
- 확인 (FreeDOS · prun · JIT): 핫키 진입 · 오류 줄 (EVT.LUA 30) → 찾아 고쳐 저장 → 빨강이 풀리고 규칙 5 → 6 · 되돌리기 ·
  바꾼 채 Esc → 묻기 → Don't Save → 다시 열면 디스크 내용 · File ▶ New «demo» → DEMO.LUA · Setup 진입 · F9 → 저장되고
  게스트로 · 목록 · 본문 클릭.  윈도우 교차 컴파일.

### 11.9 5 단계 ② 구현 — 화면 API §5.1 꼴 + Pick Image (2026-12-28 · `macro.c` · `macro_screen.c` · `ui_mscreen.c`)

- **엔진**: `image` 값 = Lua full userdata (`osa.image`).  `image("NAME")` = `MACRO/SCREEN/NAME.REF` — 이름마다 값 하나
  (레지스트리 `_IMAGES`) · 파일이 없으면 값은 생기되 맞지 않고, 그것을 보는 트리거 규칙은 «image NAME: no image …» 오류로
  불러진다 → Pick Image 가 그 이름으로 저장하면 (`macro_screen_changed`) 제자리에서 다시 읽고 오류가 걷힌다.
  `image{ x, y, w, h, "rrggbb …" }` · `image{ frame = {w, h}, {…}, {…} }` = 픽셀 수가 맞지 않거나 hex 가 아니면 그 파일의 오류.
  인라인은 frame 을 주지 않으면 크기 무관 · REF 는 늘 그 그림 크기에서만.
- **함수** (§5.1 표 그대로): 트리거 `appears(img[, opts])` (그렇게 «되는» 순간 · 시작 때 이미 그러면 한 번) · `changes(img[, opts])`
  (★한 번 맞은 뒤 벗어나는 순간 — 처음부터 안 맞는 것은 «바뀜» 이 아니다) · ev = { kind, name, x, y } ·
  `wait_appears(img[, t][, opts])` → true, dx, dy / false · `wait_changes(img[, t][, opts])` → true / false · `matches(img[, opts])` →
  true, dx, dy / false · `find(img[, opts])` → dx, dy / nil (search 를 주지 않으면 그림 전체).  (§11.20: x, y → dx, dy)  opts = `tolerance` (%) · `at = {dx, dy}`
  (묶음 왼쪽 위를 거기로) · `search = {x, y, w, h}` · `"all"` · `{}` (at 또는 떠 온 자리부터).  `screen_pixel` · `screen_text` ·
  `screen_size` 는 그대로.  **빠진 것**: `screen()` 트리거 · `wait_screen` · `screen_match` · `screen_find` · INI (when · tolerance
  · search) · `found` 종류 · Setup 의 Screen Conditions 행 · 팝업 · New Screen Condition 행.
- **Pick Image** (편집기 Ctrl+P · Edit ▶ Pick Image... — ★§11.10 에서 F2 Insert ▶ Image from Screen 으로): 커서가 `image("NAME")` 위 = 그 PNG 와 영역을 다시 열고 Enter 면 같은 이름에
  덮어씀 (코드는 그대로) · `image{…}` 안 (또는 바로 뒤) = 지금 게스트 그림 위에 그 표의 x/y/w/h 영역을 미리 골라 두고, 끝나면
  그 표를 새로 씀 · 그 밖 = 새로 고르기 → 커서 자리에 넣음.  Enter: 64 픽셀 이하면 **File / Inline / Back** (기본 Inline) · 넘으면
  이름 (`IMAGEn` 제안 · 있으면 바꿀지) → `image("NAME")` + REF · PNG.  뜻은 고르지 않는다.
- ★(§11.10 에서 없앰) **핫키 `macro_screen`** «Pick Image» (기본 없음): 앱을 열고 곧바로 Pick Image → 바뀐 채 열려 있던 스크립트 · 아니면 마지막에
  편집하던 스크립트 (커서가 있던 자리) · 그것도 없으면 새 `PICKn.LUA` (틀 규칙의 `on = appears(…)` 자리에).  넣은 것은 저장 전
  (편집기에 «modified»).  메뉴 핫키는 Pick Image 를 버리고 편집기의 메뉴 핫키처럼.
- 고르기 화면 자체 (어둡게 깔기 · 확대경 · 끌기 · 클릭 · 영역 빼기 · Space · 화살표) 는 §9.2 그대로.
- 알려진 한계: 인라인 다시 고르기의 영역 읽기는 `x = 숫자` 꼴만 (변수 · 식은 못 읽음 → 새로 고르기와 같음) · 인라인을 다시 고를 때
  그림은 «지금» 게스트 그림 (인라인엔 PNG 가 없다).
- 확인 (FreeDOS · prun · JIT): 파일 이미지 appears (ev.x/y) · changes (cls 뒤) · 없는 이미지 = 규칙 오류 · wait_appears 에서 오류 ·
  matches · find (전체 · 범위 밖 nil) · at · wait_changes · wait_appears 시간 초과 · 인라인 matches · 인라인 픽셀 수 오류 문구 ·
  Ctrl+P 새로 → Inline 커서 자리 · 인라인 위 Ctrl+P → 영역 미리 · File → `image("IMAGE1")` 로 바뀜 · `image("IMAGE1")` 위 Ctrl+P →
  PNG 위 다시 · 같은 이름 덮어씀 · 핫키 → 마지막 스크립트 · 새로 켠 판의 핫키 → PICK1.LUA.  ★같이 고침: 엔진의 Lua 오류 문구
  넷이 `%x` (Lua 의 lua_pushfstring 은 모름) — 4 단계 mem 오류가 깨져 보였다 → snprintf 로.

### 11.10 헬퍼 부르는 꼴 — F2 Insert 메뉴 · Insert Code 상자 (2026-12-28 사용자 · 직접 써 보고)

- **까닭**: Ctrl+P 는 어디에도 안내가 없어 눌러 보기 전엔 알 수 없고, 눌러도 설명 없이 고르기 화면이 나와 헷갈린다.  헬퍼는
  Point · Color · Text 로 늘어날 텐데 하나하나 단축키를 두면 복잡하다.
- **Insert 메뉴** (메뉴 막대 File · Edit · Search · Run · **Insert** · Alt+I): 헬퍼는 모두 여기.  편집기의 단축키는
  **F2 = 이 메뉴를 펼침** 하나 — 하단 바에 `F2 Insert` 로 안내 · F1 키 목록에도.  지금 항목 = **Image from Screen...** (옛 Pick Image ·
  화면 일부를 떠서 `image(...)` 를 만든다는 뜻의 이름).  커서가 `image("NAME")` 위 (그 파일이 있을 때) 나 `image{…}` 안이면 항목이
  **Image from Screen (edit this one)...** 으로 보인다 — 무엇이 일어날지 고르기 전에 안다.  ④ 의 Point · Color · Text · 끼워 넣기
  목록도 이 메뉴에 붙는다.  Ctrl+P · Edit ▶ Pick Image 는 없앴다.  목록 화면에서 F2 · 항목 = «Open a script first» 토스트.
- **Insert Code 상자**: 헬퍼에서 Enter 로 나오면 곧바로 넣지 않고 편집기 위에 상자가 뜬다 — 넣을 코드 그대로 (상자 폭에서 공백
  뒤로 줄 바꿈 · 넘치면 `...` 로 자름) · 첫 줄은 «This goes in at the caret:» 또는 «This replaces the image{...} at the caret:» ·
  쓸 파일이 있으면 `Writes: MACRO/SCREEN/NAME.REF + .PNG (new | replaces it)`.  버튼 = **Insert** (Enter · 넣음) · **Back** (Esc ·
  고르던 화면으로 — 고른 영역 · 그림이 그대로) · **Cancel** (아무것도 안 남김).  `image("NAME")` 을 다시 고른 경우는 «Code
  unchanged» + 덮어쓸 파일 · 버튼 Save.  ★**파일은 이 상자의 Insert / Save 에서야 쓴다** (전엔 고르는 화면의 Enter 에서) —
  Back · Cancel 이면 디스크에 남는 것이 없다.  이름 묻기 · «있으면 바꿀까» 는 고르는 화면 쪽에 그대로.  ④ 의 헬퍼도 같은 상자를 거친다.
- **핫키 `macro_screen` 없앰**: 매크로 생성 전용 · 고급자 기능이라 게스트 실행 중에 누를 필요가 없다 (사용자).  그에 딸린 길
  (앱을 열자마자 고르기 · 마지막 스크립트 · 새 `PICKn.LUA`) 도 함께 없앰.  SETUP.INI 에 남은 `macro_screen = …` 줄은 모르는 키로
  건너뛴다 (로그 한 줄).  `macro_record` 는 그대로 (게스트가 돌 때 받아 적는 기능이라 성격이 다르다).

### 11.11 Insert — 네 분류 · 빈칸으로 매크로 만들기 (§mac-ins · 2026-12-28 사용자 · 설계)

**목표**: Lua 도, 우리 매크로의 프리미티브 (트리거 11 종 · 함수 40 개 가까이) 도 다 알지 못하는 사람이 **Insert 만 되풀이해
매크로를 만든다**.  헬퍼 (§11.4 · §11.10) 가 «데이터» 를 만들듯, 조건 · 작업 · 규칙도 고르기만 하면 코드가 된다.

**분류 넷** (Insert 창의 왼쪽 · 항목은 실제 API 에 맞춘 조각):

| 분류 | 묶음 | 항목 (예) → 들어가는 코드 |
|---|---|---|
| **규칙** | | 새 규칙 `rule{ name = "…", on = <trigger>, run = function(ev) <action> end }` (이름은 상자에서 묻기) |
| **조건** | 시작 조건 (`on =` 자리 · 빈칸 `<trigger>`) | 핫키 `hotkey("ctrl+f5")` · 이미지가 보이면 `appears(<image>)` · 사라지면 `changes(<image>)` · 글자가 보이면 `text("…")` · 이벤트 `event("disk.write")` · 메모리 `mem(…)` · I/O 포트 `io(…)` · 몇 초마다 `every(…)` · 몇 초 뒤 `after(…)` · 머신이 켜질 때 `machine(…)` · 클릭 `click(…)` |
| | 검사 (`if` · 루프 자리 · 빈칸 `<condition>`) | 지금 보이나 `matches(<image>)` · 안 보이나 `not matches(<image>)` · 글자가 있나 · 변수 값 `vars.x == …` · 그리고 / 또는 `<condition> and <condition>` |
| **작업** | 동작 | 키 누르기 `press("enter")` · 글자 치기 `type_text("…")` · 마우스 이동 `mouse_move(<point>)` · 클릭 · 기다리기 (이미지 `wait_appears(<image>, 10)` · 글자 · 이벤트 · 시간 `sleep(1)`) · 알림 `toast("…")` · 로그 · 소리 · 스크린샷 · 다른 규칙 부르기 `invoke("…")` · 변수 저장 · 녹화한 입력 (§9.4) |
| | **조건절** (작업 틀) | `if <condition> then <action> end` · `if <condition> then <action> else <action> end` · `elseif` 를 더한 꼴 |
| | **루프** (작업 틀) | N 번 `for i = 1, N do <action> end` (N 은 상자에서) · 조건인 동안 `while <condition> do <action> end` · 될 때까지 `repeat <action> until <condition>` · 계속 (안에 `sleep` 을 함께 넣어 엔진을 잡지 않게) |
| **데이터** | | Image · Point · Color · Text from Screen (헬퍼) · 키 이름 · 이벤트 이름 · 이미 있는 이미지 파일 `image("…")` |

조건절 · 루프는 그 자체로 작업은 아니지만 **작업을 담는 틀** 이라 작업 분류에 둔다 — `<condition>` 과 `<action>` 만 빈칸으로
빠지면 모양은 단순하다.

**빈칸 — 의존하는 부분은 체인하지 않는다**
- 다른 분류가 필요한 자리는 **빈칸** 으로 남는다: `<trigger>` (시작 조건) · `<condition>` (검사) · `<action>` · `<image>` ·
  `<point>` · `<color>` · `<text>` …  바로 정할 수 있는 값 (기다릴 초 · 칠 글자 · 키 · 횟수 · 이름) 은 Insert Code 상자에서 묻는다.
- 빈칸은 일부러 **Lua 문법에 맞지 않는 꼴** — 빈칸이 남은 파일은 실행되지 않는다 (반쯤 만든 규칙이 돌지 않음).  편집기는 빈칸을
  따로 찾아 (문자열 · 주석 밖의 `<이름>`) 눈에 띄게 칠하고, 아래 보더에 «2 blanks left - F2 on one fills it».  그 파일의 Lua 오류
  문구 대신 이 안내가 앞선다.
- **빈칸 위에서 F2** = 그 빈칸에 맞는 분류 · 묶음에 놓인 채 Insert 창이 열리고, 고른 것은 빈칸 자리를 대신한다 (§11.10 의
  «edit this one» 과 같은 꼴).  고른 조각에 또 빈칸이 있으면 그대로 남는다 → 다시 F2.
- 흐름 예: F2 ▶ 규칙 ▶ 새 규칙 → `<trigger>` 에서 F2 ▶ 이미지가 보이면 → `<image>` 에서 F2 ▶ Image from Screen → `<action>` 에서
  F2 ▶ 조건절 → `<condition>` · `<action>` 을 차례로 …  Lua 문법은 몰라도 된다.

**Insert 창** (F2 · 메뉴 막대의 Insert 도 이것을 연다): 왼쪽 = 분류 넷 · 오른쪽 = 항목 (묶음 머리줄) · 아래 = 고른 항목의 한
줄 설명 + 들어갈 코드 미리보기.  화살표 · Enter · Esc · 마우스.  고른 뒤엔 Insert Code 상자 (§11.10 · 물을 값이 있으면 같은
상자에서) → 커서 자리 또는 빈칸 자리.  설명 주석 (`-- 이미지가 보이면`) 을 함께 넣을지는 창의 체크 하나 (기억함).

작업 빈칸을 채워도 다음 줄에 새 `<action>` 을 **남기지 않는다** (2026-12-28 사용자 · 그것이 마지막 작업일 수 있다 — 남기면
지우는 일이 생긴다).  작업을 더 잇고 싶으면 그 다음 줄에 커서를 두고 F2 ▶ 작업.
~~열린 것 (구현 때 정함): 검사 «그리고 / 또는» 의 꼴 · 항목 문구.~~ — 정함 (§11.15).

### 11.12 5 단계 ③ 구현 — Rules · Log 보기 (2026-12-28 · `ui_macroapp.c` · `macro.c`)

- **보기 셋**: Scripts (목록 → 편집기) · Rules · Log — **F6** (Shift+F6 = 거꾸로) · Ctrl+Tab · View 메뉴 (Alt+V).  위 보더 왼쪽 =
  보기 이름.  앱에 들어올 때는 늘 Scripts.  편집기에서 다른 보기로 가도 열린 파일은 그대로 (바뀐 것도) — 돌아오면 그 편집기.
  Rules · Log 의 Esc = 앱을 나감 (목록의 Esc 와 같음 · 바뀐 파일이 있으면 묻고).  Edit · Insert 메뉴와 Replace · Go to Line 은
  Scripts 에서만 (다른 보기에선 «F6 to the Scripts view» 토스트).
- **Rules**: 열 = Name · Script (`FILE.LUA:줄` — 엔진이 `rule{` 의 줄을 기억한다, `lua_getinfo`) · Starts on · State (On · Off ·
  Running · Error) · Started (`횟수x 마지막 게스트 초`).  읽히지 않은 파일은 «(the file)» 행.  아래 칸 = 고른 규칙의 한 줄 요약 +
  오류 전문 (두 줄).  **Enter** = 그 스크립트의 그 줄로 편집기 (다른 파일이 바뀐 채면 Save / Don't Save / Cancel) · ~~Space = 켬/끔~~
  (§11.13 에서 뺌) · **R** = Run Now (게스트가 다시 돌 때) · 클릭 = 고름 · 고른 것을 다시 클릭 = Enter.
- **Log**: 엔진의 링 버퍼 (`macro_log_*` · 최근 2000 줄 · 머신이 도는 동안 · 다시 읽어도 남음).  줄 = 게스트 초 · 누구 (규칙 ·
  파일 · 엔진) · 글.  종류별 색 — log()/print() 흰색 · 규칙 시작 «started» 흐림 (★Log 에만 · 호스트 로그엔 안 씀) · 오류 빨강 ·
  엔진 · 녹화 시작/끝 청록.  긴 줄은 접힘 · 트레이스백의 줄바꿈 · 탭은 공백으로.  **Enter** = 그 줄이 말하는 스크립트 줄
  (`NAME.LUA:12:` · 아니면 그 규칙의 `rule{` · 아니면 그 파일) · Ctrl+F · F3 / Shift+F3 찾기 (대소문자 무시 · 되감김) · 들어오면 맨 끝.
- **Setup** (§11.1 꼴): Run Macros · Open Macro Editor... · Stop Running Actions · Record Input (④ 까지) · **Status** «3 rules,
  1 error» (값 칸이 좁아 짧게 · 녹화는 Stop Recording 행이 보여 줌) · Folder.  규칙 행 · 그 팝업 (On/Off · Run Now) · Reload Macros 는
  뺐다.  녹화 파일 머리 주석의 «Run it from its menu in Setup» → «the macro app's Rules view (R)».
- 같이 고침: 편집기 아래 보더 · 목록 Status 의 오류 문구에 트레이스백 줄바꿈이 그대로 찍히던 것.
- 확인 (FreeDOS · prun · JIT): Rules 4 행 (파일 오류 · machine start · every 3 s 오류 · appears) · 오류 행 Enter → TEST.LUA 8 줄 ·
  Space → OFF.TXT `bad` · R → hello 가 한 번 더 · Log 의 오류 줄 Enter → 8 줄 · Setup Status «3 rules, 1 error».  윈도우 교차 컴파일.

### 11.13 규칙 끄기는 스크립트 안에서 — `off = true` (2026-12-28 사용자 · 써 보고)

- **까닭**: 파일별 On/Off 가 있는데 규칙별 스위치 (OFF.TXT 의 규칙 이름 줄 · Rules 의 Space) 가 또 있으면 겹친다.  새 규칙이
  켜진 채냐 꺼진 채냐도 애매하고, 스크립트만 읽어서는 꺼진 줄 모른다.  테스트로 한 규칙만 잠시 끄는 것도 **스크립트를 읽으면
  보이는 꼴** 이 낫다.
- **`rule{ name = "…", off = true, … }`** = 읽고 문법 · 트리거 검사도 하되 **저절로 시작하지 않는다** (트리거 · 핫키 모두).
  `invoke("…")` 와 Rules 의 R (Run Now) 은 돌린다 — 끈 채로 시험할 수 있게.  없거나 `false` = 켜짐 (새 규칙은 늘 켜진 채).
  참 · 거짓이 아닌 값은 그 파일의 오류 («off is true or false»).  아예 안 읽히게 하려면 주석으로.  Rules 보기의 State = «Off» ·
  아래 칸 «Off (off = true): …».
- **없앤 것**: Rules 의 Space · `macro_rule_set_on` · 엔진이 OFF.TXT 에 쓰던 규칙 이름 줄 (`off_save` · `off_apply`).  OFF.TXT 는
  이제 `file NAME.LUA` 줄만 — 예전 규칙 줄이 남아 있으면 엔진이 읽을 때 걷어낸다 (남는 줄이 없으면 파일을 지움).
- 확인 (FreeDOS · prun · JIT): `off = true` 인 every(3) 규칙 — 7 초 동안 0 번 · Rules «Off» · R → 한 번 돎 · OFF.TXT 의 옛 `bad`
  줄 → 걷힘 (파일 지워짐) · `off = 1` → 파일 오류.

### 11.14 녹화 모드 — Insert ▶ Record Input (2026-12-28 사용자)

- **까닭**: Setup 페이지는 설정과 진입점만 둔다 (Status 행도 뺌).  녹화는 어차피 스크립트 안에 들어가야 쓰이니, 편집기 밖에서
  녹화하고 붙이기보다 **작업 쪽 Insert** 에 합치는 게 덜 귀찮다.  그리고 녹화 동안은 Image from Screen 과 똑같이 «호스트 앱 안» 으로
  다룬다 — 다른 점은 게스트가 돈다는 것뿐.
- **들어가기**: 편집기 (스크립트를 연 채) 의 Insert ▶ Record Input... → 앱 (과 Setup) 이 닫히고 게스트가 돌며 녹화가 시작된다.
  돌던 작업은 끝내고 (`macro_stop_actions`), 녹화 동안 **규칙은 시작하지 않는다** (트리거 · 규칙 핫키 모두 — 매크로가 보낸 입력이
  녹화에 섞이지 않게).  왼쪽 위 배지 `REC INPUT - Ctrl+Alt+Pause ends it` (그 PC 의 메뉴 핫키 · 영상 녹화의 REC 가 있으면 그 아래 줄).
- **핫키** — 기준은 «정상 게스트 실행 중에만 동작하나, 호스트 UI 에서도 동작하나» (사용자):
  - 호스트 UI 에서도 통하는 윗단 핫키 (`hotkey_is_host_level` — 메뉴 · 마우스 놓기 · 전체 화면 · 볼륨 셋) 는 그대로 통한다.
    **메뉴 핫키 = 녹화 끝** (메뉴를 여는 대신).
  - 게스트에서만 통하는 핫키 (Setup · 일시정지 · 스냅샷 · 매크로 앱 …) 는 **아무 일도 안 하고 게스트에도 안 가며 녹화에서도
    빠진다** (그 키와, 그 화음에 누른 Ctrl / Alt 까지 — `macro_rec_hotkey_taken`).
  - 그 밖의 키 · 마우스는 전부 게스트로 가고 적힌다 — **Esc · 우클릭도** (흔히 쓰는 키라 녹화 대상일 수 있어서, 끝내기는 따로 둔다).
- **끝나면**: 게스트가 멈추고 그 편집기로 돌아와 Insert Code 상자 — «Recorded (N s of guest time) - goes in at the caret:» 와 줄들 ·
  **Insert** (캐럿 자리에 · 둘째 줄부터 캐럿 줄의 들여쓰기 · 녹화기의 두 칸 들여쓰기는 뗌) · **Again** (버리고 다시 녹화) · **Cancel**
  (Esc 도 Cancel — Image from Screen 의 Back 자리지만 녹화에선 되돌아갈 곳이 게스트라 Again 으로 따로 둔다).  적힌 게 없으면
  «Nothing was recorded» 알림.  파일은 안 쓴다 — 저장은 편집기의 일.
- **메뉴 핫키는 끌 수 없다** (사용자): 끄면 녹화를 끝낼 길이 없고, 게스트에서 호스트 메뉴로 갈 길도 없다.  바꿀 수는 있다.
  Setup 은 Del → Enter 가 «(none)» 대신 «(auto)» (Manager ▶ Settings 의 것 — 안내 토스트) · Manager ▶ Settings 는 Del 을 거절하고,
  다른 동작에 메뉴 화음을 주면 (맞바꿀 것이 없을 때) 거절한다.  옛 파일의 «none» 은 읽을 때 기본값 (`pref_cfg` · `setup_cfg_hotkey`).
  녹화 중 끝내기도 같은 보증 (그래도 비면 기본 화음).
- **없앤 것**: 핫키 `macro_record` (옛 INI 줄은 «unknown key» 로그 뒤 건너뜀) · `MACRO/RECn.LUA` 쓰기 · `macro_rec_toggle` /
  `macro_rec_stop` · Setup 의 Record Input / Stop Recording · Status 행 (`macro_status`).  Log 의 «recording input» / «recording ended»
  줄은 그대로.
- ④ (§11.11) 에서 Insert 창의 «작업» 분류로 옮긴다.
- 확인 (FreeDOS · prun · JIT): 녹화 중 `dir` · `echo` 는 적히고 Ctrl+Alt+S 는 무시 (Setup 안 뜸 · 줄에도 없음) · 메뉴 핫키 →
  상자 · Insert → 캐럿 자리 · Again → 앞 녹화 버림 · 들여쓴 줄 안에서 여러 줄 (들여쓰기 따름 · Esc 는 `press("esc")`) · 상자의
  Esc → 그대로 · 끝내기 화음의 Ctrl / Alt 가 남지 않음 · Setup 매크로 페이지 네 행 · 메뉴 핫키 Del → Enter → (auto) + 안내.
  Manager ▶ Settings 쪽은 빌드만 (판 안 돌림).  윈도우 교차 컴파일.

### 11.15 5 단계 ④ 구현 — Insert 창 (2026-12-28 · `ui_macroins.c` · `ui_macroapp.c`)

- **창** (F2 · 메뉴 막대의 Insert · Alt+I — 예전 Insert 드롭다운 대신): 왼쪽 = Rules · Conditions · Actions · Data · 오른쪽 =
  항목 (묶음 머리줄은 노랑 · 고를 수 없음) · 아래 = 한두 줄 설명 + 들어갈 코드 첫 줄 (값은 기본값으로 · 여러 줄이면 «...»).
  ←/→ · Tab = 칸 · ↑/↓ · Home/End · PgUp/PgDn · Enter = 고름 · 고른 것을 다시 클릭 = 고름 · 바깥 클릭 · Esc = 닫음.  마지막에 본
  분류 · 항목을 기억한다.  **Space = «With a comment line»** — 규칙 · 작업 항목에 `-- 항목 이름` 줄을 앞에 붙인다 (값 조각 —
  트리거 · 검사 · 데이터 — 은 줄 가운데 들어가니 붙이지 않음).  앱이 떠 있는 동안 기억 (파일엔 안 씀).
- **항목** (실제 API 그대로 · `fixed[]`):
  - Rules: 저절로 시작하는 규칙 · invoke() 로만 시작하는 규칙 · 꺼 둔 규칙 (`off = true`) — 이름을 묻는다.
  - Conditions ▸ 시작 (`on =`): hotkey · appears / changes (`<image>`) · text · every · after · machine start / snapshot_loaded ·
    PC 의 이벤트 `event(<event>)` · 스크립트 이벤트 `event("name")` · mem(addr, n) · io(port, "out").
  - Conditions ▸ 검사: `matches(<image>)` · `not matches(<image>)` · **`has_text("…")`** (새 프렐류드 함수 — 텍스트 모드 화면
    어디든 · `screen_text` 줄마다) · `vars.x == v` · **그리고 / 또는 = `(<condition> and <condition>)` · `(<condition> or
    <condition>)`** · `not (<condition>)` (괄호로 묶어 어디 넣어도 뜻이 같게).
  - Actions ▸ 동작: press · type_text (`\n` 은 그대로 — Enter) · click · 오른쪽 click · mouse_move(dx, dy) (★상대 이동 — 설계의
    `<point>` 는 아직 없음) · Record Input · sleep · wait_appears / wait_changes (`<image>`, 초) · wait_text · wait_event(`<event>`) ·
    toast · log · beep · play · screenshot · invoke · emit · vars.x = v · persist.x = v.
  - Actions ▸ 조건절: if · if/else · if/elseif/else.  ▸ 루프: N 번 (`for`) · while · repeat … until · 계속 (`while true` + `sleep(1)`) —
    while · repeat 에도 `sleep(0.1)` 을 같이 넣어 엔진을 잡지 않게.
  - Data: Image from Screen (캐럿이 image(…) · image{…} 위면 «edit this one») · `MACRO/SCREEN` 의 이미지 파일 `image("NAME")` ·
    PC 의 이벤트 이름 (io.* 빼고 — io(port) 가 따로) · press 키 이름 몇 개.
- **빈칸** = `<trigger>` `<condition>` `<action>` `<image>` `<event>` (+ `<key>`) — 문자열 · 주석 밖에서만 (편집기 렉서의 색으로
  가름).  검정 바탕 청록으로 칠하고, 아래 보더에 «N blanks left - F2 on one fills it» (Lua 오류 문구보다 앞).  빈칸 위 F2 = 창
  제목 «Insert - fills <action>» · 그 종류 항목의 첫 자리에서 열리고 **맞지 않는 항목은 흐리게** (Enter 해도 안 고름 · 아래에 «This
  is not a <image> …»).  Image from Screen · Record Input 도 빈칸을 채운다 (앱을 떠났다 와도 그 빈칸이 그대로면).
- **값 묻기**: 항목의 `{1}` `{2}` 를 하나씩 입력 상자로 (기본값 채움).  글자는 Lua 문자열로 (`"` · `\` 이스케이프 — type_text
  만 `\` 를 남김) · 수 (`0x` 도) · 이름 (변수) · 값 그대로 · 핫키 (Ctrl / Alt 화음 검사).  틀리면 까닭을 알리고 같은 질문을
  다시.  그다음 Insert Code 상자 «This goes in at the caret:» / «This fills the <action> at the caret:» — Insert · **Back** (창으로
  다시) · Cancel.  (설계의 «같은 상자에서 묻기» 대신 입력 상자를 앞에 둔다 — 상자는 보여 주기만.)
- **넣기**: 둘째 줄부터 캐럿 (빈칸) 줄의 들여쓰기.  넣은 뒤 캐럿 = 넣은 코드의 첫 빈칸 · 없으면 파일에서 그다음 빈칸 —
  F2 만 이어 누르면 된다.
- 확인 (FreeDOS · prun · JIT): F2 ▶ 새 규칙 → `<trigger>` F2 ▶ every(5) → `<action>` F2 ▶ if/else → `<condition>` F2 ▶ has_text
  ("drive") → 두 `<action>` ▶ log — Insert 만으로 만든 규칙이 저장 뒤 5 초마다 «yes» (Log) · 빈칸 칠 · 보더 · `<image>` 에서 Data 만
  밝음 · 주석 줄 · Back · 빈칸 `<action>` 에 Record Input.  Image from Screen 으로 빈칸 채우기는 같은 넣기 함수 (판에서 영역을 고르진
  않음).  윈도우 교차 컴파일.

### 11.16 5 단계 ⑤ 구현 — File ▶ Images… (2026-12-28 · `ui_macroimg.c`)

- File ▶ Images... → 창: 왼쪽 = `MACRO/SCREEN/*.REF` (이름 · 영역 수 · 쓰는 줄 수 / «unused» 흐리게) · 오른쪽 = 고른 것의 영역을
  그 픽셀로 (영역들을 감싼 상자를 정수배로 키우거나 표본으로 줄여 · 사이는 짙은 회색 · 노란 테두리 — 검은 픽셀도 보이게) ·
  아래 = «N areas, M pixels - for a WxH picture only» 와 «Used by: TEST.LUA:22, …».  썸네일은 .PNG 대신 .REF 의 영역 — 엔진이
  실제로 비교하는 것.
- **쓰는 곳** = 스크립트의 `image("NAME")` (이름 대소문자 무시 · `--` 로 시작하는 줄은 뺌 · 문자열 · 긴 주석 안은 센다 — 남기는
  쪽이 안전).  열린 스크립트는 편집기의 글 (저장 안 한 것까지), 나머지는 파일.
- **Enter** = 쓰는 줄로 (편집기 · 다시 열고 Enter = 다음 곳) · **Del** = 지움 (확인 — 쓰는 곳이 있으면 «N script lines use it - they stop
  working») · **U** = 안 쓰이는 것 모두 지움 (확인) · Esc · 바깥 클릭 = 닫음.  쓰이던 것을 지우면 매크로를 다시 읽어 그 규칙의
  오류가 Rules · 편집기에 뜬다.
- 확인 (FreeDOS · prun · JIT): IMAGE1 (TEST.LUA:22 가 씀) · OLDONE (안 씀) → Uses «1» / «unused» · 미리보기 · Enter → TEST.LUA 22 줄 ·
  U → OLDONE.REF / .PNG 지워짐 · 목록 갱신.  윈도우 교차 컴파일.

### 11.17 키 · 마우스 항목 넓힘 (2026-12-28 사용자 — «키와 마우스는 매크로 조작의 핵심이니 인자를 더해서라도 선택지를 넓히자»)

- **까닭**: `press` 의 기본 누름 30 ms (게스트 시간) 는 키보드를 드문드문 읽는 게임 (대항해시대 4 PK 등) 이 못 볼 수 있다 —
  짧게 눌렸다 떼진 키는 실기에서도 놓친다.  기본값은 그대로 두고 (기존 스크립트 동작 불변), Insert 가 **누름 시간을 묻는다**.
- Insert ▸ Actions 를 묶음으로: **Keyboard** · **Mouse** · Wait · Tell · Rules and values · If · Loops.
  - Keyboard: Press a key `press("{key}", {초 · 기본 0.1})` (질문에 «a, 5, enter, …» — 글자 하나도 된다) · Type text
    `type_text("…", {키마다 누름 = 간격 · 기본 0.05})` · Hold a key down `key_down` · Let go of a key `key_up`.
  - Mouse: Click `click({버튼}, {누름 초 · 0.1})` · Double-click `click(b, 0.05, 2)` · 버튼 누른 채 / 떼기 `mouse_button(b, true|false)`
    (끌기) · Move `mouse_move(dx, dy)` · **Move over time** `mouse_glide(dx, dy, 초)` · Turn the wheel `mouse_wheel(n)` · Record Input.
- 새 Lua (프렐류드): **`click(b, hold, n)`** — n 번 (0.1 s 간격 · 더블클릭 = 2) · **`mouse_glide(dx, dy, t)`** — t 초에 걸쳐 10 ms
  걸음으로 (`mouse_path` 로 풀어 · 끝 자리는 정확히 dx, dy).
- 확인 (FreeDOS trio64 · prun · JIT): press(…, 0.1) · type_text(…, 0.05) · key_down("shift") + press("a") → «A» · click · 더블클릭 ·
  버튼 누른 채 glide · wheel — 오류 없이 «km done».  (마우스가 게스트에 닿는 모습은 DOS 마우스 드라이버 없이 못 봄.)

### 11.18 Image from Screen — 더하기 · 빼기 · 되돌리기 (2026-12-28 사용자)

- **까닭**: 한 번의 끌기로 정확히 고르기 어려운데 되돌릴 길이 안내되지 않았고 (Backspace = 마지막 영역 · 영역 클릭 = 통째
  삭제 — 둘 다 안내 없음), 끌 때마다 영역이 «더하기» 로만 쌓였다 (이미 고른 곳 안을 끌어도 새 영역 · 겹친 픽셀을 두 번 비교 ·
  16 개 한도만 깎임).
- **고른 것 = 픽셀 집합** — 겹치지 않는 사각형들로 둔다.  **왼쪽 끌기 / 클릭 = 더하기** (아직 안 고른 부분만 · 다 고른 곳이면 아무
  일도 없고 «Already picked») · **오른쪽 끌기 / 클릭 = 빼기** (고른 것에서 그 사각형을 깎음 · 붙은 조각은 합침).  결과가 16 사각형을
  넘으면 그 한 수는 거절하고 알린다.  «영역 클릭 = 통째 삭제» 는 없앴다 — 되돌리기가 맡는다.  오른쪽 버튼으로 나가던 것도 없앰 (Esc).
- 키보드: 화살표 (Shift = 10 px) · **Space = 더하기 누름/뗌 · Shift+Space = 빼기** · **Ctrl+Z · Backspace · Delete = 되돌리기 ·
  Ctrl+Y = 다시 하기** (64 단계 · 새 그림이면 비움 · Back 으로 돌아오면 이어짐).  끄는 중에 반대 버튼 = 그 끌기 버림.
- 그림: 테두리는 고른 것의 **바깥 둘레** 만 (조각 사이엔 없음 · 구멍엔 그 둘레) · 빼기 끌기는 빨간 테두리에 안쪽을 다시 어둡게 ·
  돋보기도 같게.  안내줄 «L-drag: add  R-drag: cut  Ctrl+Z: undo  Enter: done  Esc».  호스트 로그에 한 수마다
  `[mscreen] add|cut x,y wxh: a → b areas` · `undo` · `redo`.
- 시험 도구: `prun shift <key> [n]` (하니스엔 있던 LShift+키 · prun 에서 부르는 길만 더함).
- 확인 (FreeDOS trio64 · prun · JIT): 41×31 더하기 → 1 · 그 안 2×2 더하기 → 1 그대로 · 가운데 6×5 빼기 → 4 · Ctrl+Z ×2 → 1 → 0 ·
  Ctrl+Y → 1 · 둘레만 그려짐.  윈도우 교차 컴파일.
- (12-28 사용자) Conditions 의 묶음 제목을 빈칸 이름과 맞춤: «Starts a rule - <trigger> (on = ...)» · «A check - <condition> (if /
  while ...)» — 트리거 (그렇게 «되는» 순간 규칙 시작 · 엔진이 지켜봄) 와 검사 (그 줄에 닿은 «지금» 참인가) 가 어느 빈칸인지 보이게.

### 11.19 입력 트리거 · ev 필드 안내 · F1 참조 (2026-12-28 사용자)

- **트리거** (`on =`): `key("a" | "ctrl+s" [, opts])` · `mouse_btn(1|2|3 [, opts])` · `wheel([opts])` — 사용자가 게스트에 주는
  키 · 마우스.  opts = `{ take = true }` (게스트에 안 보냄) · `{ up = true }` (뗄 때도 시작).  ev: key → `ev.name` · `ev.down` ·
  mouse_btn → `ev.button` · `ev.down` · wheel → `ev.n` (+ = 위).  쓰임: 누를 때 소리 · 키 바꾸기 (`key("capslock", { take = true,
  up = true })` + `key_down/up`) 등.
- 규칙:
  - 화음은 앞의 키들이 눌려 있어야 (ctrl · alt · shift · win 은 좌우 아무쪽) · 화음 없는 `key("a")` 는 수식키와 상관없이.  뗌
    (up) 도 그 순간 수식키가 눌려 있어야 시작 (가로챈 키의 뗌은 늘 가로챔).
  - 키 반복 (누르고 있을 때의 make) 으로는 다시 시작 안 함 · 가로챈 키는 반복도 가로챔.
  - **매크로 자신의 입력은 트리거가 아님** (press · click 은 kbd_dev_key_down 을 안 거침 · 마우스는 엔진 스레드 표시).
  - **가로채기는 규칙에 적힌 대로 정적으로** — 입력 스레드가 공개된 표 (g_in · 규칙이 켜진 것만) 로 판정 · 해당 트리거가 없으면
    비용은 원자 읽기 하나.  호스트 핫키는 눌린 키 지도를 보므로 가로채도 그대로 (말씀대로).  화음 `ctrl+a` 의 take 는 a 만 — Ctrl 은 이미 게스트에.
  - 녹화 모드 · Run Macros 끔 · 게스트 정지 중엔 트리거도 가로채기도 없음 · 호스트 UI 가 입력을 가질 땐 대상 아님.
  - 마우스 이동 트리거는 없음 (보고가 초당 수백 번).
- **Insert**: «Starts a rule - <trigger>» 에 A key is pressed · … kept from the guest · A key goes down or up (to swap keys) ·
  A mouse button is pressed · … kept from the guest · The mouse wheel turns.  트리거 항목 설명마다 받는 ev 필드를 적음.  설명은 세 줄.
- **Data ▶ «The event that started the rule (ev)»** (12-28 사용자: 옛 이름 «ev - what started the rule» 은 소문자 시작에 ev 가 무엇인지 말하지 않았다 · Data 순서 = Images · Keys (부르는 헬퍼끼리) · The PC's events · 이것 (이벤트끼리) — 이미지 파일 목록은 제목 없이 앞 묶음 Images 를 따르므로 목록들 뒤): ev.kind · ev.name · ev.dx, ev.dy (§11.20) · ev.down · ev.button · ev.n · ev[1] · ev.time · ev.value
  — 빈칸을 채우지 않고 캐럿에 들어감 (새 종류 MI_VALUE).  The PC's events 항목 설명에 그 이벤트의 ev 필드 (ev.drive … ev.time).
- **F1 = Keys & Script Reference** — 스크롤되는 한 쪽 (보기 위에 덮음): 키 · 규칙 꼴 · 트리거와 ev · 검사 · 작업 · Data · 그 밖 함수.
  ↑↓ · PgUp/PgDn · Home/End · 휠 · F1 / Esc / 오른쪽 클릭 = 돌아감.  Run ▶ Keys & Reference.  아랫줄 F1 Help.
- 확인 (FreeDOS trio64 · prun · JIT): `x` (take) → 게스트 화면에 안 찍힘 · `a` `b` 는 찍힘 · f5 → ev.kind key · ev.name f5 · ev.down
  true · ctrl+q take · tab (take · up) → true / false · wheel 2 → ev.n 2 · 오른쪽 버튼 (take · up) → 2 true / 2 false · after(3) 의
  press("f5") 는 key("f5") 를 깨우지 않음 · F1 쪽 · Data ev 항목 · ev.value 캐럿에 넣기.  윈도우 교차 컴파일.

### 11.20 그림 위치 = 변위 dx, dy (2026-12-28 사용자)

- **까닭**: 돌려주던 x, y 는 «고른 픽셀 전체의 경계 상자 왼쪽 위» — 고른 모양이 사각형이 아니면 (ㄴ자 · 떨어진 조각) 그 모서리는
  고르지 않은 픽셀일 수 있어 뜻이 애매했다.  쓰는 쪽에선 «고른 자리에서 얼마나 옮겨 갔나» 가 바로 쓰인다 — 처음 찾은 변위는 이후
  로직에 상수로 더해지기 쉽다.
- **바꾼 것**: `appears` / `changes` 의 `ev.dx` · `ev.dy` (ev.x · ev.y 는 걷음) · `wait_appears` → true, dx, dy · `matches` → true,
  dx, dy · `find` → dx, dy / nil · 옵션 `at = {dx, dy}` (먼저 볼 자리도 변위로).  search 없이는 늘 0, 0.  고를 때 본 화면 좌표에
  dx, dy 를 더하면 지금 자리.
- **함께 고친 결함 (전부터)**: 넓은 search (화면 전체 · "all") 의 `find` 가 늘 nil — 훑는 데 한 프레임보다 오래 걸려 «보는 중 화면이
  바뀜» 으로 네 번 다 버렸다.  `frame_look` 이 빠른 길 (프레임 그대로 · 2 번) 이 안 되면 프레임을 통째 복사 (앞뒤 seq 같을 때) 해
  그 위에서 본다.
- 확인 (FreeDOS trio64 · prun · JIT): 날짜 프롬프트의 «Enter » (48×16) 을 image{} 로 → 제자리 wait_appears true 0 0 · Enter 세 번
  뒤 find (화면 전체 · 작은 범위 · "all") 모두 0 -64 · matches 제자리 false · `at = {0, -64}` true 0 -64 · appears ev.dx 0 · ev.x nil.
- 남은 문제 (사용자 결정 전): 변위로 «누를 자리» 는 알아도 게스트 포인터를 거기로 보낼 길이 없다 (mouse_move 는 상대 · 포인터 위치는
  게스트만 앎).

### 11.21 찾기 = 제자리 / anywhere 하나 · 비교 시작점 · 허용 오차 상한 (2026-12-28 사용자)

- **옵션 줄임**: 그림을 찾는 경우는 «고른 그 자리» 아니면 «어디든» 이다 — `search = {x, y, w, h}` 범위와 `at` 는 걷고
  `{ anywhere = true }` 하나로 (`find` 는 늘 anywhere).  옛 옵션을 쓰면 안내 오류.  anywhere 는 **마지막으로 찾은 자리 → 고른
  자리 → 화면 전체 (위에서부터)** 순서로 본다 (마지막 자리 = 그림마다 엔진이 기억).
- **비교 순서**: 자리마다 그림 픽셀을 행 순서대로 보되 **시작점만** 옮김 (끝까지 가면 처음으로).  시작점 = 옆 픽셀과 색이 바뀌는
  경계 중, 두 색이 그림 안에서 가장 드문 곳 (사용자: 그림에서 드문 색이 화면엔 흔할 수 있다 — 한 색보다 «두 색이 나란히» 가
  화면에서 훨씬 드물다).  경계가 없으면 (한 색) 처음부터.  픽셀 자리 표 · 시작점은 처음 볼 때 한 번 만듦 (mscr_t.pos · first).
- **허용 오차 상한 5 %** (MSCR_TOL_MAX · 사용자) — 오차 t % 면 없는 자리마다 픽셀을 t % 넘게 비교해야 틀림을 안다.
- 잰 것 (FreeDOS trio64 텍스트 720×400 · 화면 전체 한 번 · 게스트 시간 ≈ 실시간):

  | 경우 | 전 | 후 |
  |---|---|---|
  | 있음 («Enter » 48×16) · 처음 훑기 | 55 ms | 1.2 ms |
  | 있음 · 다시 (마지막 자리) | — | 0.0 ms |
  | 없음 · 2×2 색 | 1 ms | 2.1 ms |
  | 없음 · 대부분 검정 48×16 | 360 ms | 2.2 ms |

  허용 오차별 (없는 768 px 그림 · 후): 0 % 2.6 · 1 % 13.7 · 2 % 15.0 · 5 % 57.7 · 10 % 98.3 · 20 % 165 ms.
- Insert: An image appears anywhere (트리거) · The image is anywhere on the screen (검사) · Wait for an image anywhere (작업).
  F1 참조 · ev.dx 설명도 anywhere 로.
- 확인: find (anywhere) 0 -64 · wait_appears anywhere true 0 -64 · tolerance 6 → 오류 · 5 → 맞음 · search = "all" → 안내 오류.

### 11.22 Insert 분류 다섯 · 키는 눌러서 받기 (2026-12-28 사용자)

- **분류**: Rules · **Triggers** · **Conditions** · Actions · Data — 예전 Conditions 의 두 묶음 (트리거 · 검사) 을 분류로 나눔.
  묶음 제목 «Fills <trigger>» · «Fills <condition>» 은 분류 이름과 겹쳐 걷고 (사용자 12-28) 종류별 소제목 — Triggers: Keyboard and
  mouse (hotkey · key · mouse_btn · wheel) · The screen · Time · The machine · Other rules (emit) · Conditions: The screen · Values ·
  Joining checks.
- **Data ▶ Keys**: 키 이름 목록 (enter · esc · a · f1 …) 을 걷고 항목 하나 «A key or a chord - press it...» — **Press the key or
  the chord** 상자에서 눌러 받는다 (새 질문 종류 MA_KEY).  **누르는 순간 그 키가 답** — Enter · Esc 도 키 · 확인은 뒤따르는
  Insert Code 상자 (Back = 다시 고르기 · Cancel) 가 맡는다 (사용자 12-28: 상자 안 확인 단계는 군더더기 · 처음엔 «Enter = 쓰기 ·
  다른 키 = 바꿈» 이었다가 «다른 키 무시» 를 거침).  수식키만 눌렀다 떼면 그 수식키 (ctrl …) · 화음 = ctrl+ alt+ shift+ win+
  앞붙임 (좌우 구별 없음) · 오른쪽 클릭 = 취소.  이름은 press() 가 읽는 그대로 (macro_key_name · 글자 키는 그 글자).  호스트 핫키
  (메뉴 핫키 등) 는 그 윗단에서 먼저 잡힌다.
- 키 항목과 ev 묶음은 목록들 뒤 (동적 항목) — 이미지 목록이 앞 묶음 Images 를 따르게.
- 확인 (FreeDOS trio64 · prun · JIT): 분류 다섯 · F5 → 바로 Insert Code "f5" · Ctrl+S → "ctrl+s" → 캐럿에 · Esc → "esc".  윈도우 교차 컴파일.
- (12-28 사용자) press · key_down · key_up · key() 세 항목의 키 질문도 같은 상자 (MA_KEY) — 글로 적던 «Key - a, 5, enter …» 를 걷음.
  확인: Press a key → Ctrl+C → 누름 시간 → press("ctrl+c", 0.1) · Hold a key down → Shift 만 → key_down("shift").  시험용
  하니스 key 이름에 lshift · lctrl · lalt (수식키 하나만).

### 11.23 상단 메뉴에서 Insert 걷음 (2026-12-28 사용자)

- Insert 창 (§11.15) 이 생긴 뒤 상단의 «Insert» 는 드롭다운이 아니라 창을 여는 자리여서, F10 · ←→ 로 메뉴를 돌 때 건너뛰어졌다
  (뜻 없는 메뉴).  → 막대는 File · Edit · Search · Run · View · **Edit 맨 위에 «Insert...  F2»** (창을 연다) · Alt+I 도 걷음
  (막대에 없는 글자) · F1 쪽의 «Alt+F E S R V».  §11.10 의 «Insert 메뉴 · Alt+I» 는 이 절로 대체.

### 11.24 call() — 부르고 끝날 때까지 기다림 (서브루틴) · invoke 결함 (2026-12-28 사용자)

- `call("rule", ...)` = `invoke` 처럼 시작 (끈 규칙도 · 값은 ev[1] … · ev.kind = "invoke") 하되 **그 실행이 끝날 때까지 기다림**.
  돌려줌: 끝까지 돌았으면 `true` + 그 run 이 return 한 값들 · 아니면 `false` + 까닭 («it did not start (its when, or it runs
  already)» · «it failed (see the Log)» · «it was stopped»).  `invoke` 는 그대로 (시작만 · 바로 다음 줄).  옵션 대신 함수를
  따로 둔 까닭: `invoke(name, ...)` 의 `...` 가 넘길 값.
- 서로 부르기 (A → B → A) · 자기 부르기: single 모드면 «이미 도는 중» → 바로 false (영원히 기다리지 않음).  queued 모드의 도는
  규칙도 «시작 안 됨» (줄에 서지만 call 은 기다리지 않음).
- 구현: 작업마다 id · 부른 쪽 id (waiter) — 부른 규칙이 끝날 때 (task_end) 부른 쪽에 결과 (값 표 · 됐나 · 까닭) 를 넘기고, 부른
  쪽은 W_CALL 로 기다리다 엔진 루프에서 이어짐.  부른 규칙이 그 자리에서 끝나도 같은 길 (다음 돌기에, ≤10 ms).
  `start_rule` 은 시작했나를 돌려줌.
- **함께 고친 결함 (전부터)**: `invoke` 는 부른 규칙을 그 C 호출 안에서 돌리는데, 돌고 나면 «지금 작업» (g_cur) 을 NULL 로 지워
  **invoke 다음 줄의 sleep · press 등이 «only works inside a rule's run function» 오류**.  → resume 이 앞의 작업을 저장·되돌림 ·
  멈추기 (kill) 는 «C 호출이 스택에 있는 작업 모두» (on_stack) 를 늦게 놓음 (예전엔 맨 안쪽 하나만).
- Insert: Actions ▶ Rules and values ▶ «Run another rule and wait for it» · F1 참조.
- 확인 (FreeDOS trio64 · prun · JIT): invoke 다음 sleep → 이어짐 · call("slow", 21) (sleep 0.5 · return 42, "done") → true 42 done ·
  0.5 s 기다림 · 바로 끝나는 규칙 → true at once · error 난 규칙 → false + 까닭 · 자기 부르기 → false · 부른 규칙 안에서 invoke +
  call → true true 10 done.  윈도우 교차 컴파일.
- (12-28 사용자) Actions 의 «Record Input...» 은 키보드도 받으므로 Mouse 아래가 아니라 자기 소제목 **«Keyboard and mouse»** (Mouse 뒤 ·
  Triggers 의 같은 이름 소제목과 맞춤).
- (12-28 점검) 멈춘 (kill) 작업이 yield 로 돌아오면 resume 이 그걸 오류로 기록하던 것 (전부터 · on_stack 으로 늦게 놓는 경우가
  늘어 더 잘 걸림) → 오류 아님.  확인: restart 규칙의 자기 call (re 1 · re 2 · re end 3 · 오류 줄 없음) · parallel 재귀 call 5 단
  (true 5) · 기다리는 callee 가 restart 로 멈춤 → false «it was stopped».


### 11.25 mouse_to(x, y) — 포인터를 그 자리로 (§mac-ptr · 2026-12-29 사용자)

- §11.20 의 남은 문제 («누를 자리는 알아도 게스트 포인터를 보낼 길이 없다») 를 푼다.  게스트 드라이버가 **그래픽 카드의 하드웨어
  커서** 에 써 둔 위치를 읽는다 — `vga_pointer()` (`src/guest/vga/vbe_render.c`): Cirrus · S3 · Voodoo3 (Banshee) · VMware SVGA · virtio-gpu.
- `pointer()` → x, y, w, h (포인터 · 화면 크기) / nil.  `mouse_to(x, y [, 초 = 3])` → true / false, 까닭 (Log 에도 한 줄).
  게스트가 마우스 이동을 제 속도 · 가속으로 바꾸므로 한 번에 못 보낸다 → **보고 맞춰 간다**: 남은 거리의 절반 (4 픽셀 안은 그대로)
  을 보내고, 멎으면 다시 읽는다.
- **기준점 (hot spot)**: 카드에는 커서 그림의 왼쪽 위 모서리만 있다 (VMware · virtio 는 포인터 자체).  그림의 꼴로 정한다 —
  모서리 픽셀이 있으면 화살표 = 그 끝 · 위아래 대칭이면 (I 자 · 모래시계 · 크기 조절) 가운데 · 아니면 (손) 맨 윗줄의 가운데.
- (§11.26 이 대체) **안 되는 곳** (nil): 텍스트 모드 · DOS 프로그램 · 16 색 표준 드라이버 · **포인터 그림자를 켠 XP (기본값)** — 게스트가 포인터를 화면에
  직접 그리고 카드 커서는 화면 밖에 치워 둔다.  XP 는 제어판 ▶ 마우스 ▶ 포인터 ▶ «포인터 그림자 사용» 을 끄면 된다.
- 확인 (2026-12-29 · prun · JIT · 1024×768): 아홉 자리 모두 그 픽셀 — Win98 Cirrus · Trio64 0.2–0.7 초 · XP Voodoo3 (그림자 끔) 0.6–1.4 초.
  I 자로 바뀌는 순간의 어긋남 1 픽셀 (한 칸씩 움직여 봄).  안 본 것: 손 모양 · VMware · virtio · ViRGE (마스터가 16 색) · 저해상도 모드.
- Insert ▶ Actions ▶ Mouse ▶ «Move the pointer to a place» · F1 참조.

### 11.26 카드가 포인터 자리를 모를 때 — 게스트 메모리에서 찾기 (§mac-ptr2 · 2026-12-29 사용자)

- XP 기본값 (포인터 그림자) · 16 색 표준 드라이버는 포인터를 화면에 직접 그려 카드 커서가 꺼져 있거나 화면 밖에 있다.  그래도
  게스트는 좌표를 제 메모리에 들고 있다 → `mouse_to` 가 처음 한 번 **찾는다** (3–4 초): 포인터를 오른쪽 아래 구석 (w−1, h−1) 과 왼쪽 위
  (0, 0) 로 두 번 오가며 그 값을 그대로 담는 자리 (32 비트 둘 · 16 비트 둘) 를 남기고, 이어 오른쪽 아래로 여섯 번 움직여 **번번이 두
  좌표가 다 커진** 자리만 남긴다.  읽을 때는 남은 자리 (≤32) 의 다수결 — 커널 스택의 사본이 섞여도 견딘다.
- 찾은 자리는 계속 쓰고, 따라오지 않으면 (게스트 재시작 · 스냅샷) 다시 찾는다.  카드 커서가 화면 안에 있으면 그쪽이 먼저.
  찾는 시간은 호출의 제한 시간에 넣지 않는다.  `pointer()` 만으로는 찾지 않는다 (nil).
- 대가: 찾는 동안 포인터가 구석을 오간다 (버튼은 안 누름).  마우스를 상대 이동으로만 쓰는 게임에선 못 찾고 false.
- **함께 고친 것**: `mouse_move` 가 255 를 넘으면 PS/2 묶음의 넘침 비트가 서고 **XP 는 그 묶음을 버린다** → 200 씩 나눠 12 ms 간격.
- 확인 (2026-12-29 · prun): 아홉 자리 모두 그 픽셀 — XP Voodoo3 기본 설정 JIT · HYBRID (찾기 포함 첫 번 3.5–4.2 초 · 뒤 0.5–1.1 초) ·
  Win98 ViRGE 16 색 640×480 JIT.  카드 커서 길 (Win98 Cirrus) 은 그대로.  안 본 것: DOS 그래픽 프로그램.
- (2026-12-29) **Win95 · Win 3.1 확인** (prun · JIT · 아홉 자리 모두 그 픽셀): Win95 Cirrus · Trio64 · ViRGE 1024×768 = 카드 커서 0.2–0.7 초 ·
  한글 Win 3.1 ViRGE 1024×768 = 카드 커서 · 영문 Win 3.1 Cirrus · Trio64 800×600 16 색 = 메모리에서 찾기 (처음 3 초 · 뒤 0.3–0.8 초).
  함께 고침: Win 3.1 ViRGE 에서 이동 중 카드 커서가 잠깐 안 보인 것을 «놓쳤다» 로 보고 다시 찾던 것 (3.5 초 헛수고 · 한 판) → 약 0.1 초 내내
  안 보일 때만.  고친 뒤 세 판 모두 다시 찾기 0 번.

- **§mac-ptr3 (2027-01-02 사용자 — 대항해시대 4 · 깃펜을 제가 그림 · Win98 Trio64 · 실물 G502)**: 아홉 자리 모두 실패하던 것의 까닭 둘.
  ① 매크로의 이동이 호스트 마우스의 DPI 보정 (`mouse_dpi_scale`) 을 거쳐 100 칸이 7 픽셀이 됐다 — 구석까지 못 가 찾기가 실패.  이제 매크로의
  이동은 게스트가 받을 값 그대로다.  녹화도 보정 **뒤** 값을 적는다 → 다른 마우스 · 다른 PC 에서도 같은 거리 (그 전에 녹화한 `mouse_path` 는
  거리가 다를 수 있다).  ② 게임이 윈도우 커서를 숨기면 카드에는 빈 그림과 멎은 자리가 남는다 — 빈 그림이면 카드를 안 믿고, 그림이 있어도
  움직임을 안 따라온 자리는 그 값이 바뀔 때까지 안 믿는다.
- **§mac-ptr-lag (2027-01-02 사용자 — «대항해시대 4 는 마우스가 살짝 늦게 반영되는 것 같았다»)**: 게임이 마우스를 프레임마다 · 늦게 반영해도
  `mouse_to` 가 맞게 선다.  움직임이 보일 때까지 기다리고 (최대 0.5 s), 본 것 중 가장 긴 지연의 1.5 배 동안 안 바뀌면 멎은 것으로 본다.
  도착한 뒤 한 번 더 멎음을 확인하고, 메모리 자리들 (윈도우 것 · 게임 것) 이 서로 같아질 때까지 기다린 다음 돌아온다.  시간을 안 준 호출의 한도
  3 s 는 지연만큼 늘어난다.  시험 = `pointer()` 를 0 · 50 · 100 · 200 ms 늦추고 프레임으로 끊은 Win98 바탕화면 20 자리 모두 정확
  (200 ms 에서 1.2–2.3 s).
- **§mouse-aa00 (2027-01-02 · 대항해시대 4 실물 시험에서 나옴)**: 오른쪽으로 꼭 170 칸 · 위아래 0 이면 PS/2 바이트가 `AA 00` = «마우스가 새로 꽂혔다» 라
  Win98 이 그 이동을 버린다 (169 · 171 은 됨).  `mouse_to` 가 같은 걸음을 되풀이해 7 초를 헤맸다 → 마우스 장치 (`i8042.c`) 가 169 + 1 로 나눠 보낸다.

### 11.28 여러 규칙의 키가 동시에 나간다 (§mac-runs · 2026-12-30 사용자 — BM98 자동 연주)

- 증상: 두 규칙이 같은 순간에 `press` 하면 하나가 다 끝난 (누름 + 뗌 + 30 ms) 뒤에야 다른 하나가 눌렸다 — 키 대기열이 전체에 하나였다.
- 이제 `press` · `type_text` · `key_down/up` · `mouse_path` … 호출마다 제 묶음 (`krun_t`) 이고 묶음들은 **나란히** 나간다.  기다리는 경우는 셋:
  ① 수식키가 든 조합 (`ctrl+x`) 과 `type_text` 는 홀로 — 다른 규칙의 S 가 Ctrl+S 가 되지 않게 ② 같은 키 — 떼어진 뒤 다시 눌린다
  ③ 마우스 이동은 한 번에 하나 (키와는 서로 안 기다림).  기다림은 온 순서대로.
- 자기 규칙은 전처럼 제 묶음이 끝날 때까지 멈춘다.  `press` 는 뗀 뒤 30 ms 까지가 한 번이라 `mode = "single"` 규칙은 그 사이 온 트리거를 버린다.
- 확인 (FreeDOS · prun · JIT · 게스트가 포트 0x60 에서 읽은 시각): S · D · F 동시 0.1 초 — 전 5 · 138 · 270 ms 에 눌림 → 후 6 · 6 · 10 ms, 셋 다 108 ms 에
  뗌.  같은 키 둘 · Ctrl+X 와 G · 글자 치기와 Z 는 전과 같은 순서.  마우스 이동 중의 키 214 → 6 ms.

### 11.29 `mode = "restart"` 는 누르고 있던 키를 바로 뗀다 (2026-12-30 사용자 — BM98 연속 노트)

- 증상: `press("s", 0.1)` 은 뗀 뒤 쉼까지 약 130 ms — `single` 은 그 사이 온 노트를 버리고, `restart` 도 앞 누름이 끝까지 간 뒤에야 다시 눌렀다.
- 이제 `restart` 로 다시 시작하면 앞 묶음을 자른다 (`run_cut`): 눌린 키만 지금 떼고 (수식키도), 20 ms (60 Hz 한 장보다 길게 — 키 상태를 물어보는
  게임) 뒤 새로 누른다.  시작 못 한 묶음은 없앤다.  남은 글자 (`type_text`) · 마우스 길은 버린다.  `key_down` 으로 누른 키는 그대로.
- 확인 (FreeDOS · prun · JIT · 포트 0x60 · 12 번 걸기): 0.1 초 누름 · 125 / 100 / 70 ms 간격 — single 6 · 6 · 6 번 → restart 12 · 12 · 12 번 (떼고 있는
  시간 20 ms 이상).  0.03 초 누름은 둘 다 12 번.  Ctrl+X 를 자르면 X · Ctrl 이 다 떼어지고 다시 Ctrl+X.

### 11.30 오류 줄은 그 글을 따라간다 (2026-12-30 사용자)

- 엔진의 오류 · 규칙 줄 번호는 마지막 저장본 기준이다.  편집기가 «저장본의 줄 → 지금 줄» 표 (`lmap`) 를 들고 고칠 때마다 옮긴다: 위에서 줄을 넣고
  빼고 붙여넣으면 빨간 줄도 따라가고, 그 줄을 지우면 표시가 없어지고, 되돌리면 다시 나온다.  줄 수가 같은 바꿈 (들여쓰기 · Replace All) 은 그대로.
- Rules · Log 보기의 줄 번호와 «그 줄로 가기» 도 같은 표를 거친다.  저장 · 다시 읽기에서 표를 새로 한다.
- Images 창: 이미지가 없을 때의 안내가 미리보기 칸을 넘던 것 → 두 줄로.

### 11.31 새 그림이 나오는 즉시 본다 (2026-12-30 사용자 — BM98)

- 엔진은 10 ms (키가 나가는 중엔 3 ms) 마다 돌며 새 그림을 보았다.  이제 이미지를 보는 트리거 · 기다림이 있으면 게스트 그림을 내는 자리
  (`guest_present_publish`) 가 엔진을 바로 깨운다 (`macro_frame_published`).  보는 규칙이 없으면 변수 하나 읽고 끝.
- 확인 (FreeDOS 설치 메뉴 · prun · JIT · 막대가 움직이면 다음 키 · 200 번): 그림이 나온 뒤 키까지 평균 3.9 ms · 최대 9.4 → 평균 0.03 ms · 최대 0.12.
- 그림 자체의 간격 (게임이 초당 30 장이면 33 ms) 은 그대로다.  text() 트리거는 전처럼 0.1 초마다.
