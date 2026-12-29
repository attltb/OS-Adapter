/*
 * ui_usbdisks.c — «USB Device Defaults», a full-screen app like Host Log or the Screenshot Gallery (ui_usbdisks.h).
 * What is remembered and what it does: guest/usb/usb_auto.c.
 */
#include "ui/ui_usbdisks.h"
#include "ui/ui_draw.h"
#include "ui/ui_palette.h"
#include "ui/ui_modal.h"
#include "ui/ui_setup.h"
#include "ui/ui_toast.h"
#include "ui/layer3_chrome.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "driver/kbd_dev.h"
#include "fs/meta.h"
#include "guest/usb/usb_auto.h"
#include "tools/tsc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* cells: 1 frame · 2 heads · 3 line · 4..19 list · 20 line · 21..22 about the selected one · 23 frame */
#define HEAD_ROW   2
#define LIST_ROW   4
#define LIST_ROWS  16
#define ABOUT_ROW  21
#define COL_NAME   3
#define COL_SIZE   37
#define COL_DEF    46
#define COL_NOW    55           /* «Guest, USB 2.0 Port 1» */
#define COL_BAR    78

static const usb_auto_dev_t *g_d;        /* valid until the next read_list */
static int     g_n, g_sel, g_top;
static BOOLEAN g_dirty, g_asking;
static char    g_id[120];                /* the selected one: it keeps the bar when the list moves */
static usb_auto_dev_t g_del;             /* what the open question is about */
static UINT64  g_seen, g_read_tsc;       /* the list as last drawn; when it was read */
static UINT64  g_click_tsc;
static int     g_click_row;

static UINT64 list_sum(void)
{
    UINT64 h = 1469598103934665603ULL;
    const UINT8 *p = (const UINT8 *)g_d;
    for (size_t i = 0; i < (size_t)g_n * sizeof *g_d; i++) h = (h ^ p[i]) * 1099511628211ULL;
    return h ^ (UINT64)g_n;
}

static void select_row(int i)
{
    if (i >= g_n) i = g_n - 1;
    if (i < 0) i = 0;
    g_sel = i;
    if (g_top > g_sel) g_top = g_sel;
    if (g_top < g_sel - LIST_ROWS + 1) g_top = g_sel - LIST_ROWS + 1;
    if (g_top > g_n - LIST_ROWS) g_top = g_n - LIST_ROWS;
    if (g_top < 0) g_top = 0;
    snprintf(g_id, sizeof g_id, "%s", g_n ? g_d[g_sel].id : "");
    g_dirty = TRUE;
}

static void read_list(void)
{
    g_n = usb_auto_records(&g_d, !ui_setup_is_pre_vm());
    g_read_tsc = tsc_rdtsc();
    const UINT64 sum = list_sum();
    if (sum == g_seen && !g_dirty) return;
    g_seen = sum;
    int at = g_sel;
    for (int i = 0; i < g_n; i++) if (!strcmp(g_d[i].id, g_id)) at = i;
    select_row(at);
}

void ui_usbdisks_enter(void)
{
    g_sel = g_top = 0;
    g_id[0] = 0;
    g_asking = FALSE;
    g_click_row = -1;
    g_dirty = TRUE;
    read_list();
}

static void toggle(void)
{
    if (!g_n) return;
    const char *msg = usb_auto_set_default(&g_d[g_sel], !g_d[g_sel].shown);
    if (msg) ui_toast_show(msg);
    g_dirty = TRUE;
    read_list();
}

static void ask_remove(void)
{
    if (!g_n) return;
    static char line[80];
    g_del = g_d[g_sel];
    snprintf(line, sizeof line, "Remove %s from the list?", g_del.name);
    const char *const lines[] = {
        line, "",
        "It is then new the next time it is seen: a disk",
        "plugged in while the machine runs = Shown, any",
        "other device, or there at the start = Hidden.",
    };
    ui_modal_confirm_lines("Remove", lines, sizeof lines / sizeof lines[0]);
    g_asking = TRUE;
}

static void help(void)
{
    static const char *const lines[] = {
        "The USB devices this machine has met, and what",
        "it does with each when it is plugged in.",
        "",
        "Shown   The guest gets it, on a USB port set to",
        "        Host USB Device, (auto).",
        "Hidden  It stays with this computer.",
        "",
        "Met for the first time, a disk plugged in while",
        "the machine runs is Shown, all else is Hidden.",
        "Giving or taking back in Ctrl+Alt+Pause > Media",
        "& USB changes the default here too.",
        "",
        "Keyboards and mice are not listed: they go to",
        "PS/2, or to a port set to Keyboard or Mouse.",
    };
    ui_modal_info_lines("USB Device Defaults", lines, sizeof lines / sizeof lines[0], UI_MODAL_LINES_LEFT);
}

void ui_usbdisks_handle_key(UINT16 key)
{
    const UINT8 sc = (UINT8)(key & 0xFF);
    if (KBD_KEY_IS_E0(key)) {
        switch (sc) {
        case 0x48: select_row(g_sel - 1); return;
        case 0x50: select_row(g_sel + 1); return;
        case 0x49: select_row(g_sel - LIST_ROWS); return;
        case 0x51: select_row(g_sel + LIST_ROWS); return;
        case 0x47: select_row(0); return;
        case 0x4F: select_row(g_n - 1); return;
        case 0x53: ask_remove(); return;
        case 0x1C: toggle(); return;
        default:   return;
        }
    }
    switch (sc) {
    case 0x3B: help(); return;                         /* F1 */
    case 0x1C: case 0x39: toggle(); return;            /* Enter · Space */
    default: return;
    }
}

/* The strip at the bottom: what the mouse can press. */
static const struct { UINT8 col; const char *key, *what; void (*go)(void); } strip[] = {
    { 1,  "F1",    "Help",          help },
    { 11, "Enter", "Shown/Hidden",  toggle },
    { 32, "Del",   "Remove",        ask_remove },
};

BOOLEAN ui_usbdisks_handle_click(INT32 px, INT32 py, UINT8 button)
{
    if (button == 1) return FALSE;
    const int col = px / (INT32)UI_CELL_W, row = py / (INT32)UI_CELL_H;
    if (row == LAYER3_HOTKEY_ROW) {
        for (size_t i = 0; i < sizeof strip / sizeof strip[0]; i++)
            if (col >= strip[i].col && col <= strip[i].col + (int)(strlen(strip[i].key) + strlen(strip[i].what))) strip[i].go();
        return col < (int)UI_COLS - 9;                 /* Esc Exit */
    }
    const int i = g_top + row - LIST_ROW;
    if (row < LIST_ROW || row >= LIST_ROW + LIST_ROWS || i >= g_n) return TRUE;
    const UINT64 now = tsc_rdtsc();
    const BOOLEAN twice = g_click_row == i && tsc_to_us(now - g_click_tsc) <= 400000;
    select_row(i);
    if (twice || (col >= COL_DEF && col < COL_NOW - 1)) { g_click_row = -1; toggle(); return TRUE; }
    g_click_row = i;
    g_click_tsc = now;
    return TRUE;
}

void ui_usbdisks_handle_wheel(INT32 delta) { select_row(g_sel - delta * 3); }

static void put(UINT32 col, UINT32 row, const char *t, UINT32 w, UINT32 fg, UINT32 bg)
{
    char b[UI_COLS + 1];
    snprintf(b, sizeof b, "%.*s", (int)(w < UI_COLS ? w : UI_COLS), t);
    ui_draw_string(&hypervisor_surface, col, row, b, fg, bg);
}

static void rule(UINT32 row)
{
    surface_t *s = &hypervisor_surface;
    ui_draw_char(s, 0, row * UI_CELL_H, 0xC7, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, (UI_COLS - 1) * UI_CELL_W, row * UI_CELL_H, 0xB6, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    for (UINT32 c = 1; c < UI_COLS - 1; c++) ui_draw_char(s, c * UI_CELL_W, row * UI_CELL_H, 0xC4, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
}

static void now_text(const usb_auto_dev_t *d, char *out, size_t cap)
{
    if (!d->here)        snprintf(out, cap, "Not connected");
    else if (d->named)    snprintf(out, cap, "Set in Devices");
    else if (d->in_guest) snprintf(out, cap, "Guest%s%s", d->where[0] ? ", " : "", d->where);
    else                  snprintf(out, cap, "This computer");
}

static void draw(void)
{
    surface_t *s = &hypervisor_surface;
    char t[160];
    if (!s->pixels) return;
    layer3_topbar_begin(s);
    snprintf(t, sizeof t, "USB Device Defaults - %.50s", meta_machine_name());
    put(1, LAYER3_MENUBAR_ROW, t, UI_COLS - 20, UI_PAL_TOPBAR_ACCENT, UI_PAL_TOPBAR_BG);
    snprintf(t, sizeof t, "%d %s", g_n, g_n == 1 ? "device" : "devices");
    layer3_topbar_title(s, t);

    layer3_body_box_full(s, 1, LAYER3_HOTKEY_ROW - 1);
    put(COL_NAME, HEAD_ROW, "Device",  20, UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG);
    put(COL_SIZE, HEAD_ROW, "Size",    8,  UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG);
    put(COL_DEF,  HEAD_ROW, "Default", 8,  UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG);
    put(COL_NOW,  HEAD_ROW, "Now",     8,  UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG);
    rule(LIST_ROW - 1);
    rule(LIST_ROW + LIST_ROWS);

    for (int i = g_top; i < g_n && i < g_top + LIST_ROWS; i++) {
        const usb_auto_dev_t *d = &g_d[i];
        const UINT32 row = LIST_ROW + (UINT32)(i - g_top);
        const BOOLEAN sel = i == g_sel;
        const UINT32 bg = sel ? UI_PAL_SELECT_BG : UI_PAL_BODY_BG;
        const UINT32 fg = sel ? UI_PAL_SELECT_TEXT : !d->here ? UI_PAL_BODY_DIM : UI_PAL_BODY_TEXT;
        if (sel) ui_fill_rect(s, 2 * UI_CELL_W, row * UI_CELL_H, (COL_BAR - 3) * UI_CELL_W, UI_CELL_H, bg);
        /* «SanDisk Ultra 32 GB» → the name and the size */
        size_t cut = strlen(d->name), len = cut;
        if (len > 3 && d->name[len - 1] == 'B' && d->name[len - 3] == ' ') {
            cut = len - 3;
            while (cut && d->name[cut - 1] != ' ') cut--;
        }
        put(COL_NAME, row, d->name, (UINT32)(cut < COL_SIZE - COL_NAME - 1 ? cut : COL_SIZE - COL_NAME - 1), fg, bg);
        if (cut < len) put(COL_SIZE, row, d->name + cut, 9, fg, bg);
        put(COL_DEF, row, d->shown ? "Shown" : "Hidden", 8, fg, bg);
        now_text(d, t, sizeof t);
        put(COL_NOW, row, t, COL_BAR - COL_NOW - 2, fg, bg);
    }
    if (g_n > LIST_ROWS) {                              /* where we are in a long list */
        const int at = g_top * (LIST_ROWS - 1) / (g_n - LIST_ROWS);
        for (int r = 0; r < LIST_ROWS; r++)
            ui_draw_char(s, COL_BAR * UI_CELL_W, (UINT32)(LIST_ROW + r) * UI_CELL_H, r == at ? 0xDB : 0xB0, UI_PAL_BODY_DIM, UI_PAL_BODY_BG);
    }

    const char *a, *b;
    if (!g_n) {
        put(COL_NAME, LIST_ROW, "(no USB device yet)", 40, UI_PAL_BODY_DIM, UI_PAL_BODY_BG);
        a = "A USB device is listed here once this machine has met it.";
        b = "";
    } else {
        const usb_auto_dev_t *d = &g_d[g_sel];
        a = d->shown ? "Shown: when it is plugged in, the guest gets it on a USB port set to"
                     : "Hidden: when it is plugged in, it stays with this computer.";
        b = d->named ? "Host USB Device, (auto).  Now Devices names it, and that decides."
            : d->shown ? "Host USB Device, (auto)." : "";
        if (d->named && !d->shown) b = "Now Devices names it, and that decides.";
    }
    put(COL_NAME, ABOUT_ROW,     a, UI_COLS - 6, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
    put(COL_NAME, ABOUT_ROW + 1, b, UI_COLS - 6, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

    layer3_botbar_begin(s);
    for (size_t i = 0; i < sizeof strip / sizeof strip[0]; i++) layer3_botbar_slot(s, strip[i].col, strip[i].key, strip[i].what);
    layer3_botbar_esc_exit(s);

    s->used.x = s->used.y = 0;
    s->used.w = UI_COLS * UI_CELL_W;
    s->used.h = UI_ROWS * UI_CELL_H;
    s->dirty = s->used;
}

void ui_usbdisks_tick(void)
{
    if (g_asking && !ui_modal_is_visible()) {
        g_asking = FALSE;
        if (!ui_modal_was_cancelled()) usb_auto_remove(&g_del);
        g_dirty = TRUE;
    }
    if (g_dirty || tsc_to_us(tsc_rdtsc() - g_read_tsc) > 200000) read_list();       /* one plugged in or pulled out */
    if (!g_dirty) return;
    draw();
    g_dirty = FALSE;
}
