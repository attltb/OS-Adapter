# 앱 UI 설계

## 배경과 목적

OS Adapter 는 사용자에게 **기계 그 자체**로 보인다 — 밑에 thin Linux 가 있지만 그 UI 는 일절 노출하지 않는다(창 관리자도 셸도 없다). 따라서 호스트 OS 의 윈도우·메뉴 인프라를 빌릴 수 없고, 우리 앱이 화면·입력·파일 접근 UI 를 전부 제공한다. 이 문서는 그 UI 의 정체성·구조·레이어·입력 모델이다.  위젯 내부 상태 머신 등 구현 세부는 코드(`src/ui/`)가 정본이다.

## 정체성: 1990년대 AMI BIOS Setup 미감

우리는 1990년대 중·후반 PC 의 레거시 BIOS 환경을 에뮬레이션하며, 우리 제품 자체가 실질적으로 BIOS 의 역할을 한다 (POST · boot 순서 관리 · 하드웨어 구성). 따라서 우리 UI 의 참조 가족은 VirtualBox/VMware 같은 "호스트 OS 위의 가상화 앱" 이 아니라 **AMI/Award BIOS Setup Utility**, **rEFInd/GRUB 같은 pre-OS 펌웨어 UI**, **Borland Turbo Vision 기반 90년대 DOS 앱**이다.

주요 시각 언어:

- 파란 배경, 노란 타이틀, 흰색 본문
- 더블라인 `╔═╗` 또는 싱글라인 `┌─┐` 박스 외곽
- 오른쪽·아래로 1칸 이동한 character-cell 드롭 섀도우 (픽셀 블러가 아님)
- 9×16 VGA 폰트, CGA 16색 팔레트
- 메뉴 항목의 핫키 글자 한 자를 빨강(또는 하이라이트 색)으로 강조 (Turbo Vision 관례)

## UI 레이어 스택

```
Layer 0   게스트 실행 중
Layer 1   런타임 오버레이 박스         ← 핫키 진입, 게스트 pause
Layer 2   OS Adapter Setup (풀스크린)    ← Layer 1 의 "OS Adapter Setup" 선택
Layer 3   풀스크린 DOS 앱             ← Layer 2 의 Tools 탭 내 앱 엔트리 (+ 디버그 콘솔, Ctrl+Alt+B)
```

각 레이어는 Esc 로 한 단계 pop. Layer 1·2·3 이 표시되는 동안 게스트 vCPU 는 pause 상태.
디버그 콘솔(`UI_MODE_CONSOLE`)은 [../debug/DESIGN-DEBUG-PIVOT.md](../debug/DESIGN-DEBUG-PIVOT.md) 기둥 2.

---

## 렌더 타겟: 비디오 파이프라인 mux

하이퍼바이저 UI 는 **게스트 화면과 동일한 비디오 파이프라인을 거쳐 출력된다**.  Vintage POST 화면도 같은 파이프라인을 탄다 — 따로 그리는 경로가 없다.  목적:

1. 미감 일관성 — 게스트 VGA · 하이퍼바이저 UI · 부팅 화면이 물리적으로 같은 "화면"에 떠 있다는 느낌.
2. 사용자 화면 설정 (integer scaling · 최대화면 · 원본 · CRT 필터 등) 이 UI · 부팅 화면 모두에 **자동으로** 동일 적용.  부팅 화면 → 게스트 전환 시 화면 모드가 바뀌어 보이는 일 없음.  (그래서 화면 설정이 사는 머신 폴더는 첫 렌더 전에 마운트돼 있어야 한다.)

### 파이프라인

```
guest VRAM ─► VGA 래스터라이저 ─┐
                               ├─► [mux] ─► 픽셀 프레임 ─► 포스트FX ─► 호스트 디스플레이 (DRM / SDL)
하이퍼바이저 캔버스 ────────────┘
```

- **하이퍼바이저 캔버스** (`hypervisor_surface`): **720×400 × 32bpp 고정** 버퍼. 근거 = 9×16 VGA 폰트 × 80×25 격자 = AMI BIOS Setup 실해상도 (1990s 중/후반 시기 고증).
- **게스트 캔버스** (`guest_surface`): **1600×1200 × 32bpp 고정** 버퍼. 근거 = `VBE_DISPI_MAX` 와 동기화, 1990s 말 최상급 CRT (Sony Trinitron GDM-F500 등) 실효 상한. 게스트 논리 해상도는 이 박스의 (0,0) 부터 `used_w × used_h` 영역에만 쓰임.
- **mux/합성 시점**: compositor 가 두 surface + active layer 상태를 받아 출력 surface 를 조립.
- **포스트FX**: integer scale + 중앙 정렬 + CRT/AA 필터 (CPU `src/render/postfx.c` 또는 GL `gl_postfx.c`). compositor 출력을 받아 호스트 디스플레이로 낸다 (표시 리듬은 [../platform/DESIGN-LINUX-KVM-PIVOT.md](../platform/DESIGN-LINUX-KVM-PIVOT.md) §5.4.1).
- **dirty/used tracking**: 두 surface 모두 `dirty_rect` + `used_rect` 를 유지. compositor/postfx 는 dirty ∩ used 만 처리 (`surface_t` 필수 필드).

### 주요 속성

- **게스트 VGA 버퍼를 건드리지 않음**. pause 시 snapshot/restore 불필요. 메뉴 활성 중에도 게스트 VRAM 은 무결.
- **게스트 비디오 모드와 무관**. 게스트가 Mode 13h (320×200) 이든 VESA 1024×768 이든, 하이퍼바이저 캔버스는 720×400 고정.
- **VGA 텍스트 버퍼 자체는 재사용하지 않음**. 재사용하는 것은 VGA 래스터라이저의 **폰트·속성 해석 로직**뿐 — 우리 캔버스에 글자 찍을 때 9×16 VGA 폰트와 CGA 16색 팔레트를 쓰면 미감이 게스트 텍스트 모드와 일치한다.
- **픽셀 캔버스**라 그래픽 요소 (스냅샷 썸네일, 로고) 를 섞을 수 있다.

### 렌더 driver: phase 별 분기

파이프라인 (compositor + postfx + fb_flush) 자체는 순수 동기 — 타이머 의존성 없음.  Driver 만 phase 별로 분기한다: 타이머 인프라가 살기 전에는 상태 변화 시점의 동기 호출(`present_now()`), 그 이후엔 present 워커.  같은 화면이 양 phase 에서 같은 결과로 출력된다.

### 기본 텍스트 해상도

- 캔버스 720×400, 폰트 9×16 → **80×25 문자 격자 (확정)**.
- 80×50 대안 기각: 폰트 9×8 압축으로 미감 저하. 리스트 길이 부족은 Turbo Vision 관례대로 스크롤로 해결.

### 글꼴 — CP437 + Unifont (2026-11-16)

- 문자열은 UTF-8.  ASCII 와 CP437 에 대응이 있는 글자 (상자 선 · 화살표 · `·` 등) 는 지금처럼 VGA 8×16 (`vgafont16`) —
  BIOS Setup 모양을 지킨다.  그 밖의 BMP 는 **GNU Unifont 17.0.05** (`third_party/unifont`, OFL 1.1 / GPLv2+ 폰트 예외 이중
  라이선스) — 8×16 은 1 칸, 16×16 (한글 · CJK · 가나 · 전각) 은 **2 칸** (18 px 에 16 px 가운데).  결합 문자는 0 칸 (앞 칸에
  겹침), 분해형 한글 (NFD — macOS 가 쓴 파일 이름) 은 읽을 때 음절로 합친다 (`ui_next_cp`).  BMP 밖 · 글리프 없음 = `?`.
- 폭이 걸린 계산은 모두 칸 기준: `ui_strwidth_cells` · `ui_utf8_fit` (글자를 쪼개지 않는 자르기) · Host Log 의 줄 바꿈 ·
  커서 · 선택 (전각이 줄 끝에 걸리면 통째로 다음 줄) · Picker 목록 · 경로 · Setup 값 칸 · 팝업.
- 폰트 표는 빌드 때 `tools/gen-unifont.py` 가 `build/unifont_gen.c` 로 (글리프 57,086 · 약 1.9 MB).
- 머신 폴더 디렉터리 항목 이름 = `meta_dirent_t.name` 256 바이트 (긴 이름 · UTF-8).  Picker 의 머신 폴더 줄은 «Machine Folder [라벨] 크기».

---

## 핫키

### 메뉴 핫키 (기본 `Ctrl+Alt+Pause` — 바꿀 수 있음)

```
Ctrl + Alt + Pause    ← 메뉴 (Open Menu · INI 키 `menu`) 의 설치 기본값
```

(2026-11-18 사용자) 고정 핫키는 없다.  메뉴 핫키도 Hotkey Bindings 의 General 첫 줄에서 바꾸거나 풀 수 있다 — Pause 키가
없는 키보드가 있고, 회복 경로는 POST 중 `Del` (늘 Setup) 이 이미 쥐고 있기 때문이다.  Pause 키 유무 자동 감지는 하지 않는다:
evdev 의 키 능력 비트는 실제 자판이 아니라 기술자 (descriptor) 를 따른다 (AT 자판·USB HID 자판은 물론 마우스의 «Keyboard»
인터페이스도 KEY_PAUSE 를 낸다 — 11-18 이 PC 의 G502 에서 확인).  전환 창의 `Ctrl+Alt+Home` (베어메탈 · [DESIGN-MULTI-MACHINE.md](DESIGN-MULTI-MACHINE.md) §3) · 디버그 콘솔의 `Ctrl+Alt+B` · 전원 끄기의 `Ctrl+Alt+End` (디버그 빌드에만) 도 고정이 아니라 바꿀 수 있는 **기본값**이다
(DESIGN-SETUP-LAYOUT.md §3.7).  디버그 빌드 전용 계측 chord (`Ctrl+Alt+L` 로그 덤프 · `Ctrl+Alt+A` 동결 번들) 는 제품
빌드에 없으므로 이 정책 밖이다.

### POST 진입 전용

```
Del                   ← 전통적 BIOS Setup 진입 키
```

POST 화면에 `Press DEL to enter Setup` 힌트 동반. `Del` 은 POST 중에만 동작하며 런타임엔 게스트로 그대로 전달.

### 사용자 커스텀 바인딩

Tools 탭 → Hotkey Bindings 에서 바꾼다.  메뉴 핫키도 같은 행 하나다.

**편집 모델 — inline 캡처 (staging + Enter commit)**. 행에서 Enter → 그 행의 value 셀이 캡처 모드로 진입. 진입 시 현재 binding 이 buffer 에 preload (date/time 편집기 같은 결) — 바로 Enter 누르면 같은 값 그대로 commit (관찰상 무변화).

**시각 규칙** (inverted = commit 후보, non-inverted = "modifier 만 들고 아직 chord 미입력"):
- `mods != 0 && session 안에서 chord staging 아직 안 됨` → live preview `[Ctrl+_]` non-inverted
- chord staging 직후 (modifier 들고 있어도) → `[Ctrl+G]` inverted 즉시
- mods 떼고 has_buffer → buffer inverted
- mods==0 && !has_buffer → `[ ]` 1-cell 공백 inverted

`session_committed` 플래그가 "현재 modifier-hold 세션에서 chord 가 staged 됐는가" 추적: chord staging 시 TRUE, modifier 전부 떼면 (`mods_live==0` 전이) 자동 FALSE.  덕분에 `Ctrl+G` 누른 즉시 inverted 로 피드백 + modifier 만 잠깐 눌렀다 떼는 케이스는 live preview → buffer/blank 자연 복귀가 양립.

**입력 전이**:
- modifier 누름/뗌은 buffer 안 건드림 — 잠깐 눌렀다 떼면 화면이 live preview → buffer 로 자연 복귀
- 유효 chord (Ctrl/Alt 포함 + 일반 키) 가 staging 되어야 buffer 덮어쓰기 (= 새 값 교체)
- Del (modifier 없이) → buffer 비움. commit 은 추가 Enter 필요. modifier+Del (Ctrl+Del 등) 은 보통 chord 후보로 staging
- Enter (modifier 없이) → buffer 그대로 commit. 빈 buffer commit = unbind. modifier+Enter (Ctrl+Enter 등) 는 보통 chord 후보로 staging

**정책**:
- Ctrl 또는 Alt 중 최소 하나는 필수 (modifier 없는 키는 게스트 입력을 가로채므로 차단).  staging 시점에 거부 toast (`Need Ctrl or Alt`).
- 미지 키 — `Unsupported key` toast, staging 시점 거부.
- 다른 user action 과 chord 가 겹치면 commit 시 **자동 swap** — 그 action 이 이전에 갖고 있던 바인딩으로 교환 (unbound 였으면 그쪽이 unbound 가 됨).  swap 알림 toast 없음 (값 셀 두 곳 변화가 피드백).
- 성공 commit toast 없음 — 값 셀 변화 자체가 피드백.  토스트는 거부 사유 3종만.

**저장**: commit / clear 시점에 즉시 디스크 영속 (`setup_cfg_set_hotkeys_live`). Save & Exit 안 거침. Display / Debug Output 과 같은 라이브 패턴.

**디스패치**: `input_router::check_hotkeys()` 가 매 kbd notify 마다 전 action (`hotkey_actions[]` · DESIGN-SETUP-LAYOUT.md §3.7 — 7 분류 48 개) 을 순회. 각 binding (`setup_cfg_hotkey` — `(auto)` 는 사용자 선호 층에서 풀림) 의 (mods, key) 가 현재 held 상태와 일치하면 rising edge 에서 액션 핸들러 호출.  §hk-grace: Ctrl+Alt+키 를 다 못 싣는 키보드 (매트릭스가 셋 중 하나를 떨어뜨림) 때문에, 키가 눌리기 직전 `HOTKEY_GRACE_MS` (기본 80) 안에 뗀 Ctrl/Alt 도 다른 하나가 눌려 있으면 친다.

**디스패치 게이트**: user-binding hotkey 는 `mode == RUNNING || mode == PAUSED_NO_UI` 일 때만 fire. host UI 활성 중 (ACTIVE / SETUP / SNAPSHOT / SCREENSHOT / Layer 3) 에서는 dispatch skip — 모든 액션이 게스트 활성 시점에만 의미 있고, 특히 hotkey 편집 모달 안에서 기존 chord 누르면 그 chord 의 binding 이 발동하는 게 가장 치명적. chord prev 추적은 mode 무관 항상 갱신 (안 그러면 host UI 안에서 held 상태로 RUNNING 복귀 시 spurious edge 발동). 예외 = **호스트 수준 동작** (§hk-hostui · 2026-12-01 사용자) — 메뉴 (`menu`) · Release Mouse (`mouse_release`) · Full Screen (`fullscreen`) 은 mode 무관 (Setup 등 호스트 화면에서도) 동작하되, Setup 이 chord 를 캡처하는 동안엔 발동하지 않는다 (그 chord 자체를 다시 바인딩할 수 있게).

**액션별 동작**:
- `SNAPSHOT_MGR` / `OPEN_GALLERY`: RUNNING/PAUSED_NO_UI → SNAPSHOT/SCREENSHOT direct (Layer 1 건너뜀). Esc/hotkey 종료 시 prev_non_active_mode 로 복귀.
- `QUICK_SAVE` / `QUICK_LOAD`: `ui_snapshot_quick_save/load()` 직접 호출.
- `TAKE_SHOT`: 현재 composite_surface 캡처 (Layer 1 menu Screen Capture 와 같은 경로).

### POST/런타임 통합 원칙

메뉴 핫키 (기본 `Ctrl+Alt+Pause`) 는 POST 중엔 Setup 진입, 런타임엔 오버레이 박스 소환으로 동일하게 동작한다. 사용자 모델은 하나: "이걸 누르면 하이퍼바이저가 나온다."

### 입력 라우팅 원칙

키보드 인터럽트는 **게스트에 도달하기 전 호스트 하이퍼바이저가 먼저 판정**한다. 따라서 게스트가 INT 9 핸들러를 어떻게 재정의하든, 키보드 드라이버가 어떤 상태에 있든 호스트 핫키는 반드시 동작한다. 사용자 misconfiguration (메뉴 핫키를 풀었거나 잊음) 의 회복 경로는 POST 중 `Del` 이다.

---

## Layer 1: 런타임 오버레이 박스

런타임 중 핫키 누름 → 게스트 즉시 pause → 다음 박스가 게스트 화면 위에 중앙 합성:

```
Continue
Pause
────────────────────
Media & USB...
Display...
Performance...
────────────────────
Screen Capture
Start Video Capture
Snapshot...
────────────────────
OS Adapter Setup
```

메뉴에는 «지금 하는 일» 만 둔다 — 저장된 기본값의 관리는 Setup 쪽 (2026-12-27 사용자).  메뉴에서 연 상자는 Esc 로 이 메뉴에 돌아오고, 핫키로 연 것은
게스트로 간다.  게스트 화면이 세로 320 줄일 수 있어 상자는 항목 15 줄까지만 커지고 그 뒤는 스크롤한다 (`MENU_VIS`).

(`ui.c` `layer1_items`.  같은 상자에 핫키의 퀵 메뉴 — Performance · Display · Media — 도 뜬다: DESIGN-SETUP-LAYOUT.md §3.7.)

### 항목 의미 모델

게스트 run 상태와 메뉴 표시 상태는 직교한다:

| 항목 | 메뉴 상태 | 게스트 상태 |
|------|-----------|-------------|
| Continue | 닫힘 | Running |
| Pause | 닫힘 | Paused (+ 화면 모서리 `[PAUSED]` 인디케이터) |
| Resume (Pause 대신 표시됨, Paused 일 때) | 닫힘 | Running |
| Screen Capture | 유지 | 유지, 하단 토스트 "Saved: …" |
| Start / Stop Video Capture | 닫힘 (게스트로 돌아가 찍음) | Running ([DESIGN-VIDEO-CAPTURE.md](DESIGN-VIDEO-CAPTURE.md) §7.1) |
| Snapshot... | 풀스크린 Snapshot Manager 로 전환 | 유지 |
| Media & USB... (USB 포트가 없는 머신 · 박스 러너에서는 Media...) | 같은 자리의 상자로 바뀜: 드라이브마다 한 줄 (Enter = 바꾸기 · Del 또는 [x] = 꺼내기) · 지금 꽂힌 USB 디스크마다 한 줄 (Enter = 게스트에 넘기기 / 되찾기 — DESIGN-P4-CLASS U8a) | 고르면 Running |
| Display... · Performance... | 핫키의 퀵 메뉴와 같은 상자 | 고르면 Running |
| OS Adapter Setup | Layer 2 진입 | Paused 유지 |

### 시각 규칙

- 더블라인 박스 (최상위 대화 표시용).
- 배경 디밍 **없음** — 실기 BIOS 팝업이 그렇듯 박스 자체가 불투명이고 나머지는 원본 그대로.
- 그림자는 오른쪽·아래 1칸 character-cell shadow.

---

## Layer 2: OS Adapter Setup

풀스크린 탭형 BIOS Setup Utility. 상단 탭 바 + 좌측 항목 리스트 + 우측 상세/헬프 패널 + 하단 F-key 힌트 (전형적 AMI 스타일).

### 탭 로스터

> 탭 구성 · 항목 배치 · 라이브/재부팅 항목의 정본 = [DESIGN-SETUP-LAYOUT.md](DESIGN-SETUP-LAYOUT.md).  아래는 개요 (`ui_setup.c` `tabs` · 각 `*_items`).

```
Main | Machine | Devices | Boot | Tools | Save & Exit
```

| 탭 | 내용 |
|---|---|
| **Main** | Version Information · System Date & Time + «OS Adapter Settings» (▶ Execution Engine · ▶ Host Displays · ▶ Host Audio · ▶ Host USB) |
| **Machine** | Machine Class + ▶ Board & BIOS · ▶ Processor & Memory · ▶ Integrated Peripherals · ▶ Storage Controllers · ▶ PCI Configuration · ▶ Power Management |
| **Devices** | 게스트 장치 — Storage / Display / Audio / Network / Serial Port / Parallel Port / PS/2 Configuration (+ 머신에 따라 USB Configuration · Host Connection) |
| **Boot** | Boot Priority (1st–3rd Boot Device) · Setup Timeout · POST Screen (Style + ▶ Settings) |
| **Tools** | 하이퍼바이저 고유 기능 (아래 섹션) |
| **Save & Exit** | Save Changes and Reset · Save Changes and Exit · Exit Without Saving · Load Setup Defaults · Discard Changes |

### 포함하지 않는 탭

- **Chipset** — 칩셋은 머신 클래스가 정하고 Machine 탭에 읽기 전용으로 보인다.
- **Security** · **PC Health / Hardware Monitor** — VM 에서 의미 없음.

### 종료 관례

`Save & Exit` 의 옵션은 "세션 중 누적된 설정 변경" 과 "vCPU 재개 · 리셋" 을 조합한 결과다. 메뉴 핫키 진입 / `Esc` 종료 경로와 의미적으로 구분되며, 재부팅 항목은 Save 를 거쳐야 디스크에 기록된다 — 라이브 항목 (마젠타) 은 바꾸는 즉시 기록 (DESIGN-SETUP-LAYOUT.md §5).

---

## Layer 3: Tools 탭 엔트리와 "앱 vs 설정" 분리

Tools 탭 내부 항목은 두 종류로 나뉜다:

Tools 탭 = `Diagnostics` · `Snapshots` · `Screenshots` · `Video Capture` · `Hotkey Bindings` 서브폼 + `About` (`src/ui/ui_setup.c` `tools_items` — 첫 화면은 하위 페이지만).  핫키는 Snapshots · Screenshots · Video Capture 를 한 분류 «Snapshot, Screenshot & Video» 의 세 소제목으로 묶는다 (2026-11-22 사용자).

| 엔트리 | 종류 | 동작 |
|---|---|---|
| Diagnostics ▶ View Host Log | **App** | Layer 3.  게스트가 디버그 포트 (0xE9 / 0x402) 로 흘리는 바이트 + 하이퍼바이저 로그 |
| Diagnostics ▶ View Execution State | **App** | Layer 3 |
| Diagnostics ▶ View Memory | **App** | Layer 3 |
| Diagnostics ▶ Debug Port (0xE9 · 0x402) · Output Target | **Setting** | 폼 편집 (라이브) — 포트 enable · 출력 = Host Log 뷰어 / 표준 출력 (Stdout · 개발용 — 설치된 PC 에서는 `console=ttynull` 이라 아무 데도 안 나가므로 고를 수 없고, `com1` 이 저장돼 있어도 Host Log 에 남는다 (`serial_hw_tx_nowhere`) · ini 값은 `com1` 그대로) |
| Snapshots ▶ Manage Snapshots | **App** | Layer 3 Snapshot Manager |
| Snapshots ▶ File Name · Folder | 표시 | `<name>.SNP` · `SNAPSHOT/` (읽기 전용 · 스냅샷 이름 = 파일 이름) |
| Screenshots ▶ Open Screenshot Gallery | **App** | Layer 3 갤러리 |
| Screenshots ▶ File Name · Folder | 표시 | `SHOT###.PNG` · `SCREENSHOT/` (읽기 전용) |
| Video Capture ▶ 동영상 설정 | **Setting** | 폼 편집 (라이브 · [DESIGN-VIDEO-CAPTURE.md](DESIGN-VIDEO-CAPTURE.md) §3) |
| Video Capture ▶ Open Video Folder… | **App** | Layer 3 갤러리의 영상 모드 |
| Input & Output Macro ▶ Run Macros | **Setting** | 폼 편집 (라이브) |
| Input & Output Macro ▶ Open Macro Editor | **App** | Layer 3 매크로 앱 — 스크립트 편집기 (화면에서 집어 오는 생성 헬퍼 포함) · 규칙 · 매크로 로그 ([DESIGN-MACRO.md](DESIGN-MACRO.md) §11 · 설계) |
| Hotkey Bindings | **Setting** | 폼 편집 |
| About | **Setting (dialog)** | 박스 다이얼로그 |

### 분리 규칙

- **"내용을 본다" (inspection) → 앱 스타일** (풀스크린 Layer 3)
- **"값을 설정한다" (configuration) → 폼 스타일** (Layer 2 내부)

### 근거

BIOS Setup UI 는 폼 인터페이스다 (라벨-값 대응, 항목별 help). 로그 뷰어·disasm 은 문서 읽기 인터페이스가 필요하다 (넓은 텍스트 영역, 빠른 스크롤, 검색). 두 UI 방언을 한 틀에 섞으면 둘 다 나빠진다. 역사적으로도 1990년대 DOS 사용자는 설정은 CMOS Setup 에서, 로그/코드 조회는 LIST·DEBUG·Turbo Vision IDE 같은 별도 풀스크린 앱에서 했다 — 이 전통을 계승한다.

---

## 풀스크린 DOS 앱 Shell (Layer 3)

Turbo Vision 기반 90년대 DOS 앱 (Turbo Pascal 7 IDE, Borland C++ IDE, MS-DOS EDIT, MS-DOS 6 HELP) 의 공통 쉘을 재사용한다.

```
 F_ile  V_iew  S_earch                           App Title
╔════════════════════════════════════════════════════════╗
║                                                        ║
║                 콘텐츠 영역                            ║
║                                                        ║
╚════════════════════════════════════════════════════════╝
 F1 Help  F3 Find  F5 Refresh  Alt-X Exit               
```

### 쉘 규칙

- **상단 메뉴바**: 핫키 글자 한 자를 다른 색으로 하이라이트 (Turbo Vision 관례).
- **하단 상태라인**: 현재 컨텍스트의 F-key 힌트.
- **종료 키**: `Esc` 와 `Alt-X` 둘 다 허용. 상태라인엔 `Alt-X Exit` 로 명시.
- **공통 shell 하나**, 각 앱은 콘텐츠 영역 + 메뉴바 항목 + F-key 힌트만 공급.

### App: Host Log

호스트 로그 sink (`serial_print` 누적) 의 스크롤 뷰.  콘텐츠 출처: guest 가
debug port 0xE9 / 0x402 로 보내는 바이트 + 하이퍼바이저 자체 로그 + 베어메탈은 리눅스 커널의 줄 (`host/kmsg.c`: 도는 동안의 경고 ·
오류 모두와 화면에 관한 줄 · 컴퓨터가 켜질 때의 것은 처음 뜬 프로그램의 로그에만, 나머지는 어디 있는지 한 줄).

```
 E_dit  V_iew  S_earch                                               Host Log
╔═All═══════════════════════════════════════════════════════════════4521 / 9883╗
║xhci port 0 reset complete                                                  ▲
║[pic] mask=0xfb                                                             ▒
║[vmexit] cr_access write CR0                                                ▒
║panic: invalid descriptor                                                   ▓
║[dos] freadbuf eof that wraps onto a second visual row because the line is  ▒
║longer than 78 cells and continuation rows flush to the left wall too       ▒
║...                                                                         ▼
╚══════════════════════════════════════════════════════════════════════════════╝
 F1 Help  F10 Menu  F3 Find  C Clear  X Export                       Esc Exit
```

- 상단 보더 좌측 `═<filter>═` = **source filter** — View 메뉴에서 All ·
  UDOS · 0xE9 · 0x402 · Macro · Kernel 을 고른다 (비매칭 라인은 통째로 숨김).
  우측 `X / Y` 는 라인 카운터 (현재 visual row 가 속한 log 라인 번호 /
  총 log 라인 수) — snapshot/screenshot 패널과 동일 컨벤션 (좌우 끝 공백
  없이 `═` 와 직접 butt, 색 라이트 시안).  내부 status row + divider
  없음 — 본문 21줄 확보.
- **source 식별은 본문 텍스트 색 톤으로만** — UDOS (하이퍼바이저 자체)
  기본 text, 0xE9 (guest debug port) 시안, 0x402 (guest debug port) 라이트
  그린.  매크로 노랑, 커널 주황.  두 debug port 는 같은 계열 채도로 묶어 시각 그룹화.  라벨은
  뺀 형태 — 본문 78 cell 풀폭 확보.
- **자동 줄바꿈**: 78 cell 을 넘는 라인은 다음 visual row 로 이어진다
  (좌측 벽 flush).  스크롤·네비게이션·스크롤바 모두 visual row 단위로 동작.
- **스크롤바**: 우측 col 79 (오른쪽 `║` 자리) 에 ▲ / trough ▒ / thumb ▓ /
  ▼.  thumb 크기 = trough × VIS_ROWS / v_count, 위치는 scroll_top 비율.
  내용이 화면에 다 들어가면 thumb 가 trough 전체를 채움.
- 버퍼 수명: **VM 전원 사이클 동안 유지** (게스트 reboot 시 유지, OS Adapter
  자체 종료 시 증발).  영속화는 사용자 명시적 Export.
- 키: PgUp/PgDn/Home/End/↑↓ 캐럿 이동 (visual row 단위, Shift= selection 확장),
  Ctrl+Home/End 문서 끝, Ctrl+A 전체 선택, F3 / Shift+F3 Find / Find Backward,
  N / Shift+N Find Next / Previous, C Clear, X Export, F10 메뉴.
- 로그는 앱 진입 시점 snapshot 으로 frozen — Refresh 없음.  Setup 이 게스트를
  일시정지시킨 후 진입하므로 앱 안에서 새 로그 거의 발생 안 함.  필요 시
  앱을 나갔다 다시 들어오면 fresh snapshot.

### App: Execution State

좌측 disassembly · 우상 레지스터 · 우하 스택의 삼분할.  실행 제어 없음
(아래 "디버거 posture" 참조).

```
 E_dit  G_o     [Edit Mode]                          Execution State
╔══════════════════════════════════════════════════════════════════════════════╗
║ 029E:0000  CD 13           INT  13h           ║ Mode: 16-bit Real            ║
║ 029E:0002  EB FE           JMP  $-2           ║                              ║
║ 029E:0004  90              NOP                ║ AX=0000  BX=0000             ║
║▶029E:0005  B4 02           MOV  AH, 02h       ║ CX=0000  DX=0080             ║
║ 029E:0007  CD 13           INT  13h           ║ SI=7C00  DI=0000             ║
║▶029E:0009  73 0A           JNC  +0A           ║ BP=0000  SP=1FF8             ║
║ 029E:000B  ...                                ║ CS=029E  IP=0005             ║
║ ...                                           ║ DS=029E  ES=029E             ║
║                                               ║ SS=029E                      ║
║                                               ║ FLAGS  --PA--Z--C            ║
║                                               ╠══════════════════════════════║
║                                               ║ SS:SP  029E:1FF8             ║
║                                               ║                              ║
║                                               ║ 1FF8: 0102                   ║
║                                               ║ 1FFA: 029E                   ║
║                                               ║ 1FFC: 0000                   ║
║                                               ║ 1FFE: F000                   ║
║                                               ║ ...                          ║
╚══════════════════════════════════════════════════════════════════════════════╝
 F1 Help  F10 Menu  G Goto  F2 Edit                                Esc Exit
```

#### Display

- 모드 = `CR0.PE` + `CS.D` 자동 판정, 우측 첫 줄에 `Mode: 16-bit Real` /
  `16-bit Protected` / `32-bit Protected`.
- 32-bit 모드에선 `EAX=00000000` 형식으로 한 줄당 2 reg (`EAX  EBX` /
  `ECX  EDX` …).  segment register 는 selector hex 만 (`CS=001B`),
  descriptor 의 base/limit/flags 는 노출 안 함.
- FLAGS = `OF DF IF TF SF ZF AF PF CF` 9 비트, set 만 글자, clear 는 `-`.
- Stack 단위는 모드 자동: 16-bit = word (4 nibble), 32-bit = dword
  (8 nibble).  사용자 토글 없음.

#### Disasm pane: 두 ▶ marker

- **빨간 ▶** = 현재 IP 줄 (고정).
- **시안 ▶** = 사용자 cursor (이동 가능).  진입 / F5 / Goto 직후엔 IP
  행과 겹쳐서 노란 ▶.
- 두 marker 가 같은 행이면 **노란 ▶** (red + cyan 보색 의미).
- ↑↓ = cursor 이동, edge 에서 view 스크롤.  PgUp/PgDn = 20행 점프
  (한 줄 overlap).
- Backward 스크롤 = forward history pop → 실패 시 realign 휴리스틱
  (s = 1..15 중 view_start-s 에서 forward decode 길이 == s 인 가장 큰
  s 채택) → 실패 시 byte-level (-1, 다음 ↑ 몇 번에 자연 재정렬).
- 명령 길이가 5 byte 이상이면 첫 3 byte + `..` 로 표시 (4 슬롯 × 3 cell
  폭 고정).

#### Edit: 두 단계 모델

`F2` 토글로 Edit Mode 진입.  변경분은 즉시 vCPU 에 commit (저장 보류 아님)
— Undo 스택이 안전망 역할.

- **Level 1 — 필드 nav**: 화살표로 셀 간 이동, 현재 셀 전체 width 가 빨간
  bg + 흰 fg 로 highlight.
- **Level 2 — cell-edit (Enter 로 진입)**: 셀 안 한 자리만 cyan bg + black
  fg overlay (필드 highlight 위에).  
  - hex 셀: 0-9 a-f 입력 = 현재 자리 write + 다음 자리로 advance (마지막
    자리에서 클램프).  ←/→ = nibble 위치 이동.  ↑/↓ = 현재 nibble 을
    mod 16 회전 (자리 위치에 따라 ±1/±0x10/±0x100... 효과).
  - FLAGS 비트 셀: 0/1 = clear/set.  ↑/↓ = 토글.
  - `Enter` 또는 `Esc` = Level 1 복귀 (트랜잭션 종료).
  - `Ctrl+Z` = 현재 트랜잭션 abort (orig 복원 + Level 1 복귀, undo entry
    안 쌓음).

편집 대상 셀 = GP regs / 세그먼트 selector / IP / FLAGS 각 비트 / **Stack
8 슬롯** (SS:SP 메모리 직접 쓰기, `view_snap` 의 SS:SP 기준 좌표).

#### Undo: 트랜잭션 단위

`Ctrl+Z` (Edit 메뉴의 Undo 항목과 동치) = cell-edit 트랜잭션 한 묶음 pop.
**중간의 개별 nibble write / spin / toggle 은 한 entry**, 통째로 복원.
- 트랜잭션 시작 = cell-edit 진입 시 셀 전체 값 캡처
- 트랜잭션 종료 = 변경됐으면 push (변경 없으면 push 안 함)
- 한도 512 entry, 도달 시 가장 오래된 것 FIFO drop

Discard All (Edit 메뉴) = 스택 전체 reverse-pop.

#### View freeze: disasm/stack pane

- 좌측 disasm 와 우하단 stack 은 `view_snap` (frozen) 기반 — cell-edit 중에는
  IP/CS/SS/SP 셀을 편집해도 좌표 안 흔들림 (regs 패널만 라이브 반영).
- 매 cell-edit 종료 시점에 view_snap = snap 동기화.
  - IP/CS 변경됐으면 disasm view_start 를 새 IP 로 점프 + cursor 0행
    + history clear (= F5 와 동일 효과)
  - 그 외 변경은 view_snap 만 sync — 사용자의 disasm 스크롤 위치 보존,
    stack 패널 주소 좌표만 새 SS:SP 반영
- Undo 도 같은 sync 호출 → IP/SP 복원이 disasm/stack 에 반영됨.

#### Goto Address modal (G)

`G` 또는 Go 메뉴 → 중앙 40×8 박스.  현재 cursor 가 가리키는 linear 주소
prefill.

- 16-bit 모드: `seg:off` 두 필드 4 nibble.  Tab 으로 필드 토글.  좌/우
  화살표가 필드 끝에서 인접 필드로 cross.
- 32-bit 모드: linear 한 필드 8 nibble.
- Hex digit 입력만, fixed-width.  Enter = view_start 점프 + cursor 0행 +
  history clear (= F5 임의 주소 버전).  Esc / 우클릭 = dismiss.
- IP 는 안 건드림 — 사용자가 코드 인스펙션 용도.

#### 메뉴 (F10 / 라벨 클릭) — 2 카테고리, cascade 없음

- **Edit** = Edit Mode (F2), Undo (Ctrl+Z), Discard All
- **Go** = Jump to IP (F5), Goto Address... (G)

#### 키 / 마우스 요약

- **View mode**: ↑↓ disasm cursor 한 줄 (edge 스크롤), PgUp/PgDn 20행
  점프, G Goto modal, F5 Jump to IP, F2 Edit 진입, F10 / E / G 메뉴,
  Esc / 우클릭 = App exit (변경 있으면 confirm modal).
- **Edit Level 1**: ←→↑↓ 셀 간 이동, Enter 셀-편집 진입, F2 Edit 종료,
  Esc / 우클릭 = 한 단계 back-out (= Edit 종료, modal 없음).
- **Edit Level 2**: hex 디지트 / 0-1 (FLAGS) write, ←→ nibble 이동, ↑↓
  nibble spin (hex) / 토글 (FLAGS), Enter / Esc / 우클릭 = Level 1 복귀,
  Ctrl+Z = abort.

#### App exit modal

`Esc` / 우클릭 / `Alt-X` 가 view mode 에서 발생 + undo 스택 비어있지 않으면
`Apply changes before exit?` 3-way modal:
- **Apply** = 변경 유지 + Layer 3 pop (undo 스택 drop)
- **Discard** = undo_all + Layer 3 pop
- **Cancel** = Layer 3 머무름

편집 모드 토글 (F2 off / Level 1 Esc) 에서는 modal 안 띄움 — 변경분은 vCPU
에 이미 적용된 상태고, Apply/Discard 결정은 "앱 종료 직전" 시점에서만 의미.

스코프 밖: Protected mode descriptor 상세 (base/limit/flags, CR·DR, LDTR/TR) —
selector hex 만 보인다.

### App: Memory Viewer

세그먼트:오프셋 또는 선형 주소 입력으로 이동.  좌측 hex, 우측 ASCII.  한
줄당 16 byte.  Tab 으로 hex/ASCII 컬럼 커서 포커스 전환.  기본 read-only,
`F2` 로 edit mode 토글 (default 무영향 가드 — 모르고 누른 키가 게스트
상태를 바꾸지 않게 명시적 진입 필요).

```
 E_dit  S_earch   V_iew                                           Memory Viewer
╔══════════════════════════════════════════════════════════════════════════════╗
║ 029E:0000  CD 13 EB FE 00 00 00 00 00 00 00 00 00 00 00 00  Í.ëþ............ ║
║ 029E:0010  B4 02 CD 13 73 0A 90 90 50 53 51 52 06 1E E8 7B  ´.Í.s...PSQR..è{ ║
║ 029E:0020  00 5A 59 5B 58 1F 07 C3 90 90 90 90 90 90 90 90  .ZY[X..Ã........ ║
║ 029E:0030  ...                                                               ║
║ ...                                                                          ║
║ (총 21 줄, 페이지당 336 byte)                                                ║
║                                                                              ║
╚══════════════════════════════════════════════════════════════════════════════╝
 F1 Help  F10 Menu  G Goto  F3 Find  F2 Edit  Tab Hex/Asc              Esc Exit
```

- Goto 입력 형식 자동 감지: `XXXX:YYYY` (real-mode seg:off) /
  `0xNNNNNNNN` (linear hex) / decimal.
- Address 표시 = 행 첫 컬럼.  진입 시 default 가 게스트 mode 따라 결정
  (16-bit Real → `XXXX:YYYY`, 그 외 → linear hex), 이후 `M` 키로 토글.
- 키: ←/→/↑/↓ cursor (byte / row), PgUp/PgDn 페이지, Home/End RAM
  시작·끝, G Goto, F3/Shift+F3 Find (forward/backward modal), N/Shift+N
  Find next/previous (last needle), F2 edit mode 토글, Ctrl+Z Undo,
  Tab 컬럼 토글, M Address 형식 토글, F10 Menu, Esc Exit.
- 마우스: 셀 클릭 = 커서 이동 (HEX cell / gap = 좌측 byte, ASCII cell =
  해당 byte).  메뉴바 라벨 클릭 = dropdown 열기.  우클릭 = Exit (변경
  있으면 confirm 모달).  자체 modal (Goto / Find / Dropdown) 활성 시
  우클릭 = dismiss (Esc 등가).  드래그 / 휠 / 셀렉션 / 클립보드는 미구현.
- Edit mode 시 시각 표시: 메뉴바 가운데 `[Edit Mode]` 빨강 라벨, cursor
  색 빨강.  hex 영역 = `0-9 a-f` 한 nibble씩 (2 nibble 누적 후 byte
  commit + cursor advance), ASCII 영역 = printable ASCII (1 char =
  1 byte commit + advance).  guest RAM 만 쓰기 가능, 미할당 페이지 /
  MMIO 영역은 거부 토스트.
- Edit mode 의 안전망 = **Undo 스택** (`Ctrl+Z`).  매 byte write 직전의
  old_value 가 스택에 push 되어 차례로 복원 가능 (한도 4096 entry,
  도달 시 가장 오래된 entry FIFO drop).  Setup utility 의 Discard
  Changes 와 동치 효과 — Layer 3 진입 동안 vCPU 가 정지 상태라 변경
  시점에 다른 시스템 동작이 끼지 않으므로 즉시 적용 + Undo 스택이
  보류 모델과 사용자 체감상 동일하면서 구현이 단순.
- Exit 시 변경 사항 확인: undo 스택이 비어있지 않은 상태에서 Esc /
  우클릭 / 메뉴바 밖 클릭으로 나가려 하면 `Apply changes before exit?`
  3-way 모달 (`[ Apply ]` `[ Discard ]` `[ Cancel ]`).  Apply = 변경
  유지하고 나감, Discard = 모든 변경 되돌리고 나감, Cancel = 메모리
  뷰어 유지.  핫키 강제 전환은 모달 없이 변경 보존 (모달을 띄울
  event-loop 진입점 없음).

Find 모달:
- HEX / ASCII 두 모드, `Tab` 으로 토글.  진입 시 default 모드 = cursor 의
  column (hex 영역 → HEX, ASCII 영역 → ASCII).  이전 검색 needle 이
  있으면 prefill (모드도).
- HEX 모드 = hex digit + 공백 (시각 구분용).  byte 시퀀스 max 16 byte
  (32 hex char).  ASCII 모드 = printable max 32 byte.
- 진입 키:
  - `F3`        = Forward modal
  - `Shift+F3`  = Backward modal (backward 첫 검색 가능)
  - `n`         = Forward Next (modal 없이 last needle 다음 hit; last 없으면 forward modal)
  - `N`         = Backward Next (last 이전 hit; last 없으면 backward modal)
- miss = "not found" 토스트.  GB+ RAM 도 1~2 초 stall 안에 끝남 (vCPU
  paused 라 race 없음).

메뉴 (F10 / 라벨 클릭) — 3 카테고리, cascade 없음:
- **Edit** = Edit Mode (F2), Undo (Ctrl+Z), Discard All
- **Search** = Find (F3), Find Backward (Shift+F3), Find Next (N), Find
  Previous (Shift+N), Goto (G)
- **View** = Switch to ASCII/HEX Column (Tab), Switch to Linear/Seg:Off
  Address (M) — 동적 라벨, 현재와 반대 모드를 표시

Goto / Find / Dropdown 은 상호배타 — 한 번에 하나만 활성.  M 키 (주소
형식 토글) 은 strip 칸 양보로 메뉴 안에서만 발견됨.

### 디버거 posture: 실행 제어 없음 — 상태 편집은 명시적 가드 뒤

Tools 의 Execution State / Memory Viewer 에는 **실행 제어 기능 (step /
breakpoint) 이 없다**.  엔드유저 용도는 "치명 오류 시 상태 캡처" 가 대부분이고,
실행 제어를 열면 scope 가 폭발한다 (LDTR/TR · CR/DR 편집 등으로 도미노).
레지스터·스택·메모리 편집은 `F2` Edit Mode (기본 read-only) + Undo 스택 뒤에 있다.

---

## 박스 위젯과 알림

### 박스 hierarchy

- **더블라인 `╔═╗`** — top-level (오버레이 메뉴, 확인 다이얼로그, 치명 오류, Insert Media 같은 주요 다이얼로그).
- **싱글라인 `┌─┐`** — 내부 서브다이얼로그 (최상위 박스 안에서 다시 뜨는 sub).

### Severity variant

| 종류 | 테두리/타이틀 색 | 용도 |
|---|---|---|
| Info | 파랑 | 일반 확인·알림 |
| Warning | 노랑 | 주의 필요·되돌릴 수 없는 동작 경고 |
| Fatal | 빨강 | 치명 오류, 복구 불가 |

### 알림 표현 분기

| 사건 성격 | 표현 |
|---|---|
| benign & 자주 (예: 스크린샷 저장, 스냅샷 성공, 경미한 디스크 이벤트) | 하단 상태라인 **토스트** (2~3초 자동 사라짐, 박스 아님) |
| 확인 필요 (예: "이 변경은 되돌릴 수 없습니다") | **Info/Warning 모달 박스** |
| 치명 오류 | **Fatal 모달 박스** |
---

## 파일 선택기 (Insert Media 등)

### 디자인 계통

**Borland Turbo Vision "Open File" 다이얼로그** + **ASUS EZ Flash / MSI M-Flash 볼륨 진입 플로우** 의 합성.

- 외형은 Turbo Vision (Name 필드 + Files/Directories 듀얼 리스트 + OK/Cancel)
- 진입 플로우는 EZ Flash (볼륨 먼저 선택 → 그 안에서 브라우징)

### 공통 레이아웃

```
╔══════ Select Image File ════════════════════════════╗
║  Volume: [USB  — KINGSTON 8GB (FAT32)         ▼]    ║
║  Path:   \IMAGES\                                   ║
║                                                     ║
║  ┌─ Files ─────────────┬─ Directories ─────────┐    ║
║  │ FD14-LIVE.ISO  650M │ [..]                  │    ║
║  │ WIN98-SE.IMG   1.4M │ [ARCHIVE]             │    ║
║  │ ...                 │ ...                   │    ║
║  └─────────────────────┴───────────────────────┘    ║
║                                                     ║
║  Filter: (*) ISO/IMG  ( ) Floppy  ( ) All           ║
║                                                     ║
║            [  OK  ]     [ Cancel ]                  ║
╚═════════════════════════════════════════════════════╝
```

### 호출 컨텍스트별 기본값

| 호출 지점 | 기본 필터 (`ui_picker.h` `PICKER_FILTER_*`) |
|---|---|
| CD-ROM Media | `*.iso;*.cue;*.mds;*.ccd;*.img` |
| Floppy Media | `*.ima;*.img;*.vfd;*.flp` |
| HDD Source ▶ Disk Image File… | `*.img` (디스크 풀에서 열림) |
| 장치 ROM File (DESIGN-SETUP-LAYOUT §3.3.1) | `*.rom;*.bin;*.raw;*.vbi;*.awd;*.ami;*.bio` · 숫자 세 자리 (`0402.001`) |
| POST Logo · Cert Mark | `*.bmp` |
| Monitor Model ▶ EDID File… | `*.bin;*.edid;*.dat;*.raw` |

같은 다이얼로그가 호출 컨텍스트에서 타이틀·기본 필터만 바꿔 재사용된다 (`All` 필터는 늘 고를 수 있다).

### 볼륨 범위

호스트 디스크의 데이터 파티션 (GPT/MBR, FS 를 아는 것 — FAT · ext4 · NTFS, 커널 마운트 경유 `src/fs/posix.c`), ESP, USB 스틱, 머신 폴더 (`meta:`) · 디스크 풀 (`pool:`).  게스트에 패스스루된 디스크의 볼륨은 `[GUEST DISK]` 로 막힌다 ([DESIGN-GUEST-DISK.md](../platform/DESIGN-GUEST-DISK.md)).

---

## 입력: 키보드 + 마우스

### 원칙

- **모든 레이어에서 키보드 완전 조작 가능** — 마우스는 증강 레이어일 뿐 대체 경로가 아님.
- **마우스는 모든 레이어에서 허용** — 오버레이 박스 (Layer 1), Setup 폼 (Layer 2), DOS 앱 (Layer 3), 파일 다이얼로그 전부.

### 커서

- **꽤 큰 retro 커서** — 현대 OS 의 작은 커서 아님.
- 기준 레퍼런스: **Windows 3.0 화살표를 1.2~1.5배 키운 느낌**, 두꺼운 1-bit 외곽 + 흰 속.
- 소스 크기: 18×24 ~ 24×32 픽셀 (하이퍼바이저 캔버스 720×400 기준).
- **가시성**: 하이퍼바이저 UI 활성 중에만 표시. 메뉴 닫히면 즉시 숨김 — 게스트는 자기 마우스 상태 그대로 유지.

### 이벤트 라우팅

하이퍼바이저 UI 활성 시 마우스 이벤트는 게스트 전달 전에 호스트가 가로챈다 (키보드와 동일 원리). 하이퍼바이저가 이벤트를 소비했든 무시했든 게스트로는 전달하지 않는다 — 활성 UI 가 있는 동안 게스트는 pause.

---

## 설정 저장

| 범주 | 저장소 |
|---|---|
| 게스트가 CMOS 로 보는 값 (날짜·시간 오프셋 · setup 바이트) | 머신 폴더 `CMOS.BIN` (가상 CMOS) |
| 부트 순서 | 머신 폴더 `BOOT.INI` |
| 드라이브 배치 | 머신 폴더 `TOPOLOGY.INI` |
| 그 밖의 머신 설정 (장치 · 엔진 · 화면 · 핫키/녹화의 머신 값 …) | 머신 폴더 `SETUP.INI` (`src/config/setup_cfg.c`) |
| 사용자 선호 (핫키 · 녹화 · Pause Dimming) · 컴퓨터 층 | 설치 폴더 `manager/` (DESIGN-SETUP-LAYOUT §4.1 · §4.2) |

라이브 항목은 바꾸는 즉시 디스크에도 기록된다 (Save 와 무관) — [DESIGN-SETUP-LAYOUT.md](DESIGN-SETUP-LAYOUT.md) §5.

가상 CMOS 는 128 B 정도라 핫키 바인딩 하나도 넣기 빠듯 — 설정을 별도 저장소로 분리하는 구조적 근거. 가상 CMOS 는 "게스트에서 보이는 설정"만 담는다.

---

## 결정 요약

| 축 | 결정 |
|---|---|
| 정체성 | 1990년대 AMI BIOS Setup 미감 (VirtualBox 류 아님) |
| 하이퍼바이저 기능 위치 | BIOS Setup 의 `Tools` 탭 (ASUS EZ Flash 패턴) |
| 런타임 진입 | 핫키 → 게스트 pause → 파란 더블라인 오버레이 박스 |
| 풀 Setup | 탭형 AMI 스타일 유틸리티, 6개 탭 (Main/Machine/Devices/Boot/Tools/Save & Exit) |
| hypervisor_surface | 720×400 × 32bpp 고정. 근거: 9×16 × 80×25 = AMI BIOS Setup 실해상도 |
| guest_surface | 1600×1200 × 32bpp 고정. 근거: `VBE_DISPI_MAX` 와 동기화, 1990s 말 최상급 CRT 상한 |
| surface tracking | `dirty_rect` + `used_rect` 필수. compositor/postfx 는 dirty ∩ used 만 처리 |
| 포스트FX 일관성 | 게스트 VGA 와 하이퍼바이저 UI 가 동일 포스트FX 통과 (integer scaling · CRT 필터 등 자동 공유) |
| 텍스트 격자 | 80×25, 9×16 폰트 (확정) |
| 메뉴 핫키 | 기본 `Ctrl+Alt+Pause` (바꾸거나 풀 수 있음 · POST/런타임 통합) — 고정 핫키 없음 |
| POST Setup 진입 | `Del` (POST 전용, 전통적 미감) |
| 입력 라우팅 | 호스트가 게스트보다 먼저 이벤트 판정 (아키텍처 레벨) |
| 파일 선택기 | Turbo Vision "Open File" + EZ Flash 볼륨 진입 플로우 |
| 마우스 | 전 레이어 허용, 꽤 큰 retro 커서 (Windows 3.0 화살표 × 1.2~1.5) |
| Tools 항목 분리 | "내용 보기" → 풀스크린 DOS 앱, "값 설정" → Setup 내부 폼/다이얼로그 |
| DOS 앱 쉘 | Turbo Vision 스타일 (메뉴바 + 콘텐츠 + F-key 상태라인), `Esc`·`Alt-X` 둘 다 종료 |
| 디버거 posture | 실행 제어 없음 (step/breakpoint 없음), 상태 편집은 F2 + Undo 뒤 |
| 박스 계층 | 더블라인 ╔═╗ = top-level, 싱글라인 ┌─┐ = sub |
| 알림 severity | Info(파랑) / Warning(노랑) / Fatal(빨강) |
| 알림 표현 분기 | 자주·benign → 토스트, 확인 필요 → 모달 박스, 치명 → 빨강 모달 |
| 설정 저장 | 게스트가 보는 CMOS → 가상 CMOS, 나머지 머신 설정 → 머신 폴더 INI, 선호·컴퓨터 층 → `manager/` |

