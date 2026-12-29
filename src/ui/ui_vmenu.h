#ifndef UI_VMENU_H
#define UI_VMENU_H

#include "ui/ui_gfx.h"

/*
 * ui_vmenu.h — the «vesamenu» screen grammar: a wallpaper, one translucent box with a
 * title, a dim note, body lines, a list of rows with a translucent selection bar (or a
 * text field), a key hint and a status line under the box, two info lines at the
 * bottom left, and the mouse pointer.
 *
 * The screen's CONTENT (which rows, what they say, what Enter does) is the caller's —
 * OS Adapter Manager today (ui_manager.c), the per-machine-class Setup skins later.
 * The caller fills a ui_vmenu_screen_t every redraw; ui_vmenu_draw paints it and hands
 * back where each row landed (ui_vmenu_layout_t), which is what mouse hit-tests use —
 * so a click finds the same row the eye sees, and only this file knows the geometry.
 */

#define UI_VMENU_MAX_ROWS 400      /* (a folder's files) */

typedef struct {
    UINT32 text, title, dim, off, hint, frame, err;
} ui_vmenu_palette_t;

typedef struct {
    UINT32             w, h;      /* screen size */
    UINT32             k;         /* integer pixel scale of text (≈ one per 500 screen lines) */
    ui_image_t         wall;      /* wallpaper resampled to w × h (px NULL = placeholder) */
    ui_vmenu_palette_t pal;
} ui_vmenu_theme_t;

/* Screen size → scale, palette, and the wallpaper from `wallpaper_png` (a host path;
 * NULL or unreadable = the built-in placeholder).  Returns whether it loaded. */
BOOLEAN ui_vmenu_theme_init(ui_vmenu_theme_t *t, UINT32 w, UINT32 h, const char *wallpaper_png);

/* Row icons — drawn here as pixel art (one size and stroke for all, at the text's
 * scale), not font glyphs: Unifont has no computer and its symbols differ in size. */
enum { UI_VMENU_ICON_NONE, UI_VMENU_ICON_MACHINE, UI_VMENU_ICON_PLUS, UI_VMENU_ICON_GEAR,
       UI_VMENU_ICON_POWER, UI_VMENU_ICON_INSTALL,
       UI_VMENU_ICON_FOLDER, UI_VMENU_ICON_DRIVE, UI_VMENU_ICON_FILE, UI_VMENU_ICON_UP, UI_VMENU_ICON_COUNT };

typedef struct {
    const char *label;
    const char *info;          /* right column, dim (NULL = none) */
    BOOLEAN     off;           /* shown, not selectable (greyed) */
    BOOLEAN     gap_before;    /* an empty row above this one */
    BOOLEAN     rule_before;   /* … with a dividing line across it (a group of another kind starts) */
    UINT8       icon;          /* UI_VMENU_ICON_* in front of the label — what KIND of row (0 = none) */
    BOOLEAN     soft;          /* drawn dim (a secondary row) — full ink only under the selection bar */
    BOOLEAN     more;          /* a «>» at the right: this row opens a menu of its own */
    BOOLEAN     heading;       /* a subtitle over the rows that follow (title colour) — set off too */
} ui_vmenu_row_t;

typedef struct {
    const char           *title;
    const char           *note;        /* dim, under the title; '\n' splits lines; a blank row follows */
    const char *const    *lines;       /* body text, then a blank row */
    int                   max_rows;    /* §vm-sbar — at most this many rows on screen (0 = as many as fit) · the Manager's list: 10 */
    int                   nlines;
    const ui_vmenu_row_t *rows;
    int                   nrows, sel;  /* sel < 0 = no bar */
    const char           *field;       /* non-NULL: a text field (with a caret) instead of the rows */
    const char           *hint;        /* key help under the box */
    const char           *status;      /* one line under the hint (NULL / "" = none) */
    BOOLEAN               status_info; /* news (text colour), not a refusal (error colour) */
    const char           *foot[2];     /* bottom-left lines: [0] text colour, [1] dim */
} ui_vmenu_screen_t;

typedef struct { INT32 x, y, w, h; } ui_vmenu_rect_t;

typedef struct {
    ui_vmenu_rect_t box;
    ui_vmenu_rect_t row[UI_VMENU_MAX_ROWS];    /* each row's hit rectangle (its text row, the bar's width) */
    ui_vmenu_rect_t more[UI_VMENU_MAX_ROWS];   /* its «>» column (w 0 = none) */
    int             nrows;
    ui_vmenu_rect_t sbar, thumb;               /* §vm-sbar — the scroll bar's track and thumb (w 0 = every row shows) */
} ui_vmenu_layout_t;

/* The whole screen onto s (every pixel).  *lay (may be NULL) gets the geometry. */
void ui_vmenu_draw(const ui_vmenu_theme_t *t, surface_t *s, const ui_vmenu_screen_t *sc,
                   ui_vmenu_layout_t *lay);

/* The row under (x, y), or -1.  *on_more (may be NULL) = on its «>» column. */
int ui_vmenu_hit(const ui_vmenu_layout_t *lay, INT32 x, INT32 y, BOOLEAN *on_more);

/* The mouse pointer (an arrow, tip at x, y, scaled like the text).  Returns the
 * rectangle it covers (for the presenter's dirty tracking). */
ui_vmenu_rect_t ui_vmenu_draw_pointer(const ui_vmenu_theme_t *t, surface_t *s, INT32 x, INT32 y);

#endif /* UI_VMENU_H */
