#ifndef UI_MODAL_H
#define UI_MODAL_H

#include <efi.h>
#include "render/surface.h"

/*
 * ui_modal.h — Layer 1 메뉴 위에 덮이는 모달 박스.
 *
 * 지원 타입:
 *   - Info:    단일 [OK] 버튼.  Enter/Space/클릭/Esc 로 dismiss.
 *   - Confirm: [Yes] / [No] 두 버튼.  ←/→ 로 focus 이동, Enter 로 활성,
 *              Y/N 핫키 또는 클릭, Esc = No.
 *   - 3-way:   3 버튼 (라벨 caller 지정).  ←/→ 로 focus 순환, Enter 로
 *              focused 활성, Esc = cancel.  결과는 ui_modal_button_idx().
 *              Snapshot Del 의 Clear/Remove/Cancel 분기 등에 사용.
 *
 * 렌더 경로: present_frame 이 compositor → cursor → modal → toast 순서로
 * composite_surface 에 직접 덮어 그린다.
 *
 * 포커스 규칙: modal 이 visible 이면 Layer 1 메뉴는 입력을 받지 않는다.
 * ui_tick 이 이벤트 라우팅에서 ui_modal_handle_* 을 먼저 호출.
 */

void ui_modal_info(const char *title, const char *body);

/* INFO_LINES 본문 정렬 — caller 가 콘텐츠 성격에 맞춰 지정.
 *   CENTER : 짧은 정보 카드 (About 등)
 *   LEFT   : 설명성 텍스트 블록 (Help 등) — 가독성 우선 */
typedef enum {
    UI_MODAL_LINES_CENTER = 0,
    UI_MODAL_LINES_LEFT,
} ui_modal_lines_align_t;

/* Multi-line Info 모달.  단행 Info 와 동일한 OK 1버튼 + dismiss 규칙
 * (Enter/Space/클릭 = OK, Esc/우클릭 = cancel).  박스 높이는 nlines 에
 * 따라 자동 확장, 폭은 라인/타이틀 최대 길이.  각 라인은 ASCII 만, 폭
 * MODAL_LINE_MAX_W 자 cap.  blank 라인 = 빈 문자열 ("") 한 행. */
void ui_modal_info_lines(const char *title,
                         const char *const *lines, UINT32 nlines,
                         ui_modal_lines_align_t align);

/* Work going on: the same box, its one button [ Cancel ].  Called again with new lines as the work goes; closed by any
 * key or click = the user gave up; the caller dismisses it when the work is done. */
void ui_modal_progress_lines(const char *title, const char *const *lines, UINT32 nlines);

/* Yes/No confirm 모달.  Yes 디폴트 focus.  dismiss 후 ui_modal_was_cancelled()
 * 로 분기 — Esc / No 클릭 / N 핫키 = cancelled, Enter (Yes focus) /
 * Yes 클릭 / Y 핫키 = confirmed. */
void ui_modal_confirm(const char *title, const char *body);
/* The same Yes/No with a body of several lines (left-aligned, ASCII, MODAL_LINE_MAX_W each) —
 * for a reason that does not fit one line (§pass-warn). */
void ui_modal_confirm_lines(const char *title, const char *const *lines, UINT32 nlines);

/* 3-way 모달.  3 버튼 라벨 caller 지정 — inner text 만 전달, 표시는 자동
 * 으로 `[ <text> ]` wrap (Confirm/Input 의 `[ Yes ]` `[ OK ]` 와 시각 일관).
 * 라벨 inner text 는 brackets+padding 포함 최대 20 자 안에 들어가야 함
 * (실용상 14~16 자).  Default focus = btn0.  dismiss 후 was_cancelled()
 * 와 button_idx() 둘 다 검사:
 *   - was_cancelled() TRUE  → Esc / 우클릭 dismiss
 *   - was_cancelled() FALSE → button_idx() 0/1/2 중 활성된 버튼
 * 통상 btn2 를 "Cancel" 같은 비-액션으로 두면 caller 가 자연스럽게 분기. */
void ui_modal_3way(const char *title, const char *body,
                   const char *btn0, const char *btn1, const char *btn2);

/* The same three buttons with a body of several lines (as ui_modal_confirm_lines). */
void ui_modal_3way_focus(UINT32 btn);
void ui_modal_3way_lines(const char *title, const char *const *lines, UINT32 nlines,
                         const char *btn0, const char *btn1, const char *btn2);

/* 텍스트 입력 모달.  ASCII 만, max_len 자 cap (0 = 디폴트 32).  initial 이
 * 비어있지 않으면 그 글자들로 시작 (편집 시 caret 은 끝).
 * dismiss 후 was_cancelled() 로 OK/Cancel 분기, ui_modal_input_text() 로
 * 입력된 문자열 회수.  Esc/우클릭/Enter 만 dismiss 키. */
void ui_modal_input(const char *title, const char *initial, UINT32 max_len);

/* The same for a name that is kept in capitals (macro scripts · images): they show as capitals while typed. */
void ui_modal_input_upper(const char *title, const char *initial, UINT32 max_len);

/* INPUT 모달의 dismiss 후 입력 문자열 (null-terminated, ASCII).  다른 kind
 * dismiss 후 호출하면 직전 INPUT 의 잔존 값 — 신뢰 말 것. */
const char *ui_modal_input_text(void);

BOOLEAN ui_modal_is_visible(void);

/* 강제 dismiss.  외부에서 드물게 사용 (e.g. 모드 전환). */
void ui_modal_dismiss(void);

/* 직전 dismiss 가 cancel (Esc) 이었는지.  Enter/Space/OK 클릭은 confirm,
 * Esc 는 cancel.  ui_modal_info() 호출로 reset 됨.  caller 가 confirm/
 * cancel 로 분기해야 할 때만 의미 있음 (info 알림창은 무시). */
BOOLEAN ui_modal_was_cancelled(void);

/* 3-way 모달의 직전 dismiss 에서 활성된 버튼 (0/1/2).  Confirm/Info 에선
 * 무의미 (각각 1버튼/2버튼 모두 0/1 인덱스 자체가 다른 의미라 별도 API).
 * was_cancelled() 가 TRUE 면 이 값은 신뢰하지 말 것. */
UINT8 ui_modal_button_idx(void);

/* ui_tick 에서 키 이벤트를 먼저 라우팅.  Enter/Esc 는 소비,
 * 그 외는 swallow (모달 뒤로 가지 않게). */
void ui_modal_handle_key(UINT16 key, BOOLEAN down);

/* 마우스 클릭 처리.  button: 0=left (OK/Yes/No 버튼 hit-test 후 dismiss),
 * 1=right (modal traits.right_click_dismisses 가 TRUE 면 cancel 로 dismiss
 * — Esc 등가).  cursor_x/y 는 router 에서 읽음. */
void ui_modal_handle_click(UINT8 button);

/* Confirm 모달에서 마우스가 Yes/No 버튼 위에 있으면 focus 를 그쪽으로
 * 이동.  버튼 밖이면 focus 변경 없음 (= 직전 키보드/직전 hover 상태
 * 보존).  Info 모달에선 no-op. */
void ui_modal_handle_hover(void);

/* present_frame 이 composite_surface 에 덮어 그린다.  자기 그린 영역의
 * 픽셀 rect 를 리턴 — orchestrator 가 prev/cur dirty 마킹에 사용.  invisible
 * 이거나 그릴 수 없으면 {0,0,0,0}. */
rect_t ui_modal_draw_onto(surface_t *out);

/* §post-overlay-token — everything that changes what draw_onto would put on
 * screen, folded into one value.  The presenter's gate compares it frame to
 * frame; see the definition in ui_modal.c for why a post-compositor element
 * cannot open that gate any other way. */
UINT64 ui_modal_state_token(void);

/* Modal 박스 cell 크기 — show 시점에 content 길이로 결정, dismiss 까지
 * 고정.  cursor focus 가 modal 로 옮겨갈 때 bounds 로 사용. */
void ui_modal_box_cell_size(UINT32 *w_cells, UINT32 *h_cells);

/* Modal 박스의 composite 픽셀 위치 — out 의 used 영역 기준 중앙 배치.
 * cursor focus 가 modal 일 때 visualization origin 으로 사용. */
void ui_modal_box_origin_px(const surface_t *out,
                            UINT32 *origin_x_px, UINT32 *origin_y_px);

#endif /* UI_MODAL_H */
