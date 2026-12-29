/*
 * layer3_chrome.c — Layer 3 풀스크린 앱 공통 chrome 구현.
 *
 * 색은 ui_palette.h 매크로만 사용 — CGA_* 직접 참조 금지.
 * 화면 폭/높이 는 ui_draw.h 의 UI_COLS / UI_ROWS.
 */

#include "ui/layer3_chrome.h"
#include "ui/ui_palette.h"

/* ===== Top bar ======================================================= */

void layer3_topbar_begin(surface_t *s)
{
    ui_fill_rect(s, 0, LAYER3_MENUBAR_ROW * UI_CELL_H,
                 UI_COLS * UI_CELL_W, UI_CELL_H, UI_PAL_TOPBAR_BG);
}

void layer3_topbar_slot(surface_t *s, UINT32 col,
                        const char *hot, const char *rest)
{
    ui_draw_string(s, col, LAYER3_MENUBAR_ROW,
                   hot, UI_PAL_TOPBAR_ACCENT, UI_PAL_TOPBAR_BG);
    ui_draw_string(s, col + ui_strwidth_cells(hot), LAYER3_MENUBAR_ROW,
                   rest, UI_PAL_TOPBAR_TEXT, UI_PAL_TOPBAR_BG);
}

void layer3_topbar_title(surface_t *s, const char *title)
{
    UINT32 tlen = ui_strwidth_cells(title);
    ui_draw_string(s, UI_COLS - tlen - 1, LAYER3_MENUBAR_ROW,
                   title, UI_PAL_TOPBAR_ACCENT, UI_PAL_TOPBAR_BG);
}

/* ===== Bottom bar ==================================================== */

void layer3_botbar_begin(surface_t *s)
{
    ui_fill_rect(s, 0, LAYER3_HOTKEY_ROW * UI_CELL_H,
                 UI_COLS * UI_CELL_W, UI_CELL_H, UI_PAL_BOTBAR_BG);
}

void layer3_botbar_slot(surface_t *s, UINT32 col,
                        const char *key, const char *label)
{
    UINT32 klen = ui_strwidth_cells(key);
    ui_draw_string(s, col, LAYER3_HOTKEY_ROW,
                   key, UI_PAL_BOTBAR_ACCENT, UI_PAL_BOTBAR_BG);
    ui_draw_string(s, col + klen + 1, LAYER3_HOTKEY_ROW,
                   label, UI_PAL_BOTBAR_TEXT, UI_PAL_BOTBAR_BG);
}

void layer3_botbar_esc_exit(surface_t *s)
{
    const char *k = "Esc";
    const char *l = "Exit";
    UINT32 k_w = ui_strwidth_cells(k);
    UINT32 l_w = ui_strwidth_cells(l);
    UINT32 right = k_w + 1 + l_w;
    UINT32 col   = UI_COLS - right - 1;
    ui_draw_string(s, col, LAYER3_HOTKEY_ROW,
                   k, UI_PAL_BOTBAR_ACCENT, UI_PAL_BOTBAR_BG);
    ui_draw_string(s, col + k_w + 1, LAYER3_HOTKEY_ROW,
                   l, UI_PAL_BOTBAR_TEXT, UI_PAL_BOTBAR_BG);
}

/* ===== 외곽 박스 / 캔버스 ============================================= */

/* 더블라인 박스 한 장 — bg 채움 + ╔╗╚╝ 모서리 + ═ 가로 + ║ 세로.
 * col, row 는 좌상단 셀, w, h 는 셀 단위 (테두리 포함).  w, h >= 2 가정. */
static void draw_double_box(surface_t *s,
                            UINT32 col, UINT32 row,
                            UINT32 w, UINT32 h,
                            UINT32 frame_fg, UINT32 bg)
{
    ui_fill_rect(s, col * UI_CELL_W, row * UI_CELL_H,
                 w * UI_CELL_W, h * UI_CELL_H, bg);

    UINT32 px_l = col * UI_CELL_W;
    UINT32 px_r = (col + w - 1) * UI_CELL_W;
    UINT32 py_t = row * UI_CELL_H;
    UINT32 py_b = (row + h - 1) * UI_CELL_H;

    ui_draw_char(s, px_l, py_t, 0xC9, frame_fg, bg); /* ╔ */
    ui_draw_char(s, px_r, py_t, 0xBB, frame_fg, bg); /* ╗ */
    ui_draw_char(s, px_l, py_b, 0xC8, frame_fg, bg); /* ╚ */
    ui_draw_char(s, px_r, py_b, 0xBC, frame_fg, bg); /* ╝ */

    for (UINT32 c = 1; c < w - 1; c++) {
        UINT32 px = (col + c) * UI_CELL_W;
        ui_draw_char(s, px, py_t, 0xCD, frame_fg, bg);
        ui_draw_char(s, px, py_b, 0xCD, frame_fg, bg);
    }
    for (UINT32 r = 1; r < h - 1; r++) {
        UINT32 py = (row + r) * UI_CELL_H;
        ui_draw_char(s, px_l, py, 0xBA, frame_fg, bg);
        ui_draw_char(s, px_r, py, 0xBA, frame_fg, bg);
    }
}

void layer3_body_box_full(surface_t *s, UINT32 top_row, UINT32 bot_row)
{
    draw_double_box(s, 0, top_row, UI_COLS, bot_row - top_row + 1,
                    UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
}

void layer3_gui_canvas_full(surface_t *s, UINT32 top_row, UINT32 bot_row)
{
    draw_double_box(s, 0, top_row, UI_COLS, bot_row - top_row + 1,
                    UI_PAL_GUI_FRAME, UI_PAL_GUI_BG);
}

void layer3_inner_body_box(surface_t *s,
                           UINT32 col, UINT32 row,
                           UINT32 w, UINT32 h)
{
    draw_double_box(s, col, row, w, h,
                    UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
}
