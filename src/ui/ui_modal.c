/*
 * ui_modal.c — Info modal box.  See ui_modal.h.
 */

#include "ui/ui_modal.h"
#include "ui/ui_draw.h"
#include "ui/ui_overlay.h"
#include "render/surface.h"
#include "driver/kbd_dev.h"
#include "driver/input_router.h"

#define MODAL_TITLE_MAX  40
#define MODAL_BODY_MAX   120

typedef enum {
    MODAL_KIND_INFO = 0,    /* 단일 OK 버튼 */
    MODAL_KIND_CONFIRM,     /* Yes / No 두 버튼 */
    MODAL_KIND_3WAY,        /* 3 버튼 (caller 라벨) */
    MODAL_KIND_INPUT,       /* 텍스트 입력 필드 (snapshot 이름 등) */
    MODAL_KIND_INFO_LINES,  /* 다행 Info — 박스 높이 가변, OK 1버튼 */
} modal_kind_t;

#define MODAL_3WAY_LABEL_MAX  20
#define MODAL_3WAY_BTN_GAP    2     /* 버튼 사이 간격 (cells) */

#define MODAL_INPUT_MAX_LEN   32    /* ASCII 32 B cap (design doc Rename) */

/* INFO_LINES 전용 cap — 박스 폭 (MAX_W=60) - padding 4 = 56 까지 라인,
 * About 류 정적 콘텐츠를 충분히 담는 16 줄. */
#define MODAL_LINES_MAX_N   16
#define MODAL_LINE_MAX_W    56

static struct {
    BOOLEAN visible;
    modal_kind_t kind;
    char    title[MODAL_TITLE_MAX + 1];
    char    body [MODAL_BODY_MAX  + 1];
    UINT32  body_len;
    /* Show 시점에 결정되는 box 크기 (cells).  cursor focus 가 modal 로
     * 옮겨갈 때 bounds 로 쓰기 위해 미리 계산해 둔다.  단행 kind 는 height
     * 고정 (= MODAL_DEFAULT_H), INFO_LINES 만 가변. */
    UINT32  box_w_cells;
    UINT32  box_h_cells;
    /* focused 버튼 — Confirm: 0=Yes, 1=No.  3-way: 0/1/2.  Info: 미사용. */
    UINT8   focus;
    /* 마지막 dismiss 가 cancel (Esc / No 선택) 이었는지.  show 시점에
     * FALSE 로 리셋, dismiss 종류에 따라 갱신.  caller 가 confirm/cancel
     * 분기에 사용. */
    BOOLEAN cancelled;
    /* 3-way 버튼 라벨 + 측정된 폭 (cells).  Confirm/Info 에선 미사용.
     * 라벨 폭은 화면에 보이는 정확한 글자 수, 버튼 셀폭은 폭+2 (양옆 padding). */
    char    btn3w_label[3][MODAL_3WAY_LABEL_MAX + 1];
    UINT32  btn3w_label_w[3];
    UINT32  btn3w_cell_w[3];

    /* INPUT 모달 — body[] 가 입력 버퍼로 재사용.  body_len 이 현재 글자 수,
     * input_max 가 입력 가능 최대 길이. */
    UINT32  input_max;
    BOOLEAN input_upper;     /* letters go in as capitals (ui_modal_input_upper) */

    /* INFO_LINES — 라인별 ASCII 텍스트 + 미리 측정된 길이.  About 등 정적
     * 콘텐츠용.  caller 가 일회성 호출 후 잊어버려도 dismiss 까지 안전. */
    char    lines[MODAL_LINES_MAX_N][MODAL_LINE_MAX_W + 1];
    UINT32  line_w[MODAL_LINES_MAX_N];
    UINT32  line_n;
    BOOLEAN confirm_lines;   /* §pass-warn — a CONFIRM / 3WAY whose body is lines[] (ui_modal_confirm_lines · _3way_lines) */
    ui_modal_lines_align_t lines_align;
    BOOLEAN only_cancel;     /* INFO_LINES with [ Cancel ] for its one button (ui_modal_progress_lines) */

    ui_overlay_traits_t traits;
} modal = {
    .traits = { .right_click_dismisses = TRUE },
};

/* ---- 박스 레이아웃 ----------------------------------------------- */
/*   단행 kind (INFO/CONFIRM/INPUT/3WAY) 는 기존 스타일 — 별도 title row +
 *   divider.  INFO_LINES 만 picker 식 in-border overlay (`╔══ Title ══╗`).
 *   폭 = content 폭 또는 title 폭 중 큰 값 + 좌우 padding 2 cell.
 *   단행 높이 = title 1 + divider 1 + body 1 + blank 1 + button 1 +
 *   bottom padding 1 = 6 cell.  INFO_LINES 는 line_n 만큼 가변. */
#define MODAL_MIN_W      24
#define MODAL_MAX_W      60
#define MODAL_DEFAULT_H  6
#define BTN_OK_TEXT   "[ OK ]"
#define BTN_OK_LEN    6
/* Yes/No: 라벨이 자기 박스 안에서 센터링되도록 폭을 따로 잡음.
 *   Yes = 3 글자 → 7 cell (1 padding each)
 *   No  = 2 글자 → 6 cell (1 padding each)
 * 같은 폭으로 맞추면 한쪽이 비대칭 padding 이 됨. */
#define BTN_YES_TEXT  "[ Yes ]"
#define BTN_YES_LEN   7
#define BTN_NO_TEXT   "[ No ]"
#define BTN_NO_LEN    6
#define BTN_YN_GAP    4         /* Yes/No 두 버튼 사이 간격 (cells) */

/* composite_surface.used 기준 — postfx 가 used 영역만 blit 하므로
 * 그 밖에 그려도 화면엔 안 보인다. */
static UINT32 ui_cols_of(const surface_t *s) { return s->used.w / UI_CELL_W; }
static UINT32 ui_rows_of(const surface_t *s) { return s->used.h / UI_CELL_H; }

static UINT32 strlen_ascii(const char *s)
{
    UINT32 n = 0;
    while (s[n]) n++;
    return n;
}

static UINT32 copy_ascii(char *dst, UINT32 cap, const char *src)
{
    UINT32 n = 0;
    for (const char *p = src; *p && n < cap; p++)
        dst[n++] = *p;
    dst[n] = 0;
    return n;
}

/* ---- public API --------------------------------------------------- */

/* INPUT 모달의 OK/Cancel 버튼 — 라벨/폭/간격. */
#define BTN_CANCEL_TEXT     "[ Cancel ]"
#define BTN_CANCEL_LEN      10
static BOOLEAN only_cancel(void)    { return modal.kind == MODAL_KIND_INFO_LINES && modal.only_cancel; }
static UINT32  one_button_len(void) { return only_cancel() ? BTN_CANCEL_LEN : BTN_OK_LEN; }
#define BTN_OK_CANCEL_GAP   4

static BOOLEAN button_lines(void)
{
    return (modal.kind == MODAL_KIND_CONFIRM || modal.kind == MODAL_KIND_3WAY) && modal.confirm_lines;
}

/* 버튼 영역 가로 폭 (kind 별).  Info=OK, Confirm=Yes+gap+No, 3-way=3+2gap,
 * INPUT=OK+gap+Cancel. */
static UINT32 btn_row_w_cells(void)
{
    if (modal.kind == MODAL_KIND_CONFIRM)
        return BTN_YES_LEN + BTN_YN_GAP + BTN_NO_LEN;
    if (modal.kind == MODAL_KIND_3WAY)
        return modal.btn3w_cell_w[0] + MODAL_3WAY_BTN_GAP
             + modal.btn3w_cell_w[1] + MODAL_3WAY_BTN_GAP
             + modal.btn3w_cell_w[2];
    if (modal.kind == MODAL_KIND_INPUT)
        return BTN_OK_LEN + BTN_OK_CANCEL_GAP + BTN_CANCEL_LEN;
    return one_button_len();
}

/* Box 폭 cells 계산 — out 의 cols clamping 은 적용 못 함 (out 모름)
 * 이지만 일반적인 composite (>= 80 cells) 에서는 무시해도 됨. */
static UINT32 compute_box_w_cells(void)
{
    UINT32 title_len = strlen_ascii(modal.title);
    /* INPUT 은 input_max + caret + field 내부 1-cell 패딩 까지 자리 잡음 —
     * 사용자가 max_len 까지 타이핑해도 마지막 글자 + caret 모두 보이게. */
    UINT32 content_w;
    if (modal.kind == MODAL_KIND_INPUT) {
        content_w = modal.input_max + 4;   /* 1 pad + max chars + caret + 1 pad */
    } else if (modal.kind == MODAL_KIND_INFO_LINES || button_lines()) {
        content_w = 0;
        for (UINT32 i = 0; i < modal.line_n; i++)
            if (modal.line_w[i] > content_w) content_w = modal.line_w[i];
    } else {
        content_w = modal.body_len;
    }
    if (title_len > content_w) content_w = title_len;
    UINT32 btn_w = btn_row_w_cells();
    if (content_w < btn_w) content_w = btn_w;
    content_w += 4;  /* 외곽 padding 2 cell each */
    if (content_w < MODAL_MIN_W) content_w = MODAL_MIN_W;
    if (content_w > MODAL_MAX_W) content_w = MODAL_MAX_W;
    return content_w;
}

void ui_modal_info(const char *title, const char *body)
{
    if (body && strlen_ascii(body) > MODAL_MAX_W - 4) {     /* wider than the box: in lines, broken at spaces */
        static char row[4][MODAL_LINE_MAX_W + 1];
        const char *lp[4];
        UINT32 n = 0;
        while (*body && n < 4) {
            while (*body == ' ') body++;
            UINT32 len = 0, cut = 0;
            while (body[len] && len < 46) { if (body[len] == ' ') cut = len; len++; }
            if (body[len] && body[len] != ' ' && cut) len = cut;
            for (UINT32 i = 0; i < len; i++) row[n][i] = body[i];
            row[n][len] = 0;
            lp[n] = row[n];
            n++;
            body += len;
        }
        ui_modal_info_lines(title, lp, n, UI_MODAL_LINES_LEFT);
        return;
    }
    modal.kind = MODAL_KIND_INFO;
    copy_ascii(modal.title, MODAL_TITLE_MAX, title ? title : "");
    modal.body_len = copy_ascii(modal.body, MODAL_BODY_MAX, body ? body : "");
    modal.box_w_cells = compute_box_w_cells();
    modal.box_h_cells = MODAL_DEFAULT_H;
    modal.focus = 0;
    modal.cancelled = FALSE;
    modal.visible = TRUE;
}

void ui_modal_info_lines(const char *title,
                         const char *const *lines, UINT32 nlines,
                         ui_modal_lines_align_t align)
{
    modal.kind = MODAL_KIND_INFO_LINES;
    copy_ascii(modal.title, MODAL_TITLE_MAX, title ? title : "");
    modal.lines_align = align;
    modal.only_cancel = FALSE;

    if (nlines > MODAL_LINES_MAX_N) nlines = MODAL_LINES_MAX_N;
    modal.line_n = nlines;
    for (UINT32 i = 0; i < nlines; i++) {
        const char *src = lines && lines[i] ? lines[i] : "";
        modal.line_w[i] = copy_ascii(modal.lines[i], MODAL_LINE_MAX_W, src);
    }

    modal.box_w_cells = compute_box_w_cells();
    /* 높이 = top border 1 + N lines + blank 1 + button 1 + bottom border 1.
     * Caller 가 lines[] 에 leading/trailing "" 을 넣어 추가 여백 컨트롤.
     * 최소 단행 기본값 보장. */
    UINT32 h = 4 + modal.line_n;
    if (h < MODAL_DEFAULT_H) h = MODAL_DEFAULT_H;
    modal.box_h_cells = h;
    modal.focus = 0;
    modal.cancelled = FALSE;
    modal.visible = TRUE;
}

void ui_modal_progress_lines(const char *title, const char *const *lines, UINT32 nlines)
{
    ui_modal_info_lines(title, lines, nlines, UI_MODAL_LINES_CENTER);
    modal.only_cancel = TRUE;
}

void ui_modal_confirm_lines(const char *title, const char *const *lines, UINT32 nlines)
{
    modal.kind = MODAL_KIND_CONFIRM;
    modal.confirm_lines = TRUE;
    copy_ascii(modal.title, MODAL_TITLE_MAX, title ? title : "");
    modal.body_len = 0;
    if (nlines > MODAL_LINES_MAX_N) nlines = MODAL_LINES_MAX_N;
    modal.line_n = nlines;
    for (UINT32 i = 0; i < nlines; i++)
        modal.line_w[i] = copy_ascii(modal.lines[i], MODAL_LINE_MAX_W, lines && lines[i] ? lines[i] : "");
    modal.box_w_cells = compute_box_w_cells();
    /* border · title · rule · N lines · blank · buttons · border */
    modal.box_h_cells = 6 + nlines > MODAL_DEFAULT_H ? 6 + nlines : MODAL_DEFAULT_H;
    modal.focus = 0;
    modal.cancelled = FALSE;
    modal.visible = TRUE;
}

void ui_modal_confirm(const char *title, const char *body)
{
    modal.kind = MODAL_KIND_CONFIRM;
    modal.confirm_lines = FALSE;
    copy_ascii(modal.title, MODAL_TITLE_MAX, title ? title : "");
    modal.body_len = copy_ascii(modal.body, MODAL_BODY_MAX, body ? body : "");
    modal.box_w_cells = compute_box_w_cells();
    modal.box_h_cells = MODAL_DEFAULT_H;
    modal.focus = 0;          /* 디폴트 Yes — Aptio 식 */
    modal.cancelled = FALSE;  /* dismiss 에서 갱신 */
    modal.visible = TRUE;
}

void ui_modal_input(const char *title, const char *initial, UINT32 max_len)
{
    modal.kind = MODAL_KIND_INPUT;
    copy_ascii(modal.title, MODAL_TITLE_MAX, title ? title : "");

    if (max_len == 0)                       max_len = MODAL_INPUT_MAX_LEN;
    if (max_len > MODAL_INPUT_MAX_LEN)      max_len = MODAL_INPUT_MAX_LEN;
    if (max_len > MODAL_BODY_MAX)           max_len = MODAL_BODY_MAX;
    modal.input_max = max_len;
    modal.input_upper = FALSE;

    modal.body_len  = copy_ascii(modal.body, max_len,
                                 initial ? initial : "");
    modal.box_w_cells = compute_box_w_cells();
    modal.box_h_cells = MODAL_DEFAULT_H;
    modal.focus     = 0;
    modal.cancelled = FALSE;
    modal.visible   = TRUE;
}

void ui_modal_input_upper(const char *title, const char *initial, UINT32 max_len)
{
    ui_modal_input(title, initial, max_len);
    modal.input_upper = TRUE;
}

const char *ui_modal_input_text(void)
{
    return modal.body;
}

void ui_modal_3way(const char *title, const char *body,
                   const char *btn0, const char *btn1, const char *btn2)
{
    modal.kind = MODAL_KIND_3WAY;
    modal.confirm_lines = FALSE;
    copy_ascii(modal.title, MODAL_TITLE_MAX, title ? title : "");
    modal.body_len = copy_ascii(modal.body, MODAL_BODY_MAX, body ? body : "");
    modal.box_h_cells = MODAL_DEFAULT_H;

    const char *labels[3] = { btn0, btn1, btn2 };
    for (UINT32 i = 0; i < 3; i++) {
        const char *src = labels[i] ? labels[i] : "";
        /* `[ <name> ]` 자동 wrap — Confirm/Input 의 `[ Yes ]` `[ OK ]` 와
         * 시각 일관.  Caller 는 inner text 만 전달. */
        char wrapped[MODAL_3WAY_LABEL_MAX + 1];
        UINT32 w = 0;
        wrapped[w++] = '[';
        wrapped[w++] = ' ';
        UINT32 j = 0;
        while (src[j] && w + 2 < MODAL_3WAY_LABEL_MAX) wrapped[w++] = src[j++];
        wrapped[w++] = ' ';
        wrapped[w++] = ']';
        wrapped[w] = 0;
        UINT32 n = copy_ascii(modal.btn3w_label[i], MODAL_3WAY_LABEL_MAX, wrapped);
        modal.btn3w_label_w[i] = n;
        /* Cell 폭 = 라벨 폭 그대로 (brackets 안에 이미 padding 포함).  hilight
         * 영역도 label 폭 = label 그대로 — Confirm 모달의 BTN_YES_LEN 처리와 동일. */
        modal.btn3w_cell_w[i] = n;
    }

    modal.box_w_cells = compute_box_w_cells();
    modal.focus = 0;
    modal.cancelled = FALSE;
    modal.visible = TRUE;
}

/* The button the 3-way modal starts on (0..2) — call right after opening it. */
void ui_modal_3way_focus(UINT32 btn)
{
    if (btn < 3) modal.focus = btn;
}

void ui_modal_3way_lines(const char *title, const char *const *lines, UINT32 nlines,
                         const char *btn0, const char *btn1, const char *btn2)
{
    ui_modal_3way(title, "", btn0, btn1, btn2);
    modal.visible = FALSE;                 /* not drawn half made */
    modal.confirm_lines = TRUE;
    if (nlines > MODAL_LINES_MAX_N) nlines = MODAL_LINES_MAX_N;
    modal.line_n = nlines;
    for (UINT32 i = 0; i < nlines; i++)
        modal.line_w[i] = copy_ascii(modal.lines[i], MODAL_LINE_MAX_W, lines && lines[i] ? lines[i] : "");
    modal.box_w_cells = compute_box_w_cells();
    modal.box_h_cells = 6 + nlines;        /* as ui_modal_confirm_lines */
    modal.visible = TRUE;
}

void ui_modal_box_cell_size(UINT32 *w_cells, UINT32 *h_cells)
{
    if (w_cells) *w_cells = modal.box_w_cells;
    if (h_cells) *h_cells = modal.box_h_cells;
}

void ui_modal_box_origin_px(const surface_t *out,
                            UINT32 *origin_x_px, UINT32 *origin_y_px)
{
    UINT32 cols = (out && out->used.w) ? out->used.w / UI_CELL_W : 0;
    UINT32 rows = (out && out->used.h) ? out->used.h / UI_CELL_H : 0;
    UINT32 box_cx = (cols > modal.box_w_cells) ? (cols - modal.box_w_cells) / 2 : 0;
    UINT32 box_cy = (rows > modal.box_h_cells)      ? (rows - modal.box_h_cells)      / 2 : 0;
    if (origin_x_px) *origin_x_px = box_cx * UI_CELL_W;
    if (origin_y_px) *origin_y_px = box_cy * UI_CELL_H;
}

BOOLEAN ui_modal_is_visible(void)
{
    return modal.visible;
}

void ui_modal_dismiss(void)
{
    /* 외부 강제 dismiss — confirm 도 cancel 도 아닌 중립.  캘러 정책으로
     * 두지만, 안전 디폴트는 cancel (변경 적용 안 함). */
    modal.cancelled = TRUE;
    modal.visible = FALSE;
}

BOOLEAN ui_modal_was_cancelled(void)
{
    return modal.cancelled;
}

UINT8 ui_modal_button_idx(void)
{
    return modal.focus;
}

/* ---- input handling ---------------------------------------------- */

/* PS/2 Set 1 scancode → ASCII (소문자, shift 미적용).  미지원 = 0.
 * INPUT 모달에서만 사용 (다른 kind 는 액션 키만 처리). */
static char scancode_to_ascii(UINT16 key)
{
    if (KBD_KEY_IS_E0(key) || key == KBD_KEY_PAUSE) return 0;
    UINT8 sc = (UINT8)(key & 0xFF);

    /* US layout — capitals and signs too (2026-12-30: a typed text, a file name).  What a name may hold is its owner's to say. */
    static const char lo[] = "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0" "asdfghjkl;'`" "\0" "\\zxcvbnm,./";
    static const char up[] = "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0" "ASDFGHJKL:\"~" "\0" "|ZXCVBNM<>?";
    if (sc == 0x39) return ' ';
    if (sc >= sizeof lo - 1) return 0;
    const BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);
    const char c = shift ? up[sc] : lo[sc];
    return modal.input_upper && c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
}

void ui_modal_handle_key(UINT16 key, BOOLEAN down)
{
    if (!modal.visible || !down) return;

    /* INPUT 모달 — 타이핑 + OK/Cancel 버튼 (CONFIRM 과 유사한 ←/→ focus). */
    if (modal.kind == MODAL_KIND_INPUT) {
        if (KBD_KEY_IS_E0(key)) {
            UINT8 sc = (UINT8)(key & 0xFF);
            if (sc == 0x4B /* Left */ || sc == 0x4D /* Right */) {
                modal.focus ^= 1;   /* 0=OK, 1=Cancel */
            }
            /* 다른 E0 (화살표 위/아래/Home/End 등) 은 무시 — 텍스트 cursor
             * 이동은 미구현, 항상 끝에 caret. */
            return;
        }
        UINT8 sc = (UINT8)(key & 0xFF);
        if (sc == 0x1C) {           /* Enter — focused 버튼 활성 */
            kbd_dev_force_release(key);
            modal.cancelled = (modal.focus == 1);
            modal.visible   = FALSE;
            return;
        }
        if (sc == 0x01) {           /* Esc — 항상 cancel */
            kbd_dev_force_release(key);
            modal.cancelled = TRUE;
            modal.visible   = FALSE;
            return;
        }
        if (sc == 0x0E) {           /* Backspace */
            if (modal.body_len > 0) {
                modal.body_len--;
                modal.body[modal.body_len] = 0;
            }
            return;
        }
        char ch = scancode_to_ascii(key);
        if (!ch) return;
        if (modal.body_len >= modal.input_max) return;
        if (modal.body_len >= MODAL_BODY_MAX)  return;
        modal.body[modal.body_len++] = ch;
        modal.body[modal.body_len]   = 0;
        return;
    }

    /* ←/→ 로 focus 이동 — Confirm: 0↔1, 3-way: 0→1→2→0 wrap. */
    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        if (modal.kind == MODAL_KIND_CONFIRM &&
            (sc == 0x4B /* Left */ || sc == 0x4D /* Right */)) {
            modal.focus ^= 1;
            return;
        }
        if (modal.kind == MODAL_KIND_3WAY) {
            if (sc == 0x4B /* Left */) {
                modal.focus = (modal.focus == 0) ? 2 : modal.focus - 1;
            } else if (sc == 0x4D /* Right */) {
                modal.focus = (modal.focus == 2) ? 0 : modal.focus + 1;
            }
            return;
        }
        return;
    }

    UINT8 sc = (UINT8)(key & 0xFF);

    /* Confirm 모달 — Y/N 핫키.  Y = confirm (focus 무시), N = cancel. */
    if (modal.kind == MODAL_KIND_CONFIRM) {
        if (sc == 0x15 /* Y */) {
            kbd_dev_force_release(key);
            modal.cancelled = FALSE;
            modal.visible = FALSE;
            return;
        }
        if (sc == 0x31 /* N */) {
            kbd_dev_force_release(key);
            modal.cancelled = TRUE;
            modal.visible = FALSE;
            return;
        }
    }

    /* 3-way 모달 — Tab 으로도 focus 순환 (←/→ 의 키보드 대체 표준). */
    if (modal.kind == MODAL_KIND_3WAY && sc == 0x0F /* Tab */) {
        modal.focus = (modal.focus == 2) ? 0 : modal.focus + 1;
        return;
    }

    if (sc == 0x1C /* Enter */ || sc == 0x01 /* Esc */ || sc == 0x39 /* Space */) {
        /* activation 키를 bitmap 에서 치운다 — guest 가 그 make 를 본 적이 없으니
         * held 로 기억할 이유가 없다.  «갚아야 할 뗌» 판정과는 무관하다: 그건
         * 게스트가 실제로 읽은 스캔코드로만 갱신되는 원장이 답한다.
         * (현재 모달 dismiss 는 leave_active 를 부르지 않지만 안전 디폴트.) */
        kbd_dev_force_release(key);

        if (modal.kind == MODAL_KIND_CONFIRM) {
            /* Esc 는 항상 cancel.  Enter/Space 는 focus 에 따라 분기 —
             * Yes(0)=confirm, No(1)=cancel. */
            modal.cancelled = (sc == 0x01) || (modal.focus == 1);
        } else if (modal.kind == MODAL_KIND_3WAY) {
            /* Esc 는 항상 cancel.  Enter/Space 는 focused button 활성 —
             * button_idx 는 modal.focus 그대로, was_cancelled 는 FALSE.
             * caller 가 button idx 보고 분기 (관례: idx 2 = Cancel). */
            modal.cancelled = (sc == 0x01);
        } else {
            /* Info — Esc 만 cancel. */
            modal.cancelled = (sc == 0x01);
        }
        modal.visible = FALSE;
    }
    /* 그 외 키는 swallow — 메뉴로 넘어가지 않는다. */
}

/* Confirm 모달의 Yes/No 버튼 hit-test.  out_idx 0=Yes, 1=No, -1=miss.
 * cursor 는 modal-local 좌표 (0..box_w, 0..box_h).  click/hover 가 공유. */
static INT32 confirm_button_hit_test(INT32 cx, INT32 cy)
{
    INT32 btn_y_px = (INT32)(modal.box_h_cells - 2) * (INT32)UI_CELL_H;
    INT32 btn_h_px = (INT32)UI_CELL_H;
    if (cy < btn_y_px || cy >= btn_y_px + btn_h_px) return -1;

    UINT32 row_w = btn_row_w_cells();
    INT32 row_x = (INT32)((modal.box_w_cells - row_w) / 2) * (INT32)UI_CELL_W;

    INT32 yes_x = row_x;
    INT32 yes_w = (INT32)BTN_YES_LEN * (INT32)UI_CELL_W;
    INT32 no_x  = row_x + (INT32)(BTN_YES_LEN + BTN_YN_GAP) * (INT32)UI_CELL_W;
    INT32 no_w  = (INT32)BTN_NO_LEN * (INT32)UI_CELL_W;

    if (cx >= yes_x && cx < yes_x + yes_w) return 0;
    if (cx >= no_x  && cx < no_x  + no_w)  return 1;
    return -1;
}

/* INPUT 모달의 OK/Cancel 버튼 hit-test.  0=OK, 1=Cancel, -1=miss. */
static INT32 input_button_hit_test(INT32 cx, INT32 cy)
{
    INT32 btn_y_px = (INT32)(modal.box_h_cells - 2) * (INT32)UI_CELL_H;
    INT32 btn_h_px = (INT32)UI_CELL_H;
    if (cy < btn_y_px || cy >= btn_y_px + btn_h_px) return -1;

    UINT32 row_w = btn_row_w_cells();
    INT32 row_x = (INT32)((modal.box_w_cells - row_w) / 2) * (INT32)UI_CELL_W;

    INT32 ok_x = row_x;
    INT32 ok_w = (INT32)BTN_OK_LEN * (INT32)UI_CELL_W;
    INT32 cancel_x = row_x + (INT32)(BTN_OK_LEN + BTN_OK_CANCEL_GAP) * (INT32)UI_CELL_W;
    INT32 cancel_w = (INT32)BTN_CANCEL_LEN * (INT32)UI_CELL_W;

    if (cx >= ok_x     && cx < ok_x     + ok_w)     return 0;
    if (cx >= cancel_x && cx < cancel_x + cancel_w) return 1;
    return -1;
}

/* 3-way 모달의 3 버튼 hit-test.  out_idx 0/1/2, -1=miss. */
static INT32 threeway_button_hit_test(INT32 cx, INT32 cy)
{
    INT32 btn_y_px = (INT32)(modal.box_h_cells - 2) * (INT32)UI_CELL_H;
    INT32 btn_h_px = (INT32)UI_CELL_H;
    if (cy < btn_y_px || cy >= btn_y_px + btn_h_px) return -1;

    UINT32 row_w = btn_row_w_cells();
    INT32 row_x = (INT32)((modal.box_w_cells - row_w) / 2) * (INT32)UI_CELL_W;

    INT32 cur_x = row_x;
    for (UINT32 i = 0; i < 3; i++) {
        INT32 w = (INT32)modal.btn3w_cell_w[i] * (INT32)UI_CELL_W;
        if (cx >= cur_x && cx < cur_x + w) return (INT32)i;
        cur_x += w + (INT32)MODAL_3WAY_BTN_GAP * (INT32)UI_CELL_W;
    }
    return -1;
}

void ui_modal_handle_hover(void)
{
    if (!modal.visible) return;
    if (modal.kind == MODAL_KIND_INFO ||
        modal.kind == MODAL_KIND_INFO_LINES) return;

    INT32 cx, cy;
    input_router_get_cursor(&cx, &cy);
    INT32 hit;
    if (modal.kind == MODAL_KIND_CONFIRM)      hit = confirm_button_hit_test(cx, cy);
    else if (modal.kind == MODAL_KIND_3WAY)    hit = threeway_button_hit_test(cx, cy);
    else if (modal.kind == MODAL_KIND_INPUT)   hit = input_button_hit_test(cx, cy);
    else                                       return;

    if (hit < 0) return;
    modal.focus = (UINT8)hit;
}

void ui_modal_handle_click(UINT8 button)
{
    if (!modal.visible) return;

    /* 우클릭 = traits 가 허용하면 cancel 로 dismiss (Esc 등가). */
    if (button == 1) {
        if (modal.traits.right_click_dismisses) {
            modal.cancelled = TRUE;
            modal.visible = FALSE;
        }
        return;
    }
    if (button != 0) return;

    /* cursor 는 modal focus 일 때 modal-local 좌표 (0..box_w, 0..box_h).
     * 버튼 위 클릭만 dismiss, 다른 곳은 no-op. */
    INT32 cx, cy;
    input_router_get_cursor(&cx, &cy);

    if (modal.kind == MODAL_KIND_CONFIRM) {
        INT32 hit = confirm_button_hit_test(cx, cy);
        if (hit == 0) {              /* Yes */
            modal.cancelled = FALSE;
            modal.visible = FALSE;
        } else if (hit == 1) {       /* No */
            modal.cancelled = TRUE;
            modal.visible = FALSE;
        }
    } else if (modal.kind == MODAL_KIND_3WAY) {
        INT32 hit = threeway_button_hit_test(cx, cy);
        if (hit >= 0) {
            modal.focus = (UINT8)hit;
            modal.cancelled = FALSE;  /* button_idx 신뢰 */
            modal.visible = FALSE;
        }
    } else if (modal.kind == MODAL_KIND_INPUT) {
        INT32 hit = input_button_hit_test(cx, cy);
        if (hit == 0) {              /* OK */
            modal.cancelled = FALSE;
            modal.visible = FALSE;
        } else if (hit == 1) {       /* Cancel */
            modal.cancelled = TRUE;
            modal.visible = FALSE;
        }
        /* 입력 필드 본문 클릭 = no-op (커서 이동 미구현). */
        return;
    } else {
        /* Info 모달 — OK 한 버튼.  y 범위 + x 범위 둘 다 체크. */
        INT32 btn_y_px = (INT32)(modal.box_h_cells - 2) * (INT32)UI_CELL_H;
        INT32 btn_h_px = (INT32)UI_CELL_H;
        if (cy < btn_y_px || cy >= btn_y_px + btn_h_px) return;

        INT32 btn_x_px = (INT32)((modal.box_w_cells - one_button_len()) / 2) * (INT32)UI_CELL_W;
        INT32 btn_w_px = (INT32)one_button_len() * (INT32)UI_CELL_W;

        if (cx >= btn_x_px && cx < btn_x_px + btn_w_px) {
            modal.cancelled = FALSE;
            modal.visible = FALSE;
        }
    }
}

/* ---- rendering ---------------------------------------------------- */

rect_t ui_modal_draw_onto(surface_t *out)
{
    rect_t empty = {0, 0, 0, 0};
    if (!modal.visible || !out || !out->pixels) return empty;

    UINT32 cols = ui_cols_of(out);
    UINT32 rows = ui_rows_of(out);
    if (cols < MODAL_MIN_W + 2 || rows < modal.box_h_cells + 2) return empty;

    UINT32 title_len = strlen_ascii(modal.title);
    UINT32 content_w = modal.box_w_cells;
    /* out cols 가 modal box 보다 좁으면 clamp — 비정상 경우. */
    if (content_w > cols - 2) content_w = cols - 2;

    UINT32 box_cx = (cols - content_w) / 2;
    UINT32 box_cy = (rows - modal.box_h_cells) / 2;

    /* 본체 박스 + shadow.  더블라인 테두리, 파란 배경.
     * inline_shadow=TRUE — out (composite) 에 직접 그리고 compositor 를
     * 더 거치지 않으므로 shadow 도 inline 으로 즉시 resolve 한다. */
    ui_draw_shadow_box(out, box_cx, box_cy, content_w, modal.box_h_cells,
                       CGA_WHITE, CGA_BLUE,
                       TRUE  /* inline_shadow */,
                       TRUE  /* doubleline */);

    /* 제목 — INFO_LINES 만 picker 와 같은 in-border overlay (`╔══ Title ══╗`).
     * 단행 kind (INFO/CONFIRM/INPUT/3WAY) 는 기존 그대로 — title row +
     * divider row.  About 류 다행 콘텐츠와 단행 알림/확인 모달은 시각적
     * 무게가 달라 분기 유지. */
    if (modal.kind == MODAL_KIND_INFO_LINES) {
        if (title_len > 0) {
            UINT32 max_t = (content_w > 4) ? content_w - 4 : 0;
            UINT32 shown = (title_len > max_t) ? max_t : title_len;
            UINT32 padded_w = shown + 2;
            UINT32 tx = box_cx + (content_w - padded_w) / 2;
            UINT32 ty = box_cy;
            ui_draw_char(out, tx * UI_CELL_W, ty * UI_CELL_H,
                         ' ', CGA_YELLOW, CGA_BLUE);
            for (UINT32 i = 0; i < shown; i++) {
                ui_draw_char(out, (tx + 1 + i) * UI_CELL_W, ty * UI_CELL_H,
                             (UINT8)modal.title[i], CGA_YELLOW, CGA_BLUE);
            }
            ui_draw_char(out, (tx + 1 + shown) * UI_CELL_W, ty * UI_CELL_H,
                         ' ', CGA_YELLOW, CGA_BLUE);
        }
    } else {
        if (title_len > 0) {
            UINT32 tx = box_cx + (content_w - title_len) / 2;
            UINT32 ty = box_cy + 1;
            ui_draw_string(out, tx, ty, modal.title, CGA_YELLOW, CGA_BLUE);
        }

        /* 타이틀-내용 구분선 */
        UINT32 gy = box_cy + 2;
        UINT32 px_left  = (box_cx) * UI_CELL_W;
        UINT32 px_right = (box_cx + content_w - 1) * UI_CELL_W;
        ui_draw_char(out, px_left,  gy * UI_CELL_H, 0xCC, CGA_WHITE, CGA_BLUE);
        ui_draw_char(out, px_right, gy * UI_CELL_H, 0xB9, CGA_WHITE, CGA_BLUE);
        for (UINT32 i = 1; i < content_w - 1; i++) {
            UINT32 px = (box_cx + i) * UI_CELL_W;
            ui_draw_char(out, px, gy * UI_CELL_H, 0xCD, CGA_WHITE, CGA_BLUE);
        }
    }

    /* 본문 — 가운데 정렬, 흰 글씨.  INPUT 모달은 input field 로 그림 —
     * BLUE 배경에 LIGHT_GRAY 띠로 분리해 "여기가 편집 영역" 시각 신호.
     * 단행 kind 는 body row = box_cy + 3 (divider 다음), INFO_LINES 는
     * box_cy + 1 부터 시작 (caller 가 lines[0]="" 로 위 여백 컨트롤). */
    if (modal.kind == MODAL_KIND_INPUT) {
        UINT32 by      = box_cy + 3;
        UINT32 inner_w = (content_w > 4) ? content_w - 4 : 0;   /* 좌우 padding 2 */
        UINT32 bx      = box_cx + 2;
        UINT32 field_bg = CGA_LIGHT_GRAY;
        UINT32 field_fg = CGA_BLACK;

        /* 필드 띠 전체를 LIGHT_GRAY 로 fill — 빈 자리도 시각적으로 박스. */
        ui_fill_rect(out, bx * UI_CELL_W, by * UI_CELL_H,
                     inner_w * UI_CELL_W, UI_CELL_H, field_bg);

        /* 좌측 1 cell 패딩 후 텍스트 시작 — 글자가 띠 가장자리에 붙지 않게. */
        UINT32 text_x  = bx + 1;
        UINT32 text_cap = (inner_w > 2) ? inner_w - 2 : 0;
        UINT32 drawn = 0;
        for (UINT32 i = 0; i < modal.body_len && drawn < text_cap; i++, drawn++) {
            ui_draw_char(out, (text_x + drawn) * UI_CELL_W, by * UI_CELL_H,
                         (UINT8)modal.body[i], field_fg, field_bg);
        }
        /* Caret '_' — LIGHT_RED 가 LIGHT_GRAY 위에서 잘 보임. */
        if (drawn < text_cap) {
            ui_draw_char(out, (text_x + drawn) * UI_CELL_W, by * UI_CELL_H,
                         '_', CGA_LIGHT_RED, field_bg);
        }
    } else if (modal.kind == MODAL_KIND_INFO_LINES) {
        /* 정렬은 caller 가 lines_align 으로 지정.  짧은 정보 카드는
         * CENTER (About 등), 설명성 텍스트 블록은 LEFT (Help 등). */
        UINT32 by = box_cy + 1;
        for (UINT32 i = 0; i < modal.line_n; i++) {
            UINT32 lw = modal.line_w[i];
            UINT32 bx;
            if (modal.lines_align == UI_MODAL_LINES_LEFT) {
                bx = box_cx + 2;
            } else {
                bx = (lw <= content_w) ? box_cx + (content_w - lw) / 2
                                       : box_cx;
            }
            ui_draw_string(out, bx, by + i, modal.lines[i],
                           CGA_WHITE, CGA_BLUE);
        }
    } else if (button_lines()) {
        for (UINT32 i = 0; i < modal.line_n; i++)
            ui_draw_string(out, box_cx + 2, box_cy + 3 + i, modal.lines[i], CGA_WHITE, CGA_BLUE);
    } else if (modal.body_len > 0) {
        UINT32 bx = box_cx + (content_w - modal.body_len) / 2;
        UINT32 by = box_cy + 3;
        ui_draw_string(out, bx, by, modal.body, CGA_WHITE, CGA_BLUE);
    }

    /* 버튼 행 — 박스 하단 가운데.  Info=OK 1개 (항상 focus), Confirm=
     * Yes/No 2개 (focus 한쪽만 cyan, 나머지는 흑백 그대로). */
    {
        UINT32 by = box_cy + modal.box_h_cells - 2;
        UINT32 py = by * UI_CELL_H;

        if (modal.kind == MODAL_KIND_CONFIRM) {
            UINT32 row_w = btn_row_w_cells();
            UINT32 row_cx = box_cx + (content_w - row_w) / 2;
            UINT32 yes_cx = row_cx;
            UINT32 no_cx  = row_cx + BTN_YES_LEN + BTN_YN_GAP;

            /* Yes */
            UINT32 yes_bg = (modal.focus == 0) ? CGA_LIGHT_CYAN : CGA_BLUE;
            UINT32 yes_fg = (modal.focus == 0) ? CGA_BLACK      : CGA_WHITE;
            ui_fill_rect(out, yes_cx * UI_CELL_W, py,
                         BTN_YES_LEN * UI_CELL_W, UI_CELL_H, yes_bg);
            ui_draw_string(out, yes_cx, by, BTN_YES_TEXT, yes_fg, yes_bg);

            /* No */
            UINT32 no_bg = (modal.focus == 1) ? CGA_LIGHT_CYAN : CGA_BLUE;
            UINT32 no_fg = (modal.focus == 1) ? CGA_BLACK      : CGA_WHITE;
            ui_fill_rect(out, no_cx * UI_CELL_W, py,
                         BTN_NO_LEN * UI_CELL_W, UI_CELL_H, no_bg);
            ui_draw_string(out, no_cx, by, BTN_NO_TEXT, no_fg, no_bg);
        } else if (modal.kind == MODAL_KIND_3WAY) {
            UINT32 row_w = btn_row_w_cells();
            UINT32 row_cx = box_cx + (content_w - row_w) / 2;
            UINT32 cur_cx = row_cx;
            for (UINT32 i = 0; i < 3; i++) {
                UINT32 cw   = modal.btn3w_cell_w[i];
                UINT32 lw   = modal.btn3w_label_w[i];
                UINT32 bg   = (modal.focus == i) ? CGA_LIGHT_CYAN : CGA_BLUE;
                UINT32 fg   = (modal.focus == i) ? CGA_BLACK      : CGA_WHITE;
                ui_fill_rect(out, cur_cx * UI_CELL_W, py,
                             cw * UI_CELL_W, UI_CELL_H, bg);
                /* 라벨 가운데 정렬 (좌우 1 cell padding 균등). */
                UINT32 lcx = cur_cx + (cw - lw) / 2;
                ui_draw_string(out, lcx, by, modal.btn3w_label[i], fg, bg);
                cur_cx += cw + MODAL_3WAY_BTN_GAP;
            }
        } else if (modal.kind == MODAL_KIND_INPUT) {
            /* INPUT 모달 — OK / Cancel 버튼 (CONFIRM 과 같은 visual rule,
             * focus 0=OK, 1=Cancel). */
            UINT32 row_w  = btn_row_w_cells();
            UINT32 row_cx = box_cx + (content_w - row_w) / 2;
            UINT32 ok_cx     = row_cx;
            UINT32 cancel_cx = row_cx + BTN_OK_LEN + BTN_OK_CANCEL_GAP;

            UINT32 ok_bg = (modal.focus == 0) ? CGA_LIGHT_CYAN : CGA_BLUE;
            UINT32 ok_fg = (modal.focus == 0) ? CGA_BLACK      : CGA_WHITE;
            ui_fill_rect(out, ok_cx * UI_CELL_W, py,
                         BTN_OK_LEN * UI_CELL_W, UI_CELL_H, ok_bg);
            ui_draw_string(out, ok_cx, by, BTN_OK_TEXT, ok_fg, ok_bg);

            UINT32 cn_bg = (modal.focus == 1) ? CGA_LIGHT_CYAN : CGA_BLUE;
            UINT32 cn_fg = (modal.focus == 1) ? CGA_BLACK      : CGA_WHITE;
            ui_fill_rect(out, cancel_cx * UI_CELL_W, py,
                         BTN_CANCEL_LEN * UI_CELL_W, UI_CELL_H, cn_bg);
            ui_draw_string(out, cancel_cx, by, BTN_CANCEL_TEXT, cn_fg, cn_bg);
        } else {
            UINT32 len = one_button_len();
            UINT32 bx = box_cx + (content_w - len) / 2;
            UINT32 px = bx * UI_CELL_W;
            ui_fill_rect(out, px, py, len * UI_CELL_W, UI_CELL_H,
                         CGA_LIGHT_CYAN);
            ui_draw_string(out, bx, by, only_cancel() ? BTN_CANCEL_TEXT : BTN_OK_TEXT, CGA_BLACK, CGA_LIGHT_CYAN);
        }
    }

    /* 그린 영역 = 박스 + 우측/하단 full-cell shadow.  ui_draw_shadow_box
     * 가 그림자를 1 cell 폭으로 그리므로 prev_rect 도 그만큼 잡아 두지
     * 않으면 dismiss 시 그림자 절반이 dirty 마킹 밖이라 잔상이 남는다. */
    rect_t r = {
        box_cx * UI_CELL_W,
        box_cy * UI_CELL_H,
        content_w * UI_CELL_W + UI_CELL_W,
        modal.box_h_cells * UI_CELL_H + UI_CELL_H,
    };
    return r;
}

/* §post-overlay-token — everything about this modal that changes what
 * ui_modal_draw_onto() would put on the screen, folded into one value.
 *
 * The presenter's gate (present.c present_have_new) needs this because the
 * modal is a POST-COMPOSITOR element: it is drawn after the gate has already
 * decided whether to submit a frame at all, so nothing it does can open that
 * gate by itself.  While the host UI is up the guest is frozen and publishes no
 * frames, which left the menu canvas's dirty flag as the only way through — and
 * a modal that appears without the menu being redrawn was therefore live in
 * state and absent from the screen.  Measured 2026-07-29: Enter opened a
 * Snapshot Manager confirm, nothing was drawn, and the second Enter went to the
 * invisible modal's default action — the user meant to overwrite a snapshot and
 * loaded one instead.
 *
 * body_len and focus are in here, not just `visible`: typing into an INPUT
 * modal and moving the focus between Yes/No both change the pixels. */
UINT64 ui_modal_state_token(void)
{
    if (!modal.visible)
        return 0;
    UINT64 t = 1;
    t = t * 31 + (UINT64)modal.kind;
    t = t * 31 + (UINT64)modal.focus;
    t = t * 31 + (UINT64)modal.body_len;
    t = t * 31 + (UINT64)modal.box_w_cells;
    t = t * 31 + (UINT64)modal.box_h_cells;
    t = t * 31 + (UINT64)modal.line_n * 2 + (UINT64)modal.confirm_lines;
    /* INPUT edits change the body bytes without changing its length (caret
     * moves, overwrite), so fold the bytes too — it is a short buffer. */
    for (UINT32 i = 0; i < modal.body_len && i < MODAL_BODY_MAX; i++)
        t = t * 131 + (UINT64)(UINT8)modal.body[i];
    return t;
}
