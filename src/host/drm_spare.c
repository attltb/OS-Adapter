/*
 * drm_spare.c — the host outputs the guest was not given (drm_spare.h).
 *
 * Before (2026-11-18 user): at our first modeset on the GPU device only the guest's
 * output changed; every other monitor kept the kernel console's last frame, frozen —
 * fbcon stops drawing once the VT is in KD_GRAPHICS (§vt-graphics), and the CRTC
 * keeps scanning its framebuffer.  Now each of those outputs gets one of two things:
 *
 *   - Log on Spare Monitors on: the Host Log as a live console (render/logcon.c) —
 *     what fbcon gave those monitors by accident until 2026-07 (fc8d34c), now drawn
 *     by us into a dumb buffer on a CRTC of its own.
 *   - off, or no CRTC left for it, or a guest monitor's host pick names it (that
 *     guest monitor is not driven yet): the CRTC is switched off.  No signal — the
 *     monitor goes to standby.
 *
 * The modesets of the other outputs run on this module's thread, not on the present
 * worker that called us: a modeset can take tens of ms (link training) and the
 * guest's picture must not wait for a monitor it does not use.  After that the
 * thread only writes pixels into the dumb buffers — no further ioctls on a GPU that
 * scans them (driver_copies), so nothing here can hold the modeset locks the guest's
 * page flips need.
 *
 * ★The guest output is never touched: its CRTC is excluded everywhere below.
 * ★Dropping DRM master at exit hands every output back to the kernel's fbdev
 *   client, which re-modesets them all — the console returns on every monitor.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm.h>
#include <drm_mode.h>
#include "host/drm_spare.h"
#include "render/logcon.h"
#include "ui/ui.h"
#include "ui/ui_console.h"
#include "config/setup_cfg.h"
#include "config/host_cfg.h"
#include "tools/serial.h"
#include "render/guest_view.h"
#include "render/scale_geom.h"
#include "config/devcfg.h"
#include "host/runreg.h"

/* §dual-head — card 1 (the c1_ copy of the card sources, vmm.mk vga1.o) */
surface_t c1_guest_present_current(void);
void      c1_guest_present_release(void);
UINT32    c1_guest_present_seq(void);

#define SPARE_MAX 8

typedef struct {
    uint32_t conn, crtc;
    char     name[32];
    drmModeModeInfo mode;
    uint32_t handle, fb_id, pitch;
    uint64_t size;
    uint8_t *map;
    logcon_t *con;                 /* the Host Log — or NULL: */
    int      head2;                /* §dual-head: guest Monitor-2 (card 1's frames) · neither = black (it was lit by the machine before us) */
    UINT32   seq, last_w, last_h;  /* head2: last frame shown · its size (borders) */
    int      no_dirty;             /* head2: the driver has no dirty-fb (scans the buffer) */
} spare_t;

static struct {
    int      fd;
    uint32_t guest_crtc, guest_conn;
    spare_t  out[SPARE_MAX];
    int      n;
    int      log_dirty;            /* this driver shows new pixels of a dumb buffer only when told */
} g;

static int g_started_fd = -1;
static pthread_t    g_th;
static volatile int g_stop;            /* §mon-follow: drm_spare_stop asks the thread to end */
static volatile int g_ready;           /* its modesets are done */
static volatile int g_kept;            /* §multi: lit, while another program has the main monitor (drm_spare_keep) */

/* §dual-head — head 2 handed to drm.c's GPU path (drm_spare.h). */
static spare_t *volatile g_head2_lit;      /* set once its modeset is done */
static volatile int      g_head2_taken, g_head2_let_go;

int drm_spare_head2(uint32_t *crtc, uint32_t *conn, drmModeModeInfo *mode)
{
    spare_t *s = __atomic_load_n(&g_head2_lit, __ATOMIC_ACQUIRE);
    if (!s) return 0;
    *crtc = s->crtc; *conn = s->conn; *mode = s->mode;
    return 1;
}
int drm_spare_head2_take(void)
{
    if (!g_head2_taken) {
        __atomic_store_n(&g_head2_let_go, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_head2_taken, 1, __ATOMIC_RELEASE);
        return 0;                                  /* the thread answers from now on */
    }
    return __atomic_load_n(&g_head2_let_go, __ATOMIC_ACQUIRE);
}

static int spare_dumb(spare_t *s)
{
    struct drm_mode_create_dumb c; memset(&c, 0, sizeof c);
    c.width = s->mode.hdisplay; c.height = s->mode.vdisplay; c.bpp = 32;
    if (drmIoctl(g.fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) return -1;
    s->handle = c.handle; s->pitch = c.pitch; s->size = c.size;
    if (drmModeAddFB(g.fd, c.width, c.height, 24, 32, c.pitch, c.handle, &s->fb_id)) return -1;
    struct drm_mode_map_dumb m; memset(&m, 0, sizeof m);
    m.handle = c.handle;
    if (drmIoctl(g.fd, DRM_IOCTL_MODE_MAP_DUMB, &m)) return -1;
    void *p = mmap(0, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, g.fd, m.offset);
    if (p == MAP_FAILED) return -1;
    s->map = p;
    memset(s->map, 0, c.size);                     /* black until the first frame */
    return 0;
}

static void spare_free(spare_t *s)
{
    if (s->con) logcon_free(s->con);
    if (s->map) munmap(s->map, s->size);
    if (s->fb_id) drmModeRmFB(g.fd, s->fb_id);
    if (s->handle) {
        struct drm_mode_destroy_dumb d; memset(&d, 0, sizeof d);
        d.handle = s->handle;
        drmIoctl(g.fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    }
    memset(s, 0, sizeof *s);
}

/* Does a guest monitor's host pick name this output?  Asked after head2_conn: a
 * guest monitor no card drives (Monitor-2 on a one-card machine) keeps its monitor
 * dark rather than turning it into a log screen. */
static int named_by_guest_monitor(const setup_cfg_t *cfg, const display_cand_t *d)
{
    if (!cfg) return 0;
    for (int m = 0; m < GUEST_MONITORS; m++) {
        const char *h = host_cfg_mon_spec(cfg->mon[m].host, m);   /* (auto) = the computer's pick */
        if (!h[0] || !strcmp(h, "none")) continue;
        if (display_pref_pick(h, d, 1) == 0) return 1;
    }
    return 0;
}

/* §dual-head (DESIGN-DUAL-HEAD §4.1) — the output guest Monitor-2 is shown on, when the machine has a second video card:
 * the one its host pick names, else — it is not here, or (auto) — the first connected one the main picture is not on
 * (2026-12-30 user: a spare monitor shows Monitor-2 before it shows the log).  0 = none.  This module lights it (modeset
 * on its own thread, like every spare output) and, until drm.c's GPU path takes it over (drm_spare_head2_take — then
 * Monitor-2 gets its full Settings: AA, CRT, page flips), draws card 1's published frames here: Monitor-2's stretch mode
 * and scale cap, nearest-neighbour on the CPU into one dumb buffer, no page flip — so on a machine without the GPU path
 * the picture can tear and has no AA / CRT. */
static uint32_t head2_conn(const drmModeRes *res)
{
    const char *h = host_cfg_head2_spec();
    if (!strcmp(h, "none")) return 0;
    enum { MAXC = 16 };
    display_cand_t d[MAXC];
    uint32_t id[MAXC];
    int n = 0;
    for (int i = 0; i < res->count_connectors && n < MAXC; i++) {
        drmModeConnector *c = drmModeGetConnector(g.fd, res->connectors[i]);
        if (!c) continue;
        if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0 && c->connector_id != g.guest_conn) {
            host_drm_conn_cand(g.fd, c, &d[n]);
            id[n++] = c->connector_id;
        }
        drmModeFreeConnector(c);
    }
    int k = display_pref_pick(h, d, n);
    if (k < 0 && n) {
        k = 0;
        if (h[0]) serial_printf("[drm-spare] guest Monitor-2's own monitor (%a) is not free: on %a until it is\n", h, d[k].conn);
    }
    return k < 0 ? 0 : id[k];
}

static void head2_update(spare_t *s)
{
    UINT32 seq = c1_guest_present_seq();
    if (!seq || seq == s->seq) return;
    surface_t f = c1_guest_present_current();
    s->seq = f.seq ? f.seq : seq;
    UINT32 uw = f.used.w, uh = f.used.h;
    if (f.pixels && uw && uh) {
        const setup_cfg_t *cfg = setup_cfg_get();
        const guest_monitor_cfg_t *m = &cfg->mon[CARD_MON_IDX(*cfg, 1)];
        UINT32 fw = s->mode.hdisplay, fh = s->mode.vdisplay, ox, oy, dw, dh;
        scale_geom_dst_rect(m->stretch_mode, m->scale_cap, uw, uh, fw, fh, &ox, &oy, &dw, &dh);
        if (uw != s->last_w || uh != s->last_h) {           /* new geometry: clear the borders */
            memset(s->map, 0, s->size);
            s->last_w = uw; s->last_h = uh;
        }
        static UINT32 xs[8192];
        if (dw > 8192) dw = 8192;
        for (UINT32 x = 0; x < dw; x++) xs[x] = (UINT32)(((UINT64)x * uw) / dw);
        for (UINT32 y = 0; y < dh && oy + y < fh; y++) {
            const UINT32 *src = f.pixels + (size_t)(((UINT64)y * uh) / dh) * f.stride;
            UINT32 *dst = (UINT32 *)(s->map + (size_t)(oy + y) * s->pitch) + ox;
            for (UINT32 x = 0; x < dw && ox + x < fw; x++) dst[x] = src[xs[x]];
        }
        static UINT32 logged;
        if (logged < 3) {
            logged++;
            serial_printf("[drm-spare] %a: Monitor-2 frame #%u %ux%u -> %ux%u at %u,%u\n", s->name,
                          (UINT64)s->seq, (UINT64)uw, (UINT64)uh, (UINT64)dw, (UINT64)dh, (UINT64)ox, (UINT64)oy);
        }
    }
    c1_guest_present_release();
    /* A shadow-buffered driver (virtio-gpu, udl, …) shows a dumb buffer's new pixels
     * only after a dirty-fb; a scanning GPU answers ENOSYS — then stop asking. */
    if (!s->no_dirty && drmModeDirtyFB(g.fd, s->fb_id, NULL, 0) != 0) s->no_dirty = 1;
}

/* §multi — drm.c gives Monitor-2 back: its picture goes on here, on the CPU (while we are still master: the monitor has to
 * scan our own buffer before the GPU's are freed, or its CRTC goes off). */
void drm_spare_head2_back(void)
{
    spare_t *s = __atomic_load_n(&g_head2_lit, __ATOMIC_ACQUIRE);
    if (!s || !g_head2_taken) return;
    for (int i = 0; i < 50 && !__atomic_load_n(&g_head2_let_go, __ATOMIC_ACQUIRE); i++) usleep(1000);
    s->seq = 0; s->last_w = s->last_h = 0;
    head2_update(s);
    if (drmModeSetCrtc(g.fd, s->crtc, s->fb_id, 0, 0, &s->conn, 1, &s->mode))
        serial_printf("[drm-spare] %a: Monitor-2 not taken back (%a)\n", s->name, strerror(errno));
    __atomic_store_n(&g_head2_taken, 0, __ATOMIC_RELEASE);
}

/* §multi — are our pictures still the ones on those monitors? */
static int still_shown(void)
{
    for (int i = 0; i < g.n; i++) {
        drmModeCrtc *c = drmModeGetCrtc(g.fd, g.out[i].crtc);
        const int ours = c && c->mode_valid && c->buffer_id == g.out[i].fb_id;
        if (c) drmModeFreeCrtc(c);
        if (!ours) return 0;
    }
    return g.n > 0;
}

static void row_out(void *ctx, UINT32 y, const UINT32 *row, UINT32 w)
{
    spare_t *s = ctx;
    memcpy(s->map + (size_t)y * s->pitch, row, (size_t)w * sizeof(UINT32));
}

/* A driver that copies the dumb buffer out (virtio-gpu, udl, a PC without its GPU's driver …) needs a dirty-fb after
 * every change; without it the log stood at its first picture.  The GPUs that scan the buffer are not asked: there the
 * call can become an atomic commit, taking the locks the guest's page flips need. */
static int driver_copies(int fd)
{
    static const char *const scans[] = { "i915", "xe", "amdgpu", "radeon", "nouveau", "nvidia-drm" };
    drmVersionPtr v = drmGetVersion(fd);
    if (!v) return 0;
    int yes = 1;
    for (size_t i = 0; i < sizeof scans / sizeof scans[0]; i++) if (!strcmp(v->name, scans[i])) yes = 0;
    drmFreeVersion(v);
    return yes;
}

static int conn_lit(const drmModeConnector *c)
{
    drmModeEncoder *en = c->encoder_id ? drmModeGetEncoder(g.fd, c->encoder_id) : NULL;
    drmModeCrtc *cr = en && en->crtc_id ? drmModeGetCrtc(g.fd, en->crtc_id) : NULL;
    const int lit = cr && cr->mode_valid;
    if (cr) drmModeFreeCrtc(cr);
    if (en) drmModeFreeEncoder(en);
    return lit;
}

static void *spare_run(void *arg)
{
    (void)arg;
    /* §mgr-not-machine (2026-11-24 user): the Manager is not a machine.  Log on Spare
     * Monitors and guest Monitor-2 are a machine's (the computer layer a machine
     * reads) — the Manager draws on its one output and leaves the others alone. */
    {
        const char *mg = getenv("OSA_MANAGER");
        if (mg && atoi(mg) > 0) { serial_printf("[drm-spare] Manager: other outputs left alone\n"); return NULL; }
    }
    const setup_cfg_t *cfg = setup_cfg_get();
    const int log_on = host_cfg_get()->log_spare_monitors;    /* the computer's (host_cfg.h) */
    drmModeRes *res = drmModeGetResources(g.fd);
    if (!res) return NULL;

    uint32_t taken = 0;                           /* CRTC indices given to log consoles */
    const int others = runreg_machines() > 1;     /* §multi: what is lit now is another machine's */
    const uint32_t conn2 = head2_conn(res);
    if (ui_mode() != UI_MODE_CONSOLE) ui_console_idle_prompt();
    int guest_idx = -1;
    for (int i = 0; i < res->count_crtcs; i++) if (res->crtcs[i] == g.guest_crtc) guest_idx = i;

    for (int i = 0; i < res->count_connectors; i++) {
        drmModeConnector *c = drmModeGetConnector(g.fd, res->connectors[i]);
        if (!c) continue;
        if (c->connection != DRM_MODE_CONNECTED || c->count_modes == 0 ||
            c->connector_id == g.guest_conn) { drmModeFreeConnector(c); continue; }
        display_cand_t d;
        host_drm_conn_cand(g.fd, c, &d);
        const char *why = NULL;
        const int head2 = c->connector_id == conn2;
        if (head2) { /* guest Monitor-2 — whatever Log on Spare Monitors says */ }
        else if (!log_on) why = "Log on Spare Monitors is off";
        else if (named_by_guest_monitor(cfg, &d)) why = "a guest monitor's host pick";
        else if (g.n >= SPARE_MAX) why = "too many outputs";
        /* §multi (2026-12-31 user): from machine to machine the signal stays — black, where the one before had a picture */
        const int black = why && others && g.n < SPARE_MAX && conn_lit(c);
        int crtc_idx = -1;
        if (!why || black) {
            /* Its own CRTC: the one already driving it (fbcon's) if that is not the
             * guest's, else any legal one nobody else gets. */
            uint32_t legal = 0;
            for (int e = 0; e < c->count_encoders; e++) {
                drmModeEncoder *en = drmModeGetEncoder(g.fd, c->encoders[e]);
                if (!en) continue;
                legal |= en->possible_crtcs;
                drmModeFreeEncoder(en);
            }
            legal &= ~taken;
            if (guest_idx >= 0) legal &= ~(1u << guest_idx);
            if (c->encoder_id) {
                drmModeEncoder *en = drmModeGetEncoder(g.fd, c->encoder_id);
                if (en) {
                    for (int k = 0; k < res->count_crtcs; k++)
                        if (res->crtcs[k] == en->crtc_id && (legal & (1u << k))) crtc_idx = k;
                    drmModeFreeEncoder(en);
                }
            }
            for (int k = 0; k < res->count_crtcs && crtc_idx < 0; k++)
                if (legal & (1u << k)) crtc_idx = k;
            if (crtc_idx < 0) why = "no free CRTC";
        }
        if (why && !(black && crtc_idx >= 0)) {
            serial_printf("[drm-spare] %a: off (%a)\n", d.conn, why);
            drmModeFreeConnector(c);
            continue;
        }
        spare_t *s = &g.out[g.n];
        memset(s, 0, sizeof *s);
        s->conn = c->connector_id;
        s->crtc = res->crtcs[crtc_idx];
        s->mode = c->modes[0];                        /* the preferred mode, as for the guest */
        uint32_t mm_w = c->mmWidth;
        snprintf(s->name, sizeof s->name, "%s", d.conn);
        drmModeFreeConnector(c);
        s->head2 = head2;
        if (!head2 && !black) s->con = logcon_new(s->mode.hdisplay, s->mode.vdisplay, mm_w);
        if ((!head2 && !black && !s->con) || spare_dumb(s) != 0) {
            serial_printf("[drm-spare] %a: off (no buffer: %a)\n", s->name, strerror(errno));
            spare_free(s);
            continue;
        }
        if (s->con) logcon_update(s->con, row_out, s);   /* paint before the modeset */
        if (drmModeSetCrtc(g.fd, s->crtc, s->fb_id, 0, 0, &s->conn, 1, &s->mode)) {
            serial_printf("[drm-spare] %a: off (modeset failed: %a)\n", s->name, strerror(errno));
            spare_free(s);
            continue;
        }
        taken |= 1u << crtc_idx;
        if (head2) {
            guest_view_set_head2(TRUE);
            __atomic_store_n(&g_head2_lit, s, __ATOMIC_RELEASE);
            serial_printf("[drm-spare] %a: guest Monitor-2 (video card 2) %ux%u, crtc %u\n",
                          s->name, (UINT64)s->mode.hdisplay, (UINT64)s->mode.vdisplay, (UINT64)s->crtc);
            g.n++;
            continue;
        }
        if (black) {
            serial_printf("[drm-spare] %a: black (%a), crtc %u\n", s->name, why, (UINT64)s->crtc);
            g.n++;
            continue;
        }
        UINT32 cols, rows, cw, ch;
        logcon_geometry(s->con, &cols, &rows, &cw, &ch);
        serial_printf("[drm-spare] %a: Host Log console %ux%u (%u mm wide), %ux%u cells of %ux%u, crtc %u\n",
                      s->name, (UINT64)s->mode.hdisplay, (UINT64)s->mode.vdisplay, (UINT64)mm_w,
                      (UINT64)cols, (UINT64)rows, (UINT64)cw, (UINT64)ch, (UINT64)s->crtc);
        g.n++;
    }

    /* Every CRTC still scanning something that is neither the guest's nor a log
     * console's: fbcon's frozen frame.  Switch it off. */
    for (int k = 0; k < res->count_crtcs; k++) {
        if (k == guest_idx || (taken & (1u << k))) continue;
        drmModeCrtc *cr = drmModeGetCrtc(g.fd, res->crtcs[k]);
        if (!cr) continue;
        int on = cr->mode_valid;
        drmModeFreeCrtc(cr);
        if (!on) continue;
        if (drmModeSetCrtc(g.fd, res->crtcs[k], 0, 0, 0, NULL, 0, NULL))
            serial_printf("[drm-spare] crtc %u: could not switch off (%a)\n",
                          (UINT64)res->crtcs[k], strerror(errno));
        else
            serial_printf("[drm-spare] crtc %u: switched off\n", (UINT64)res->crtcs[k]);
    }
    drmModeFreeResources(res);
    if (g.n == 0) return NULL;
    g.log_dirty = driver_copies(g.fd);

    /* From here on only pixels: the log at up to 20 updates a second, at low
     * priority; guest Monitor-2 polled every 4 ms (its frames come at the guest's
     * refresh) at normal priority. */
    __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
    int any_head2 = 0, shown = 1;
    for (int i = 0; i < g.n; i++) any_head2 |= g.out[i].head2;
    if (!any_head2) setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    for (unsigned tick = 0; !__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE); tick++) {
        struct timespec ts = { 0, (any_head2 ? 4 : 50) * 1000 * 1000 };
        nanosleep(&ts, NULL);
        int log_now = !any_head2 || tick % 12 == 0;
        if (!__atomic_load_n(&g_kept, __ATOMIC_ACQUIRE)) shown = 1;
        else if (tick % 20 == 0) shown = still_shown();
        if (!shown || (g.log_dirty && __atomic_load_n(&g_kept, __ATOMIC_ACQUIRE))) continue;   /* another machine's picture is there now · or it stands still: showing a new one takes the mastership here */
        if (log_now && ui_mode() != UI_MODE_CONSOLE) ui_console_idle_prompt();   /* the hotkey may have been rebound */
        for (int i = 0; i < g.n; i++) {
            if (g.out[i].head2) {
                /* the GPU path has it — card 1's ring has one reader */
                if (!__atomic_load_n(&g_head2_taken, __ATOMIC_ACQUIRE)) head2_update(&g.out[i]);
                else __atomic_store_n(&g_head2_let_go, 1, __ATOMIC_RELEASE);
            }
            else if (g.out[i].con && log_now && logcon_update(g.out[i].con, row_out, &g.out[i]) && g.log_dirty)
                drmModeDirtyFB(g.fd, g.out[i].fb_id, NULL, 0);
        }
    }
    return NULL;
}

static void spare_end(int off);
static void *spare_main(void *arg)
{
    void *r = spare_run(arg);
    __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);  /* (it may end before its loop: nothing to light) */
    return r;
}

void drm_spare_takeover(int fd, uint32_t guest_crtc, uint32_t guest_conn)
{
    if (g_kept) {                                     /* §multi: back in front */
        if (still_shown() && g.guest_crtc == guest_crtc && g.guest_conn == guest_conn) {
            __atomic_store_n(&g_kept, 0, __ATOMIC_RELEASE);
            return;
        }
        spare_end(0);                                 /* what is lit there is another's, or gone */
    }
    if (fd < 0 || g_started_fd >= 0) return;          /* once: the GPU device is final */
    g_started_fd = fd;
    g.fd = fd; g.guest_crtc = guest_crtc; g.guest_conn = guest_conn;
    if (pthread_create(&g_th, NULL, spare_main, NULL) != 0) {
        serial_printf("[drm-spare] no thread -- the other outputs keep what they show\n");
        g_started_fd = -1;
        return;
    }
    pthread_setname_np(g_th, "osa-spare");
}

/* §multi — the main monitor goes to another program: the log stays lit and goes on (it draws into the buffer that is
 * scanned: no mastership needed).  Switched off and lit again at every switch, the monitor lost its signal for seconds,
 * and its modeset blanked the MAIN monitor for one frame (AMD, 2026-12-31).  Guest Monitor-2 the same way, on the CPU
 * (drm_spare_head2_back).  FALSE = nothing is lit: stop. */
int drm_spare_keep(void)
{
    if (g_started_fd < 0) return 1;
    for (int i = 0; i < 2000 && !__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE); i++) usleep(1000);
    if (!g_ready || !g.n) return 0;
    __atomic_store_n(&g_kept, 1, __ATOMIC_RELEASE);
    return 1;
}

static void spare_end(int off)
{
    if (g_started_fd < 0) return;
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    pthread_join(g_th, NULL);
    for (int i = 0; i < g.n; i++) {
        if (off) drmModeSetCrtc(g.fd, g.out[i].crtc, 0, 0, 0, NULL, 0, NULL);
        if (g.out[i].head2) guest_view_set_head2(FALSE);
        spare_free(&g.out[i]);
    }
    memset(&g, 0, sizeof g);
    g_head2_lit = NULL; g_head2_taken = g_head2_let_go = 0;
    g_stop = 0; g_started_fd = -1;
    g_ready = 0; g_kept = 0;
}
void drm_spare_stop(void) { spare_end(1); }
int  drm_spare_done(void) { return g_started_fd < 0 || __atomic_load_n(&g_ready, __ATOMIC_ACQUIRE); }
