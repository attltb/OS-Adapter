/*
 * mouse_dev.c — Host-side mouse abstraction layer.
 *
 * Unified entry point for all mouse input (USB, PS/2, etc.).
 * All physical drivers report events via mouse_dev_report().
 * Accumulates movement deltas and tracks button state.
 *
 * This module has NO dependency on guest devices or PS/2 protocol.
 * Raw deltas are placed in internal accumulators; the guest device
 * (i8042 aux port) pulls from them via mouse_dev_get_deltas().
 */

#include "tools/macro.h"   /* Record Input (§mac-rec) */
#include "config/setup_cfg.h"   /* mouse_speed — Devices ▶ PS/2 */
#include "driver/mouse_dev.h"
#include "driver/input_sink.h"
#include "tools/tsc.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "tools/serial.h"

/* ================================================================== */
/* Internal state                                                      */
/* ================================================================== */

/* §in-sink — one accumulator per guest mouse (PS/2 · USB ports 1-4).
 * While the host UI holds the machine every report goes to the PS/2 one, which
 * is what the UI cursor reads (input_router on_mouse_dev_update). */
typedef struct {
    INT16  delayed_dx;
    INT16  delayed_dy;
    INT8   delayed_dz;
    UINT8  button_status;       /* current button state */
    UINT8  prev_button_status;  /* previous state for change detection */
} mouse_acc_t;
static mouse_acc_t mouse_s[INPUT_SINKS];
static volatile UINT8 g_msink_default = INPUT_SINK_PS2, g_msink = INPUT_SINK_PS2;
void mouse_dev_set_default_sink(UINT8 s) { g_msink_default = s; g_msink = s; }
void mouse_dev_set_sink(UINT8 s)         { g_msink = s; }
void mouse_dev_reset_sink(void)          { g_msink = g_msink_default; }
extern BOOLEAN ui_consumes_input(void);

/* 누적기는 두 스레드가 만진다 — 쓰는 쪽은 입력원 스레드(evdev 입력 스레드 · SDL present 워커),
 * 꺼내는 쪽은 i8042 의 보고 시계(vCPU).  `+=` 와 «꺼내고 0» 이 엇갈리면 델타가 사라진다.
 * 구간이 몇 명령뿐이라 스핀락이다. */
static volatile char g_mlock;
static inline void mlock(void)   { while (__atomic_test_and_set(&g_mlock, __ATOMIC_ACQUIRE)) __builtin_ia32_pause(); }
static inline void munlock(void) { __atomic_clear(&g_mlock, __ATOMIC_RELEASE); }

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

static void (*notify_cb)(void);

void mouse_dev_set_notify(void (*cb)(void))
{
    notify_cb = cb;
}

void mouse_dev_init(void)
{
    memset(mouse_s, 0, sizeof mouse_s);

    notify_cb = NULL;
}

/* ================================================================== */
/* Report event (called by host drivers)                               */
/* ================================================================== */

/* §mouse-lat — host time of the first report still sitting in the accumulator
 * (0 = empty), and the one the last mouse_dev_get_deltas took.  Read by the
 * i8042's MOUSE_LAT latency probe. */
static UINT64 g_first_tsc;
UINT64 g_mouse_taken_first_tsc;

/* §mouse-dpi — the counts a period mouse would have sent for the same hand motion.
 * A mouse today reports a few thousand counts per inch where a PS/2 mouse reported
 * at most 8 counts/mm (~203 cpi — the resolution the guest picks with E8; Win98
 * picks 8), and the guest's driver accelerates by counts PER PACKET (Win98 doubles
 * past 2), so raw modern counts cross it at a hand speed that never did on the
 * hardware: a slow move goes 1, 2, then 6 px a packet (MOUSE_TRACE, 10-31).
 *   host cpi  = the device's own (host/mouse_cpi.c: HID++ follows the cpi button,
 *               else udev hwdb's default); MOUSE_DPI=<cpi> overrides, MOUSE_DPI=0
 *               passes counts 1:1; unknown → MOUSE_DPI_ASSUMED.
 *   guest cpi = MOUSE_DPI_GUEST (Setup Mouse Speed when unset — auto = «host», §mouse-host below):
 *               <cpi> = a mouse of that cpi that ignores E8.  MOUSE_DPI_GUEST=0 follows the resolution the
 *               guest set (i8042 → mouse_dev_set_guest_cpmm) — the period distance
 *               (Win98: 203 cpi), which the user found too slow to use (10-31).
 *               MOUSE_DPI_GUEST=[<n>]/<d> makes it n/d of the host cpi ("/4" =
 *               a quarter), so the mouse's own cpi button changes the guest's
 *               speed as it does the host's.
 *               Packets stay at the guest's sample rate either way; a higher cpi
 *               only makes each packet's count larger (and reaches the guest's
 *               acceleration sooner).
 * The fraction carries to the next report so slow motion is not lost.  Under mlock
 * (backends report from their own threads). */
#define MOUSE_DPI_ASSUMED 800
__attribute__((weak)) void host_mouse_cpi_init(void) {}
__attribute__((weak)) int  host_mouse_cpi(void) { return 0; }
static INT32 g_dpi_env = -1, g_dpi_guest_env;   /* -1 = not read yet */
static INT32 g_dpi_ratio_n, g_dpi_ratio_d;      /* MOUSE_DPI_GUEST=n/d — 0 = not a ratio */
static BOOLEAN g_dpi_host_ptr;                  /* MOUSE_DPI_GUEST=host — §mouse-host */
static volatile INT32 g_guest_c10 = 4 * 254;    /* guest counts per 10 in (E8 default 4/mm) */
static INT32 g_dpi_host_was, g_dpi_guest_was;
static INT64 g_dpi_rx, g_dpi_ry;
void mouse_dev_set_guest_cpmm(UINT32 cpmm)      /* guest device: the resolution it was told */
{
    __atomic_store_n(&g_guest_c10, (INT32)(cpmm * 254), __ATOMIC_RELAXED);
}
/* §mouse-host — «Host Pointer» (Setup ▶ Devices ▶ PS/2 ▶ Mouse Speed, the default from 12-15): the guest gets
 * what a desktop's pointer would have moved, the way QEMU's window passes the host cursor's motion on.
 *   1. the mouse's counts → libinput, as a desktop's two knobs set it (Setup ▶ Pointer Speed · Mouse Acceleration):
 *      acceleration off (the default — the user, 12-15: with the guest's curve on top of ours, a reach planned at one
 *      hand speed missed at another, so every click took a chain of corrections) = libinput's «flat», one factor
 *      1 + speed at any hand speed · on = libinput's «adaptive» (GNOME's and KDE's own default), ported below from libinput src/filter.c · filter-mouse.c (MIT, © 2006-2009 Simon Thum,
 *      © 2012 Jonas Ådahl, © 2014-2015 Red Hat): counts normalised to 1000 dpi, velocity from two trackers
 *      (libinput's default without the velocity-averaging quirk), Simpson's average of the profile between the
 *      last and this velocity.  Not ported: the separate low-dpi filter libinput takes for a mouse it knows is
 *      < 1000 dpi.  Bare metal has no libinput, so this runs here on every backend alike.
 *   2. screen pixels → guest pixels by the size the guest picture is drawn at (render/scale_geom_view), so a
 *      640x480 guest stretched over a 2560-wide monitor moves as far on the glass as the host cursor would.
 * The guest's own acceleration then applies on top — as under QEMU.  The fraction carries to the next report. */
#define HP_DEFAULT_DPI   1000                       /* libinput DEFAULT_MOUSE_DPI */
#define HP_TIMEOUT_US    1000000.0                  /* MOTION_TIMEOUT */
#define HP_UNDEF_DIR     0xffu
extern BOOLEAN scale_geom_view(UINT32 *uw, UINT32 *uh, UINT32 *dw, UINT32 *dh) __attribute__((weak));
typedef struct { double dx, dy, t; UINT32 dir; } hp_tracker_t;
static hp_tracker_t g_hp_tr[2];
static UINT32 g_hp_cur;
static double g_hp_last_v, g_hp_fx, g_hp_fy;
static INT32  g_hp_dpi_was = -1;
static UINT32 hp_dir(double x, double y)            /* libinput xy_get_direction — N = bit 0, clockwise */
{
    if (fabs(x) < 2.0 && fabs(y) < 2.0) {
        enum { N = 1, NE = 2, E = 4, SE = 8, S = 16, SW = 32, W = 64, NW = 128 };
        if (x > 0 && y > 0) return S | SE | E;
        if (x > 0 && y < 0) return N | NE | E;
        if (x < 0 && y > 0) return S | SW | W;
        if (x < 0 && y < 0) return N | NW | W;
        if (x > 0) return NE | E | SE;
        if (x < 0) return NW | W | SW;
        if (y > 0) return SE | S | SW;
        if (y < 0) return NE | N | NW;
        return HP_UNDEF_DIR;
    }
    double r = atan2(y, x);
    r = fmod(r + 2.5 * M_PI, 2 * M_PI);
    r *= 4 * M_1_PI;
    return (1u << ((int)(r + 0.9) % 8)) | (1u << ((int)(r + 0.1) % 8));
}
/* accelerator_set_speed — libinput's «speed» s (-1 .. 1; Setup ▶ Pointer Speed in quarters): threshold
 * 0.4 − 0.25 s u/ms (floor 0.2) · max factor 2 + 1.5 s · incline 1.1 + 0.75 s.  At −1 the cap is 0.5. */
static double g_hp_threshold = 0.4 / 1000.0, g_hp_incline = 1.1, g_hp_max = 2.0;
static INT32  g_hp_speed_was = -99, g_hp_accel_was = -1;
static double g_hp_flat = 1.0;                      /* accelerator_set_speed_flat: max(0.005, 1 + s) */
static void hp_set_speed(INT32 q, INT32 accel)
{
    if (q == g_hp_speed_was && accel == g_hp_accel_was) return;
    g_hp_speed_was = q; g_hp_accel_was = accel;
    double sp = q / 4.0;
    g_hp_threshold = (0.4 - 0.25 * sp) / 1000.0;
    if (g_hp_threshold < 0.2 / 1000.0) g_hp_threshold = 0.2 / 1000.0;
    g_hp_max = 2.0 + 1.5 * sp;
    g_hp_incline = 1.1 + 0.75 * sp;
    g_hp_flat = 1.0 + sp < 0.005 ? 0.005 : 1.0 + sp;
    serial_printf("[mouse] §mouse-host: speed %a · acceleration %a\n", (UINT64)(UINTN)setup_pointer_speed_name(q),
                  (UINT64)(UINTN)(accel ? "on (libinput adaptive)" : "off (flat)"));
}
static double hp_profile(double v)                  /* pointer_accel_profile_linear · v in 1000-dpi units/µs */
{
    const double threshold = g_hp_threshold, incline = g_hp_incline, max_accel = g_hp_max;
    double f;
    if (v * 1000.0 < 0.07)  f = 10.0 * v * 1000.0 + 0.3;
    else if (v < threshold) f = 1.0;
    else                    f = incline * (v - threshold) * 1000.0 + 1.0;
    return f < max_accel ? f : max_accel;
}
static double hp_tr_velocity(const hp_tracker_t *tr, double now)
{
    return hypot(tr->dx, tr->dy) / (now - tr->t + 1.0);
}
static void mouse_host_pointer(INT16 *dx, INT16 *dy)
{
    INT32 dpi = g_dpi_env > 0 && g_dpi_env != 0x7fffffff ? g_dpi_env : host_mouse_cpi();
    if (dpi <= 0) dpi = HP_DEFAULT_DPI;
    if (dpi != g_hp_dpi_was) {
        g_hp_dpi_was = dpi;
        serial_printf("[mouse] §mouse-host: Host Pointer — %d dpi mouse, libinput adaptive curve, guest pixels by the picture's size on screen\n", (INT64)dpi);
    }
    {   const setup_cfg_t *sc = setup_cfg_get();     /* live — Setup ▶ Pointer Speed · Mouse Acceleration */
        const char *e = getenv("MOUSE_POINTER_SPEED"), *a = getenv("MOUSE_POINTER_ACCEL");   /* env wins: -1.0 .. +1.0 · 0|1 */
        INT32 q = e && *e ? setup_pointer_speed_parse(e) : sc ? sc->pointer_speed : 0;
        INT32 ac = a && *a ? a[0] == '1' : sc ? sc->mouse_accel != 0 : 0;
        hp_set_speed(q < -4 ? 0 : q, ac); }
    if (!*dx && !*dy) return;
    double now = (double)tsc_to_us(tsc_rdtsc());     /* host time — input is the host's */
    double nx = (double)*dx * HP_DEFAULT_DPI / dpi, ny = (double)*dy * HP_DEFAULT_DPI / dpi;
    /* trackers_feed (2 trackers) */
    for (int i = 0; i < 2; i++) { g_hp_tr[i].dx += nx; g_hp_tr[i].dy += ny; }
    g_hp_cur ^= 1;
    g_hp_tr[g_hp_cur] = (hp_tracker_t){ 0, 0, now, hp_dir(nx, ny) };
    /* trackers_velocity — with two trackers only offset 1 is looked at */
    double v = 0;
    const hp_tracker_t *t1 = &g_hp_tr[g_hp_cur ^ 1];
    if (t1->t <= now) {
        if (now - t1->t > HP_TIMEOUT_US) v = hypot(t1->dx, t1->dy) / (HP_TIMEOUT_US + 1.0);
        else                             v = hp_tr_velocity(t1, now);   /* a direction change keeps it too */
    }
    double f = g_hp_accel_was ? (hp_profile(v) + hp_profile(g_hp_last_v) + 4.0 * hp_profile((g_hp_last_v + v) / 2)) / 6.0
                              : g_hp_flat;          /* §mouse-host off — libinput «flat» */
    g_hp_last_v = v;
    double px = nx * f, py = ny * f;                 /* screen pixels */
    UINT32 uw, uh, dw, dh;
    if (scale_geom_view && scale_geom_view(&uw, &uh, &dw, &dh)) { px = px * uw / dw; py = py * uh / dh; }
    g_hp_fx += px; g_hp_fy += py;
    double ox = trunc(g_hp_fx), oy = trunc(g_hp_fy);   /* toward zero; the rest carries */
    g_hp_fx -= ox; g_hp_fy -= oy;
    *dx = (INT16)ox; *dy = (INT16)oy;
}

static void mouse_dpi_scale(INT16 *dx, INT16 *dy)
{
    /* Devices ▶ PS/2 Configuration ▶ Mouse Speed is a LIVE item (12-15): Setup writes the running setup_cfg on the
     * spot, so a change of it re-derives the scale here (env MOUSE_DPI_GUEST, when set, still wins and is read once). */
    static INT32 ms_was = -1;
    const char *ge = getenv("MOUSE_DPI_GUEST");
    if (!ge || !*ge) {
        const setup_cfg_t *sc = setup_cfg_get();
        INT32 ms = sc ? sc->mouse_speed : 0;
        if (ms != ms_was) { ms_was = ms; g_dpi_env = -1; g_dpi_ratio_n = g_dpi_ratio_d = 0; }
    }
    if (g_dpi_env < 0) {
        const char *e = getenv("MOUSE_DPI"), *g = ge;
        if (!g || !*g) {             /* Devices ▶ PS/2 Configuration ▶ Mouse Speed */
            g = ms_was == 1 ? "/4" : ms_was == 2 ? "1/1" : ms_was == 3 ? "0" : ms_was == 4 ? "/2" : "1/1";   /* 0 = Host Pointer below */
        }
        g_dpi_env = (e && *e) ? atoi(e) : 0x7fffffff;   /* unset = from the device */
        g_dpi_host_ptr = (ge && *ge) ? !strcmp(ge, "host") : ms_was == 0;   /* §mouse-host — auto = Host Pointer */
        if (g_dpi_host_ptr) {
            if (g_dpi_env == 0) g_dpi_env = 0x7fffffff;  /* MOUSE_DPI=0 (1:1) means nothing to the Host Pointer */
            g_hp_dpi_was = -1;
        } else {
            const char *sl = strchr(g, '/');
            if (sl && atoi(sl + 1) > 0) {
                g_dpi_ratio_n = sl == g ? 1 : atoi(g);
                g_dpi_ratio_d = atoi(sl + 1);
                if (g_dpi_ratio_n <= 0) g_dpi_ratio_n = 1;
                g_dpi_guest_env = 1;                        /* E8 ignored, as for a fixed cpi */
            } else {
                g_dpi_guest_env = atoi(g);
                if (g_dpi_guest_env < 0) g_dpi_guest_env = 0;
            }
        }
        if (g_dpi_env == 0) serial_printf("[mouse] §mouse-dpi: off (MOUSE_DPI=0) — counts pass 1:1\n");
        else if (g_dpi_env == 0x7fffffff) host_mouse_cpi_init();
    }
    if (g_dpi_host_ptr) { mouse_host_pointer(dx, dy); return; }
    if (g_dpi_env == 0 || (!*dx && !*dy)) return;
    INT32 host = g_dpi_env != 0x7fffffff ? g_dpi_env : host_mouse_cpi();
    int assumed = host <= 0;
    if (assumed) host = MOUSE_DPI_ASSUMED;
    INT32 g10 = g_dpi_ratio_d ? (INT32)((INT64)host * 10 * g_dpi_ratio_n / g_dpi_ratio_d)
              : g_dpi_guest_env ? g_dpi_guest_env * 10 : __atomic_load_n(&g_guest_c10, __ATOMIC_RELAXED);
    if (g10 <= 0) g10 = 1;
    if (host != g_dpi_host_was || g10 != g_dpi_guest_was) {
        g_dpi_host_was = host; g_dpi_guest_was = g10;
        g_dpi_rx = g_dpi_ry = 0;
        serial_printf("[mouse] §mouse-dpi: host %d cpi (%a) -> guest %d cpi (%a)\n", (INT64)host,
                      g_dpi_env != 0x7fffffff ? "MOUSE_DPI" : assumed ? "unknown, assumed" : "device",
                      (INT64)(g10 / 10), g_dpi_ratio_d ? "MOUSE_DPI_GUEST ratio of host, E8 ignored"
                                       : g_dpi_guest_env ? "MOUSE_DPI_GUEST, E8 ignored" : "guest E8");
    }
    INT64 h10 = (INT64)host * 10;
    g_dpi_rx += (INT64)*dx * g10;
    g_dpi_ry += (INT64)*dy * g10;
    INT64 ox = g_dpi_rx / h10, oy = g_dpi_ry / h10;   /* toward zero; the rest carries */
    g_dpi_rx -= ox * h10;
    g_dpi_ry -= oy * h10;
    *dx = (INT16)ox; *dy = (INT16)oy;
}

static volatile UINT8 g_host_btn;                                   /* the host mouse's buttons, as last reported */
UINT8 mouse_dev_buttons(void) { return g_host_btn; }

void mouse_dev_report(INT16 dx, INT16 dy, INT8 dz, UINT8 buttons)
{
    if (!g_macro_rec_self) g_host_btn = buttons;
    { extern void mouse_phase_host(INT16 dy); if (dy) mouse_phase_host(dy); }   /* §mouse-phase */
    { extern void mouse_ev_host(INT16, INT16); if (dx || dy) mouse_ev_host(dx, dy); }   /* §mouse-ev */
    UINT8 sink = ui_consumes_input() ? INPUT_SINK_PS2 : g_msink;   /* the UI cursor reads PS/2's */
    if (sink >= INPUT_SINKS) return;                                /* not the guest's mouse */
    const UINT8 hand = buttons;
    if (__builtin_expect(g_macro_in_n, 0) && !g_macro_rec_self && !ui_consumes_input()) buttons = macro_in_mouse(buttons, &dz);   /* §11.19 */
    mlock();
    mouse_acc_t *m = &mouse_s[sink];
    if (!g_macro_rec_self) mouse_dpi_scale(&dx, &dy);               /* a macro's moves are the guest's counts already — the host mouse's
                                                                     *   dpi must not shrink them (100 came out as 7 with a fast mouse plugged in) */
    { extern void mouse_trace(char, INT32, INT32); if (dx || dy) mouse_trace('G', dx, dy); }   /* §mouse-trace */
    if (!g_first_tsc && (dx || dy || dz)) g_first_tsc = tsc_now();
    m->delayed_dx += dx;
    m->delayed_dy += dy;
    m->delayed_dz += dz;
    m->button_status = buttons & 0x07;

    /* Clamp to prevent excessive accumulation */
    if (m->delayed_dx > 2048)  m->delayed_dx = 2048;
    if (m->delayed_dx < -2048) m->delayed_dx = -2048;
    if (m->delayed_dy > 2048)  m->delayed_dy = 2048;
    if (m->delayed_dy < -2048) m->delayed_dy = -2048;
    munlock();
    if (__builtin_expect(g_macro_rec_on, 0)) macro_rec_mouse(dx, dy, dz, hand);   /* what the guest gets: played back as it is */

    if (notify_cb)
        notify_cb();
}

/* ================================================================== */
/* Consume accumulated data (called by guest device)                   */
/* ================================================================== */

BOOLEAN mouse_dev_get_deltas_sink(UINT8 sink, INT16 *dx, INT16 *dy, INT8 *dz, UINT8 *buttons)
{
    if (sink >= INPUT_SINKS) return FALSE;
    mouse_acc_t *m = &mouse_s[sink];
    mlock();
    BOOLEAN has_data = (m->delayed_dx != 0) ||
                       (m->delayed_dy != 0) ||
                       (m->delayed_dz != 0) ||
                       (m->button_status != m->prev_button_status);

    *dx = m->delayed_dx;
    *dy = m->delayed_dy;
    *dz = m->delayed_dz;
    *buttons = m->button_status;

    m->delayed_dx = 0;
    m->delayed_dy = 0;
    m->delayed_dz = 0;
    m->prev_button_status = m->button_status;
    g_mouse_taken_first_tsc = g_first_tsc;
    g_first_tsc = 0;
    munlock();

    return has_data;
}

BOOLEAN mouse_dev_get_deltas(INT16 *dx, INT16 *dy, INT8 *dz, UINT8 *buttons)
{
    return mouse_dev_get_deltas_sink(INPUT_SINK_PS2, dx, dy, dz, buttons);
}

BOOLEAN mouse_dev_has_data(void)
{
    mouse_acc_t *m = &mouse_s[INPUT_SINK_PS2];
    mlock();
    BOOLEAN r = (m->delayed_dx != 0) ||
                (m->delayed_dy != 0) ||
                (m->delayed_dz != 0) ||
                (m->button_status != m->prev_button_status);
    munlock();
    return r;
}

void mouse_dev_clear(void)
{
    mlock();
    for (int i = 0; i < INPUT_SINKS; i++) {
        mouse_s[i].delayed_dx         = 0;
        mouse_s[i].delayed_dy         = 0;
        mouse_s[i].delayed_dz         = 0;
        mouse_s[i].prev_button_status = mouse_s[i].button_status;
    }
    munlock();
}
