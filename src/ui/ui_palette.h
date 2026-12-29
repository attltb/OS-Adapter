#ifndef UI_PALETTE_H
#define UI_PALETTE_H

#include "ui/ui_draw.h"

/*
 * ui_palette.h — Layer 3 앱 공통 색 정책.
 *
 * 메뉴/핫키/본문/캔버스/셀렉션/버튼 등 정책-의존 색을 한 곳에 모아두어
 * 전 앱(Execution State / Host Log / Memory Viewer / Snapshots /
 * Screenshots Gallery 등) 이 한꺼번에 따라가도록 한다.  각 앱은 CGA_*
 * 베이스 팔레트를 직접 참조하지 말고 여기 UI_PAL_* 매크로를 통해
 * 사용한다.
 *
 * 색 그룹 간 분리 의도:
 *   TOPBAR / BOTBAR     — 화면 상하단 바 (메뉴, 핫키 스트립)
 *   BODY                — 데이터 영역 깊은 파랑 박스 + 그 안의 텍스트
 *                          (텍스트 앱 본문, 슬롯 패널 인너 프레임 등)
 *   GUI                 — 자유 배치 캔버스 (밝은 파랑 + 그 위의 메타)
 *   SELECT              — TV 풍 cyan 하이라이트 바
 *   BUTTON              — 액션 버튼 (TV 풍 green + 검은 그림자)
 *
 * 현재 값이 같더라도 의미가 다르면 다른 이름.  나중에 한 그룹만 바꿔도
 * 다른 그룹은 영향 받지 않는다.
 */

/* 상단 바 (메뉴) */
#define UI_PAL_TOPBAR_BG          CGA_BLUE
#define UI_PAL_TOPBAR_TEXT        CGA_WHITE
#define UI_PAL_TOPBAR_ACCENT      CGA_YELLOW

/* 하단 바 (핫키 스트립) */
#define UI_PAL_BOTBAR_BG          CGA_BLUE
#define UI_PAL_BOTBAR_TEXT        CGA_WHITE
#define UI_PAL_BOTBAR_ACCENT      CGA_YELLOW

/* 본문 — 데이터 영역 (깊은 파랑) */
#define UI_PAL_BODY_BG            CGA_BLUE
#define UI_PAL_BODY_FRAME         CGA_WHITE
#define UI_PAL_BODY_TEXT          CGA_WHITE
#define UI_PAL_BODY_DIM           CGA_LIGHT_GRAY
#define UI_PAL_BODY_ACCENT        CGA_YELLOW

/* GUI 캔버스 — 자유 배치 영역 (밝은 파랑) */
#define UI_PAL_GUI_BG             CGA_LIGHT_BLUE
#define UI_PAL_GUI_FRAME          CGA_WHITE
#define UI_PAL_GUI_TEXT           CGA_WHITE
#define UI_PAL_GUI_DIM            CGA_LIGHT_GRAY

/* 셀렉션 (cyan 바) */
#define UI_PAL_SELECT_BG          CGA_LIGHT_CYAN
#define UI_PAL_SELECT_TEXT        CGA_BLACK

/* 액션 버튼 (TV 풍).
 *
 * 상태별 색 분리:
 *   normal       — 키보드/마우스 focus 없는 기본 상태
 *   focus        — 키보드 focus 또는 마우스 hover (TV 는 둘을 동일 처리)
 *   disabled     — 사용 불가 (e.g., 빈 슬롯에서 Load)
 *
 * 핫키 글자 = "S_ave Here" 의 S 처럼 단축키로 활성되는 한 글자. 본문 글자
 * 와 색을 다르게 줘서 시각적으로 구분.
 *
 * 현재 (2026-05-12) wire 미적용 — 버튼 draw 는 normal 상태만 사용,
 * focus 추적/hover 감지/hotkey 글자 분리 렌더는 후속 작업.  팔레트만
 * 미리 정의해 둠. */
#define UI_PAL_BUTTON_BG              CGA_LIGHT_GRAY
#define UI_PAL_BUTTON_TEXT            CGA_BLACK
#define UI_PAL_BUTTON_HOTKEY          CGA_LIGHT_RED   /* normal 핫키 글자 */
#define UI_PAL_BUTTON_SHADOW          CGA_BLACK

#define UI_PAL_BUTTON_FOCUS_BG        CGA_LIGHT_GRAY  /* TV 기본: bg 동일 */
#define UI_PAL_BUTTON_FOCUS_TEXT      CGA_WHITE
#define UI_PAL_BUTTON_FOCUS_HOTKEY    CGA_YELLOW

#define UI_PAL_BUTTON_DISABLED_TEXT   CGA_DARK_GRAY

#endif /* UI_PALETTE_H */
