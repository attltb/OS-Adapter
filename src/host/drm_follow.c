/*
 * drm_follow.c — §mon-follow (2026-12-30 user): the monitor the picture is on is unplugged → it moves to another one.
 *
 *   the monitor in use is gone for 2 s     → the picture goes to a connected one (a log screen gives way)
 *   guest Monitor-2's is gone              → it is shown on a connected one nobody uses (drm_spare.c), else nowhere
 *   its own monitor is back                → the picture goes back to it
 *   no monitor at all                      → everything runs on; the first one plugged in shows the picture
 *   only some other monitor came or went   → the log screens are set up again
 *
 * Nothing here is a setting: which monitor is «its own» stays what Setup / the session says (host_drm_home).
 *
 * This thread only watches and decides.  Asking a connector for its state reads the monitor's EDID and may take tens of
 * ms, so it is never done on the present thread; the present thread takes the request (drm_follow_take) and does the
 * modeset between two frames (drm.c output_move).
 *
 * Two sources, because neither alone is enough: the kernel's hot-plug message (then each output is really asked — some
 * drivers keep the old state until somebody does), and once a second the state the kernel already has (no EDID read).
 * Outputs of another graphics card are not looked at: the renderer lives on this one.
 */
#define _GNU_SOURCE
#include "host/drm_follow.h"
#include "host/drm_spare.h"
#include "config/host_cfg.h"
#include "tools/serial.h"

#include <linux/netlink.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define MAXC       16
#define GONE_MS    2000u        /* a monitor changing its input or waking up drops out for less */
#define SETTLE_MS  700u

typedef struct { display_cand_t c[MAXC]; uint32_t id[MAXC]; int n; } outs_t;

static int g_fd = -1;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static int      g_req;
static uint32_t g_req_conn;

int drm_follow_take(uint32_t *conn)
{
    if (!__atomic_load_n(&g_req, __ATOMIC_ACQUIRE)) return DRM_FOLLOW_NONE;
    pthread_mutex_lock(&g_mtx);
    int r = g_req;
    *conn = g_req_conn;
    __atomic_store_n(&g_req, DRM_FOLLOW_NONE, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mtx);
    return r;
}

static void ask(int what, uint32_t conn)
{
    pthread_mutex_lock(&g_mtx);
    g_req_conn = conn;
    __atomic_store_n(&g_req, what, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mtx);
}

static UINT64 now_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (UINT64)t.tv_sec * 1000 + (UINT64)t.tv_nsec / 1000000;
}

static void look(outs_t *o, BOOLEAN really)
{
    o->n = 0;
    drmModeRes *r = drmModeGetResources(g_fd);
    if (!r) return;
    for (int i = 0; i < r->count_connectors && o->n < MAXC; i++) {
        drmModeConnector *c = really ? drmModeGetConnector(g_fd, r->connectors[i]) : drmModeGetConnectorCurrent(g_fd, r->connectors[i]);
        if (!c) continue;
        if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            host_drm_conn_cand(g_fd, c, &o->c[o->n]);
            o->id[o->n++] = c->connector_id;
        }
        drmModeFreeConnector(c);
    }
    drmModeFreeResources(r);
}
static int find(const outs_t *o, uint32_t id) { for (int i = 0; i < o->n; i++) if (o->id[i] == id) return i; return -1; }
/* The same outputs with the same monitors on them? */
static BOOLEAN same(const outs_t *a, const outs_t *b)
{
    if (a->n != b->n) return FALSE;
    for (int i = 0; i < a->n; i++) { int k = find(b, a->id[i]); if (k < 0 || strcmp(a->c[i].id, b->c[k].id)) return FALSE; }
    return TRUE;
}

static int uevent_socket(void)
{
    int s = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (s < 0) return -1;
    struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { close(s); return -1; }
    return s;
}
/* Everything waiting on the socket; TRUE = one of them was about a graphics output. */
static BOOLEAN drm_event(int s)
{
    char b[4096];
    BOOLEAN hit = FALSE;
    for (;;) {
        ssize_t n = recv(s, b, sizeof b - 1, 0);
        if (n <= 0) return hit;
        b[n] = 0;
        for (char *p = b; p < b + n; p += strlen(p) + 1) if (!strcmp(p, "SUBSYSTEM=drm")) hit = TRUE;
    }
}

/* MON_FOLLOW_TEST="20:Virtual-1=off,35:Virtual-1=on" — pull and plug monitors without hands: at that many seconds after the
 * start the kernel is told what to believe about the output (/sys/class/drm/<card>-<name>/status), and that it changed. */
static void test_script(void)
{
    static char script[512]; static char *at; static UINT64 t0; static int init;
    if (!init) { init = 1; const char *e = getenv("MON_FOLLOW_TEST"); if (e && *e) { snprintf(script, sizeof script, "%s", e); at = script; t0 = now_ms(); } }
    unsigned sec; char name[40], st[12]; int used = 0;
    while (at && *at && sscanf(at, "%u:%39[^=]=%11[a-z]%n", &sec, name, st, &used) == 3) {
        if (now_ms() - t0 < sec * 1000ull) return;
        at += used; if (*at == ',') at++;
        for (int c = 0; c < 8; c++) {
            char path[128];
            const char *f[2] = { "status", "uevent" }, *v[2] = { st, "change" };
            for (int i = 0; i < 2; i++) {
                if (i) snprintf(path, sizeof path, "/sys/class/drm/card%d/%s", c, f[i]); else snprintf(path, sizeof path, "/sys/class/drm/card%d-%s/%s", c, name, f[i]);
                FILE *w = fopen(path, "w");
                if (!w) break;
                fputs(v[i], w);
                if (fclose(w) == 0 && !i) serial_printf("[mon-follow] test: %a = %a\n", name, st);
            }
        }
    }
}

static void *follow_main(void *arg)
{
    (void)arg;
    static outs_t lit, cur;              /* as of the last modeset · now */
    int s = uevent_socket();
    look(&lit, FALSE);
    cur = lit;
    UINT64 changed = 0, gone = 0, asked = 0;
    BOOLEAN dropped = FALSE, was_none = FALSE;
    char lit_mon[48] = "";               /* the monitor the picture is on (EDID): another one on the same socket is a move too */
    { int k = find(&lit, host_drm_conn_now()); if (k >= 0) snprintf(lit_mon, sizeof lit_mon, "%s", lit.c[k].id); }
    serial_printf("[mon-follow] watching %d connected output(s)%a\n", (INT64)lit.n, s < 0 ? " (no hot-plug messages: once a second)" : "");
    for (;;) {
        struct pollfd p = { .fd = s, .events = POLLIN };
        const BOOLEAN busy = changed || gone;
        poll(&p, s >= 0 ? 1 : 0, busy ? 100 : 1000);
        test_script();
        const BOOLEAN ev = s >= 0 && drm_event(s);
        const UINT64 now = now_ms();
        outs_t o;
        look(&o, ev);
        const uint32_t conn = host_drm_conn_now();
        if (!same(&o, &cur)) { cur = o; changed = now; }
        const int k = find(&o, conn);
        if (k < 0) {
            if (!gone) {
                gone = now ? now : 1;
                serial_printf("[mon-follow] the monitor in use is gone\n");
            }
            dropped = TRUE;
        } else gone = 0;

        if (o.n == 0) {
            if (!was_none && gone && now - gone >= GONE_MS) { was_none = TRUE; serial_printf("[mon-follow] no monitor: running on without one\n"); }
            continue;
        }
        if (changed && now - changed < SETTLE_MS) continue;              /* still coming up */
        if (gone && !was_none && now - gone < GONE_MS) continue;
        if (asked && now - asked < 1500) continue;                       /* the last request is being done */
        if (!changed && !gone && !dropped) { asked = 0; continue; }

        look(&o, TRUE);                                                  /* the states that decide are asked for, not remembered */
        const int here = find(&o, conn);
        int t = host_drm_home(o.c, o.id, o.n);
        if (t < 0) t = here;
        if (t < 0) {                                                     /* any other: not guest Monitor-2's, if there is a choice */
            uint32_t c2 = 0, n2 = 0; drmModeModeInfo m2;
            (void)drm_spare_head2(&c2, &n2, &m2);                        /* the one it is on · the one it asks for: */
            const char *s2 = host_cfg_head2_spec();
            const int k2 = display_pref_pick(s2, o.c, o.n);
            for (int i = 0; i < o.n && t < 0; i++) if (i != k2 && o.id[i] != n2) t = i;
            if (t < 0) t = display_pref_fallback(s2, o.c, o.n);
        }
        if (t < 0) continue;
        cur = o; changed = 0;
        if (o.id[t] != conn || dropped || strcmp(o.c[t].id, lit_mon)) {
            serial_printf("[mon-follow] picture -> %a (%a)\n", o.c[t].conn, o.c[t].name[0] ? o.c[t].name : o.c[t].id[0] ? o.c[t].id : "-");
            snprintf(lit_mon, sizeof lit_mon, "%s", o.c[t].id);
            dropped = FALSE; was_none = FALSE; gone = 0; asked = now;
            lit = o;
            ask(DRM_FOLLOW_MOVE, o.id[t]);
        } else if (!same(&o, &lit)) {
            serial_printf("[mon-follow] the other monitors changed\n");
            lit = o; asked = now;
            ask(DRM_FOLLOW_SPARES, 0);
        }
    }
    return NULL;
}

void drm_follow_start(int fd)
{
    if (g_fd >= 0 || fd < 0) return;
    g_fd = fd;
    pthread_t th;
    if (pthread_create(&th, NULL, follow_main, NULL) != 0) { serial_printf("[mon-follow] no thread: the picture stays where it is\n"); return; }
    pthread_setname_np(th, "osa-monitors");
    pthread_detach(th);
}
