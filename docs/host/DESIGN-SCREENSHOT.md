# Screenshot — Design Doc

> 캡처 액션 + 갤러리 뷰어 + 설정.  사용자 경험 + 큰 줄기 결정.  구현 =
> `src/tools/screenshot.{h,c}` (캡처) · `src/ui/ui_screenshot.c` (갤러리) ·
> `src/tools/png.c` (lodepng).

## 목표

호스트 OS 가 보이지 않는 어플라이언스에서 사용자가:

1. 게스트 화면을 한 번에 캡처할 수 있고,
2. 캡처한 PNG 를 **같은 세션 안에서** 다시 볼 수 있어야 한다 ("끄고
   다른 OS 켜서 보기" 는 베어메탈에선 부조리).
3. 다른 OS 로 가져가는 것도 자연스럽게 (머신 폴더가 호스트 볼륨에 있다).

## 불변 — 재논의 금지

- **캡처 대상 = 활성 레이어의 surface, overlay 숨김, pre-postfx**.
  - L0 / L1 → 게시된 게스트 프레임 used_rect (Layer 1 메뉴는 캡처 프레임에서
    숨김 — 메뉴로 트리거해도 게스트 깔끔)
  - L2 / L3 → `hypervisor_surface`
  - postfx 이전 — CRT 필터 / integer scaling / scanline 위에 굳어진
    artifact 가 파일에 새겨지지 않음.  파일은 native canvas 해상도.
- **소스 = `capture_source()`** (`ui_mode` 로 고름).  게스트 프레임은 게시 슬롯을
  잡지 않고 복사한 뒤 게시 seq 가 복사 전후 같은지 보고, 다르면 새 프레임에서
  다시 복사한다 (§shot-pub — 게시 슬롯의 핀은 presenter 몫).  24bpp 스테이징에 담는다.
- 사용자 입구는 지금 게스트 화면 (L0 / L1) 뿐이다 — Take Screenshot 핫키는 게스트
  활성 때만 발동한다 (DESIGN-HYPERVISOR-UI §핫키 «디스패치 게이트»).  L2 / L3 소스는
  시험 하니스 (`vmm_test`) 가 쓴다.
- **포맷 = PNG**.  BMP·PCX 기각 — BMP 7.7 MB vs PNG ~2 MB (1600×1200)
  파일 사이즈 차이 + 모든 호스트 OS 즉시 thumbnail/preview.  PCX 미감
  매력은 인정하나 보편성 양보 가치 부족.
- **인코더/디코더 = lodepng**.  single-file, PNG 전용, zlib 라이선스 (GPL-2.0
  호환), PNG `tEXt` chunk 네이티브 read/write.  작업 버퍼는 lodepng arena
  (`png_arena_alloc`, 캡처마다 `png_release`).
- **메타데이터 동봉 = PNG `tEXt` chunk**.  픽셀 크기 / 캡처 시각 / 빌드
  hash 를 chunk 에 동봉 (lodepng 네이티브 API 사용).  sidecar 기각 —
  orphan 위험 + 호스트 OS 도구 (exiftool 등) 로 PNG 한 파일에서 바로
  읽힘.  키 = `Dimensions` · `CapturedAt` · `BuildHash`.  활성 레이어는
  이미지가 자명하게 알려주므로 싣지 않는다.
- **저장 위치 = 머신 폴더 `SCREENSHOT/`**.  스냅샷과 동일 구조.  게스트
  비노출, 머신 폴더가 호스트 볼륨이라 다른 OS 에서 그대로 가져간다.
- **고정 핫키 없음**.  Take Screenshot / Open Screenshot Gallery / Quick Save /
  Quick Load / Open Snapshot Manager 는 Tools > Hotkey Bindings 에서 사용자가
  등록 — 기본값 없음.
- **default 진입점 = Layer 1 메뉴 한 곳**.  핫키 default 없음으로 인해
  메뉴가 항상 가능한 fallback.
- **갤러리 = Layer 3 풀스크린 앱**.  HYPERVISOR-UI 의 Turbo Vision
  shell 재사용.  진입 = Tools ▶ Screenshots ▶ Open Screenshot Gallery ·
  변동 핫키 `open_gallery` — Layer 1 메뉴 미노출 (영구).
- **단발 캡처만** — 동영상은 별도 기능 [DESIGN-VIDEO-CAPTURE.md](DESIGN-VIDEO-CAPTURE.md) (2026-11-22 사용자가
  «동영상 없음» 을 풀었다 · 그 문서가 이 문서의 «무엇을 찍나» 를 이어 받는다).
- **부분 파일 잔존 금지**.  PNG 인코딩 실패 / ENOSPC 어떤 경로든 부분
  파일 즉시 삭제 + fatal modal (스냅샷과 동일 정책).
- **자동 정리 없음**.  사용자 수동 삭제만.  ENOSPC 정책 (위
  "부분 파일 잔존 금지" 의 fatal modal) 이 임계 알림 역할.  자동삭제
  (n일 / LRU / 자유공간 threshold) 는 사용자 작품 손실 위험.

## 캡처 액션 흐름

```
사용자 트리거 (Layer 1 메뉴 / 변동 핫키)
   │
   ├─ overlay 가 활성이면 다음 프레임에서 overlay 숨긴 상태로 capture
   │   (Layer 1 메뉴 자체가 화면에 안 새겨지도록)
   │
   ▼
활성 surface 의 used_rect 픽셀을 PNG 인코딩
   │
   ├─ 성공 → 토스트 한 줄 `Saved: /SCREENSHOT/SHOT042.PNG`
   │   (2~3초 자동 사라짐, 박스 아님 — HYPERVISOR-UI 알림 분기 정책)
   │
   └─ 실패 (인코딩 / ENOSPC / 번호 1000 개 다 씀) → 부분 파일 삭제 + fatal modal
       (까닭 한 줄 + 남은 공간 «… has N MB free.» — `ui.c` `invoke_screen_capture`)
```

캡처는 fire-and-forget — 진행 모달 없음.  핫키로 찍다 실패하면 모달을 닫을 수 있게 먼저 ACTIVE (게스트 정지) 로 들어간다.

### 파일명

`SHOT###.PNG` (8.3 호환, 90s 미감, ### ≤ 999).  번호는 `SCREENSHOT/`
디렉토리의 가장 작은 빈 번호 (`find_next_index`).

## 갤러리 뷰어 — Layer 3 앱

진입: Tools ▶ Screenshots ▶ Open Screenshot Gallery  (변동 핫키 `open_gallery`
등록 시 직진입).  같은 화면이 VIDEO/ 의 «영상 모드» 로도 쓰인다
([DESIGN-VIDEO-CAPTURE.md](DESIGN-VIDEO-CAPTURE.md) §8).

```
 F_ile                                                Screenshot Gallery
╔════════════════════════════════════════════════════════════════════════════╗
║ ╔═════════════════════════════╗                                            ║
║ ║▶SHOT042.PNG      05-07 14:23║ ┌──────────────────────────────────────┐  ║
║ ║ SHOT041.PNG      05-07 14:21║ │                                      │  ║
║ ║ SHOT040.PNG      05-06 22:14║ │                                      │  ║
║ ║ SHOT039.PNG      05-06 22:10║ │            (썸네일)                  │  ║
║ ║ SHOT038.PNG      05-05 18:02║ │                                      │  ║
║ ║ ...                         ║ │                                      │  ║
║ ║                             ║ └──────────────────────────────────────┘  ║
║ ║                             ║                                            ║
║ ║                             ║  Date  : 2026-05-07 14:23                  ║
║ ║                             ║  Dim   : 1024x768                          ║
║ ║                             ║  Size  : 1.4 MB                ►[ View ]◄  ║
║ ╚═════════════════════════════╝                                            ║
╚════════════════════════════════════════════════════════════════════════════╝
 F1 Help   F10 Menu   Enter View   Del Delete   F5 Refresh             Esc Exit
```

좌측 박스 = 31 cell 폭 (SHOT###.PNG + 시각 + 마커 + 패딩 자연 폭).  우측
썸네일 = **360 × 200 px 픽셀 고정** — 임의 종횡비 캡처를 nearest-neighbor
letterbox 로 가운데 정렬, 양쪽/위아래는 검은 여백 (잡아늘림 X).

- **좌측 셀 리스트** — 파일명 + 시각.  최신 위로.
- **우측 픽셀 썸네일** — 현재 선택된 파일의 축소판.  종횡비 used_rect
  그대로, letterbox.
- **메타 detail** — 사이즈, 캡처 시각, 원본 dimension.  시각은 파일 mtime
  (머신 폴더), dimension 은 PNG `tEXt` chunk 의 `Dimensions` 값.
- **셀 박스 + 픽셀 콘텐츠** 하이브리드 (스냅샷 캐러셀과 같은 패턴, 90s
  ACDSee for DOS / Display by Jih-Shin Ho 정통).

### 풀스크린 단일 뷰

목록 위에서 Enter → 콘텐츠 영역 전체에 한 장.  두 모드 `fit` /
`1:1` 을 `F` 키로 토글 (ACDSee 패턴).

**fit 모드** — 720×400 - 상하단 바 영역에 letterbox.  nearest-neighbor
스케일러.  큰 캡처도 한눈에 들어오나 high-res 그래픽 모드 글자는
다운스케일로 뭉개짐.

**1:1 모드** — src 픽셀 그대로.  viewport 안 들어오는 부분은 스크롤로
보임.  작은 캡처 (콘텐츠 영역보다 작음) 는 가운데 박힘 + 여백
`UI_PAL_GUI_BG`.

**진입 시 기본 모드** — 캡처가 콘텐츠 영역 (720 × (400 - 상하단)) 안에
들어가면 `1:1`, 더 크면 `fit`.  안 줄여도 다 보이는 캡처에 다운스케일을
강제하지 않음.

**1:1 모드 초기 viewport 위치** — 캡처 중앙 (fit 으로 보던 시점과 시각
연속성).

**키 바인딩**:

| 키 | fit 모드 | 1:1 모드 |
|---|---|---|
| `F` | → 1:1 토글 | → fit 토글 |
| ←/→ | 이전/다음 파일 | viewport 좌/우 스크롤 |
| ↑/↓ | (없음) | viewport 상/하 스크롤 |
| `PgUp`/`PgDn` | 이전/다음 파일 | 한 페이지 스크롤 |
| `Home`/`End` | 첫/마지막 파일 | viewport 좌상/우하 끝 |
| `Esc` | 그리드 복귀 | 그리드 복귀 |

파일 네비는 fit 모드 전용 — 1:1 에서 파일 바꾸려면 F 로 fit 돌아간 뒤
←/→.  단순성 우선.

### Delete

목록 위에서 Del → Warning 모달 `Delete SHOT042.PNG?  This cannot be
undone.` → Yes 시 파일 삭제 + 목록 다음 항목으로 포커스.

## Setup 진입 경로 — Tools ▶ Screenshots

`ui_setup.c` `tools_shot_items`:

| 항목 | 값 / 동작 |
|---|---|
| Open Screenshot Gallery | Layer 3 갤러리 진입 (App) |
| File Name | `SHOT###.PNG` (표시만) |
| Folder | `SCREENSHOT/` (표시만 — 머신 폴더 안) |

핫키는 Hotkey Bindings ▶ «Snapshot, Screenshot & Video» 의 Screenshot 소제목이 유일한 표시·편집 지점이다.

## 결정 요약

| 축 | 결정 |
|---|---|
| 캡처 대상 | 활성 레이어 surface, overlay 숨김, pre-postfx |
| 게스트 프레임 복사 | 게시 슬롯 peek + seq 재확인 (§shot-pub) |
| 포맷 | PNG |
| 인코더/디코더 | lodepng (single-file, PNG 전용, zlib 라이선스, tEXt 네이티브) |
| 메타데이터 동봉 | PNG `tEXt` chunk (Dimensions / CapturedAt / BuildHash) |
| 저장 위치 | 머신 폴더 `SCREENSHOT/` |
| 파일명 | `SHOT###.PNG` |
| 고정 핫키 | 없음 |
| 변동 핫키 default | 없음 — 사용자 등록 |
| default 진입점 | Layer 1 메뉴 → Screen Capture |
| 갤러리 | Layer 3 앱, Tools ▶ Screenshots ▶ Open Screenshot Gallery (L1 메뉴 미노출, 영구) |
| 갤러리 미감 | 셀 리스트 + 픽셀 썸네일 + 풀스크린 뷰 (ACDSee 패턴) |
| 풀스크린 뷰 | fit / 1:1 두 모드, `F` 토글, 진입 시 자동 (작으면 1:1) |
| 알림 | 캡처 토스트 / 실패 fatal modal |
| 자동 정리 | 없음 — 사용자 수동 삭제만 |
| 진행 표시 | 없음 |
| 동영상 | 별도 — [DESIGN-VIDEO-CAPTURE.md](DESIGN-VIDEO-CAPTURE.md) |
| Tools 진입 경로 | Tools ▶ Screenshots (갤러리 + 파일 이름 · 폴더 표시) |

