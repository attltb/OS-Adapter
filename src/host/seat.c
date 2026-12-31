/* host/seat.c — §multi on bare metal: who has the screen and the input (seat.h). */
#include "host/seat.h"
#include "host/runreg.h"
#include "host/cpu_pin.h"
#include "tools/timer.h"
#include "ui/ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__attribute__((weak)) void    host_seat_release(void) {}
__attribute__((weak)) BOOLEAN host_seat_stale(void) { return FALSE; }
__attribute__((weak)) BOOLEAN host_seat_acquire(void) { return TRUE; }
__attribute__((weak)) BOOLEAN host_seat_all_lit(void) { return TRUE; }   /* the second monitors too */
__attribute__((weak)) void    host_input_seat(BOOLEAN on) { (void)on; }

/* the power button of this machine (RUN_REQ_BUTTON), pressed on its vCPU — on a desktop too */
BOOLEAN piix4_acpi_button_known(void);
void piix4_acpi_pwrbtn_press(void);
static int g_btn = -1;
static void button(void *a, UINT64 s)
{
    (void)a; (void)s;
    timer_unregister(g_btn);
    g_btn = -1;
    if (!piix4_acpi_button_known()) { runreg_button_state(2); return; }     /* DOS and the like: the button would cut its power */
    runreg_button_state(1);
    piix4_acpi_pwrbtn_press();
}
void seat_note_button(void) { runreg_knows_button(piix4_acpi_button_known()); }
void seat_power_button(void)
{
    if (ui_is_guest_paused() || ui_mode() == UI_MODE_BOOT) runreg_button_state(2);
    else if (g_btn < 0) g_btn = timer_register_bsp(button, NULL, 1);
}

#ifdef _WIN32
void seat_supervise(void) {}
void seat_start(void) {}
BOOLEAN seat_on(void) { return FALSE; }
BOOLEAN seat_mine(void) { return TRUE; }
BOOLEAN seat_others(void) { return FALSE; }
void seat_tick(void) {}
void seat_go(UINT32 pid) { (void)pid; }
void seat_quit(void) {}
void seat_spawn_before(void) {}
void seat_spawn_child(void) {}
void seat_spawn_failed(void) {}
int  seat_supervisor_pid(void) { return 0; }
void seat_thumb(BOOLEAN now) { (void)now; }
#else
#include <errno.h>
#include <fcntl.h>
#include <linux/kd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "render/fb.h"
#include "render/present.h"
#include "render/surface.h"
#include "tools/serial.h"
#include "ui/ui_manager.h"
#include "ui/ui_switcher.h"
#include "ui/ui_toast.h"

void host_power_off(void);
void host_reset_cold(void);
void host_end(const char *why);

static UINT64 now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (UINT64)t.tv_sec * 1000 + (UINT64)t.tv_nsec / 1000000;
}

/* ---- the supervisor ------------------------------------------------------------------------------------------------ */

static void died_text(const char *name, int manager, char *out, size_t cap)
{
    if (manager) snprintf(out, cap, "OS Adapter Manager stopped because of an error.");
    else snprintf(out, cap, "\"%.60s\" stopped because of an error in OS Adapter.  HOSTLOG.TXT in its folder has the details.", name);
}

static void vt_text(void)                                  /* the console is appliance-init's again */
{
    int fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
    if (fd >= 0) { ioctl(fd, KDSETMODE, KD_TEXT); close(fd); }
}

static void __attribute__((noreturn)) supervise(pid_t first)
{
    prctl(PR_SET_NAME, "osa-seat", 0, 0, 0);
    for (;;) {
        int st;
        const pid_t p = waitpid(-1, &st, 0);
        if (p < 0) {
            if (errno == EINTR) continue;
            vt_text();
            _exit(0);                                      /* no child at all (cannot be: the last program ends below) */
        }
        char name[80] = "", say[240] = "";
        int manager = 0;
        const uint32_t front = runreg_front();
        const int e = runreg_ended((uint32_t)p, name, sizeof name, &manager);
        if (e < 0 && p != first && (uint32_t)p != front) continue;       /* a helper somebody left behind */
        if (e < 0 && p == first) {                         /* gone before it took its place in the table */
            const char *m = getenv("OSA_MACHINE");
            manager = getenv("OSA_MANAGER") != NULL;
            snprintf(name, sizeof name, "%s", m ? m : "");
        }
        runreg_usb_wake();                                 /* what it had is free */
        const int stage = runreg_off_stage(NULL);
        const int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        const BOOLEAN died = rc != 0 && e != 1 && stage == RUN_OFF_NO;
        if (died) died_text(name, manager, say, sizeof say);
        else if (!manager && name[0] && stage == RUN_OFF_NO) snprintf(say, sizeof say, "%.60s is off.", name);
        fprintf(stderr, "[seat] %s '%s' (process %d) ended: rc %d\n", manager ? "the Manager" : "machine", name, (int)p, rc);
        if (!runreg_running()) {                           /* the last one: appliance-init goes on (§vmm-died · power off) */
            unlink("/run/osa-machine");
            if (died && !manager && name[0]) {
                FILE *f = fopen("/run/osa-machine", "w");
                if (f) { fputs(name, f); fclose(f); }
            }
            vt_text();
            _exit(died ? rc : 0);
        }
        if (runreg_alive(front)) {                         /* one in the back ended, or it gave the seat away first */
            if (died) runreg_tell(front, say, 1, 0);
            continue;
        }
        run_prog_t q[32];
        const int n = runreg_programs(q, 32);
        if (!n) continue;                                  /* the others are on their way out too */
        runreg_tell(q[0].pid, say[0] ? say : NULL, died, n > 1);
        runreg_set_front(q[0].pid);
        fprintf(stderr, "[seat] the screen goes to %s (process %u)%s\n", q[0].name, q[0].pid, n > 1 ? " · choose" : "");
    }
}

void seat_supervise(void)
{
    const char *k = getenv("OSA_MULTI");                   /* 0 = one program at a time, as before 2026-12-31 */
    if (!getenv("OSA_APPLIANCE") || getenv("OSA_SEAT") || (k && k[0] == '0')) return;
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0) return;
    runreg_reset();                                        /* nothing of ours runs yet: what an earlier round left is over */
    char v[24];
    snprintf(v, sizeof v, "%d", (int)getpid());
    setenv("OSA_SEAT", v, 1);
    fflush(NULL);
    const pid_t p = fork();
    if (p < 0) { unsetenv("OSA_SEAT"); return; }
    if (p > 0) supervise(p);
    runreg_set_front((uint32_t)getpid());
}

/* ---- the programs --------------------------------------------------------------------------------------------------- */

static int g_on;
static volatile int g_have;
static UINT32 g_give;                                      /* the program to hand the seat to */
static pid_t g_pres;                                       /* the presenter thread */

int     seat_supervisor_pid(void) { const char *e = getenv("OSA_SEAT"); return e ? atoi(e) : 0; }
BOOLEAN seat_on(void)   { return g_on ? TRUE : FALSE; }
BOOLEAN seat_mine(void) { return !g_on || __atomic_load_n(&g_have, __ATOMIC_ACQUIRE); }
BOOLEAN seat_others(void)
{
    run_prog_t q[2];
    return g_on && runreg_programs(q, 2) > 1;
}
static uint32_t me(void) { return (uint32_t)getpid(); }

void seat_start(void)
{
    g_on = getenv("OSA_SEAT") != NULL;
    if (!g_on) return;
    g_have = runreg_front() == me();                       /* a guest that restarts in the back stays there */
    if (g_have) runreg_set_front(me());                    /* (its place among the recently used) */
    serial_printf("[seat] process %u %a\n", (UINT64)me(), g_have ? "has the screen" : "is in the back");
}

void seat_thumb(BOOLEAN now)
{
    static UINT64 last;
    if (!g_on) return;
    const UINT64 t = now_ms();
    if (!now && (t - runreg_peeked() > 700 || t - last < 250)) return;
    last = t;
    UINT32 *dst = runreg_thumb(me());
    if (dst && present_small(dst, RUN_THUMB_W, RUN_THUMB_H)) runreg_thumb_done();
}

static void let_go(void)
{
    seat_thumb(TRUE);
    host_input_seat(FALSE);
    host_seat_release();
    __atomic_store_n(&g_have, 0, __ATOMIC_RELEASE);
    ui_switcher_drop();
}
static void hand(UINT32 to)
{
    if (!runreg_alive(to)) { serial_printf("[seat] process %u is gone: staying\n", (UINT64)to); return; }
    const UINT64 t0 = now_ms();
    let_go();
    runreg_set_front(to);
    host_pin_nudge();                                      /* §multi-cores: make room for it */
    serial_printf("[seat] given to process %u (%d ms)\n", (UINT64)to, (INT64)(now_ms() - t0));
}

static void hear(void)
{
    char say[240];
    int bad, open;
    if (!runreg_told(say, sizeof say, &bad, &open)) return;
    if (open) ui_switcher_open(say, bad ? TRUE : FALSE);
    else if (ui_mode() == UI_MODE_MANAGER) ui_manager_say(say, bad ? TRUE : FALSE);
    else if (say[0]) ui_toast_show(say);
}

static void take(void)
{
    static UINT64 last, since;
    const UINT64 t0 = now_ms();
    if (t0 - last < 20) return;
    last = t0;
    if (!since) since = t0;
    if (ui_mode() == UI_MODE_MANAGER && host_seat_stale()) {
        serial_printf("[seat] on the GPU's screen from now on: starting again\n");
        host_reset_cold();
    }
    __atomic_store_n(&g_have, 1, __ATOMIC_RELEASE);
    hear();                                                /* first: its first picture may be the switcher */
    if (runreg_off_stage(NULL) != RUN_OFF_NO) ui_switcher_open(NULL, FALSE);
    if (!host_seat_acquire()) {
        __atomic_store_n(&g_have, 0, __ATOMIC_RELEASE);
        if (t0 - since > 3000) { since = 0; serial_printf("[seat] the display is not free\n"); }
        return;
    }
    host_input_seat(TRUE);
    host_pin_nudge();
    serial_printf("[seat] the screen is ours (%d ms)\n", (INT64)(now_ms() - since));
    since = 0;
}

void seat_go(UINT32 pid) { if (g_on && pid != me()) __atomic_store_n(&g_give, pid, __ATOMIC_RELEASE); }

void seat_tick(void)
{
    if (!g_on) return;
    g_pres = (pid_t)syscall(SYS_gettid);
    seat_note_button();
    switch (runreg_take_request()) {
    case RUN_REQ_OFF:
        if (getenv("OSA_MACHINE") && ui_mode() != UI_MODE_MANAGER) host_end("turned off from outside");
        host_power_off();
        break;
    case RUN_REQ_BUTTON:
        seat_power_button();
        break;
    default: break;
    }
    if (g_have) {
        if (fb.initialized && runreg_lit() != me() && host_seat_all_lit()) runreg_set_lit(me());
        const UINT32 to = __atomic_exchange_n(&g_give, 0, __ATOMIC_ACQ_REL);
        if (to) hand(to);
        else {
            hear();
            seat_thumb(FALSE);
        }
    } else {
        if (runreg_front() == me()) take();
        else seat_thumb(FALSE);
    }
}

void seat_quit(void)
{
    if (!g_on || !g_have) return;
    run_prog_t q[32];
    int n = runreg_programs(q, 32), k = 0;
    for (int i = 0; i < n; i++) if (q[i].pid != me()) q[k++] = q[i];
    if (!k) return;
    char say[120] = "";
    const char *m = getenv("OSA_MACHINE");
    if (m && !getenv("OSA_MANAGER") && !getenv("OSA_SETUP_ONLY") && runreg_off_stage(NULL) == RUN_OFF_NO) snprintf(say, sizeof say, "%.60s is off.", m);
    runreg_tell(q[0].pid, say[0] ? say : NULL, 0, k > 1);
    if (g_pres == (pid_t)syscall(SYS_gettid)) hand(q[0].pid);
    else {
        seat_go(q[0].pid);
        for (int i = 0; i < 1000 && g_have; i++) usleep(1000);
    }
    /* our last picture stays on the screen while this process lives: until the next one has lit its own */
    for (int i = 0; i < 1500 && !g_have && runreg_lit() != q[0].pid && runreg_alive(q[0].pid); i++) usleep(1000);
}

/* (nobody's until the new process has said it is its own: the next tick here must not take it back) */
void seat_spawn_before(void) { if (g_on && g_have) { let_go(); runreg_set_front(0); } }
void seat_spawn_child(void)  { if (g_on) runreg_set_front((uint32_t)getpid()); }
void seat_spawn_failed(void) { if (g_on) runreg_set_front(me()); }       /* the next tick takes it */
#endif
