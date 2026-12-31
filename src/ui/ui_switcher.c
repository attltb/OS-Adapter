/* ui_switcher.c — the switcher between the programs that run (ui_switcher.h).  Sizes are those of the approved drawing on a
 * 1920x1080 screen (px()), scaled to this one's height. */
#include "ui/ui_switcher.h"
#include "ui/ui_vmenu.h"
#include "ui/ui_manager.h"
#include "ui/ui.h"
#include "driver/kbd_dev.h"
#include "host/runreg.h"
#include "host/seat.h"
#include "render/fb.h"
#include "render/logscreen.h"
#include "tools/serial.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void host_power_off(void);
void input_router_leave_guest(void);        /* driver/input_router.c */
static void off_tick(void);

#define OFF_WAIT_MS 30000                /* how long the guests get to end by themselves */

typedef enum { PG_CARDS, PG_START, PG_OFF, PG_WAIT, PG_FORCE,
               PG_MOFF, PG_MWAIT, PG_MFORCE,                    /* Del on a card: that machine alone (2026-12-31 user) */
               PG_CORES } page_t;                               /* no core is free for one more machine: start it anyway? */

/* input thread -> presenter */
typedef struct { UINT8 kind; UINT16 key; INT32 dx, dy, dz; UINT8 b; } ev_t;     /* kind: 1 key · 2 mouse */
static ev_t g_q[64];
static volatile UINT32 g_qw, g_qr;
static volatile int g_open, g_toggle;
static volatile UINT32 g_gen;

/* presenter only */
static struct {
    page_t      pg;
    run_prog_t  p[32];
    int         n, sel, first, row, act;            /* row 0 = the cards · 1 = the line under them (act) */
    ui_image_t  card[32];
    uint32_t    card_pid[32], card_gen[32];
    char        say[240];
    BOOLEAN     bad;
    mgr_off_t   off[32];
    int         noff, lsel;
    char        status[400];
    uint32_t    t_pid;                              /* PG_MOFF …: the machine */
    char        t_name[64];                         /* … its name · PG_CORES: the one to start */
    char        t_say[240];
    BOOLEAN     t_knows;                            /* PG_MOFF: its OS turns itself off at the power button (else: no «Shut Down») */
    UINT64      t_ms;                               /* … when its power button was pressed */
    INT32       mx, my;
    BOOLEAN     ptr, del_hot;                       /* del_hot: the pointer is on «Del = …» */
    UINT8       btn;
    ui_vmenu_theme_t  th;
    ui_vmenu_layout_t lay;
    surface_t   s;
    UINT64      poll_ms;
    UINT32      sec;
} sw;

static UINT64 now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (UINT64)t.tv_sec * 1000 + (UINT64)t.tv_nsec / 1000000;
}
static void changed(void) { __atomic_add_fetch(&g_gen, 1, __ATOMIC_ACQ_REL); }
static INT32 px(INT32 v) { return (INT32)((INT64)v * (INT64)fb.height / 1080); }
/* A card's height: 240 of 1080 — and on a low screen, where the text does not shrink with the rest, wide enough for its name */
static INT32 card_h(void) { const INT32 h = px(240), m = 8 * 18 * (INT32)sw.th.k * 3 / 4; return h > m ? h : m; }

BOOLEAN ui_switcher_active(void) { return __atomic_load_n(&g_open, __ATOMIC_ACQUIRE) ? TRUE : FALSE; }
UINT64  ui_switcher_token(void)  { return 0x5357ull << 32 | __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE); }
void    ui_switcher_toggle(void) { if (seat_on() && seat_mine()) __atomic_store_n(&g_toggle, 1, __ATOMIC_RELEASE); }

static void push(ev_t e)
{
    const UINT32 w = g_qw;
    if (w - __atomic_load_n(&g_qr, __ATOMIC_ACQUIRE) >= 64) return;
    g_q[w % 64] = e;
    __atomic_store_n(&g_qw, w + 1, __ATOMIC_RELEASE);
}
void ui_switcher_key(UINT16 key, BOOLEAN down) { if (down) push((ev_t){ .kind = 1, .key = key }); }
void ui_switcher_mouse(INT32 dx, INT32 dy, INT32 dz, UINT8 b) { push((ev_t){ .kind = 2, .dx = dx, .dy = dy, .dz = dz, .b = b }); }

/* ---- what runs ---------------------------------------------------------------------------------------------------- */

static BOOLEAN manager_runs(void)
{
    for (int i = 0; i < sw.n; i++) if (sw.p[i].manager) return TRUE;
    return FALSE;
}
static int machines(void)
{
    int k = 0;
    for (int i = 0; i < sw.n; i++) k += !sw.p[i].manager;
    return k;
}
static void look(void)
{
    run_prog_t q[32];
    const uint32_t had = sw.sel < sw.n ? sw.p[sw.sel].pid : 0;
    const int n = runreg_programs(q, 32);
    BOOLEAN same = n == sw.n;
    for (int i = 0; i < n && same; i++) same = q[i].pid == sw.p[i].pid;
    const int plus = sw.sel >= sw.n;
    memcpy(sw.p, q, sizeof q);
    if (same) return;
    sw.n = n;
    if (plus) sw.sel = n;
    else {
        sw.sel = 0;
        for (int i = 0; i < n; i++) if (sw.p[i].pid == had) sw.sel = i;
    }
    if (sw.row == 1 && manager_runs()) sw.act = 1;
    changed();
}
/* the small pictures that are new */
static void pictures(void)
{
    const UINT32 ch = (UINT32)card_h(), cw = ch * 4 / 3;
    for (int i = 0; i < sw.n; i++) {
        const uint32_t pid = sw.p[i].pid, gen = runreg_thumb_gen(pid);
        int k = -1, empty = -1;
        for (int j = 0; j < 32; j++) { if (sw.card_pid[j] == pid) k = j; else if (!sw.card_pid[j] && empty < 0) empty = j; }
        if (k < 0) k = empty;
        if (k < 0 || (sw.card_pid[k] == pid && sw.card_gen[k] == gen && sw.card[k].h == ch)) continue;
        const uint32_t *t = gen ? runreg_thumb(pid) : NULL;
        ui_image_free(&sw.card[k]);
        sw.card_pid[k] = pid; sw.card_gen[k] = gen;
        if (!t) continue;
        const ui_image_t src = { (UINT32 *)t, RUN_THUMB_W, RUN_THUMB_H };
        if (EFI_ERROR(ui_image_resample_cover(&src, cw, ch, &sw.card[k]))) continue;
        for (size_t o = 0; o < (size_t)cw * ch; o++) sw.card[k].px[o] |= 0xFF000000u;
        changed();
    }
}
static const ui_image_t *picture(uint32_t pid)
{
    for (int j = 0; j < 32; j++) if (sw.card_pid[j] == pid && sw.card[j].px) return &sw.card[j];
    return NULL;
}

/* The screen as it is now, filled, blurred and dark: from the small picture (a blur has no use for more). */
static void backdrop(void)
{
    enum { W = 96, H = 72 };
    static UINT32 a[W * H], b[W * H];
    ui_image_free(&sw.th.wall);
    const uint32_t *t = runreg_thumb((uint32_t)getpid());
    if (!t) return;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            UINT32 r = 0, g = 0, l = 0, n = 0;
            for (int j = y * RUN_THUMB_H / H; j < (y + 1) * RUN_THUMB_H / H; j++)
                for (int i = x * RUN_THUMB_W / W; i < (x + 1) * RUN_THUMB_W / W; i++) {
                    const UINT32 c = t[j * RUN_THUMB_W + i];
                    r += c >> 16 & 255; g += c >> 8 & 255; l += c & 255; n++;
                }
            a[y * W + x] = 0xFF000000u | r / n << 16 | g / n << 8 | l / n;
        }
    for (int pass = 0; pass < 4; pass++) {                  /* box blurs, across and down in turn ~ a gaussian */
        const UINT32 *s = pass & 1 ? b : a;
        UINT32 *d = pass & 1 ? a : b;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                UINT32 r = 0, g = 0, l = 0;
                for (int k = -2; k <= 2; k++) {
                    int xx = pass & 1 ? x : x + k, yy = pass & 1 ? y + k : y;
                    xx = xx < 0 ? 0 : xx >= W ? W - 1 : xx; yy = yy < 0 ? 0 : yy >= H ? H - 1 : yy;
                    const UINT32 c = s[yy * W + xx];
                    r += c >> 16 & 255; g += c >> 8 & 255; l += c & 255;
                }
                d[y * W + x] = 0xFF000000u | r / 5 << 16 | g / 5 << 8 | l / 5;
            }
    }
    const ui_image_t src = { a, W, H };
    if (EFI_ERROR(ui_image_resample_cover(&src, fb.width, fb.height, &sw.th.wall))) return;
    surface_t s = { .pixels = sw.th.wall.px, .w = fb.width, .h = fb.height, .stride = fb.width };
    s.used.w = fb.width; s.used.h = fb.height;
    ui_gfx_blend_rect(&s, 0, 0, (INT32)fb.width, (INT32)fb.height, 0x050C16u, 190);
    for (size_t o = 0; o < (size_t)fb.width * fb.height; o++) sw.th.wall.px[o] |= 0xFF000000u;
}

static void free_all(void)
{
    ui_image_free(&sw.th.wall);
    for (int j = 0; j < 32; j++) { ui_image_free(&sw.card[j]); sw.card_pid[j] = 0; }
    free(sw.s.pixels);
    memset(&sw.s, 0, sizeof sw.s);
}
static BOOLEAN room(void)
{
    if (sw.s.pixels && sw.s.w == fb.width && sw.s.h == fb.height) return TRUE;
    free_all();
    if (!fb.width || !fb.height) return FALSE;
    sw.s.pixels = calloc((size_t)fb.width * fb.height, sizeof(UINT32));
    if (!sw.s.pixels) return FALSE;
    sw.s.w = sw.s.stride = sw.s.used.w = fb.width;
    sw.s.h = sw.s.used.h = fb.height;
    ui_vmenu_theme_init(&sw.th, fb.width, fb.height, NULL);
    sw.mx = (INT32)fb.width / 2; sw.my = (INT32)fb.height / 2;
    return TRUE;
}

/* ---- open · close ------------------------------------------------------------------------------------------------- */

void ui_switcher_open(const char *say, BOOLEAN bad)
{
    if (!seat_on()) return;
    if (say && say[0]) { snprintf(sw.say, sizeof sw.say, "%s", say); sw.bad = bad; }
    if (ui_switcher_active()) { changed(); return; }
    if (!say || !say[0]) sw.say[0] = 0;
    __atomic_store_n(&g_qr, __atomic_load_n(&g_qw, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    __atomic_store_n(&g_open, 1, __ATOMIC_RELEASE);         /* from here on the guest gets no input … */
    input_router_leave_guest();                              /* … and what it held is let go of */
    seat_thumb(TRUE);
    sw.pg = PG_CARDS; sw.lsel = 0; sw.row = sw.act = sw.first = 0; sw.ptr = FALSE; sw.btn = 0; sw.status[0] = 0;
    sw.n = 0; sw.sel = 0; sw.poll_ms = 0;
    look();
    /* first choice: the one used before this one; alone: [+].  Opened because a program ended: the screen's own card. */
    sw.sel = say ? 0 : sw.n > 1 ? 1 : sw.n;
    off_tick();
    changed();
}
static UINT32 g_closed;
UINT32 ui_switcher_closed(void) { return __atomic_load_n(&g_closed, __ATOMIC_ACQUIRE); }
static void close_it(void)
{
    static const UINT16 keys[] = { 0x01, 0x1C, KBD_KEY_E0(0x1C), KBD_KEY_E0(0x47) };
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) kbd_dev_force_release(keys[i]);
    __atomic_add_fetch(&g_closed, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_open, 0, __ATOMIC_RELEASE);
    changed();
}
void ui_switcher_drop(void)
{
    if (!ui_switcher_active()) return;
    close_it();
    (void)ui_switcher_retire();
}
BOOLEAN ui_switcher_retire(void)
{
    if (!sw.s.pixels) return FALSE;
    free_all();
    return TRUE;
}

/* ---- «Power Off Computer» ----------------------------------------------------------------------------------------- */

static void off_begin(void)
{
    runreg_set_off_stage(RUN_OFF_WAIT, now_ms());
    for (int i = 0; i < sw.n; i++) if (!sw.p[i].manager) runreg_button(sw.p[i].pid);
    serial_printf("[switcher] power off the computer: %d machine(s)\n", (INT64)machines());
}
static void off_cancel(void)
{
    runreg_set_off_stage(RUN_OFF_NO, 0);
    sw.pg = PG_CARDS;
    changed();
}
static void off_tick(void)
{
    UINT64 t0;
    const int st = runreg_off_stage(&t0);
    if (st == RUN_OFF_NO) { if (sw.pg == PG_WAIT || sw.pg == PG_FORCE) { sw.pg = PG_CARDS; changed(); } return; }
    if (!machines()) { if (ui_mode() == UI_MODE_MANAGER) host_power_off(); return; }     /* only the Manager is left (it is us) */
    const UINT64 dt = now_ms() - t0;
    if (st != RUN_OFF_ASK) {
        BOOLEAN deaf = TRUE;                                /* all that are left do not know the button */
        for (int i = 0; i < sw.n; i++) if (!sw.p[i].manager && sw.p[i].button != 2) deaf = FALSE;
        if ((st == RUN_OFF_WAIT && deaf) || dt > OFF_WAIT_MS) { runreg_set_off_stage(RUN_OFF_ASK, t0); sw.lsel = 0; }
    }
    const page_t want = runreg_off_stage(NULL) == RUN_OFF_ASK ? PG_FORCE : PG_WAIT;
    if (sw.pg != want) { sw.pg = want; sw.lsel = 0; changed(); }
    if (dt / 1000 != sw.sec) { sw.sec = (UINT32)(dt / 1000); changed(); }
}

/* ---- keys --------------------------------------------------------------------------------------------------------- */

static void go(page_t p)
{
    sw.pg = p; sw.lsel = 0; sw.status[0] = 0;
    if (p == PG_START) sw.noff = ui_manager_off_machines(sw.off, 32);
    changed();
}
/* DOS and the like (no ACPI) do not know the power button: «Shut Down» would be nothing but pulling the plug — such a machine
 * gets «Turn Off» alone, and is not asked twice (2026-12-31 user) */
static int  moff_rows(void) { return sw.t_knows ? 3 : 2; }
static void moff_open(void) { sw.t_knows = runreg_button_known(sw.t_pid) ? TRUE : FALSE; go(PG_MOFF); sw.lsel = moff_rows() - 1; }   /* on Cancel */
/* Del: the Manager closes at once (it holds nothing), a machine asks how */
static void del_card(void)
{
    if (sw.row || sw.sel >= sw.n) return;
    const run_prog_t *p = &sw.p[sw.sel];
    sw.say[0] = 0;
    if (!p->manager) {
        sw.t_pid = p->pid;
        snprintf(sw.t_name, sizeof sw.t_name, "%s", p->name);
        moff_open();
        return;
    }
    changed();
    if (sw.n < 2) return;                                   /* nothing else runs: that is «Power Off Computer» */
    if (p->busy) {
        snprintf(sw.say, sizeof sw.say, "%s", p->busy == RUN_BUSY_SETUP ? "The Manager has a machine's settings open.  Close them first." : "The Manager is still working.  Let it finish first.");
        sw.bad = TRUE;
        return;
    }
    const UINT32 pid = p->pid;
    if (pid == (UINT32)getpid()) close_it();
    runreg_ask_off(pid);
}
static BOOLEAN del_page(void) { return sw.pg == PG_MOFF || sw.pg == PG_MWAIT || sw.pg == PG_MFORCE; }
static void del_tick(void)
{
    if (!del_page()) return;
    const run_prog_t *p = NULL;
    for (int i = 0; i < sw.n; i++) if (sw.p[i].pid == sw.t_pid) p = &sw.p[i];
    if (!p) {
        if (sw.t_pid == (UINT32)getpid()) return;           /* us: on the way out */
        snprintf(sw.say, sizeof sw.say, "%.60s is off.", sw.t_name);
        sw.bad = FALSE;
        go(PG_CARDS);
        return;
    }
    if (sw.pg == PG_MOFF && (BOOLEAN)!!p->knows != sw.t_knows) { moff_open(); return; }   /* it started (ended) its OS meanwhile */
    if (sw.pg != PG_MWAIT) return;
    const UINT64 dt = now_ms() - sw.t_ms;
    if (p->button == 2 || dt > OFF_WAIT_MS) { go(PG_MFORCE); sw.lsel = 1; return; }
    if (dt / 1000 != sw.sec) { sw.sec = (UINT32)(dt / 1000); changed(); }
}
static void start(BOOLEAN anyway)
{
    char why[sizeof sw.status];
    serial_printf("[switcher] start '%a'\n", sw.t_name);
    const int r = ui_manager_start_beside(sw.t_name, anyway, why, sizeof why);
    if (r == MGR_START_ASK) { snprintf(sw.t_say, sizeof sw.t_say, "%.239s", why); go(PG_CORES); sw.lsel = 1; return; }
    if (sw.pg != PG_START) go(PG_START);
    snprintf(sw.status, sizeof sw.status, "%s", why);
    changed();
}
static void enter_card(void)
{
    if (sw.row == 1) {
        if (sw.act == 1) { go(PG_OFF); return; }
        if (!ui_manager_open_beside(sw.status, sizeof sw.status)) { snprintf(sw.say, sizeof sw.say, "%.230s", sw.status); sw.bad = TRUE; }
        changed();
        return;
    }
    if (sw.sel >= sw.n) { go(PG_START); return; }
    const UINT32 pid = sw.p[sw.sel].pid;
    if (pid == (UINT32)getpid()) close_it();
    else seat_go(pid);                                      /* closed when the screen is given away */
}
static void enter_list(void)
{
    if (sw.pg == PG_START) {
        if (!sw.noff) { go(PG_CARDS); sw.sel = sw.n; return; }
        snprintf(sw.t_name, sizeof sw.t_name, "%.63s", sw.off[sw.lsel].name);
        start(FALSE);
        return;
    }
    if (sw.pg == PG_CORES) { if (sw.lsel == 0) start(TRUE); else go(PG_START); return; }
    if (sw.pg == PG_MOFF && (BOOLEAN)!!runreg_button_known(sw.t_pid) != sw.t_knows) { moff_open(); return; }   /* the rows were for another state */
    if (sw.pg == PG_MOFF && sw.t_knows && sw.lsel == 0) {
        if (runreg_button(sw.t_pid)) { sw.t_ms = now_ms(); sw.sec = 0; go(PG_MWAIT); }
        serial_printf("[switcher] '%a': power button\n", sw.t_name);
        return;
    }
    if (del_page()) {
        if ((sw.pg == PG_MOFF && sw.lsel == moff_rows() - 2) || (sw.pg == PG_MFORCE && sw.lsel == 0)) {
            serial_printf("[switcher] '%a': turned off now\n", sw.t_name);
            runreg_ask_off(sw.t_pid);
        }
        go(PG_CARDS);
        return;
    }
    if (sw.pg == PG_OFF)        { if (sw.lsel == 0) { off_begin(); off_tick(); } else go(PG_CARDS); }
    else if (sw.pg == PG_WAIT)  off_cancel();
    else if (sw.pg == PG_FORCE) {
        if (sw.lsel != 0) { off_cancel(); return; }
        runreg_set_off_stage(RUN_OFF_LAST, now_ms());
        const UINT32 me = (UINT32)getpid();
        for (int i = 0; i < sw.n; i++) if (!sw.p[i].manager && sw.p[i].pid != me) runreg_ask_off(sw.p[i].pid);
        runreg_ask_off(me);
    }
    changed();
}
static int list_rows(void) { return sw.pg == PG_START ? sw.noff : sw.pg == PG_WAIT || sw.pg == PG_MWAIT ? 1 : sw.pg == PG_MOFF ? moff_rows() : 2; }
static void on_key(UINT16 key)
{
    const UINT8 c = KBD_KEY_CODE(key);
    if (key == 0x01) {                                      /* Esc */
        if (sw.pg == PG_CARDS) { if (sw.row) { sw.row = 0; changed(); } else close_it(); }
        else if (sw.pg == PG_WAIT || sw.pg == PG_FORCE) off_cancel();
        else go(sw.pg == PG_CORES ? PG_START : PG_CARDS);
        return;
    }
    if (c == 0x53 && sw.pg == PG_CARDS) { del_card(); return; }
    if (c == 0x1C) { if (sw.pg == PG_CARDS) enter_card(); else enter_list(); return; }
    if (sw.pg != PG_CARDS) {
        const int n = list_rows();
        if (n > 0 && c == 0x48) sw.lsel = (sw.lsel + n - 1) % n;
        else if (n > 0 && c == 0x50) sw.lsel = (sw.lsel + 1) % n;
        else return;
        sw.status[0] = 0;
        changed();
        return;
    }
    if (sw.row == 1) {
        if (c == 0x48) sw.row = 0;
        else if ((c == 0x4B || c == 0x4D) && !manager_runs()) sw.act ^= 1;
        else return;
    } else if (c == 0x4B) sw.sel = (sw.sel + sw.n) % (sw.n + 1);
    else if (c == 0x4D) sw.sel = (sw.sel + 1) % (sw.n + 1);
    else if (c == 0x47) sw.sel = 0;
    else if (c == 0x4F) sw.sel = sw.n;
    else if (c == 0x50) { sw.row = 1; sw.act = manager_runs() ? 1 : 0; }
    else return;
    changed();
}

/* ---- where things are --------------------------------------------------------------------------------------------- */

typedef struct { INT32 cw, ch, g, p, x0, y; int fit; BOOLEAN scroll; } geo_t;
static geo_t geo(void)
{
    geo_t o;
    const INT32 w = (INT32)fb.width;
    o.ch = card_h(); o.cw = o.ch * 4 / 3; o.g = px(36); o.p = o.cw + o.g; o.y = px(495) - o.ch / 2;
    const int all = sw.n + 1;
    o.fit = (w + o.g - 2 * px(26)) / o.p;
    if (o.fit > 5) o.fit = 5;
    if (o.fit < 1) o.fit = 1;
    o.scroll = all > o.fit;
    if (!o.scroll) { sw.first = 0; o.x0 = (w - all * o.p + o.g) / 2; return o; }
    INT32 margin = (w - o.fit * o.p + o.g) / 2;
    if (margin > px(88)) margin = px(88);
    if (sw.sel < sw.first) sw.first = sw.sel;
    if (sw.sel >= sw.first + o.fit) sw.first = sw.sel - o.fit + 1;
    if (sw.first > all - o.fit) sw.first = all - o.fit;
    o.x0 = margin - sw.first * o.p;
    return o;
}
static const char *const act_text[2] = { "Open Manager", "Power Off Computer..." };
static ui_vmenu_rect_t act_rect(int a)
{
    const INT32 cw = 8 * (INT32)sw.th.k, ch = 16 * (INT32)sw.th.k;
    const BOOLEAN hm = manager_runs();
    INT32 tw = -4 * cw, x;
    for (int i = 0; i < 2; i++) if (!(i == 0 && hm)) tw += (INT32)ui_gfx_text_width(act_text[i], sw.th.k) + 7 * cw;
    x = ((INT32)fb.width - tw) / 2;
    if (a == 0 && hm) return (ui_vmenu_rect_t){ 0, 0, 0, 0 };
    if (a == 1 && !hm) x += (INT32)ui_gfx_text_width(act_text[0], sw.th.k) + 7 * cw;
    return (ui_vmenu_rect_t){ x, px(890), (INT32)ui_gfx_text_width(act_text[a], sw.th.k) + 3 * cw, ch };
}
/* the key hint under everything; its Del part can be clicked */
#define KEYS_1 "Enter = Open    "
#define KEYS_3 "    \xE2\x86\x90\xE2\x86\x92 = Select    \xE2\x86\x93 = More    Esc = Back"
static const char *del_text(void)
{
    if (sw.row || sw.sel >= sw.n || (sw.p[sw.sel].manager && sw.n < 2)) return "";
    return sw.p[sw.sel].manager ? "Del = Close Manager" : "Del = Turn Off";
}
static ui_vmenu_rect_t del_rect(void)
{
    const char *d = del_text();
    if (!*d) return (ui_vmenu_rect_t){ 0, 0, 0, 0 };
    const INT32 a = (INT32)ui_gfx_text_width(KEYS_1, sw.th.k), b = (INT32)ui_gfx_text_width(d, sw.th.k), c = (INT32)ui_gfx_text_width(KEYS_3, sw.th.k);
    return (ui_vmenu_rect_t){ ((INT32)fb.width - a - b - c) / 2 + a, px(970), b, 16 * (INT32)sw.th.k };
}
static BOOLEAN in(INT32 x, INT32 y, INT32 rx, INT32 ry, INT32 rw, INT32 rh) { return x >= rx && x < rx + rw && y >= ry && y < ry + rh; }
/* 0 = nothing · 1 + i = card i · 100/101 = the line under them · 200/201 = the arrows · 300 = «Del = …» */
static int hit(INT32 x, INT32 y)
{
    const geo_t o = geo();
    const ui_vmenu_rect_t d = del_rect();
    if (d.w && in(x, y, d.x - px(12), d.y - px(8), d.w + px(24), d.h + px(16))) return 300;
    for (int a = 0; a < 2; a++) {
        const ui_vmenu_rect_t r = act_rect(a);
        if (r.w && in(x, y, r.x - px(12), r.y - px(8), r.w + px(24), r.h + px(16))) return 100 + a;
    }
    if (o.scroll && sw.first > 0 && in(x, y, 0, o.y, px(60), o.ch)) return 200;
    if (o.scroll && sw.first + o.fit < sw.n + 1 && in(x, y, (INT32)fb.width - px(60), o.y, px(60), o.ch)) return 201;
    for (int i = 0; i <= sw.n; i++) if (in(x, y, o.x0 + i * o.p, o.y, o.cw, o.ch + 24 * (INT32)sw.th.k)) return 1 + i;
    return 0;
}
static void on_mouse(const ev_t *e)
{
    const UINT8 press = (UINT8)(e->b & ~sw.btn);
    sw.btn = e->b;
    if (e->dx || e->dy) {
        sw.mx += e->dx; sw.my += e->dy;
        if (sw.mx < 0) sw.mx = 0;
        if (sw.my < 0) sw.my = 0;
        if (sw.mx >= (INT32)fb.width) sw.mx = (INT32)fb.width - 1;
        if (sw.my >= (INT32)fb.height) sw.my = (INT32)fb.height - 1;
        sw.ptr = TRUE;
        changed();
    }
    if (e->dz) on_key(sw.pg == PG_CARDS ? (e->dz > 0 ? KBD_KEY_E0(0x4B) : KBD_KEY_E0(0x4D)) : (e->dz > 0 ? KBD_KEY_E0(0x48) : KBD_KEY_E0(0x50)));
    if (sw.pg != PG_CARDS) {
        const int r = ui_vmenu_hit(&sw.lay, sw.mx, sw.my, NULL);
        if (r >= 0 && r < list_rows()) {
            if (r != sw.lsel) { sw.lsel = r; changed(); }
            if (press & 1) enter_list();
        }
        if (press & 2) on_key(0x01);
        return;
    }
    const int h = hit(sw.mx, sw.my);
    if (press & 2) { on_key(0x01); return; }
    if ((h == 300) != sw.del_hot) { sw.del_hot = h == 300; changed(); }
    if (h == 300) { if (press & 1) del_card(); return; }
    if (h >= 200) { if (press & 1) { sw.row = 0; sw.sel = h == 200 ? sw.first - 1 : sw.first + geo().fit; changed(); } return; }
    if (h >= 100) { if (sw.row != 1 || sw.act != h - 100) { sw.row = 1; sw.act = h - 100; changed(); } }
    else if (h && (e->dx || e->dy || press)) {
        const geo_t o = geo();
        const INT32 x = o.x0 + (h - 1) * o.p;
        if (!press && (x < 0 || x + o.cw > (INT32)fb.width)) return;       /* a card cut by the edge moves on a click only */
        if (sw.row || sw.sel != h - 1) { sw.row = 0; sw.sel = h - 1; changed(); }
    }
    if (h && (press & 1)) enter_card();
}

void ui_switcher_tick(void)
{
    if (__atomic_exchange_n(&g_toggle, 0, __ATOMIC_ACQ_REL)) {
        if (!ui_switcher_active()) ui_switcher_open(NULL, FALSE);
        else if (sw.pg != PG_WAIT && sw.pg != PG_FORCE) close_it();
    }
    if (!ui_switcher_active()) return;
    const UINT64 t = now_ms();
    if (t - sw.poll_ms >= 100) {
        sw.poll_ms = t;
        runreg_peek(t);
        look();
        del_tick();
        off_tick();
    }
    while (ui_switcher_active() && g_qr != __atomic_load_n(&g_qw, __ATOMIC_ACQUIRE)) {
        const ev_t e = g_q[g_qr % 64];
        __atomic_store_n(&g_qr, g_qr + 1, __ATOMIC_RELEASE);
        if (e.kind == 1) on_key(e.key); else on_mouse(&e);
    }
    if (sw.pg == PG_CARDS && ui_switcher_active()) pictures();
}

/* ---- drawing ------------------------------------------------------------------------------------------------------ */

static void arrow(INT32 cx, INT32 cy, int dir)
{
    const INT32 n = px(22) < 8 ? 8 : px(22);
    for (INT32 i = 0; i < n; i++) ui_gfx_blend_rect(&sw.s, dir > 0 ? cx + n / 2 - i : cx - n / 2 + i, cy - i, 1, 2 * i + 1, 0xFFFFFFu, 220);
}
static void centered(INT32 y, const char *t, UINT32 fg, UINT32 shadow)
{
    const ui_text_style_t st = { .fg = fg, .scale = sw.th.k, .shadow = 0, .shadow_alpha = shadow };
    ui_gfx_text(&sw.s, ((INT32)fb.width - (INT32)ui_gfx_text_width(t, sw.th.k)) / 2, y, t, &st);
}
/* t in as many lines as it takes, the last one ending at `bottom` */
static void say_lines(INT32 bottom, const char *t, UINT32 fg)
{
    char line[4][240];
    int n = 0;
    line[0][0] = 0;
    const UINT32 maxw = fb.width * 9 / 10;
    char buf[240];
    snprintf(buf, sizeof buf, "%s", t);
    for (char *sv, *w = strtok_r(buf, " ", &sv); w; w = strtok_r(NULL, " ", &sv)) {
        char try[240];
        snprintf(try, sizeof try, "%.150s%s%.80s", line[n], line[n][0] ? " " : "", w);
        if (line[n][0] && n < 3 && ui_gfx_text_width(try, sw.th.k) > maxw) { n++; snprintf(line[n], sizeof line[n], "%.200s", w); }
        else memcpy(line[n], try, sizeof try);
    }
    for (int i = 0; i <= n; i++) centered(bottom - (n - i + 1) * 20 * (INT32)sw.th.k, line[i], fg, 200);
}
static void name_text(INT32 cx, INT32 y, INT32 maxw, const char *t, UINT32 fg)
{
    char b[80];
    snprintf(b, sizeof b, "%.70s", t);
    size_t n = strlen(b);
    while (n > 1 && (INT32)ui_gfx_text_width(b, sw.th.k) > maxw) {
        do n--; while (n > 1 && ((UINT8)b[n] & 0xC0) == 0x80);          /* whole characters */
        snprintf(b + n, sizeof b - n, "\xE2\x80\xA6");
    }
    const ui_text_style_t st = { .fg = fg, .scale = sw.th.k, .shadow = 0, .shadow_alpha = 200 };
    ui_gfx_text(&sw.s, cx - (INT32)ui_gfx_text_width(b, sw.th.k) / 2, y, b, &st);
}
static void draw_cards(void)
{
    const geo_t o = geo();
    const INT32 k = (INT32)sw.th.k, th = 16 * k, W = (INT32)fb.width;
    surface_t *s = &sw.s;
    for (int i = 0; i <= sw.n; i++) {
        const INT32 x = o.x0 + i * o.p, y = o.y;
        const BOOLEAN sel = i == sw.sel && sw.row == 0, plus = i == sw.n, cut = x < 0 || x + o.cw > W;
        if (x >= W || x + o.cw <= 0) continue;
        if (sel) {
            const INT32 m = px(14);
            ui_gfx_blend_rect(s, x - m, y - m, o.cw + 2 * m, o.ch + 2 * m + th + px(16), 0xFFFFFFu, 48);
            ui_gfx_frame(s, x - m, y - m, o.cw + 2 * m, o.ch + 2 * m + th + px(16), (UINT32)(px(3) < 2 ? 2 : px(3)), 0xFFFFFFu, 210);
        }
        if (plus) {
            const INT32 a = px(28), t = px(4) < 2 ? 2 : px(4), cx = x + o.cw / 2, cy = y + o.ch / 2;
            const UINT32 c = sel ? 255 : cut ? 80 : 190;
            ui_gfx_blend_rect(s, x, y, o.cw, o.ch, 0xFFFFFFu, 14);
            ui_gfx_blend_rect(s, cx - a, cy - t / 2, 2 * a, t, 0xFFFFFFu, c);
            ui_gfx_blend_rect(s, cx - t / 2, cy - a, t, a - t / 2, 0xFFFFFFu, c);
            ui_gfx_blend_rect(s, cx - t / 2, cy - t / 2 + t, t, a - t / 2, 0xFFFFFFu, c);
            if (sel) {
                const char *lab = "Start a Machine";
                const ui_text_style_t st = { .fg = 0xC4CCD2u, .scale = sw.th.k, .shadow = 0, .shadow_alpha = 110 };
                ui_gfx_text(s, cx - (INT32)ui_gfx_text_width(lab, sw.th.k) / 2, cy + px(46), lab, &st);
            }
        } else {
            const ui_image_t *im = picture(sw.p[i].pid);
            if (im) ui_gfx_image(s, x, y, im, cut ? 80 : sel ? 255 : 205);
            else {
                ui_gfx_blend_rect(s, x, y, o.cw, o.ch, 0x0A1420u, 220);
                ui_vmenu_icon(&sw.th, s, sw.p[i].manager ? UI_VMENU_ICON_WRENCH : UI_VMENU_ICON_MACHINE, x + (o.cw - th) / 2, y + (o.ch - th) / 2, sw.th.pal.dim);
            }
        }
        ui_gfx_frame(s, x - k, y - k, o.cw + 2 * k, o.ch + 2 * k, sw.th.k, sw.th.pal.frame, sel ? 220 : 90);
        if (!cut && !plus) name_text(x + o.cw / 2, y + o.ch + th / 2 + k, o.cw, sw.p[i].name, sel ? 0xFFFFFFu : sw.th.pal.dim);
    }
    if (o.scroll && sw.first > 0) arrow(px(26), o.y + o.ch / 2, -1);
    if (o.scroll && sw.first + o.fit < sw.n + 1) arrow(W - px(26), o.y + o.ch / 2, 1);
    for (int a = 0; a < 2; a++) {
        const ui_vmenu_rect_t r = act_rect(a);
        if (!r.w) continue;
        const BOOLEAN sel = sw.row == 1 && sw.act == a;
        if (sel) {
            ui_gfx_blend_rect(s, r.x - 2 * 8 * k, r.y - 2 * k, r.w + 4 * 8 * k, r.h + 4 * k, 0xFFFFFFu, 60);
            ui_gfx_frame(s, r.x - 2 * 8 * k, r.y - 2 * k, r.w + 4 * 8 * k, r.h + 4 * k, sw.th.k, 0xFFFFFFu, 140);
        }
        const UINT32 fg = sel ? sw.th.pal.text : sw.th.pal.dim;
        const ui_text_style_t st = { .fg = fg, .scale = sw.th.k, .shadow = 0, .shadow_alpha = 120 };
        ui_vmenu_icon(&sw.th, s, a ? UI_VMENU_ICON_POWER : UI_VMENU_ICON_WRENCH, r.x, r.y, fg);
        ui_gfx_text(s, r.x + 3 * 8 * k, r.y, act_text[a], &st);
    }
    const ui_vmenu_rect_t dr = del_rect();
    if (dr.w) {
        const ui_text_style_t st = { .fg = 0x76808Au, .scale = sw.th.k, .shadow = 0, .shadow_alpha = 120 };
        ui_text_style_t sd = st;
        if (sw.del_hot && sw.ptr) sd.fg = sw.th.pal.text;
        ui_gfx_text(s, dr.x - (INT32)ui_gfx_text_width(KEYS_1, sw.th.k), dr.y, KEYS_1, &st);
        ui_gfx_text(s, dr.x, dr.y, del_text(), &sd);
        ui_gfx_text(s, dr.x + dr.w, dr.y, KEYS_3, &st);
    } else centered(px(970), sw.row ? "Enter = Select    \xE2\x86\x90\xE2\x86\x92 = Move    \xE2\x86\x91 = Back to the Cards"
                                    : "Enter = Open" KEYS_3, 0x76808Au, 120);
    if (sw.say[0]) say_lines(px(345) - (card_h() - px(240)) / 2, sw.say, sw.bad ? sw.th.pal.err : sw.th.pal.text);
}

/* «Win98, XP and DOS Games» — the machines that run */
static void names(char *out, size_t cap)
{
    const int m = machines();
    int k = 0;
    out[0] = 0;
    for (int i = 0; i < sw.n; i++) {
        if (sw.p[i].manager) continue;
        const size_t o = strlen(out);
        snprintf(out + o, cap - o, "%s%.60s", !k ? "" : k == m - 1 ? " and " : ", ", sw.p[i].name);
        k++;
    }
}
static void draw_list(void)
{
    ui_vmenu_screen_t sc;
    ui_vmenu_row_t rows[32];
    static char l0[700], l1[160], title[100];
    static const char *lines[2];
    memset(&sc, 0, sizeof sc);
    memset(rows, 0, sizeof rows);
    names(l0, sizeof l0);
    lines[0] = l0; lines[1] = l1; l1[0] = 0;
    sc.lines = lines; sc.nlines = 2;
    sc.rows = rows;
    sc.hint = "Enter = Select    \xE2\x86\x91\xE2\x86\x93 = Move    Esc = Back";
    switch (sw.pg) {
    case PG_START:
        sc.title = "Start a Machine"; sc.nlines = 0;
        for (int i = 0; i < sw.noff; i++) rows[i] = (ui_vmenu_row_t){ .label = sw.off[i].name, .info = sw.off[i].info, .icon = UI_VMENU_ICON_MACHINE };
        sc.nrows = sw.noff; sc.max_rows = 10;
        sc.hint = "Enter = Start    \xE2\x86\x91\xE2\x86\x93 = Select    Esc = Back";
        if (!sw.noff) { sc.note = "Every machine is running."; sc.hint = "Esc = Back"; }
        break;
    case PG_OFF:
        sc.title = "Power Off Computer";
        if (machines()) {
            char t[600];
            snprintf(t, sizeof t, "%s", l0);
            snprintf(l0, sizeof l0, "Running now: %.600s", t);
            snprintf(l1, sizeof l1, "Each machine's power button is pressed.  The computer turns off when all of them are off.");
        } else { snprintf(l0, sizeof l0, "No machine is running."); sc.nlines = 1; }
        rows[0] = (ui_vmenu_row_t){ .label = "Power Off", .icon = UI_VMENU_ICON_POWER };
        rows[1] = (ui_vmenu_row_t){ .label = "Cancel", .soft = TRUE };
        sc.nrows = 2;
        break;
    case PG_WAIT: {
        char t[600];
        snprintf(t, sizeof t, "%s", l0);
        snprintf(l0, sizeof l0, "Waiting for %.600s", t);
        snprintf(l1, sizeof l1, "%u s", sw.sec);
        sc.title = "Turning Off";
        rows[0] = (ui_vmenu_row_t){ .label = "Cancel" };
        sc.nrows = 1;
        break; }
    case PG_MOFF: {
        static const char *const cut[2] = { "Its operating system cannot shut itself down: what is not saved in it is lost.", "The machine keeps running." };
        static const char *const does[3] = { "Presses its power button: its operating system shuts down by itself.",
                                             "Like pulling the plug: what the machine has not saved is lost.", "The machine keeps running." };
        snprintf(title, sizeof title, "Turn Off - %s", sw.t_name);
        sc.title = title;
        sc.nlines = 0;
        if (sw.n == 1) { snprintf(l0, sizeof l0, "Nothing else is running: the computer turns off with it."); sc.nlines = 1; }
        sc.nrows = sc.nnotes = moff_rows();
        sc.notes = sw.t_knows ? does : cut;
        sc.note = sc.notes[sw.lsel < sc.nrows ? sw.lsel : sc.nrows - 1];
        rows[0] = (ui_vmenu_row_t){ .label = "Shut Down", .icon = UI_VMENU_ICON_POWER };
        rows[sc.nrows - 2] = (ui_vmenu_row_t){ .label = sw.t_knows ? "Turn Off Now" : "Turn Off", .icon = UI_VMENU_ICON_POWER };
        rows[sc.nrows - 1] = (ui_vmenu_row_t){ .label = "Cancel", .soft = TRUE };
        break; }
    case PG_MWAIT:
        snprintf(title, sizeof title, "Turning Off - %s", sw.t_name);
        sc.title = title;
        snprintf(l0, sizeof l0, "Its power button was pressed.  %u s", sw.sec);
        sc.nlines = 1;
        rows[0] = (ui_vmenu_row_t){ .label = "Back", .info = "it goes on shutting down" };
        sc.nrows = 1;
        break;
    case PG_MFORCE:
        snprintf(title, sizeof title, "Turn Off - %s", sw.t_name);
        sc.title = title;
        snprintf(l0, sizeof l0, "It is still running: its operating system did not shut down.");
        snprintf(l1, sizeof l1, "Turning it off now loses what is not saved there.");
        rows[0] = (ui_vmenu_row_t){ .label = "Turn Off Now", .icon = UI_VMENU_ICON_POWER };
        rows[1] = (ui_vmenu_row_t){ .label = "Cancel", .soft = TRUE };
        sc.nrows = 2;
        break;
    case PG_CORES: {
        snprintf(title, sizeof title, "Start - %s", sw.t_name);
        sc.title = title;
        snprintf(l0, sizeof l0, "%s", sw.t_say);
        char *nl = strchr(l0, '\n');
        sc.nlines = 1;
        if (nl) { *nl = 0; snprintf(l1, sizeof l1, "%.150s", nl + 1); sc.nlines = 2; }
        rows[0] = (ui_vmenu_row_t){ .label = "Start Anyway", .icon = UI_VMENU_ICON_MACHINE };
        rows[1] = (ui_vmenu_row_t){ .label = "Cancel", .soft = TRUE };
        sc.nrows = 2;
        break; }
    default: {
        char t[600];
        snprintf(t, sizeof t, "%s", l0);
        snprintf(l0, sizeof l0, "Still running: %.600s", t);
        snprintf(l1, sizeof l1, "Turning %s off now loses what is not saved there.", machines() > 1 ? "them" : "it");
        sc.title = "Power Off Computer";
        rows[0] = (ui_vmenu_row_t){ .label = "Turn Off Anyway", .icon = UI_VMENU_ICON_POWER };
        rows[1] = (ui_vmenu_row_t){ .label = "Cancel", .soft = TRUE };
        sc.nrows = 2;
        break; }
    }
    sc.sel = sw.lsel;
    sc.status = sw.status;
    ui_vmenu_draw(&sw.th, &sw.s, &sc, &sw.lay);
}

BOOLEAN ui_switcher_present(void)
{
    const BOOLEAN had = sw.s.pixels && sw.s.w == fb.width && sw.s.h == fb.height;
    if (!room()) return FALSE;
    if (!had) { backdrop(); pictures(); }
    if (sw.pg == PG_CARDS) {
        if (sw.th.wall.px) for (UINT32 y = 0; y < fb.height; y++) memcpy(sw.s.pixels + (size_t)y * sw.s.stride, sw.th.wall.px + (size_t)y * fb.width, (size_t)fb.width * 4);
        else ui_gfx_blend_rect(&sw.s, 0, 0, (INT32)fb.width, (INT32)fb.height, 0x050C16u, 255);
        draw_cards();
    } else draw_list();
    if (sw.ptr) ui_vmenu_draw_pointer(&sw.th, &sw.s, sw.mx, sw.my);
    logscreen_put(&sw.s);
    return TRUE;
}
