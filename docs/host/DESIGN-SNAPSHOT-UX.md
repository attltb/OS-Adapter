# Snapshot UX — Design Doc

> 스냅샷 **사용자 경험 설계**.  구현 = `src/ui/ui_snapshot.c`.  엔진
> (`src/tools/snapshot.{c,h}` — 모듈 TLV, RLE, guard, round-trip) 의 API ·
> on-disk layout 은 `snapshot.h` 헤더 코멘트, 호스트 주소 규약은
> [../platform/DESIGN-SNAPSHOT-CORRECTNESS.md](../platform/DESIGN-SNAPSHOT-CORRECTNESS.md).

## 목표

호스트 OS 가 보이지 않는 어플라이언스에서, 90s AMI BIOS / Turbo
Vision 미감과 충돌 없이 **여러 스냅샷을 식별·관리할 수 있는 풀스크린
폼**을 제공한다.  UI 진입 시 호스트 디스플레이를 720×400 텍스트 모드로
스위치 (Setup·Layer 3 앱과 동일 패턴), 이탈 시 게스트 모드로 복원.
스크린샷 갤러리 뷰어와 일관된 미감.  미감 충돌이 가장 큰 위험이라 픽셀
콘텐츠 (썸네일) 와 셀 그리드 (외곽/메뉴/리스트) 의 하이브리드 — 90s DOS
표준 — 으로 해소.

진입점은 세 갈래:
- **Layer 1 메뉴 → Snapshot...** (default 진입, 항상 가능)
- **Tools > Snapshots > Manage Snapshots**
  (Setup 안에서 진입)
- **변동 핫키** (Tools > Hotkey Bindings 의 `Open Snapshot Manager` /
  `Quick Save` / `Quick Load` — default 없음, 사용자 등록)

## 불변 — 재논의 금지

- **풀스크린 폼**.  진입 시 720×400 텍스트 모드 스위치, 이탈 시 게스트
  모드로 복원.  Setup·Gallery 와 동일 패턴.  게스트 모드와 무관하게 항상
  fit (320×200 모드 위 모달은 fit 불가능 — 이게 풀스크린화의 직접 동기).
  Setup sub-form 은 아님.
- **리스트 + 디테일 패널**.  좌측 스냅샷 리스트, 우측 썸네일 + 메타데이터
  + 액션 버튼.  단일 카드 캐러셀 기각 — 풀스크린에선 슬롯 한도·썸네일
  사이즈 제약이 모두 사라져 리스트가 "전체 한눈" 우월.
- **셀 박스 + 픽셀 콘텐츠 하이브리드**.  외곽·라벨·메뉴바·핫키 스트립은
  9×16 셀, 썸네일만 픽셀.  90s DOS 정통 (ACDSee for DOS, Norton
  Commander viewer) 패턴.
- **스냅샷 = 항상 채워진 한 단위**.  "빈 슬롯" 개념 없음 — 라벨 식별
  모델에선 번호 보존 필요가 사라져 무의미.  사용자 멘탈 모델 = "스냅샷
  목록".  슬롯 추상화는 코드 내부 구현 디테일.
- **`[+]` 가상 행**.  항상 1개 존재 (기본 위치 = 끝, Move Up/Down 으로 옮길
  수 있다).  Enter → 새 스냅샷 추가 (naming 모달 → save).  0-스냅샷 상태에선
  `[+]` 가 유일 행 + 자동 선택.  `+` 행 위에선 L/S/R/Del noop.
- **스냅샷 = 파일 `SNAPSHOT/<이름>.SNP`** (§snap-name · 2026-11-22 사용자: 스크린샷처럼 파일로 관리).
  이름 = 파일 이름 — Rename 은 파일 이름을 바꾸고, 밖에서 넣거나 이름을 바꾼 `.SNP` 도 다음 진입 때 목록에 나온다.
  이름에 못 쓰는 것: `\ / : * ? " < > |` · 제어 문자 · 앞 공백 · 끝 공백·마침표 · 장치 이름 (CON · COM1 …) ·
  예약 이름 QUICK · HIBERNATE · 대소문자만 다른 같은 이름 (FAT · NTFS 볼륨).  거절하면 이름 상자가 열린 채
  토스트로 까닭을 보인다.  엔진 슬롯은 프로세스 안 손잡이일 뿐 (진입 때 `snapshot_scan` 이 폴더에서 다시
  묶는다) — 그래서 로드는 헤더의 slot_id 를 보지 않는다.
- **스냅샷 한도 = `SNAPSHOT_MAX_SLOTS` (64)** — 고정 배열로 단순 유지한 실용 cap.
- **Quick = engine slot 0 reserved namespace**.  Quick Save/Load 핫키
  전용.  스냅샷 리스트에 비노출 — 의도/lifecycle 이 일반 스냅샷과 분리
  (덮어쓰기 자유, Rename/Delete 의미 없음).  가시 경로 = 메뉴바
  `Quick: <상태>` indicator + Manage > Quick cascade (Save / Load / Clear).
- **종횡비 = 저장 시점 used_rect 그대로**.  텍스트 모드 720×400, VESA
  1024×768 등 그대로.  letterbox 검은 띠가 90s CRT 미감과도 일관.
- **S4 Hibernate 슬롯 (`SNAPSHOT_HIBERNATE_SLOT=3`) 비노출**.  `pm_s4_enter` 가
  쓰고 부팅 때 자동 재개 후 지우는 자동 관리 슬롯이라 사용자가 만지면 wake
  의미가 깨진다.
- **사이즈는 미리 안 안다**.  엔진의 zero-page RLE 압축이 라이브 게스트
  메모리 분포에 의존.  pre-flight 추정은 floor 만 보고 progress 박스가
  사후적으로 같은 역할 수행.
- **부분 파일 잔존 금지**.  ENOSPC / Cancel / 어떤 실패든 `/SNAPSHOT/`
  안에 미완 파일이 남으면 안 됨.  실패 경로는 항상 부분 파일 즉시 삭제
  → 모달 보고.
- **포커스 모델 = TV 정통 + 가로 nav**.  슬롯 리스트 ↔ 액션 버튼 영역
  의 두 focus zone.  버튼은 가로 배치 — ←/→ 가 버튼 간 이동, ↑ 가 LIST
  복귀, ↓ noop.  마우스 전용 버튼 금지 (키보드 접근 보장).  dual-highlight
  (active = bright cyan, passive = light gray).
- **썸네일 = 진입 직전 게스트 surface**.  720×400 스위치 직전 게스트
  framebuffer 를 보관, Save 시 다운스케일 → payload 헤더.  raw RGB
  인코딩 (PNG-in-payload 기각).
- **풀스크린은 풀스크린 폼에만**.  Quick Save/Load 핫키, Layer 1 토스트
  같은 소형 알림은 게스트 모드 위 오버레이 그대로 유지.
- **모든 모달 chrome 일관**.  progress 모달 / naming 모달 / Save·Load·
  Delete confirm 모달 모두 같은 박스 chrome (40×8, body 팔레트 BLUE
  bg, "title" 상단, "Press Esc to Cancel" 하단 힌트 — 확인용 confirm
  류는 ui_modal 의 chrome 사용).  naming → progress 전환은 box 자리
  그대로 본문만 갈아끼움.

## 풀스크린 레이아웃

720×400 = 80×25 셀.  스크린샷 갤러리 뷰어와 동일 외곽 패턴.

```
 M_anage   Quick: 12 MB                         Snapshot Manager
╔══════════════════════════════════════════════════════════════════╗
║                                                                  ║
║   ▶  Boss fight                  12 MB ┌──────────────────────┐  ║
║      Win95 setup wizard         686 KB │                      │  ║
║      Win98 install              450 KB │     (썸네일)         │  ║
║      DOS before fdisk           1.2 MB │                      │  ║
║      [+]                               └──────────────────────┘  ║
║                                                                  ║
║                                        Saved   : 05-07 14:23:12  ║
║                                        RAM     : 32 MB           ║
║                                        Mode    : 1024×768 VESA   ║
║                                        Size    : 12 MB           ║
║                                                                  ║
║                                       ►[ L_oad ]◄  [ S_ave Here ]║
║                                                                  ║
╚══════════════════════════════════════════════════════════════════╝
 F1 Help  F10 Menu  Enter Load  R Rename  Del Delete              Esc Exit
```

- **메뉴바** — 좌상단 `M_anage` 단일 메뉴.  중간에 `Quick: <상태>`
  indicator — Quick 슬롯 (engine slot 0) 의 시각 상태.  우상단 타이틀
  `Snapshot Manager`.  드롭다운 본체는 §메뉴 — Manage 참조.
- **리스트 (좌)** — `▶` 마커가 현재 선택, 좌측 정렬 라벨 + 우측 정렬
  ` size ` suffix.  슬롯 번호 (`Slot N`) prefix 없음 — 라벨이 유일 식별자.
- **디테일 (우)** — 썸네일 박스, 메타 4 행 (Saved · RAM · Mode · Size), 액션 버튼.  `[+]` 행 선택
  시엔 우측 패널 통째로 비움 (action 대상 스냅샷 없음).  Filled 스냅샷
  thumb 미로드 시 `loading...`, stale 스냅샷은 `[incompatible]`.
- **액션 버튼** — `►[ L_oad ]◄ [ S_ave Here ]`.  Load 가 default,
  chevron `►◄` 영구 마커.  배경 LIGHT_GRAY (파란 캔버스와 색감 정합).
  포커스 시 색 invert.
- **하단 핫키 스트립** — 정적 (슬롯 상태/포커스 무관):
  `F1 Help  F10 Menu  Enter Load  R Rename  Del Delete` + 우측 Exit.
  Load/Save Here 는 버튼이 광고하므로 strip 에 없고, Add 전용 키도 없다
  (`[+]` 행 Enter 가 진입로).

## 키 모델

**리스트 포커스 (default 시작 위치):**
```
↑↓             : 행 이동 (스냅샷 + `[+]` 행 포함)
PgUp/PgDn      : 페이지 이동
Home/End       : 첫/마지막 행
Enter          : default 액션
                 - 스냅샷 행: Load (+ confirm modal)
                 - `[+]` 행: Add Snapshot (naming modal → save → append)
S              : Save Here = 덮어쓰기 confirm (스냅샷 행에서만, `+` 행 noop)
L              : Load (스냅샷 행에서만)
R              : Rename (naming 모달, 스냅샷 행에서만)
Del            : Delete confirm (스냅샷 행에서만, `+` 행 noop)
Shift+↑/↓      : Move Up / Move Down (`[+]` 행 포함 — 순서는 /SNAPSHOT/ORDER.TXT 에 영속)
우→            : 포커스를 액션 버튼으로 (스냅샷 행에서만)
Esc / Alt-X    : 폼 닫기
F1             : Help
F10            : 메뉴바 (Manage 드롭다운) 진입
```

**버튼 포커스 (가로 배치 ←/→ nav):**
```
→              : Load → Save Here (이미 우측 끝이면 noop)
←              : Save Here → Load → 리스트 복귀
↑              : 리스트 복귀 (버튼 위에 리스트)
↓              : noop (버튼 아래엔 없음)
Tab            : 버튼 토글 (2개 시) / 리스트 복귀 (1개 시)
Enter / Space  : 포커스된 버튼 활성화
Esc / Alt-X    : 폼 닫기
```

**Naming 모달 (Add / Rename):**
```
영문 + Shift   : 대문자 + 일반 punctuation (US layout)
←/→            : 커서 좌/우
Home / End     : 커서 양 끝
Backspace      : 커서 좌측 글자 삭제
Forward Delete : 커서 위치 글자 삭제 (E0 0x53)
Enter          : 커밋 (Save 흐름은 progress 모달로 자연 전환)
Esc            : 취소
```

**메뉴바 모드:**
- F10 → Manage 드롭다운
- 드롭다운 내: ↑↓ 항목 이동, Enter 활성, → cascade(Quick) 진입,
  ← 부모 복귀, Esc 닫기

**마우스:**
- 스냅샷 행 클릭 = 선택, 더블클릭 = Load
- `[+]` 행 클릭 = 선택, 더블클릭 = Add Snapshot
- 버튼 클릭 = 즉시 활성화 (포커스도 그쪽으로)
- 메뉴바 클릭 = 드롭다운 열기
- 휠 = 리스트 스크롤

**키 auto-repeat** (input_router 단): UI 모드에서 held 키는 PS/2
typematic 풍으로 합성 repeat (초기 delay 500 ms, 이후 ~30 Hz).  방향키
스크롤 / rename 텍스트 입력에 적용.  Modifier (Shift/Ctrl/Alt/lock 류)
는 제외.

## 메뉴 — Manage

좌상단 단일 메뉴 `M_anage` 드롭다운 (`draw_manage_dropdown`).  마우스 사용자가
Rename / Delete / Move / Quick 작업에 접근하는 유일 경로.  키보드 사용자는
글로벌 hotkey (S/L/R/Del/Enter/Shift+↑↓) 우선.

```
M_anage ▼
 Save Here              S
 Load                   Enter
 ─────
 Rename                 R
 Delete                 Del
 ─────
 Move Up                Shift-↑
 Move Down              Shift-↓
 Add Snapshot
 ─────
 Quick                  ►

 Quick ►
   Save
   Load
   Clear
```

**Grayed 로직:**

| 위치 | 항목 | 비활성 조건 |
|---|---|---|
| Manage | Save Here / Load / Rename / Delete | `[+]` 행 선택 (스냅샷 없음) |
| Manage | Move Up / Move Down | 첫 행 / 마지막 행 |
| Manage | Quick ► | 항상 cascade 진입 가능 |
| Quick | Load | Quick empty |
| Quick | Clear | Quick empty |

## 포커스 모델

두 영역 — 슬롯 리스트 / 액션 버튼.  한 순간엔 하나만 키 입력을 받음.
파일 picker (`ui_picker.c`) 의 dual-highlight 컨벤션과 일관.

**초기 포커스 = 리스트** (스냅샷 ≥ 0 어느 경우든).  스냅샷 0개 상태에선
`[+]` 행이 자동 선택.

**리스트 행 색상:**

| 상태 | bg | fg |
|---|---|---|
| Active (포커스 + 선택) | LIGHT_CYAN | BLACK |
| Passive (선택만 — 포커스 = 버튼) | LIGHT_GRAY | BLACK |
| 비선택 (스냅샷) | BLUE | WHITE (라벨) + LIGHT_GRAY (size suffix) |
| 비선택 (`[+]`) | BLUE | LIGHT_GRAY (dim) |

**액션 버튼 — TV 정통 default + focus 두 축 독립:**

| 버튼 상태 | 표기 |
|---|---|
| Default + 포커스 | `►[ L_oad ]◄`, 색 반전 (WHITE/LIGHT_GRAY) |
| Default + 포커스 X | `►[ L_oad ]◄`, 평상 색 (BLACK/LIGHT_GRAY) |
| 일반 + 포커스 | `[ S_ave Here ]`, 색 반전 |
| 일반 + 포커스 X | `[ S_ave Here ]`, 평상 색 |

- Chevron `►◄` = default 영구 마커 (filled 스냅샷에서 Load 가 default).
- 색 반전 = 현 포커스 위치.  두 축이 동시에 적용됨.

**포커스 전환:**
- 우→ : 리스트 → 버튼 (default = Load).  슬롯 = passive.
- ←/Shift-Tab: 버튼 → 리스트 (단, BUTTON Save Here 에선 한 번 ← 가
  Load, 다시 ← 가 리스트 — 가로 배치 자연 흐름).
- ↑ : 버튼 → 리스트 (가로 배치라 ↑↓ 으론 버튼 간 이동 안 함).
- Tab : 버튼 모드에서 토글, 1 버튼 모드에선 리스트 복귀.

## 모달 chrome 통합

스냅샷 UI 의 모든 풀스크린 모달은 같은 chrome (40 cells × 8 rows, body
팔레트 BLUE bg + 흰 더블라인 frame + DARK_GRAY 그림자 + 상단 yellow
title + 하단 dim "Press Esc to Cancel" 힌트).  본문 (row 3~4) 만 모달
종류별로 다르게.

**Naming 모달** (Add / Rename — Save 흐름은 이 후 progress 모달로 자연
전환, 같은 박스 자리에 본문만 갈아끼움):

```
┌──── Saving Snapshot ───────────────────┐
│                                         │
│           Snapshot Name:                │
│  ░Boss fight█                          ░│   ← LIGHT_GRAY 입력 필드
│                                         │
│         Press Esc to Cancel             │
└─────────────────────────────────────────┘
```

- Title: `Saving Snapshot` (Add) / `Rename Snapshot` (R 키).  Save 흐름
  은 progress 와 title 일치.
- Body row 3 = `Snapshot Name:` 라벨 가운데 정렬
- Body row 4 = LIGHT_GRAY 36-cell 입력 필드 띠 (진행률 바와 같은 자리).
  BLACK 텍스트 + 블록 커서 (커서 위치 글자 색 반전).
- 라벨 max 28 cells, ASCII only, shift / 화살표 / Home / End / forward
  delete 지원.
- "이름 부여" 의 자연스러운 mental model 위해 Save 흐름에 `Rename`
  단어 안 씀.

**Progress 모달** (Save / Load):

```
┌──── Saving Snapshot ───────────────────┐
│                                         │
│         233 KB / 633 KB                 │
│  ████████░░░░░░░░░░░░░░░░░░░░░░░░░░░    │
│                                         │
│         Press Esc to Cancel             │
└─────────────────────────────────────────┘
```

- Body row 3 = "<현재> / <전체>" 카운터.  KB / MB / GB 단위 자동 (0
  bytes 도 "0 KB").  baseline = 시작 시점 estimated_size.
- Body row 4 = 36-cell 진행률 바.  채워진 부분 ▓ (CGA_LIGHT_CYAN),
  나머지 ░.
- Cancel 요청 시 하단 힌트가 `Cancelling...` 으로 일시 갱신.

**Confirm 모달** (Save Here overwrite / Load / Delete): 표준 ui_modal
chrome (Yes/No 또는 OK).  body 텍스트로 disambiguate.

## Save 흐름 — Progress + Rollback

엔진의 압축 후 사이즈를 미리 알 수 없다는 사실을 솔직히 인정.

1. **`[+]` 행 Enter** → naming 모달 진입 (이름 입력).  Esc 취소 시
   리스트 변경 없음.
2. **Enter commit** → 같은 박스 자리에 progress 모달이 인입.  엔진에
   `engine_slot` 만 미리 할당 (in-memory 리스트에는 아직 삽입 안 함 —
   `(empty)` 중간상태 노출 회피).
3. **Floor pre-flight** — `/SNAPSHOT/` 자유공간이 명백히 부족 (예 < 1 MB)
   하면 즉시 modal 차단.
4. **진행률 모달** — 카운터 (현재/전체) + 진행률 바 + "Press Esc to
   Cancel" 힌트.
5. **성공 시** — 비로소 리스트에 새 스냅샷 삽입 + fill_slot_meta
   로 메타 채움 + 새 항목 선택.  사용자 눈엔 `(empty)` 중간 단계 없이
   완성된 스냅샷이 등장.
6. **ENOSPC / Cancel 시** — 부분 파일 즉시 삭제, fatal modal 또는 toast.
   in-memory 리스트 무변경 (`+` 행 selected 그대로).
7. **S 키 (덮어쓰기) 흐름** — 채워진 스냅샷 선택 + S → "Overwrite
   <name>?" Yes/No → Yes 시 같은 engine_slot 에 새 페이로드 + 라벨 유지.

## Load 흐름

Load 는 현재 VM 상태를 대체하는 destructive 동작.  단일 키스트로크
(Enter / L) 로 발동되므로 **confirm modal 의무**:

```
┌──── Snapshot ──────────────────────────┐
│                                         │
│  Load Boss fight?                       │
│  Current state will be lost.            │
│                                         │
│       [ Yes ]    [ No ]                 │
└─────────────────────────────────────────┘
```

Yes 이후 엔진의 guard chain (magic / version / vendor / ram_mb /
vga_vram / pci / topology / cpu / per-device fingerprint) 호출:

- guard 통과 → 폼 닫고 게스트 모드 복원 후 게스트 재개.  토스트
  `Loaded`.
- guard 실패 → fatal modal, **어떤 가드가 깨졌는지 한 줄 표시**.
  예 `Cannot load: guest RAM differs (saved 32 MB, current 64 MB)`.
- **디스크 가드** (§pool-gen · [DESIGN-INSTALL-LAYOUT.md](../platform/DESIGN-INSTALL-LAYOUT.md) §스냅샷 가드) —
  저장 뒤 다른 머신 · 앱 밖에서 그 디스크에 썼으면 누가 썼는지 설명 모달 → OK 면 강제 복원 확인.  Quick 슬롯은 목록에 없으므로 그 자리 = Manage > Quick > Load.

## Delete / Add / Rename 흐름

- **Add Snapshot** — `[+]` 행 선택 + Enter (또는 더블클릭).  naming 모달
  진입 → 이름 입력 → 저장 → 리스트 끝에 새 스냅샷 append.  자세한 사항은
  §Save 흐름.  별도 키 (A 등) 없음 — `[+]` 행이 시각 affordance.
- **Delete** (Del 키) — 단일 confirm modal:
  ```
  Delete Boss fight?    [ Yes ]    [ No ]
  ```
  Yes 시 engine_delete + 리스트에서 제거 + 뒤 스냅샷들 한 칸 위로 이동.
  포커스는 같은 행 인덱스 유지.
- **Rename** (R 키) — naming 모달 진입.  Title `Rename Snapshot`,
  initial = 현재 라벨 (커서 끝).  Enter 시 파일 이름을 바꾸고 헤더 라벨도
  맞춘다 (`snapshot_rename`).  ASCII 28 cells cap (리스트 행 라벨
  영역에 맞춤).

## Quick Save / Quick Load (변동 핫키 + Manage 메뉴)

Quick = engine slot 0 reserved namespace.  일반 스냅샷과 분리된 별개
lifecycle.  리스트 비노출, 가시 경로 두 갈래:

1. **메뉴바 `Quick: <상태>` indicator** — 현 상태 시각화
   (`empty` / `<size>` / `[bad] <size>` (호환 안 됨) / `corrupt`).
2. **Manage > Quick ►** cascade — 마우스 사용자의 조작 경로.
   Save / Load / Clear 세 항목.

키보드는 **변동 핫키** (Tools > Hotkey Bindings 에서 사용자가 등록):

- **Quick Save** — engine slot 0 자동 덮어쓰기.  해상도 스위치 안 함,
  게스트 모드 위 오버레이로 progress 모달 + 토스트 `Quick saved`
  (취소 · 실패면 `Quick save cancelled` · `Quick save failed`).
- **Quick Load** — engine slot 0 즉시 로드 (확인 모달 없음).  막히면 토스트:
  비었으면 `Quick: empty` · 하드웨어 구성 불일치 `Quick: HW config mismatch` ·
  디스크 가드 `Quick: a disk changed - Manage > Quick > Load` (핫키에선
  강제 복원을 열지 않는다).
- **Quick Clear** — Manage > Quick > Clear 만 (핫키 없음).

### Esc 취소 · 스레드 (§snap-progress · §load-cancel · 2026-11-22)

스냅샷 크기가 수백 MB 면 저장 · 로드가 몇 초 걸린다 (사용자) — Esc 취소는 Quick 경로에도 있어야 한다.

- 핫키는 입력 스레드에서 **요청만** 올린다 (`ui_request_quick_save/load`).  `ui_tick` (present 스레드) 이
  `ui_snapshot_quick_tick` 에서 실행한다 — 입력 스레드가 저장 내내 막혀 Esc 를 못 받던 것을 없앴다.
  실행 중엔 키가 전부 UI 로 간다 (`ui_consumes_input` · `kbd_dev_set_guest_blocked` · 게스트 키보드
  drain 생략 — 저장이 장치 잠금을 쥐고 있어 거기서 막혔다).  끝나면 게스트가 눌렸다고 믿는 Ctrl · Alt 를 뗀다.
  Setup · Snapshot Manager 같은 전체 화면이 떠 있으면 Quick 핫키는 «닫고 하라» 토스트 (그 화면의 Manage ▶ Quick).
- 실제 저장 · 로드는 vCPU 스레드 (안전 지점) — 진행 콜백 (상자 그리기 · present · Esc 읽기) 은 **기다리는 쪽**
  이 부른다.  vCPU 는 위치만 올리고 취소 깃발만 읽는다.  시간 초과는 «vCPU 가 일을 받기까지» 만.
  HLT 로 쉬는 게스트 (Win98) 는 시간이 멈춰 IRQ 가 안 오므로 HLT 대기가 `snapshot_deferred_pending` 으로도 빠진다.
- **저장 취소 · 실패** — `<이름>.SNP.TMP` 에 쓰고 끝나야 원래 이름으로 바꾼다.  그래서 덮어쓰기 (Quick Save ·
  Save Here) 를 취소해도 원래 스냅샷이 남는다.
- **로드 취소** — 로드는 파일 전체를 메모리로 읽는 단계 (취소 가능 · 기계는 그대로) 와 메모리에서 적용하는
  단계 (취소 없음 · 빠름) 로 나뉜다.  Esc = «Load cancelled» (기계는 그대로).
  메모리가 모자라면 파일에서 바로 적용 (취소 없음).
- 시험 노브 `SNAP_SLOW_MS_PER_MB=<n>` — 스냅샷 I/O 1 MB 마다 n ms 를 더해 작은 게스트에서도 취소를 해 볼 수 있다.

## 진입 / 이탈 모드 전환

UI 본체 진입 시:
1. 게스트 일시정지.
2. 현재 게스트 framebuffer 보관 → 썸네일 소스로 사용.  현재 게스트 모드
   기록.
3. 호스트 디스플레이를 720×400 텍스트 모드로 스위치.
4. 풀스크린 폼 렌더.

이탈 시:
1. 폼 닫기.
2. 게스트 모드 복원.
3. 게스트 재개 (Load 한 경우엔 새 상태에서 재개).

Quick Save/Load 핫키, progress 모달 (Quick 경로), Layer 1 토스트는 위
전환 거치지 않고 게스트 모드 위 오버레이로 직접 표시.

## 저장소 / 메타데이터

| 항목 | 위치 |
|---|---|
| 스냅샷 페이로드 | `/SNAPSHOT/<이름>.SNP` (§snap-name · 진입 때 engine_slot 에 묶음) |
| 표시 순서 | `/SNAPSHOT/ORDER.TXT` — 이름 한 줄에 하나 |
| 이름 | 파일 이름 (헤더의 라벨도 같게 맞춰 두지만 목록은 파일 이름을 쓴다) |
| 메타 (시각, RAM, backend, mode, used_rect) | 페이로드 내부 헤더 |
| 썸네일 | 페이로드 내부 raw RGB (다운스케일) |
| Quick (engine slot 0) | `QUICK.SNP`, 리스트 비노출 |
| Hibernate (S4) 슬롯 | `HIBERNATE.SNP`, 리스트 비노출 |

**Manifest** — 폴더의 `*.SNP` (QUICK · HIBERNATE 제외) = 목록.  표시 순서는 `ORDER.TXT`, 거기 없는 파일
(밖에서 넣은 것) 은 끝에.

**디스크 내용은 싣지 않는다** (2026-11-22 사용자 — 이득보다 비용이 크다).  스냅샷 뒤 이 머신이 디스크에
쓴 다음 그 스냅샷을 불러오면 게스트 파일시스템이 어긋날 수 있다 — 그대로 둔다.  검토했던 «쓰기 전에 옛
내용 떠 두기» 안은 커밋 8ea75ed2 의 DESIGN-SNAPSHOT-DISK.md (지움) 에 있다.  다른 머신 · 앱 밖의 쓰기만
디스크 가드 (§Load 흐름) 가 막는다 — 스냅샷은 디스크마다 저장 때의 쓰기 세대만 싣는다.

## 결정 요약

| 축 | 결정 |
|---|---|
| UI 형태 | 풀스크린 폼 (진입 시 720×400 스위치) |
| 내부 레이아웃 | 리스트 + 디테일 패널 (Turbo Vision / 갤러리 패턴) |
| 진입점 | Layer 1 메뉴 default + 변동 핫키 + Setup > Tools |
| 슬롯 모델 | "스냅샷 = 항상 채워진 한 단위", 빈 슬롯 없음 |
| 슬롯 식별 | 파일 이름 `<이름>.SNP` (1..28 자 ASCII · 파일 이름 규칙), 슬롯 번호 prefix 없음 |
| 한도 | `SNAPSHOT_MAX_SLOTS` = 64 |
| 추가 affordance | `[+]` 가상 행 (기본 끝, Enter = Add) |
| 마우스 진입 | `[+]` 더블클릭 = Add, 슬롯 더블클릭 = Load |
| Save 흐름 | naming 모달 → progress 모달 (같은 chrome, 자연 전환) |
| Save 사이즈 정책 | progress + rollback, baseline = 시작 시점 estimated |
| 진행률 카운터 단위 | KB / MB / GB 자동 (0 bytes = "0 KB") |
| Deferred insertion | save 성공 시점에만 in-memory append — 중간 (empty) 노출 없음 |
| Load 정책 | confirm modal 의무 + guard chain |
| Delete | 단일 confirm Yes/No, 3-way 분리 폐기 |
| Rename | naming 모달 (Add 와 같은 chrome, title 만 다름) |
| Naming 텍스트 | shift / 화살표 / Home / End / forward delete 풀 지원 |
| 메뉴바 | 단일 `M_anage` 드롭다운 + `Quick:` indicator |
| Quick 슬롯 | engine slot 0 reserved, 리스트 비노출 |
| 종횡비 | 저장 시점 used_rect (letterbox) |
| 액션 버튼 | 가로 배치 `►[ L_oad ]◄ [ S_ave Here ]`, LIGHT_GRAY bg |
| 버튼 nav | ←/→ 가로 이동, ↑ 리스트 복귀, ↓ noop |
| 포커스 모델 | dual-highlight (active cyan / passive gray), default chevron |
| 초기 포커스 | 리스트 (스냅샷 ≥ 1 시 첫 슬롯, 0 시 `[+]` 행) |
| 하단 strip | 정적, `F1 Help · F10 Menu · Enter Load · R Rename · Del Delete · Exit` |
| 모달 chrome | progress / naming 통합 (40×8, body 팔레트, hint "Press Esc to Cancel") |
| 썸네일 인코딩 | raw RGB (PNG-in-payload 기각) |
| 키 auto-repeat | input_router 단에서 typematic 합성 (500/33 ms) |
| Reorder | Move Up/Down (Shift+↑↓, Manage 메뉴) → `ORDER.TXT` |

