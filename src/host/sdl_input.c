/*
 * src/host/sdl_input.c — SDL host-input source (DEV tier)
 * (DESIGN-LINUX-KVM-PIVOT §5.4 input host backend).
 *
 * Dev-tier input source (§5.4: dev=SDL, final=evdev — the evdev source joins
 * this in src/ at phase 5).  Linux-hosted (SDL2), excluded from the freestanding
 * EFI build (SOURCES filter-out in the top Makefile).
 *
 * Input mirrors display (§5.4): dev-box = SDL events (X11/Wayland, window-focus
 * scoped) → final = evdev (raw /dev/input/event*, PID1).  The upper layers are
 * source-agnostic and KEPT: SDL key/mouse events are translated to PS/2 Set 1
 * scancodes here and fed into the real kbd_dev.c / mouse_dev.c (§5.1 TRANSFORM),
 * which the guest i8042 model already pulls from.  Only this source file differs
 * between dev and final; the evdev source is written at the DRM-KMS/PID1 stage.
 *
 *   SDL_Event ─► sdl_input_handle_event ─► kbd_dev_key_down/up ─┐
 *   (present worker thread, sdl_fb.c pump)  mouse_dev_report ────┤
 *                                                  i8042 notify ◄┘ (drains, IRQ1/12)
 *
 * input_router (UI vs guest routing + hotkeys) is DEFERRED — like 1c-3 deferred
 * the host-UI compositing — because it pulls the not-yet-ported UI layer.  With
 * no UI active, every event goes to the guest, so the i8042 drains are wired
 * straight as the kbd_dev/mouse_dev notify callbacks (the bridge below).
 *
 * Threading: SDL events are pumped on the present worker thread (the thread that
 * owns the window).  kbd_dev/i8042 thus run there, raising the guest IRQ while
 * the vCPU thread may be parked in host_wait_for_event's poll().  A wake eventfd
 * (registered in the host poll set) is poked after each event so the park wakes
 * and the run loop dispatches the IRQ immediately instead of waiting for the
 * next PIT tick.  The i8042 outq is touched by both threads with the dev-box
 * no-op lock shim (§5.1 lock TRANSFORM pending) — benign at input rates.
 */
#define _GNU_SOURCE
#include <math.h>
#include "driver/kbd_dev.h"
#include "driver/mouse_dev.h"
#include "event.h"

#include <SDL2/SDL.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <pthread.h>
#include <stdint.h>

/* SDL_Scancode (physical position, layout-independent) → kbd_dev key:
 * a PS/2 Set 1 make code, KBD_KEY_E0() for E0-extended keys, KBD_KEY_PAUSE for
 * Pause, 0 = unmapped.  kbd_dev emits the make on key_down and the break
 * (code|0x80, with the E0 prefix preserved) on key_up. */
static const UINT16 sdl2ps2[SDL_NUM_SCANCODES] = {
    [SDL_SCANCODE_A]=0x1E, [SDL_SCANCODE_B]=0x30, [SDL_SCANCODE_C]=0x2E,
    [SDL_SCANCODE_D]=0x20, [SDL_SCANCODE_E]=0x12, [SDL_SCANCODE_F]=0x21,
    [SDL_SCANCODE_G]=0x22, [SDL_SCANCODE_H]=0x23, [SDL_SCANCODE_I]=0x17,
    [SDL_SCANCODE_J]=0x24, [SDL_SCANCODE_K]=0x25, [SDL_SCANCODE_L]=0x26,
    [SDL_SCANCODE_M]=0x32, [SDL_SCANCODE_N]=0x31, [SDL_SCANCODE_O]=0x18,
    [SDL_SCANCODE_P]=0x19, [SDL_SCANCODE_Q]=0x10, [SDL_SCANCODE_R]=0x13,
    [SDL_SCANCODE_S]=0x1F, [SDL_SCANCODE_T]=0x14, [SDL_SCANCODE_U]=0x16,
    [SDL_SCANCODE_V]=0x2F, [SDL_SCANCODE_W]=0x11, [SDL_SCANCODE_X]=0x2D,
    [SDL_SCANCODE_Y]=0x15, [SDL_SCANCODE_Z]=0x2C,

    [SDL_SCANCODE_1]=0x02, [SDL_SCANCODE_2]=0x03, [SDL_SCANCODE_3]=0x04,
    [SDL_SCANCODE_4]=0x05, [SDL_SCANCODE_5]=0x06, [SDL_SCANCODE_6]=0x07,
    [SDL_SCANCODE_7]=0x08, [SDL_SCANCODE_8]=0x09, [SDL_SCANCODE_9]=0x0A,
    [SDL_SCANCODE_0]=0x0B,

    [SDL_SCANCODE_RETURN]=0x1C, [SDL_SCANCODE_ESCAPE]=0x01,
    [SDL_SCANCODE_BACKSPACE]=0x0E, [SDL_SCANCODE_TAB]=0x0F,
    [SDL_SCANCODE_SPACE]=0x39,
    [SDL_SCANCODE_MINUS]=0x0C, [SDL_SCANCODE_EQUALS]=0x0D,
    [SDL_SCANCODE_LEFTBRACKET]=0x1A, [SDL_SCANCODE_RIGHTBRACKET]=0x1B,
    [SDL_SCANCODE_BACKSLASH]=0x2B, [SDL_SCANCODE_NONUSHASH]=0x2B,
    [SDL_SCANCODE_SEMICOLON]=0x27, [SDL_SCANCODE_APOSTROPHE]=0x28,
    [SDL_SCANCODE_GRAVE]=0x29, [SDL_SCANCODE_COMMA]=0x33,
    [SDL_SCANCODE_PERIOD]=0x34, [SDL_SCANCODE_SLASH]=0x35,
    [SDL_SCANCODE_NONUSBACKSLASH]=0x56,
    [SDL_SCANCODE_CAPSLOCK]=0x3A,

    [SDL_SCANCODE_F1]=0x3B, [SDL_SCANCODE_F2]=0x3C, [SDL_SCANCODE_F3]=0x3D,
    [SDL_SCANCODE_F4]=0x3E, [SDL_SCANCODE_F5]=0x3F, [SDL_SCANCODE_F6]=0x40,
    [SDL_SCANCODE_F7]=0x41, [SDL_SCANCODE_F8]=0x42, [SDL_SCANCODE_F9]=0x43,
    [SDL_SCANCODE_F10]=0x44, [SDL_SCANCODE_F11]=0x57, [SDL_SCANCODE_F12]=0x58,
    [SDL_SCANCODE_SCROLLLOCK]=0x46, [SDL_SCANCODE_NUMLOCKCLEAR]=0x45,

    [SDL_SCANCODE_KP_7]=0x47, [SDL_SCANCODE_KP_8]=0x48, [SDL_SCANCODE_KP_9]=0x49,
    [SDL_SCANCODE_KP_MINUS]=0x4A, [SDL_SCANCODE_KP_4]=0x4B,
    [SDL_SCANCODE_KP_5]=0x4C, [SDL_SCANCODE_KP_6]=0x4D, [SDL_SCANCODE_KP_PLUS]=0x4E,
    [SDL_SCANCODE_KP_1]=0x4F, [SDL_SCANCODE_KP_2]=0x50, [SDL_SCANCODE_KP_3]=0x51,
    [SDL_SCANCODE_KP_0]=0x52, [SDL_SCANCODE_KP_PERIOD]=0x53,
    [SDL_SCANCODE_KP_MULTIPLY]=0x37,

    [SDL_SCANCODE_LCTRL]=0x1D, [SDL_SCANCODE_LSHIFT]=0x2A,
    [SDL_SCANCODE_LALT]=0x38, [SDL_SCANCODE_RSHIFT]=0x36,

    /* E0-extended */
    [SDL_SCANCODE_KP_DIVIDE]=KBD_KEY_E0(0x35), [SDL_SCANCODE_KP_ENTER]=KBD_KEY_E0(0x1C),
    [SDL_SCANCODE_RCTRL]=KBD_KEY_E0(0x1D), [SDL_SCANCODE_RALT]=KBD_KEY_E0(0x38),
    [SDL_SCANCODE_INSERT]=KBD_KEY_E0(0x52), [SDL_SCANCODE_HOME]=KBD_KEY_E0(0x47),
    [SDL_SCANCODE_PAGEUP]=KBD_KEY_E0(0x49), [SDL_SCANCODE_DELETE]=KBD_KEY_E0(0x53),
    [SDL_SCANCODE_END]=KBD_KEY_E0(0x4F), [SDL_SCANCODE_PAGEDOWN]=KBD_KEY_E0(0x51),
    [SDL_SCANCODE_UP]=KBD_KEY_E0(0x48), [SDL_SCANCODE_LEFT]=KBD_KEY_E0(0x4B),
    [SDL_SCANCODE_DOWN]=KBD_KEY_E0(0x50), [SDL_SCANCODE_RIGHT]=KBD_KEY_E0(0x4D),
    [SDL_SCANCODE_LGUI]=KBD_KEY_E0(0x5B), [SDL_SCANCODE_RGUI]=KBD_KEY_E0(0x5C),
    [SDL_SCANCODE_APPLICATION]=KBD_KEY_E0(0x5D),
    [SDL_SCANCODE_PRINTSCREEN]=KBD_KEY_E0(0x37),

    [SDL_SCANCODE_PAUSE]=KBD_KEY_PAUSE,
    [SDL_SCANCODE_LANG1]=KBD_KEY_HANGUL, [SDL_SCANCODE_LANG2]=KBD_KEY_HANJA,
};

/* --- wake eventfd: poke the vCPU's host_wait_for_event poll() from the input
 * thread so a parked HLT guest dispatches the just-raised IRQ at once --- */
static int g_wake_fd = -1;

static void wake_drain(void *ctx)
{
    (void)ctx;
    uint64_t v;
    if (g_wake_fd >= 0) { ssize_t r = read(g_wake_fd, &v, sizeof v); (void)r; }
}

static void wake_poke(void)
{
    host_ev_note();                                /* §host-ev-pending — fd 를 쓰기 «전» */
    if (g_wake_fd >= 0) { uint64_t v = 1; ssize_t r = write(g_wake_fd, &v, sizeof v); (void)r; }
}

/* Called from vmm_register_host_sources (main thread, before the guest runs) so
 * the fd is in the poll set before any concurrent poll(). */
#ifdef _WIN32
static void brk_install(void);   /* §win-break (below) */
#endif
void host_input_register(void)
{
    g_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g_wake_fd >= 0)
        host_event_register(g_wake_fd, wake_drain, NULL);
#ifdef _WIN32
    brk_install();
#endif
}

/* The real input_router (src/driver/input_router.c, UI-campaign increment 1) now
 * owns input_router_set_guest_drains + the kbd_dev/mouse_dev notify callbacks
 * (hotkey detection + UI-vs-guest routing).  The earlier direct bridge here is
 * gone; this backend just feeds raw events into kbd_dev/mouse_dev below. */

static UINT8 g_btn;     /* mouse button bitmap: b0=left b1=right b2=middle */

/* §mouse-raw — the guest gets the mouse's own motion, not the host pointer's.
 *
 * SDL's xrel/yrel on X11 are the X pointer's moves, already through libinput's
 * acceleration; the guest's driver then accelerates again — a doubled curve the
 * period mouse never had (measured 2026-10-31: guest cursor ~2x the host one at
 * 1:1, «crawls, then jumps» on slow moves).  So a thread on its own X connection
 * takes XInput2 (2.1+) raw motion (device counts before any acceleration) and feeds
 * those while the pointer is over our window; the SDL motion is then only the
 * «inside» signal.  Synthetic motion (`mg`, which = MG_WHICH) keeps the SDL path.
 * MOUSE_RAW=0 — the SDL deltas as before.  Falls back to them when X or XI2 2.0
 * is not there (prun's dummy driver never starts it).  Requests 2.2: from 2.1 the
 * raw events keep coming while SDL's window holds the implicit button grab. */
#include "tools/serial.h"   /* serial_printf — KEYLOG */
#include <dlfcn.h>
#ifndef _WIN32
#include <X11/Xlib.h>
#include <X11/extensions/XInput2.h>
#endif
#define MG_WHICH 0x4D47u                   /* synthetic motion (mg_inject) */
static volatile int g_raw_live;            /* the raw thread is delivering */
static volatile int g_raw_inside;          /* pointer over our window (SDL motion seen, no LEAVE since) */
static void wake_poke(void);
/* §mouse-capture (sdl_fb.c) — while captured the pointer cannot leave the window */
void sdl_input_set_captured(BOOLEAN on) { if (on) g_raw_inside = 1; }
#ifndef _WIN32
static void *raw_thread_fn(void *arg)
{
    (void)arg;
    void *x11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL), *xi = dlopen("libXi.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!x11 || !xi) { printf("[sdl] §mouse-raw: no libX11/libXi — SDL deltas\n"); return NULL; }
    Display *(*xopen)(const char *)                         = (Display *(*)(const char *))dlsym(x11, "XOpenDisplay");
    Bool (*xqext)(Display *, const char *, int *, int *, int *) = (Bool (*)(Display *, const char *, int *, int *, int *))dlsym(x11, "XQueryExtension");
    int (*xnext)(Display *, XEvent *)                       = (int (*)(Display *, XEvent *))dlsym(x11, "XNextEvent");
    Bool (*xgetdata)(Display *, XGenericEventCookie *)      = (Bool (*)(Display *, XGenericEventCookie *))dlsym(x11, "XGetEventData");
    void (*xfreedata)(Display *, XGenericEventCookie *)     = (void (*)(Display *, XGenericEventCookie *))dlsym(x11, "XFreeEventData");
    int (*xflush)(Display *)                                = (int (*)(Display *))dlsym(x11, "XFlush");
    Status (*xiqv)(Display *, int *, int *)                 = (Status (*)(Display *, int *, int *))dlsym(xi, "XIQueryVersion");
    int (*xisel)(Display *, Window, XIEventMask *, int)     = (int (*)(Display *, Window, XIEventMask *, int))dlsym(xi, "XISelectEvents");
    if (!xopen || !xqext || !xnext || !xgetdata || !xfreedata || !xflush || !xiqv || !xisel) {
        printf("[sdl] §mouse-raw: missing X symbols — SDL deltas\n"); return NULL; }
    Display *d = xopen(NULL);
    /* ≥ 2.1: raw events reach a root-selecting client even while another client
     * holds a grab.  As a 2.0 client we lost every motion between press and
     * release — the implicit grab SDL's window takes on a button press — and
     * drags stopped working. */
    int op, ev0, er0, maj = 2, min = 2;
    if (!d || !xqext(d, "XInputExtension", &op, &ev0, &er0) || xiqv(d, &maj, &min) != Success
        || maj < 2 || (maj == 2 && min < 1)) {
        printf("[sdl] §mouse-raw: no XInput2 2.1+ — SDL deltas\n"); return NULL; }
    unsigned char mask[XIMaskLen(XI_LASTEVENT)] = {0};
    XISetMask(mask, XI_RawMotion);
    XIEventMask em = { XIAllMasterDevices, sizeof mask, mask };
    xisel(d, DefaultRootWindow(d), &em, 1);
    xflush(d);
    g_raw_live = 1;
    printf("[sdl] §mouse-raw: XInput2 %d.%d raw motion — the guest gets device counts (MOUSE_RAW=0 = SDL deltas)\n", maj, min);
    fflush(stdout);
    double fx = 0, fy = 0;                 /* raw values are doubles; the fraction carries */
    for (;;) {
        XEvent e;
        xnext(d, &e);
        XGenericEventCookie *c = &e.xcookie;
        if (c->type != GenericEvent || c->extension != op || !xgetdata(d, c)) continue;
        if (c->evtype == XI_RawMotion) {
            const XIRawEvent *r = (const XIRawEvent *)c->data;
            const double *v = r->raw_values;
            double ax = 0, ay = 0;
            for (int i = 0; i < r->valuators.mask_len * 8 && i < 2; i++)
                if (XIMaskIsSet(r->valuators.mask, i)) { if (i == 0) ax = *v++; else ay = *v++; }
            if (g_raw_inside) {
                fx += ax; fy += ay;
                INT16 dx = (INT16)fx, dy = (INT16)fy;     /* toward zero */
                fx -= dx; fy -= dy;
                if (dx || dy) { mouse_dev_report(dx, dy, 0, g_btn); wake_poke(); }
            } else fx = fy = 0;
        }
        xfreedata(d, c);
    }
    return NULL;
}
#endif
static void raw_start_once(void)
{
#ifndef _WIN32                                    /* §mouse-raw is X11 (XInput2) — Windows: SDL's deltas */
    static int tried;
    if (tried) return;
    tried = 1;
    const char *e = getenv("MOUSE_RAW");
    if (e && *e == '0') return;
    const char *drv = SDL_GetCurrentVideoDriver();
    if (!drv || strcmp(drv, "x11") != 0) return;
    pthread_t th;
    if (pthread_create(&th, NULL, raw_thread_fn, NULL) == 0) pthread_detach(th);
#endif
}

#ifdef _WIN32
/* §win-break — on Windows a keyboard's Ctrl+Pause arrives as «Break» (scan code 46 with the E0 bit), and SDL2 hands it
 * to us as SDL_SCANCODE_SCROLLLOCK — so the menu chord Ctrl+Alt+Pause read as Ctrl+Alt+ScrollLock: no menu, and no
 * closing it with the same chord (2026-11-26, the user's keyboard; KEYLOG=1 showed sc=71 every time).  Linux evdev
 * reports that key as Pause.  The E0 bit is only in the window message, so the message hook (SDL calls it for every
 * message it pumps, before TranslateMessage) feeds the Pause to kbd_dev itself, and the SCROLLLOCK event SDL may make
 * of the same message is dropped (brk_take).  ★Not «rename SDL's event»: with the UI up the user's real Break produced
 * no SDL key event at all (only Ctrl · Alt in KEYLOG) — the chord could open the menu but never close it.
 * A real ScrollLock (46 without E0) is left alone.  KEYLOG=1 also prints every key message the hook sees. */
static Uint64 g_brk_t[2];                 /* when the last Break down [1] / up [0] message came (SDL ticks) */
static int g_brk_held;
static void wake_poke(void);
static void SDLCALL brk_hook(void *ud, void *hwnd, unsigned int msg, Uint64 wp, Sint64 lp)
{
    (void)ud; (void)hwnd;
    if (msg != 0x100 && msg != 0x101 && msg != 0x104 && msg != 0x105) return;   /* WM_(SYS)KEYDOWN/UP */
    BOOLEAN down = (msg == 0x100 || msg == 0x104);
    {   static int kl = -1;
        if (kl < 0) { const char *e = getenv("KEYLOG"); kl = e && e[0] == '1'; }
        if (kl) serial_printf("[keylog-msg] %a vk=%x sc=%x ext=%d\n", (UINT64)(UINTN)(down ? "down" : "up  "),
                              (UINT64)wp, (UINT64)((lp >> 16) & 0xFF), (UINT64)((lp >> 24) & 1));
    }
    /* §win-korean (2026-12-30) — 한/영 · 한자 of a Korean keyboard: Windows gives them the one-byte scan codes F2 · F1 and
     * only a press, never a release; SDL2 has no name for them (its table ends at 7F) and drops both.  Press + release here. */
    const UINT8 msc = (UINT8)(lp >> 16);
    if (down && (msc == 0xF2 || msc == 0xF1)) {
        const UINT16 hk = msc == 0xF2 ? KBD_KEY_HANGUL : KBD_KEY_HANJA;
        kbd_dev_key_down(hk); kbd_dev_key_up(hk); wake_poke(); return;
    }
    UINT16 k = sdl2ps2[SDL_SCANCODE_PAUSE];
    /* Ctrl let go before Pause: the release comes as plain Pause (45 without E0 · VK_PAUSE), not Break — and SDL drops it
     * (it never saw that key go down).  Without this the Pause stayed held in kbd_dev, and from then on Ctrl+Alt alone
     * made the menu chord: the menu opened and closed on every Ctrl+Alt (2026-12-08, the user's keyboard · KEYLOG). */
    if (!down && g_brk_held && ((lp >> 16) & 0xFF) == 0x45 && !((lp >> 24) & 1)) {
        g_brk_held = 0; kbd_dev_key_up(k); wake_poke(); return;
    }
    if (((lp >> 16) & 0xFF) != 0x46 || !((lp >> 24) & 1)) return;
    g_brk_t[down ? 1 : 0] = SDL_GetTicks64();
    if (down && !g_brk_held) { g_brk_held = 1; kbd_dev_key_down(k); wake_poke(); }
    /* any Break release lets the Pause go — also the other order (Pause down first = SDL's Pause, Ctrl after: the
     * release is then Break, and the SCROLLLOCK SDL makes of it is dropped by brk_take) */
    else if (!down) { g_brk_held = 0; if (kbd_dev_is_pressed(k)) { kbd_dev_key_up(k); wake_poke(); } }
}
static BOOLEAN brk_take(BOOLEAN down)
{
    /* the SCROLLLOCK event SDL makes of a Break message comes right after it (same pump) — 250 ms is margin */
    Uint64 t = g_brk_t[down ? 1 : 0];
    if (!t || SDL_GetTicks64() - t > 250) return FALSE;
    g_brk_t[down ? 1 : 0] = 0;
    return TRUE;
}
static void brk_install(void) { SDL_SetWindowsMessageHook(brk_hook, NULL); }
#endif

void sdl_input_handle_event(const SDL_Event *ev)
{
    switch (ev->type) {
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        {   /* KEYLOG=1 — what SDL hands us (scancode · keycode · modifiers): a key that never reaches kbd_dev shows here */
            static int kl = -1;
            if (kl < 0) { const char *e = getenv("KEYLOG"); kl = e && e[0] == '1'; }
            /* to the log, not stderr: a stderr line cost 25-50 ms on Windows (2026-11-26) — on this thread that is the
             * event pump, and with the keyboard grab (a low-level hook) every key on the whole desktop waits for it */
            if (kl) serial_printf("[keylog] %a sc=%d (%a) sym=%x mod=%x rep=%d ps2 %x\n",
                                  (UINT64)(UINTN)(ev->type == SDL_KEYDOWN ? "down" : "up  "), (UINT64)ev->key.keysym.scancode,
                                  (UINT64)(UINTN)SDL_GetScancodeName(ev->key.keysym.scancode), (UINT64)ev->key.keysym.sym,
                                  (UINT64)ev->key.keysym.mod, (UINT64)ev->key.repeat,
                                  (UINT64)((ev->key.keysym.scancode > 0 && ev->key.keysym.scancode < SDL_NUM_SCANCODES)
                                           ? sdl2ps2[ev->key.keysym.scancode] : 0u));
        }
        SDL_Scancode sc = ev->key.keysym.scancode;
#ifdef _WIN32
        if (sc == SDL_SCANCODE_SCROLLLOCK && brk_take(ev->type == SDL_KEYDOWN)) return;   /* §win-break — the hook fed it */
#endif
        if (ev->key.repeat) return;            /* kbd_dev does its own typematic */
        if (sc <= 0 || sc >= SDL_NUM_SCANCODES) return;
        UINT16 k = sdl2ps2[sc];
        if (!k) return;
        if (ev->type == SDL_KEYDOWN) kbd_dev_key_down(k);
        else                         kbd_dev_key_up(k);
        wake_poke();
        break;
    }
    case SDL_WINDOWEVENT:
        if (ev->window.event == SDL_WINDOWEVENT_LEAVE) g_raw_inside = 0;   /* §mouse-raw */
        break;
    case SDL_MOUSEMOTION:
        if (ev->motion.which != MG_WHICH) {                                /* §mouse-raw */
            raw_start_once();
            g_raw_inside = 1;
            if (g_raw_live) break;           /* the raw thread delivers the motion */
        }
        if (ev->motion.xrel || ev->motion.yrel) {
            /* SDL yrel +down matches the HID convention usb_mouse fed mouse_dev
             * (i8042 aux applies the PS/2 sign). */
            mouse_dev_report((INT16)ev->motion.xrel, (INT16)ev->motion.yrel, 0, g_btn);
            wake_poke();
        }
        break;
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
        UINT8 bit = ev->button.button == SDL_BUTTON_LEFT   ? 0x1
                  : ev->button.button == SDL_BUTTON_RIGHT  ? 0x2
                  : ev->button.button == SDL_BUTTON_MIDDLE ? 0x4 : 0;
        if (!bit) break;
        if (ev->type == SDL_MOUSEBUTTONDOWN) g_btn |= bit; else g_btn &= (UINT8)~bit;
        mouse_dev_report(0, 0, 0, g_btn);
        wake_poke();
        break;
    }
    case SDL_MOUSEWHEEL: {
        INT8 dz = (INT8)(ev->wheel.y > 0 ? 1 : ev->wheel.y < 0 ? -1 : 0);
        if (dz) { mouse_dev_report(0, 0, dz, g_btn); wake_poke(); }
        break;
    }
    default:
        break;
    }
}

/* Dev-box self-test: synthesize a string as SDL key events (used by the harness
 * to drive the guest headlessly).  Pushes onto the SDL queue so it traverses the
 * exact same handler path as a real keystroke.  Letters/digits/space/enter
 * only — enough to type a command at the FreeDOS prompt. */
void host_input_selftest_type(const char *s)
{
    for (; *s; s++) {
        char c = *s;
        SDL_Scancode sc = 0;
        if (c >= 'a' && c <= 'z') sc = SDL_SCANCODE_A + (c - 'a');
        else if (c >= 'A' && c <= 'Z') sc = SDL_SCANCODE_A + (c - 'A');
        else if (c == ' ') sc = SDL_SCANCODE_SPACE;
        else if (c == '\n' || c == '\r') sc = SDL_SCANCODE_RETURN;
        else if (c >= '1' && c <= '9') sc = SDL_SCANCODE_1 + (c - '1');
        else if (c == '0') sc = SDL_SCANCODE_0;
        else continue;
        SDL_Event d = {0}, u = {0};
        d.type = SDL_KEYDOWN; d.key.keysym.scancode = sc;
        u.type = SDL_KEYUP;   u.key.keysym.scancode = sc;
        SDL_PushEvent(&d);
        SDL_PushEvent(&u);
    }
}

/* ── Synthetic mouse generator (dev diagnostic) ──────────────────────────
 * Drives a predictable, repeating vertical oscillation via SDL_MOUSEMOTION
 * events — same path as a real mouse (SDL_PushEvent → sdl_input_handle_event
 * → mouse_dev_report) — so the mouse-corruption bug can be reproduced
 * hands-free while the user watches the on-screen cursor deviate.  A pure
 * up/down triangle wave reverses direction at each extreme (the reported
 * "jump happens after a direction change" trigger).  Toggle: console `mg`. */
static pthread_t    g_mg_thread;
static volatile int g_mg_run;

static void mg_inject(int dx, int dy)
{
    SDL_Event e = {0};
    e.type = SDL_MOUSEMOTION;
    e.motion.which = MG_WHICH;               /* §mouse-raw — keeps the SDL path */
    e.motion.xrel = dx;
    e.motion.yrel = dy;
    SDL_PushEvent(&e);
}

/* MOUSEGEN_HZ=<f> — instead of the triangle: a vertical sine at f Hz, peak
 * MOUSEGEN_AMP px (default 200), one event per ms like a 1 kHz mouse.  For
 * §mouse-phase: a hand shaking the mouse. */
static void *mg_sine_fn(double hz, double amp)
{
    double prev = 0; UINT64 i = 0;
    while (g_mg_run) {
        double y = amp * sin(2 * 3.14159265358979 * hz * (double)(++i) / 1000.0);
        int d = (int)lround(y - prev);
        if (d) { mg_inject(0, d); prev += d; }
        usleep(1000);
    }
    return NULL;
}

/* MOUSEGEN_FLICK=1 — rest 300..700 ms, then 80 px in 10 ms, direction alternating:
 * the «rest, flick, rest» a hand does for §mouse-ev start/stop pairing. */
static void *mg_flick_fn(void)
{
    int dir = 1; unsigned r = 12345;
    while (g_mg_run) {
        r = r * 1103515245u + 12345u;
        usleep(300000 + (r >> 8) % 400000);
        for (int i = 0; i < 10 && g_mg_run; i++) { mg_inject(0, 8 * dir); usleep(1000); }
        dir = -dir;
    }
    return NULL;
}

static void *mg_thread_fn(void *arg)
{
    if (getenv("MOUSEGEN_FLICK")) return mg_flick_fn();
    const char *hz = getenv("MOUSEGEN_HZ");
    if (hz && atof(hz) > 0) {
        const char *a = getenv("MOUSEGEN_AMP");
        return mg_sine_fn(atof(hz), a && atof(a) > 0 ? atof(a) : 200.0);
    }
    int step = ((int)(intptr_t)arg) ? 8 : 3;   /* fast vs slow: counts/10ms */
    int amp  = 140;                             /* counts before reversing */
    int y = 0, dir = -1;                        /* start upward (screen -y) */
    while (g_mg_run) {
        mg_inject(0, dir * step);
        y += dir * step;
        if (y <= -amp)     dir = +1;            /* top    → reverse (dir change) */
        else if (y >= amp) dir = -1;            /* bottom → reverse (dir change) */
        usleep(10000);                          /* ~100 Hz */
    }
    return NULL;
}

void host_mousegen_start(int fast)
{
    if (g_mg_run) return;
    g_mg_run = 1;
    if (pthread_create(&g_mg_thread, NULL, mg_thread_fn, (void *)(intptr_t)fast) != 0)
        g_mg_run = 0;
}

void host_mousegen_stop(void)
{
    if (!g_mg_run) return;
    g_mg_run = 0;
    pthread_join(g_mg_thread, NULL);
}

/* ── Synthetic DRAG generator (dev diagnostic) ───────────────────────────
 * Like the mouse generator (mg), but HOLDS the left button while jogging the
 * pointer back and forth HORIZONTALLY at the same coordinates: press, move
 * right, release, press, move left (back to origin), release, repeat — a
 * hands-free window drag that reproduces the Win3.1 Cirrus drag-corruption
 * while you watch on screen.  Uses the SAME SDL-event path as a real mouse
 * (SDL_PushEvent → sdl_input_handle_event → g_btn/mouse_dev_report), so the
 * held button and the per-step redraws are exactly what a hand drag produces
 * — the motion steps carry g_btn=1 because the button-DOWN event is processed
 * first (SDL queue is FIFO).  Position the pointer on the target title bar
 * first (move the real mouse there).  Toggle: console `drag`.  The usleeps
 * run on this dedicated thread, so the guest processes each event in between. */
static pthread_t    g_dg_thread;
static volatile int g_dg_run;
static int          g_dg_amp, g_dg_step;

static void dg_button(int down)
{
    SDL_Event e = {0};
    e.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    e.button.button = SDL_BUTTON_LEFT;
    SDL_PushEvent(&e);
}

static void *dg_thread_fn(void *arg)
{
    (void)arg;
    int amp = g_dg_amp, step = g_dg_step;
    while (g_dg_run) {
        /* dir = +1 (rightward stroke) then -1 (leftward, back to origin) */
        for (int dir = +1; dir >= -1 && g_dg_run; dir -= 2) {
            dg_button(1);  usleep(80000);        /* press in place */
            for (int moved = 0; moved < amp && g_dg_run; moved += step) {
                int d = (amp - moved < step) ? (amp - moved) : step;
                mg_inject(dir * d, 0);           /* move, left button HELD (g_btn=1) */
                usleep(50000);
            }
            dg_button(0);  usleep(120000);       /* release */
        }
    }
    dg_button(0);                                /* never leave the button stuck */
    return NULL;
}

void host_draggen_start(int amp, int step)
{
    if (g_dg_run) return;
    g_dg_amp  = amp  > 0 ? amp  : 120;
    g_dg_step = step > 0 ? step : 12;
    g_dg_run = 1;
    if (pthread_create(&g_dg_thread, NULL, dg_thread_fn, NULL) != 0)
        g_dg_run = 0;
}

void host_draggen_stop(void)
{
    if (!g_dg_run) return;
    g_dg_run = 0;
    pthread_join(g_dg_thread, NULL);
}

int host_draggen_active(void) { return g_dg_run; }
