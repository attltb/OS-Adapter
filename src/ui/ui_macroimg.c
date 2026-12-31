/*
 * ui_macroimg.c — File ▶ Images... in the macro editor (DESIGN-MACRO.md §11.16).  See ui_macroimg.h.
 *
 * Left: the files (name · areas · uses).  Right: the chosen one's areas, as their pixels (scaled to fit, the space
 * between them dark).  Below: the picture it was picked on and where it is used.  Enter = the first use (or the next,
 * again) in the editor · Del = delete it · U = delete every unused one.  A use = image("NAME") in a script, any case,
 * outside a comment line (a use in a string or a long comment still counts — it is kept, which is the safe way).
 */
#include "ui/ui_macroimg.h"
#include "ui/ui_draw.h"
#include "ui/ui_palette.h"
#include "ui/ui_modal.h"
#include "ui/ui_toast.h"
#include "ui/layer3_chrome.h"
#include "driver/kbd_dev.h"
#include "fs/meta.h"
#include "tools/macro_screen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_IMG   128
#define MAX_USE   512

typedef struct { char file[META_NAME_MAX]; UINT32 line; UINT16 img; } use_t;

static BOOLEAN open_;
static char    names[MAX_IMG][MSCR_NAME_LEN];
static UINT32  nimg, uses_of[MAX_IMG];
static use_t   uses[MAX_USE];
static UINT32  nuse;
static UINT32  sel, scroll, use_next;
static mscr_t  cur_img; static INT32 cur_loaded = -1; static char cur_why[120];
static BOOLEAN go_ready; static char go_file[META_NAME_MAX]; static UINT32 go_line;
static enum { W_NONE, W_DEL, W_UNUSED } wait_;

/* ---- the layout (cells) ---- */
#define BX 2
#define BY 2
#define BW 76
#define BH 20
#define LX (BX + 2)
#define LY (BY + 2)                  /* under the column heads */
#define LVIS (BH - 9)
#define PX (BX + 36)                 /* the preview */
#define PY (BY + 1)
#define PW (BX + BW - 2 - PX)
#define PH (BH - 7)
#define IY (BY + BH - 5)             /* the info rows */

static BOOLEAN ieqn(const char *a, const char *b, size_t n) { for (size_t i = 0; i < n; i++) if ((a[i] | 0x20) != (b[i] | 0x20)) return FALSE; return TRUE; }
static BOOLEAN id_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

/* image("NAME") in one script's text */
static void scan(const char *file, const char *t, UINT32 n)
{
    UINT32 line = 1, ls = 0;
    for (UINT32 i = 0; i < n; i++) {
        if (t[i] == '\n') { line++; ls = i + 1; continue; }
        if (t[i] != 'i' || i + 6 > n || memcmp(t + i, "image", 5) || (i && id_char(t[i - 1]))) continue;
        { UINT32 k = ls; while (k < i && (t[k] == ' ' || t[k] == '\t')) k++; if (k + 1 < n && t[k] == '-' && t[k + 1] == '-') continue; }
        UINT32 q = i + 5;
        while (q < n && t[q] == ' ') q++;
        if (q < n && t[q] == '(') { q++; while (q < n && t[q] == ' ') q++; }
        if (q >= n || (t[q] != '"' && t[q] != '\'')) continue;
        const char quote = t[q]; const UINT32 a = ++q;
        while (q < n && t[q] != quote && t[q] != '\n') q++;
        if (q >= n || t[q] != quote) continue;
        for (UINT32 m = 0; m < nimg; m++)
            if (strlen(names[m]) == q - a && ieqn(names[m], t + a, q - a)) {
                uses_of[m]++;
                if (nuse < MAX_USE) { snprintf(uses[nuse].file, sizeof uses[nuse].file, "%s", file); uses[nuse].line = line; uses[nuse].img = (UINT16)m; nuse++; }
                break;
            }
        i = q;
    }
}

static BOOLEAN is_lua(const char *n) { const size_t l = strlen(n); return l > 4 && !strcasecmp(n + l - 4, ".LUA"); }

static void read_all(const char *open_name, const char *open_text, UINT32 open_len)
{
    nimg = mscr_list(names, MAX_IMG);
    memset(uses_of, 0, sizeof uses_of); nuse = 0;
    if (open_name && open_name[0]) scan(open_name, open_text, open_len);
    meta_dir_t *d = NULL;
    if (!meta_is_mounted() || EFI_ERROR(meta_opendir("/MACRO", &d)) || !d) return;
    char *b = malloc((1u << 20) + 1);
    meta_dirent_t e; BOOLEAN eof = FALSE;
    while (b && !EFI_ERROR(meta_readdir(d, &e, &eof)) && !eof) {
        if (e.is_dir || !is_lua(e.name) || (open_name && !strcasecmp(open_name, e.name))) continue;
        char path[META_NAME_MAX + 16]; snprintf(path, sizeof path, "/MACRO/%s", e.name);
        UINTN got = 0;
        if (!EFI_ERROR(meta_read_file(path, b, 1u << 20, &got))) scan(e.name, b, (UINT32)got);
    }
    meta_closedir(d);
    free(b);
}

static void unload(void) { if (cur_loaded >= 0) mscr_free(&cur_img); cur_loaded = -1; cur_why[0] = 0; }

static const char *s_open_name; static const char *s_open_text; static UINT32 s_open_len;

void ui_macroimg_open(const char *open_name, const char *open_text, UINT32 open_len)
{
    s_open_name = open_name; s_open_text = open_text; s_open_len = open_len;
    read_all(open_name, open_text, open_len);
    unload();
    if (sel >= nimg) sel = nimg ? nimg - 1 : 0;
    scroll = sel >= LVIS ? sel - LVIS + 1 : 0;
    use_next = 0; go_ready = FALSE; wait_ = W_NONE;
    open_ = TRUE;
}
BOOLEAN ui_macroimg_is_open(void) { return open_; }
void    ui_macroimg_close(void) { open_ = FALSE; unload(); wait_ = W_NONE; }

BOOLEAN ui_macroimg_take_goto(char *file, UINTN cap, UINT32 *line)
{
    if (!go_ready) return FALSE;
    go_ready = FALSE;
    snprintf(file, cap, "%s", go_file); *line = go_line;
    return TRUE;
}

static void keep_visible(void)
{
    if (sel < scroll) scroll = sel;
    if (sel >= scroll + LVIS) scroll = sel - LVIS + 1;
}

static void go_use(void)
{
    if (!nimg) return;
    UINT32 k = 0, seen = 0;
    for (UINT32 i = 0; i < nuse; i++) if (uses[i].img == sel) { if (seen++ == use_next % (uses_of[sel] ? uses_of[sel] : 1)) { k = i; break; } }
    if (!uses_of[sel]) { ui_toast_show("No script uses it - Del deletes it"); return; }
    snprintf(go_file, sizeof go_file, "%s", uses[k].file); go_line = uses[k].line; go_ready = TRUE;
    use_next++;
    open_ = FALSE; unload();
}

static void ask_delete(void)
{
    if (!nimg) return;
    char b[200];
    if (uses_of[sel]) snprintf(b, sizeof b, "Delete %s?  %u script line%s use%s it - they stop working.", names[sel],
                               uses_of[sel], uses_of[sel] == 1 ? "" : "s", uses_of[sel] == 1 ? "s" : "");
    else snprintf(b, sizeof b, "Delete %s (.REF and .PNG)?  No script uses it.", names[sel]);
    ui_modal_confirm("Delete Image", b);
    wait_ = W_DEL;
}

static void ask_unused(void)
{
    UINT32 n = 0;
    for (UINT32 i = 0; i < nimg; i++) if (!uses_of[i]) n++;
    if (!n) { ui_toast_show("Every image is used by a script"); return; }
    char b[160]; snprintf(b, sizeof b, "Delete the %u image%s no script uses?", n, n == 1 ? "" : "s");
    ui_modal_confirm("Delete Unused Images", b);
    wait_ = W_UNUSED;
}

UINT32 ui_macroimg_tick(void)
{
    if (wait_ == W_NONE || ui_modal_is_visible()) return 0;
    const int w = wait_; wait_ = W_NONE;
    if (ui_modal_was_cancelled()) return 1;
    BOOLEAN used = FALSE; UINT32 gone = 0;
    for (UINT32 i = 0; i < nimg; i++) {
        if (w == W_DEL ? i != sel : uses_of[i] != 0) continue;
        if (EFI_ERROR(mscr_delete(names[i]))) { char t[80]; snprintf(t, sizeof t, "%s could not be deleted", names[i]); ui_toast_show(t); continue; }
        if (uses_of[i]) used = TRUE;
        gone++;
    }
    if (gone) { char t[80]; if (gone == 1) snprintf(t, sizeof t, "Deleted"); else snprintf(t, sizeof t, "Deleted %u images", gone); ui_toast_show(t); }
    read_all(s_open_name, s_open_text, s_open_len);
    unload();
    if (sel >= nimg) sel = nimg ? nimg - 1 : 0;
    keep_visible();
    return used ? 2 : 1;
}

void ui_macroimg_key(UINT16 key, BOOLEAN shift)
{
    (void)shift;
    const UINT8 sc = (UINT8)KBD_KEY_CODE(key);
    const BOOLEAN e0 = KBD_KEY_IS_E0(key) != 0;
    const UINT32 old = sel;
    if (!e0 && sc == 0x01) { ui_macroimg_close(); return; }
    if (sc == 0x1C) { go_use(); return; }
    if (!e0 && sc == 0x16) { ask_unused(); return; }               /* U */
    if (e0 && sc == 0x53) { ask_delete(); return; }               /* Del */
    if (!e0) return;
    switch (sc) {
    case 0x48: if (sel) sel--; break;
    case 0x50: if (sel + 1 < nimg) sel++; break;
    case 0x47: sel = 0; break;
    case 0x4F: sel = nimg ? nimg - 1 : 0; break;
    case 0x49: sel = sel > LVIS ? sel - LVIS : 0; break;
    case 0x51: sel = sel + LVIS < nimg ? sel + LVIS : (nimg ? nimg - 1 : 0); break;
    default: break;
    }
    if (sel != old) { use_next = 0; unload(); }
    keep_visible();
}

void ui_macroimg_click(INT32 col, INT32 row)
{
    if (col < BX || col >= BX + BW || row < BY || row >= BY + BH) { ui_macroimg_close(); return; }
    if (col >= LX - 1 && col < PX - 1 && row >= LY && row < LY + LVIS) {
        const UINT32 i = scroll + (UINT32)(row - LY);
        if (i >= nimg) return;
        if (i == sel) go_use(); else { sel = i; use_next = 0; unload(); }
    }
}

void ui_macroimg_wheel(INT32 notches)
{
    const INT32 t = (INT32)sel - notches * 3;
    const UINT32 old = sel;
    sel = t < 0 ? 0 : (UINT32)t >= nimg ? (nimg ? nimg - 1 : 0) : (UINT32)t;
    if (sel != old) { use_next = 0; unload(); }
    keep_visible();
}

static void put(surface_t *s, UINT32 col, UINT32 row, const char *t, UINT32 fg, UINT32 bg, UINT32 maxc)
{
    char b[160]; snprintf(b, sizeof b, "%.*s", (int)(maxc < sizeof b - 1 ? maxc : sizeof b - 1), t);
    ui_draw_string(s, col, row, b, fg, bg);
}

/* the areas: their bounding box scaled into the preview (whole steps up, sampled down), the space between dark */
static void draw_preview(surface_t *s)
{
    const UINT32 x0 = PX * UI_CELL_W, y0 = PY * UI_CELL_H, w = PW * UI_CELL_W, h = PH * UI_CELL_H;
    ui_fill_rect(s, x0, y0, w, h, CGA_BLACK);
    if (!nimg) return;
    if (cur_loaded != (INT32)sel) {
        unload();
        if (mscr_load(names[sel], &cur_img, cur_why, sizeof cur_why)) cur_loaded = (INT32)sel;
        else { cur_loaded = -2; }
    }
    if (cur_loaded < 0 || !cur_img.narea) { put(s, PX + 1, PY + 1, cur_why[0] ? cur_why : "Cannot read it.", CGA_LIGHT_RED, CGA_BLACK, PW - 2); return; }
    UINT32 bx0 = 0xFFFF, by0 = 0xFFFF, bx1 = 0, by1 = 0;
    for (UINT32 a = 0; a < cur_img.narea; a++) {
        const mscr_area_t *r = &cur_img.area[a];
        if (r->x < bx0) bx0 = r->x;
        if (r->y < by0) by0 = r->y;
        if (r->x + r->w > bx1) bx1 = r->x + r->w;
        if (r->y + r->h > by1) by1 = r->y + r->h;
    }
    const UINT32 bw = bx1 - bx0, bh = by1 - by0;
    /* scale: num/den — up by a whole step when it is small, down when it is big */
    UINT32 num = 1, den = 1;
    if (bw * 2 <= w && bh * 2 <= h) { num = w / bw < h / bh ? w / bw : h / bh; if (num > 32) num = 32; }
    else if (bw > w || bh > h) { den = (bw + w - 1) / w > (bh + h - 1) / h ? (bw + w - 1) / w : (bh + h - 1) / h; }
    const UINT32 dw = bw * num / den, dh = bh * num / den;
    const UINT32 ox = x0 + (w - dw) / 2, oy = y0 + (h - dh) / 2;
    /* a frame around it — black pixels on the black ground show where they are */
    ui_fill_rect(s, ox - 2, oy - 2, dw + 4, 1, CGA_YELLOW); ui_fill_rect(s, ox - 2, oy + dh + 1, dw + 4, 1, CGA_YELLOW);
    ui_fill_rect(s, ox - 2, oy - 2, 1, dh + 4, CGA_YELLOW); ui_fill_rect(s, ox + dw + 1, oy - 2, 1, dh + 4, CGA_YELLOW);
    ui_fill_rect(s, ox, oy, dw ? dw : 1, dh ? dh : 1, CGA_DARK_GRAY);
    const UINT32 *px = cur_img.px;
    for (UINT32 a = 0; a < cur_img.narea; a++) {
        const mscr_area_t *r = &cur_img.area[a];
        for (UINT32 yy = 0; yy < r->h; yy++)
            for (UINT32 xx = 0; xx < r->w; xx++) {
                const UINT32 c = px[yy * r->w + xx];
                const UINT32 gx = (r->x - bx0 + xx), gy = (r->y - by0 + yy);
                if (den > 1 && (gx % den || gy % den)) continue;
                const UINT32 sz = num;
                ui_fill_rect(s, ox + gx * num / den, oy + gy * num / den, sz, sz, c & 0xFFFFFF);
            }
        px += (UINT32)r->w * r->h;
    }
}

void ui_macroimg_draw(surface_t *s)
{
    if (!open_) return;
    ui_fill_rect(s, (BX + 1) * UI_CELL_W, (BY + BH) * UI_CELL_H, BW * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, (BX + BW) * UI_CELL_W, (BY + 1) * UI_CELL_H, UI_CELL_W, BH * UI_CELL_H, CGA_DARK_GRAY);
    layer3_inner_body_box(s, BX, BY, BW, BH);
    char t[200];
    snprintf(t, sizeof t, " Images - MACRO/SCREEN (%u) ", nimg);
    put(s, BX + (BW - (UINT32)strlen(t)) / 2, BY, t, UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG, BW);
    draw_preview(s);                                              /* first: it reads the chosen one (Areas below) */
    put(s, LX, BY + 1, "Name", CGA_YELLOW, UI_PAL_BODY_BG, 16);
    put(s, LX + 18, BY + 1, "Areas", CGA_YELLOW, UI_PAL_BODY_BG, 6);
    put(s, LX + 25, BY + 1, "Uses", CGA_YELLOW, UI_PAL_BODY_BG, 6);
    if (!nimg) {                                                  /* beside the preview: PX - LX - 1 wide */
        put(s, LX, LY + 1, "None yet.  To make one:", UI_PAL_BODY_DIM, UI_PAL_BODY_BG, PX - LX - 1);
        put(s, LX, LY + 2, "F2 > Data > Image from Screen", UI_PAL_BODY_DIM, UI_PAL_BODY_BG, PX - LX - 1);
    }
    for (UINT32 k = 0; k < LVIS && scroll + k < nimg; k++) {
        const UINT32 i = scroll + k, y = LY + k;
        const BOOLEAN on = i == sel;
        const UINT32 bg = on ? UI_PAL_SELECT_BG : UI_PAL_BODY_BG, fg = on ? UI_PAL_SELECT_TEXT : uses_of[i] ? UI_PAL_BODY_TEXT : UI_PAL_BODY_DIM;
        ui_fill_rect(s, (LX - 1) * UI_CELL_W, y * UI_CELL_H, (PX - LX - 1) * UI_CELL_W, UI_CELL_H, bg);
        put(s, LX, y, names[i], fg, bg, 16);
        if (on && cur_loaded == (INT32)i) { snprintf(t, sizeof t, "%u", cur_img.narea); put(s, LX + 18, y, t, fg, bg, 4); }
        if (uses_of[i]) snprintf(t, sizeof t, "%u", uses_of[i]); else snprintf(t, sizeof t, "unused");
        put(s, LX + 25, y, t, fg, bg, 6);
    }
    if (nimg > LVIS) {
        if (scroll) ui_draw_char(s, (PX - 2) * UI_CELL_W, LY * UI_CELL_H, 0x1E, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        if (scroll + LVIS < nimg) ui_draw_char(s, (PX - 2) * UI_CELL_W, (LY + LVIS - 1) * UI_CELL_H, 0x1F, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }
    ui_fill_rect(s, (BX + 1) * UI_CELL_W, (IY - 1) * UI_CELL_H + UI_CELL_H / 2, (BW - 2) * UI_CELL_W, 1, UI_PAL_BODY_FRAME);
    if (!nimg) return;
    if (cur_loaded == (INT32)sel) {
        UINT32 n = 0; for (UINT32 a = 0; a < cur_img.narea; a++) n += (UINT32)cur_img.area[a].w * cur_img.area[a].h;
        if (cur_img.fw) snprintf(t, sizeof t, "%s: %u area%s, %u pixel%s - for a %ux%u picture only",
                                 names[sel], cur_img.narea, cur_img.narea == 1 ? "" : "s", n, n == 1 ? "" : "s", cur_img.fw, cur_img.fh);
        else snprintf(t, sizeof t, "%s: %u area%s, %u pixel%s", names[sel], cur_img.narea, cur_img.narea == 1 ? "" : "s", n, n == 1 ? "" : "s");
        put(s, BX + 2, IY, t, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, BW - 4);
    }
    if (!uses_of[sel]) { put(s, BX + 2, IY + 1, "No script uses it (image(\"NAME\") in a .LUA).", UI_PAL_BODY_DIM, UI_PAL_BODY_BG, BW - 4); return; }
    UINT32 n = (UINT32)snprintf(t, sizeof t, "Used by: ");
    for (UINT32 i = 0; i < nuse && n < sizeof t - 30; i++)
        if (uses[i].img == sel) n += (UINT32)snprintf(t + n, sizeof t - n, "%s%s:%u", n > 9 ? ", " : "", uses[i].file, uses[i].line);
    put(s, BX + 2, IY + 1, t, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, BW - 4);
    if (strlen(t) > BW - 4) put(s, BX + 2 + 9, IY + 2, t + BW - 4, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, BW - 4 - 9);
}

void ui_macroimg_botbar(surface_t *s)
{
    layer3_botbar_slot(s, 1,  "Enter", "Go to a Use");
    layer3_botbar_slot(s, 20, "Del", "Delete");
    layer3_botbar_slot(s, 32, "U", "Delete Unused");
    layer3_botbar_slot(s, 64, "Esc", "Close");
}
