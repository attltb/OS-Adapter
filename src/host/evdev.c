/*
 * src/host/evdev.c — evdev host-input source (FINAL tier)
 * (DESIGN-LINUX-KVM-PIVOT §5.4 input host backend, §5.5 phase 5a).
 *
 * The final (PID1/no-X) input source, replacing the dev SDL source (§5.4: dev=
 * SDL, final=evdev).  Same upper layers (kbd_dev/mouse_dev → i8042, §5.1
 * TRANSFORM); only the source differs.  Reads /dev/input/event* directly and
 * translates Linux evdev codes → PS/2 Set 1 → kbd_dev / mouse_dev.
 *
 * ★읽기는 전용 입력 스레드가 한다 — 막힘 poll() 로 커널이 사건을 내는 순간 깬다.
 * vCPU 의 호스트 poll 집합에 fd 를 두면 사건은 vCPU 가 그 집합을 볼 때(HLT 파크 ·
 * 경계 서비스 · 1 ms 안전망)에만 읽힌다 — 게스트가 바쁘게 도는 동안 입력이 그 격자에
 * 실린다.  위층(kbd_dev · mouse_dev → 입력 라우터 → i8042)은 SDL 원천이 present 워커에서
 * 부르는 것과 같은 경로이고, 그 경로가 이미 다른 스레드에서의 호출을 견딘다(i8042 락 ·
 * 정숙 게이트 · mouse_dev 스핀락).  IRQ 는 pic_spark → bsp_kick 이 vCPU 를 부른다.
 *
 * Needs read access to /dev/input/event* — granted under the PID1/root appliance
 * (and on a dev VT run as root); not openable from a desktop session as a normal
 * user, which is exactly why dev uses SDL.  Linux-hosted, excluded from the EFI
 * build (SOURCES filter-out in the top Makefile).
 */
#define _GNU_SOURCE
#include "driver/kbd_dev.h"
#include "driver/mouse_dev.h"
#include "event.h"
#include "host/seat.h"
#include "tools/serial.h"   /* serial_printf — 링에도 남겨야 실기에서 회수된다 */
#include "tools/debug/debug_printf.h"   /* DBG_CLS_EVDEV */

/* R-PM-3 host→guest power-button forward: a host KEY_POWER press becomes a guest
 * ACPI PWRBTN# (piix4_acpi raises the SCI for an ACPI OS, or powers off in legacy
 * mode).  Hand-declared to keep this Linux-only file off the guest PCI headers. */
void piix4_acpi_pwrbtn_press(void);

#include <linux/input.h>
#include "guest/usb/usb_ports.h"
#include "host/input_enum.h"   /* classification + Devices ▶ PS/2 · USB rule */
#include "driver/input_sink.h"
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/inotify.h>
#include <poll.h>
#include <pthread.h>
#include "tools/timer.h"   /* timer_register_bsp — 전원 버튼을 vCPU 로 */

/* Linux evdev keycode → kbd_dev key (PS/2 Set 1 make code; KBD_KEY_E0 for
 * E0-extended, KBD_KEY_PAUSE for Pause; 0 = unmapped).  The base AT block
 * (Linux codes 1..88 = ESC..F12) is numerically identical to PS/2 Set 1, so it
 * maps as identity; only the E0-extended cluster needs a lookup. */
static UINT16 lin2ps2(UINT16 code)
{
    if (code >= 1 && code <= 88)
        return code;                 /* base AT set == PS/2 Set 1 make code */
    switch (code) {
    case KEY_KPENTER:    return KBD_KEY_E0(0x1C);
    case KEY_RIGHTCTRL:  return KBD_KEY_E0(0x1D);
    case KEY_KPSLASH:    return KBD_KEY_E0(0x35);
    case KEY_RIGHTALT:   return KBD_KEY_E0(0x38);
    case KEY_HOME:       return KBD_KEY_E0(0x47);
    case KEY_UP:         return KBD_KEY_E0(0x48);
    case KEY_PAGEUP:     return KBD_KEY_E0(0x49);
    case KEY_LEFT:       return KBD_KEY_E0(0x4B);
    case KEY_RIGHT:      return KBD_KEY_E0(0x4D);
    case KEY_END:        return KBD_KEY_E0(0x4F);
    case KEY_DOWN:       return KBD_KEY_E0(0x50);
    case KEY_PAGEDOWN:   return KBD_KEY_E0(0x51);
    case KEY_INSERT:     return KBD_KEY_E0(0x52);
    case KEY_DELETE:     return KBD_KEY_E0(0x53);
    case KEY_LEFTMETA:   return KBD_KEY_E0(0x5B);
    case KEY_RIGHTMETA:  return KBD_KEY_E0(0x5C);
    case KEY_COMPOSE:    return KBD_KEY_E0(0x5D);
    case KEY_SYSRQ:      return KBD_KEY_E0(0x37);   /* PrintScreen (best-effort) */
    case KEY_PAUSE:      return KBD_KEY_PAUSE;
    case KEY_HANGEUL:    return KBD_KEY_HANGUL;
    case KEY_HANJA:      return KBD_KEY_HANJA;
    default:             return 0;
    }
}

/* §multi — the input is the front program's (host/seat.c): the others hold the devices open, not grabbed, and drop what
 * they read.  A key's release only counts when its press was ours (Enter pressed in one program, let go in the next). */
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static int g_seat = 1;
static UINT8 g_down[KEY_CNT];

static UINT8 g_btn;                  /* mouse buttons: b0=left b1=right b2=middle */
static INT16 acc_dx, acc_dy;         /* relative motion accumulated to SYN_REPORT */
static INT8  acc_dz;
static UINT64 g_keys;                /* key events fed to kbd_dev — DBG_CLASSES=EVDEV 가 한 줄씩
                                      * (uinput 헤드리스 검증 tools/test-evdev-uinput.sh 의 판정) */

/* 전원 버튼은 ACPI 상태(pm_sts · SCI)를 바꾼다 — 입력 스레드가 아니라 vCPU 에서. */
static int g_pwr_timer = -1;
static void pwrbtn_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    timer_unregister(g_pwr_timer);
    g_pwr_timer = -1;
    piix4_acpi_pwrbtn_press();
}

/* A mouse that is not the guest's moves only the host UI's cursor — mouse_dev
 * drops a HOST-sink report unless the UI has the input (§in-sink). */
static void mouse_report_gated(INT16 dx, INT16 dy, INT8 dz, UINT8 b)
{
    mouse_dev_report(dx, dy, dz, b);
}

void input_router_volume_key(int dir);              /* driver/input_router.c §host-vol */
void input_router_key_repeat(UINT16 key, int dir);
static void evdev_cb(void *ctx)
{
    int fd = (int)(intptr_t)ctx;
    struct input_event ev;
    while (read(fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
        if (!g_seat) continue;
        if (ev.type == EV_KEY && ev.code < KEY_CNT) {
            if (ev.value == 1) g_down[ev.code] = 1;
            else if (!g_down[ev.code]) continue;
            else if (!ev.value) g_down[ev.code] = 0;
        }
        switch (ev.type) {
        case EV_KEY:
            if (ev.code == KEY_POWER) {
                /* Host power button → guest ACPI PWRBTN# (R-PM-3).  Forward the
                 * press edge only; the release is not meaningful to the guest. */
                if (ev.value == 1 && g_pwr_timer < 0) g_pwr_timer = timer_register_bsp(pwrbtn_fire, NULL, 1);
                break;
            }
            if (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN || ev.code == KEY_MUTE) {
                /* §host-vol — ours, not the guest's */
                const int dir = ev.code == KEY_VOLUMEUP ? 1 : ev.code == KEY_VOLUMEDOWN ? -1 : 0;
                if (ev.value == 1)             input_router_volume_key(dir);
                else if (ev.value == 2 && dir) input_router_key_repeat(0, dir);
                break;
            }
            if (ev.code == BTN_LEFT || ev.code == BTN_RIGHT || ev.code == BTN_MIDDLE) {
                UINT8 bit = ev.code == BTN_LEFT ? 0x1 : ev.code == BTN_RIGHT ? 0x2 : 0x4;
                if (ev.value) g_btn |= bit; else g_btn &= (UINT8)~bit;
                mouse_report_gated(0, 0, 0, g_btn);
            } else if (ev.value == 2) {           /* autorepeat — the guest makes its own; only the volume chord takes it */
                const UINT16 rk = lin2ps2((UINT16)ev.code);
                if (rk) input_router_key_repeat(rk, 0);
            } else {
                UINT16 k = lin2ps2((UINT16)ev.code);
                if (k) {
                    if (ev.value) kbd_dev_key_down(k); else kbd_dev_key_up(k);
                    debug_printf(DBG_CLS_EVDEV, "[evdev-diag] key lin=%u → ps2=0x%x %a (total %d)\n",
                                 (UINT64)ev.code, (UINT64)k, ev.value ? "down" : "up",
                                 (UINT64)(++g_keys));
                }
            }
            break;
        case EV_REL:
            if      (ev.code == REL_X)     acc_dx += (INT16)ev.value;
            else if (ev.code == REL_Y)     acc_dy += (INT16)ev.value;
            else if (ev.code == REL_WHEEL) acc_dz += (INT8)ev.value;
            break;
        case EV_SYN:
            if (ev.code == SYN_REPORT && (acc_dx || acc_dy || acc_dz)) {
                mouse_report_gated(acc_dx, acc_dy, acc_dz, g_btn);   /* yrel +down = HID, i8042 applies PS/2 sign */
                acc_dx = acc_dy = 0; acc_dz = 0;
            }
            break;
        }
    }
}

#define EVDEV_MAX 32
static int g_fds[EVDEV_MAX];        /* -1 = free slot (a device that went away) */
static int g_num[EVDEV_MAX];        /* its /dev/input/event<N> */
static UINT8 g_ksink[EVDEV_MAX];    /* §in-sink — the guest keyboard this device feeds (or HOST) */
static UINT8 g_msink[EVDEV_MAX];    /*            the guest mouse */
static host_input_dev_t g_dev[EVDEV_MAX];
static UINT32 g_route_gen;          /* §usb-live — the settings g_ksink / g_msink were worked out from */
static int g_nfds;
static int g_grab = 1;
static const char *g_only;
static int g_inotify = -1;          /* /dev/input watch (§evdev-hotplug) */

static void log_route(int slot, const char *why)
{
    static const char *const sn[] = { "PS/2", "USB port 1", "USB port 2", "USB port 3", "USB port 4",
                                         "USB port 5", "USB port 6", "USB port 7", "USB port 8" };
    UINT8 sk = g_dev[slot].is_kbd ? g_ksink[slot] : g_msink[slot];
    serial_printf("[evdev] %a%a -> %a%a\n", why, g_dev[slot].label,
                  sk < INPUT_SINKS ? sn[sk] : "host UI only",
                  sk < INPUT_SINKS ? " + host UI" : " (PS/2 · USB Configuration)");
}

/* Open /dev/input/event<n>, keep it if it is input we use: grab it, decide whether
 * the guest gets it too, log it.  Input thread only (the first scan, then hotplug). */
static void open_device(int n, const char *why)
{
    for (int i = 0; i < g_nfds; i++) if (g_fds[i] >= 0 && g_num[i] == n) return;   /* have it */
    char path[32];
    snprintf(path, sizeof path, "/dev/input/event%d", n);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    if (g_only && *g_only) {
        char name[256] = {0};
        ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
        if (!strstr(name, g_only)) { close(fd); return; }
    }
    host_input_dev_t d;
    if (!host_input_classify(fd, &d)) { close(fd); return; }
    int slot = -1;
    for (int i = 0; i < g_nfds; i++) if (g_fds[i] < 0) { slot = i; break; }
    if (slot < 0) {
        if (g_nfds >= EVDEV_MAX) { close(fd); return; }
        slot = g_nfds++;
    }
    if (g_grab && g_seat) ioctl(fd, EVIOCGRAB, (void *)1);
    g_num[slot] = n;
    /* Which of them also feed the guest (Devices ▶ PS/2 Configuration · Main ▶ Host
     * USB).  All of them stay this app's input (hotkeys, menus, Setup) — so no rule
     * can lock the user out of Setup. */
    g_dev[slot] = d;
    g_ksink[slot] = host_input_route(&d, 0);
    g_msink[slot] = host_input_route(&d, 1);
    g_fds[slot] = fd;
    log_route(slot, why);
}

/* §usb-live — a USB port of the guest was given another keyboard / mouse: every device's way is worked out again. */
static void reroute(void)
{
    UINT32 gen;
    (void)usb_ports_input_cfg(&gen);
    if (gen == g_route_gen) return;
    g_route_gen = gen;
    for (int i = 0; i < g_nfds; i++) {
        if (g_fds[i] < 0) continue;
        UINT8 k = host_input_route(&g_dev[i], 0), m = host_input_route(&g_dev[i], 1);
        if (k == g_ksink[i] && m == g_msink[i]) continue;
        g_ksink[i] = k; g_msink[i] = m;
        log_route(i, "(moved) ");
    }
}

/* §evdev-hotplug — the kernel brings input devices up on its own time: QEMU's PS/2
 * mouse a second or two after boot (the Manager, up sooner, missed it), USB devices
 * whenever they enumerate, and anything plugged in later.  Watch /dev/input for new
 * event nodes. */
static void hotplug_read(void)
{
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t len;
    while ((len = read(g_inotify, buf, sizeof buf)) > 0) {
        for (char *q = buf; q < buf + len; ) {
            const struct inotify_event *e = (const struct inotify_event *)q;
            int n;
            if (e->len && sscanf(e->name, "event%d", &n) == 1) open_device(n, "(plugged in) ");
            q += sizeof *e + e->len;
        }
    }
}

static void *evdev_thread(void *arg)
{
    (void)arg;
    /* §evdev-late (2026-12-17) — the first scan is here, not on the main thread: opening a USB input device sleeps
     * 50 ms in the kernel (usbhid_open), one after the other, and the first picture waited for all of them. */
    for (int i = 0; i < EVDEV_MAX; i++) { pthread_mutex_lock(&g_mx); open_device(i, ""); pthread_mutex_unlock(&g_mx); }
    int opened = 0;
    for (int i = 0; i < g_nfds; i++) if (g_fds[i] >= 0) opened++;
    /* ★serial_printf 다 (printf 가 아니다).  이 줄은 「입력이 앱으로 오나」의 유일한
     * 판정 근거인데, printf 는 stdout 으로만 나가고 실기(어플라이언스·new-drm)에는
     * stdout 을 읽을 방법이 없다 — Host Log 링만이 회수 경로다.  2026-08-19 에
     * 실기 입력 사고를 조사하면서 정확히 이 줄이 없어서 판정을 못 했다.
     * serial_printf 는 링 «과» stdout 양쪽에 나가므로 잃는 것은 없다. */
    serial_printf("[evdev] registered %d input device(s)%a%a\n",
                  (UINT64)opened, g_grab ? " (grabbed)" : "",
                  g_inotify >= 0 ? " · watching /dev/input" : " · ★no /dev/input watch (no hotplug)");
    struct pollfd p[EVDEV_MAX + 1];
    for (;;) {
        /* the set is rebuilt every round: hotplug adds devices, a removal frees a slot */
        int np = 0;
        int slot_of[EVDEV_MAX + 1];
        for (int i = 0; i < g_nfds; i++)
            if (g_fds[i] >= 0) { p[np].fd = g_fds[i]; p[np].events = POLLIN; slot_of[np++] = i; }
        int ino = -1;
        if (g_inotify >= 0) { ino = np; p[np].fd = g_inotify; p[np].events = POLLIN; slot_of[np++] = -1; }
        if (!np) return NULL;
        if (poll(p, (nfds_t)np, -1) <= 0) continue;
        pthread_mutex_lock(&g_mx);
        reroute();
        for (int j = 0; j < np; j++) {
            if (j == ino) { if (p[j].revents & POLLIN) hotplug_read(); continue; }
            int i = slot_of[j];
            if (p[j].revents & POLLIN) {
                /* Every device is this app's input — hotkeys, menus, Setup.  Only
                 * the guest's ones (Devices ▶ PS/2) also reach the guest. */
                kbd_dev_set_sink(g_ksink[i]);
                mouse_dev_set_sink(g_msink[i]);
                evdev_cb((void *)(intptr_t)g_fds[i]);
                kbd_dev_reset_sink();
                mouse_dev_reset_sink();
            }
            if (p[j].revents & (POLLERR | POLLHUP | POLLNVAL)) {   /* 장치가 빠졌다 — 헛돌지 않게 뺀다 */
                serial_printf("[evdev] event%d gone — dropped\n", (UINT64)g_num[i]);
                close(g_fds[i]);
                g_fds[i] = -1;
            }
        }
        pthread_mutex_unlock(&g_mx);
    }
    return NULL;
}

/* The kernel waits a grace period (10-20 ms) for each device let go of: one after another that was 170 ms of every switch
 * on a PC with nine of them (2026-12-31).  At the same time they share one. */
static void *ungrab(void *fd) { ioctl((int)(intptr_t)fd, EVIOCGRAB, (void *)0); return NULL; }
void host_input_seat(BOOLEAN on)
{
    pthread_t th[32];
    int nth = 0;
    pthread_mutex_lock(&g_mx);
    if (!on) {                                            /* what is held here is let go of here */
        for (UINT32 c = 0; c < KEY_CNT; c++) {
            const UINT16 k = g_down[c] ? lin2ps2((UINT16)c) : 0;
            g_down[c] = 0;
            if (k) kbd_dev_key_up(k);
        }
        if (g_btn) { g_btn = 0; mouse_report_gated(0, 0, 0, 0); }
        acc_dx = acc_dy = 0; acc_dz = 0;
    }
    for (int i = 0; i < g_nfds; i++) {
        if (g_fds[i] < 0) continue;
        struct input_event ev;
        if (on) while (read(g_fds[i], &ev, sizeof ev) == (ssize_t)sizeof ev) { }      /* what was typed at the other one */
        if (!g_grab) continue;
        if (on) ioctl(g_fds[i], EVIOCGRAB, (void *)1);
        else if (nth < 32 && !pthread_create(&th[nth], NULL, ungrab, (void *)(intptr_t)g_fds[i])) nth++;
        else ungrab((void *)(intptr_t)g_fds[i]);
    }
    while (nth) pthread_join(th[--nth], NULL);            /* the next one takes them at once: all are free first */
    g_seat = on;
    pthread_mutex_unlock(&g_mx);
}


/* Start the input thread: it opens every /dev/input/event* that reports keys or relative
 * motion, reads them, and keeps watching /dev/input for devices that come
 * later (§evdev-hotplug).  Called from vmm_register_host_sources (main thread,
 * before the guest runs).  Grabs the devices (EVIOCGRAB) so keystrokes don't also
 * reach the VT console behind us — appliance behaviour; disable with EVDEV_NOGRAB
 * for a passive dev run.  VT switching (Ctrl+Alt+F<n>) still works while grabbed
 * (kernel-level), so it's not a lockout.  EVDEV_ONLY=<substr> restricts to devices
 * whose name contains <substr> (the uinput test targets only its virtual device so
 * the real keyboard isn't pulled in). */
void host_input_register(void)
{
    const char *ng = getenv("EVDEV_NOGRAB");
    g_grab = (ng && *ng && *ng != '0') ? 0 : 1;
    g_only = getenv("EVDEV_ONLY");
    g_seat = seat_mine();
    /* the watch first, then the scan: a device that appears in between is seen by
     * both, and open_device keeps one */
    g_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_inotify >= 0 && inotify_add_watch(g_inotify, "/dev/input", IN_CREATE | IN_ATTRIB) < 0) {
        close(g_inotify);
        g_inotify = -1;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, evdev_thread, NULL) != 0)
        serial_printf("[evdev] ★입력 스레드를 못 만들었다 — 입력 없음\n");
}

/* The real input_router (src/driver/input_router.c, UI-campaign increment 1) now
 * owns input_router_set_guest_drains + the kbd_dev/mouse_dev notify callbacks;
 * this backend just feeds raw events into kbd_dev/mouse_dev. */

/* Headless self-test is SDL-only (SDL_PushEvent); evdev needs a real device or
 * uinput, so this is a no-op. */
void host_input_selftest_type(const char *s)
{
    (void)s;
    serial_printf("[evdev] self-test unsupported (type on a real keyboard)\n");
}

/* Synthetic-mouse generator (console `mg`) is SDL-only — it injects via
 * SDL_PushEvent, and the evdev/DRM path has no host event queue to feed.  Stub
 * it so the DRM link resolves; `mg` (a dev diagnostic for the mouse path) is
 * available in the SDL `make new` build.  Mirrors host_input_selftest_type. */
void host_mousegen_start(int fast)
{
    (void)fast;
    serial_printf("[evdev] synthetic mouse (mg) unsupported in DRM/evdev build "
                  "(use the SDL `make new` build)\n");
}
void host_mousegen_stop(void) { }

/* Synthetic drag generator (console `drag`) is SDL-only (injects via
 * SDL_PushEvent) — stub it so the DRM/evdev link resolves.  The interactive
 * `drag` lives in the SDL `make new` build; the headless `prun drag` directive
 * (vmm_test.c, mouse_dev_report) works in every backend. */
void host_draggen_start(int amp, int step)
{
    (void)amp; (void)step;
    serial_printf("[evdev] synthetic drag (drag) unsupported in DRM/evdev build "
                  "(use the SDL `make new` build, or headless `prun drag`)\n");
}
void host_draggen_stop(void) { }
int  host_draggen_active(void) { return 0; }
