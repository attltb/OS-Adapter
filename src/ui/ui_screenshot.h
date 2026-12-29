#ifndef UI_SCREENSHOT_H
#define UI_SCREENSHOT_H

#include <efi.h>

/*
 * ui_screenshot.h — Layer 3: Screenshot Gallery 풀스크린 앱.
 *
 * 메타파티션 \SCREENSHOT\ 안의 PNG 캡처들을 좌측 셀 리스트 + 우측
 * 픽셀 썸네일 + 메타 패널로 보여주는 ACDSee 패턴 갤러리.  Enter 시
 * 풀스크린 단일 뷰 (fit / 1:1 두 모드, F 토글).
 *
 * 설계 문서: docs/host/DESIGN-SCREENSHOT.md §갤러리 뷰어.
 * 형제 GUI 앱: ui_snapshot (BlueL chrome 공통, layer3_chrome 사용).
 *
 * 모드 전이:
 *   SETUP (Tools > Open Screenshot Gallery)                   ──► SCREENSHOT
 *   SCREENSHOT (Esc / Alt-X)                                  ──► SETUP
 *   SCREENSHOT (핫키)                                          ──► prev_non_active_mode
 *
 * Layer 1 미노출 (영구) — Tools > Open Screenshot Gallery 가 유일 진입점.
 * 변동 핫키 (Hotkey Bindings > Open Screenshot Gallery) 가 등록되면
 * 직진입도 가능 — design doc 참조.
 *
 * 본 골격 단계 — chrome + 빈 콘텐츠 영역 + Esc/Alt-X.  리스트 / 썸네일
 * / 풀스크린 뷰 / Del 은 후속 단계.
 */

/* §vidcap — the next enter shows the machine folder's VIDEO/ (Open Video Folder…) instead. */
void ui_screenshot_set_videos(BOOLEAN on);
void ui_screenshot_enter(void);
void ui_screenshot_leave(void);

void ui_screenshot_handle_key(UINT16 key, BOOLEAN down);

/* Esc 처리 분기.  sub-modal (Del confirm, 풀스크린 뷰) 이 열려 있으면
 * 한 단계 pop 하고 TRUE.  최상위 (그리드) 면 FALSE → 호출자 (ui.c) 가
 * SETUP 으로 빠져나간다. */
BOOLEAN ui_screenshot_handle_escape(void);

void ui_screenshot_tick(void);

typedef enum {
    UI_SCREENSHOT_EXIT_NONE  = 0,
    UI_SCREENSHOT_EXIT_SETUP,
} ui_screenshot_exit_t;

ui_screenshot_exit_t ui_screenshot_consume_exit_request(void);

/* ===== Mouse — 골격 단계 no-op. ====================================== */
void ui_screenshot_handle_hover(INT32 px, INT32 py);
BOOLEAN ui_screenshot_handle_click(INT32 px, INT32 py, UINT8 button);

#endif /* UI_SCREENSHOT_H */
