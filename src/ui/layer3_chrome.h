#ifndef LAYER3_CHROME_H
#define LAYER3_CHROME_H

#include <efi.h>
#include "ui/ui_draw.h"

/*
 * layer3_chrome.h — Layer 3 풀스크린 앱 공통 chrome.
 *
 * 다섯 앱 (Execution State / Host Log / Memory Viewer / Snapshots /
 * Screenshots Gallery) 이 공유하는 상단 메뉴바 / 하단 핫키 스트립 /
 * 외곽 박스 / GUI 캔버스 그리기를 한 곳에 모은다.  색 정책은
 * ui_palette.h 의 UI_PAL_TOPBAR_* / UI_PAL_BOTBAR_* / UI_PAL_BODY_* /
 * UI_PAL_GUI_* 를 그대로 따른다 — 본 모듈은 픽셀 색을 직접 결정하지
 * 않는다.
 *
 * API 는 함수-콜 시퀀스: 호출자가 슬롯 위치 (col) 와 spacing 을
 * 직접 결정한다.  앱마다 액션명 길이 / 시각 균형이 달라 균일 auto-
 * spacing 이 회귀를 일으키므로 호출자 제어가 안전한 출발점.
 *
 * 화면 폭/높이 는 ui_draw.h 의 UI_COLS / UI_ROWS (80 / 25) 를 그대로
 * 사용한다.
 */

#define LAYER3_MENUBAR_ROW   0
#define LAYER3_HOTKEY_ROW    24

/* ===== Top bar (메뉴 표시줄, row 0) ====================================
 *
 * 호출 순서 자유:
 *   layer3_topbar_begin(s);
 *   layer3_topbar_slot(s, 1, "V", "iew");
 *   layer3_topbar_slot(s, 7, "G", "o");
 *   layer3_topbar_title(s, "Execution State");
 *
 * 슬롯 사이에 raw ui_draw_string 으로 동적 상태 텍스트를 끼울 수 있다
 * (Snapshots 의 가운데 quick_status 같은 케이스).                       */

/* 상단 바 배경 fill (UI_PAL_TOPBAR_BG). */
void layer3_topbar_begin(surface_t *s);

/* 좌측 슬롯 한 칸: hot (첫 글자, ACCENT 색) + rest (나머지, TEXT 색).
 * 예: layer3_topbar_slot(s, 1, "V", "iew") → "View" (V 가 강조).
 * col 은 셀 격자 좌표.  hot/rest 모두 NULL 아님. */
void layer3_topbar_slot(surface_t *s, UINT32 col,
                        const char *hot, const char *rest);

/* 우측 정렬 타이틀 (ACCENT 색).  앱 이름을 화면 우상단에. */
void layer3_topbar_title(surface_t *s, const char *title);

/* ===== Bottom bar (핫키 스트립, row 24) ================================
 *
 *   layer3_botbar_begin(s);
 *   layer3_botbar_slot(s, 1,  "F1", "Help");
 *   layer3_botbar_slot(s, 10, "F5", "Refresh");
 *   layer3_botbar_esc_exit(s);                                          */

void layer3_botbar_begin(surface_t *s);

/* 슬롯 한 칸: key (ACCENT) + 한 칸 공백 + label (TEXT).
 * 예: layer3_botbar_slot(s, 1, "F1", "Help") → "F1 Help". */
void layer3_botbar_slot(surface_t *s, UINT32 col,
                        const char *key, const char *label);

/* 우측 정렬 "Esc Exit" — 모든 Layer 3 앱 공통.  Alt-X 컨벤션은 host
 * desktop (Xubuntu 등) 이 가로채기 일쑤라 짧고 확실한 Esc 로 통일. */
void layer3_botbar_esc_exit(surface_t *s);

/* ===== 외곽 박스 / 캔버스 ==============================================
 *
 * 두 종류: BODY 박스 (짙은 파랑, 텍스트 앱) vs GUI 캔버스 (밝은 파랑,
 * 썸네일·위젯 중심 앱).  ui_palette.h 의 그룹 분리 의미가 그대로 반영.
 *
 * top_row / bot_row 는 셀 격자 행 좌표 (포함). 일반적으로 1 / 23 —
 * MENUBAR_ROW + 1 .. HOTKEY_ROW - 1. */

/* 짙은 파랑 BODY 박스 — 전체 폭, top_row..bot_row 행, 외곽 더블라인.
 * exec / hostlog / memview 용. */
void layer3_body_box_full(surface_t *s, UINT32 top_row, UINT32 bot_row);

/* 밝은 파랑 GUI 캔버스 — 전체 폭, top_row..bot_row 행, 외곽 더블라인.
 * snapshot / screenshot gallery 용.  안에 inner BODY 박스를 자유 배치. */
void layer3_gui_canvas_full(surface_t *s, UINT32 top_row, UINT32 bot_row);

/* 임의 위치/크기 짙은 파랑 BODY 박스.  snapshot 의 list_panel, 갤러리
 * 의 셀 리스트 등 GUI 캔버스 안에 얹는 박스용.
 *
 * (col, row) 는 좌상단 셀 격자 좌표.  w, h 는 셀 단위 폭/높이 (테두리
 * 포함).  w, h >= 2 가정 (내부 영역이 0 셀이어도 모서리/변은 그려짐). */
void layer3_inner_body_box(surface_t *s,
                           UINT32 col, UINT32 row,
                           UINT32 w, UINT32 h);

#endif /* LAYER3_CHROME_H */
