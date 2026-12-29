/*
 * glidept.c — X2 G3: the Glide pass-through device (docs/device/SPEC-GLIDE-PT.md · DESIGN-PARAVIRT-DEVICES §8.7).
 *
 * An `addon3d` slot kind (Setup ▶ Devices ▶ 3D Add-on ▶ Glide pass-through).  Its own IVSHMEM (§ivsh-share): 64 MB of
 * host memory as BAR2 (SPEC §2 layout · the header written here), subsystem 1AF4:4750.  The guest wrapper (a fork of
 * qemu-3dfx's GLIDE2X.DLL, tools/guestdrv/glide-pt) fills the FIFO, writes the mailbox and rings BAR0 Doorbell.
 *
 * The doorbell is a trapped MMIO write here, so the call runs before the guest's store retires: the vCPU hands the
 * mailbox to the Glide thread and waits for it (the thread owns the library and its GL context — under the ring-0 JIT
 * the vCPU must not run GL itself), then writes `ret` and `done_seq`.  The header says INLINE: the guest finds the
 * call done without spinning.  Executor = glidept_exec.c (qemu-3dfx's glidept_mm.c without QEMU).
 *
 * The host library is openglide with our EGL platform (tools/glide-host/build.sh → build/glide/libglide2x.so):
 * dlopen()ed when the device comes up — absent = the device answers with the DLL load refused (the guest's wrapper
 * fails to load and the game falls back as on a PC without a Voodoo).
 *
 * Picture: after each grBufferSwap the thread reads the front buffer into one of two frames; the VGA frame end
 * (vga_frame_end → glidept_scanout) shows the newest while a window is open and pass-through is on.
 * Snapshot: refused while a guest DLL is loaded (the state is the host library's · QEMU: a migration blocker).
 *
 * X2 Mesa GL PT (SPEC §8): the same device carries OpenGL — qemu-3dfx's Mesa pass-through (mesapt_exec.c) with its
 * own mailbox (header 0x180 · doorbell vector 1), regions (FIFO 0x4000000 · FBTM 0x8000000 — BAR2 grows to 256 MB)
 * and thread (`osa-mesa`, owning the EGL context · mesapt_cntx.c).  The guest's OPENGL32.DLL (a qemu-3dfx fork ·
 * tools/guestdrv/glide-pt/mesa) is copied next to a game's EXE.  Its picture takes the VGA's place like Glide's.
 * Its doorbell does not stop a guest on the HV engine (§bell-ioev).
 */
#define _GNU_SOURCE
#include "host/mono_wait.h"
#include "guest/glidept/glidept.h"
#include "guest/glidept/glidept_exec.h"
#include "guest/glidept/mesapt_exec.h"
#include "guest/glidept/mesapt_trace.h"
#include "guest/ivshmem/ivshmem.h"
#include "guest/cmos/cmos.h"       /* §rtc-owed — rtc_cpu_stall */
#include "guest/machine.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "ui/ui_toast.h"
#include "fs/meta.h"
#include "vm.h"
#include <time.h>
#include <pthread.h>
#include <dlfcn.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <limits.h>
#include <unistd.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/eventfd.h>
#define osa_thread_drawing() ((void)0)
#else
void osa_thread_drawing(void);          /* §pt-prio (host/win/compat.c) */
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define GP_SUBSYS      0x4750u            /* 'GP' · ★잠정 (SPEC §1) */
#define GP_BAR2        (256ull << 20)     /* SPEC §2 · §8 — Glide below 64 MB, OpenGL above */
#define GP_OFF_FIFO    0x0100000u
#define GP_OFF_LFB     0x0400000u
#define GP_OFF_SHLFB   0x0600000u
#define GP_OFF_MBUFO   0x1000000u
#define GP_OFF_MFIFO   0x4000000u
#define GP_OFF_FBTM    0x8000000u
#define GP_OFF_WFRAME  0xC000000u        /* SPEC §8 §win — a window's frame, for the guest to draw (32 MB) */
#define GP_WFRAME_MAX  0x2000000u
#define GP_PROTO       1u
#define GP_FLAG_INLINE 1u
#define GP_FLAG_MESA   2u                 /* SPEC §8 — this host runs OpenGL */
#define GP_FLAG_VBL    4u                 /* SPEC §8 §vbl — m_vbl counts the guest display's retraces */
#define GP_VEC_MESA    1u

typedef struct {                          /* SPEC §2 — the header page */
    UINT32 magic[2];                      /* 0x000 "OSAG" "LIDE" */
    UINT32 proto;                         /* 0x008 */
    UINT32 host_peer;                     /* 0x00C */
    UINT32 flags;                         /* 0x010 */
    UINT32 fbram_mb;                      /* 0x014 */
    UINT32 rsv0[2];
    char   host_id[32];                   /* 0x020 */
    UINT8  rsv1[0x100 - 0x40];
    UINT32 seq, op, reg, val;             /* 0x100 guest */
    UINT32 ret, done_seq;                 /* 0x110 host */
    UINT8  rsv2[0x180 - 0x118];
    UINT32 m_seq, m_op, m_reg, m_val;     /* 0x180 guest — the OpenGL mailbox (SPEC §8) */
    UINT32 m_ret, m_done_seq;             /* 0x190 host */
    UINT32 m_screen;                      /* 0x198 guest — its screen, h << 16 | w */
    UINT32 m_client;                      /* 0x19C guest — §win: the drawing window's client area, h << 16 | w (0 = none) */
    UINT32 m_wframe;                      /* 0x1A0 host → guest — §win: a frame of h << 16 | w is at GP_OFF_WFRAME · the guest
                                           * draws it and writes 0 */
    UINT32 m_owner;                       /* 0x1A4 guest only — the PID of the one OpenGL program (0 = free · SPEC §8) */
    UINT32 m_vbl;                         /* 0x1A8 host — +1 at every retrace of the guest's display (§vbl) */
    UINT32 m_refused;                     /* 0x1AC guest → host — 1: a second OpenGL program was turned away · the host says so
                                           * and writes 0 */
} gp_hdr_t;
_Static_assert(__builtin_offsetof(gp_hdr_t, m_vbl) == 0x1A8, "SPEC §8 §vbl");
_Static_assert(__builtin_offsetof(gp_hdr_t, m_refused) == 0x1AC, "SPEC §8 one program");
_Static_assert(__builtin_offsetof(gp_hdr_t, m_owner) == 0x1A4, "SPEC §8 one program");
_Static_assert(__builtin_offsetof(gp_hdr_t, m_wframe) == 0x1A0, "SPEC §8 §win");
_Static_assert(__builtin_offsetof(gp_hdr_t, m_seq) == 0x180, "SPEC §8");
_Static_assert(__builtin_offsetof(gp_hdr_t, m_screen) == 0x198, "SPEC §8");
_Static_assert(__builtin_offsetof(gp_hdr_t, seq) == 0x100, "SPEC §2");
_Static_assert(__builtin_offsetof(gp_hdr_t, done_seq) == 0x114, "SPEC §2");
enum { OP_WRITE_READ = 1, OP_READ = 2 };

#define FR_W 1600
#define FR_H 1200

static struct {
    UINT8          *mem;
    volatile gp_hdr_t *hdr;
    ivshmem_t      *iv;
    void           *lib;
    int           (*read_front)(void *, int, int *, int *);
    /* vCPU → Glide thread */
    pthread_t       thr;
    pthread_mutex_t mx;
    pthread_cond_t  cv;
    UINT32          job_op, job_reg, job_val, job_ret;
    BOOLEAN         job, done;
    BOOLEAN         read_req;             /* display → Glide thread: read the front out (between calls) */
    /* picture */
    UINT32         *frame[2];
    int             fw[2], fh[2];
    volatile int    newest;               /* -1 = none yet */
    volatile int    shown;                /* a window is open and pass-through is on */
    BOOLEAN         swap_pending;         /* this call is a swap (perfs.stat runs before it) */
    volatile int    unread;               /* swapped since the last read-back */
    UINT64          calls, swaps, reads;
    UINT64          bell_ns, read_ns;           /* host time in doorbell calls · in front read-back (rate line) */
} g = { .newest = -1, .mx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

/* the OpenGL side (SPEC §8) — its own thread: a Glide game and an OpenGL program never wait on each other */
static struct {
    pthread_t       thr;
    pthread_mutex_t mx;
    pthread_cond_t  cv;
    int             ev;                   /* §bell-ioev — the thread sleeps on this eventfd */
    int             asleep, waiting;      /* the thread is (going) asleep · the vCPU is, in bell_mesa() */
    BOOLEAN         kicked, up;           /* kicked: no eventfd (Windows) */
    volatile int    shown;                /* a context is drawing — its frames replace the VGA */
    UINT64          calls, swaps;
} m = { .ev = -1, .mx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

/* ------------------------------------------------------------------ */
/* the Glide thread                                                     */
/* ------------------------------------------------------------------ */
static void on_shown(int on)
{
    if (__atomic_exchange_n(&g.shown, on, __ATOMIC_ACQ_REL) != on)
        serial_printf("[glidept] picture -> %s\n", on ? "3D" : "VGA");
    if (!on) g.newest = -1;
}
static void on_swapped(void) { g.swap_pending = TRUE; }
static const glidept_wnd_ops_t k_ops = { .shown = on_shown, .swapped = on_swapped };

static UINT64 now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (UINT64)t.tv_sec * 1000000000ull + (UINT64)t.tv_nsec; }

/* §glpt-rb — the front buffer is read out at most once per display frame (glidept_scanout asks), not after every
 * swap: frames between two refreshes are never on screen (as on a real card), and the read-back (a GL sync +
 * 640×480×4 copy) was 40 % of the host time per second at ~240 swaps/s.  Runs on the Glide thread, between calls. */
static void rate_line(int w, int h);
static void read_out(void)
{
    if (!g.read_front) return;
    __atomic_store_n(&g.unread, 0, __ATOMIC_RELAXED);
    UINT64 r0 = now_ns();
    int k = g.newest == 0 ? 1 : 0, w = 0, h = 0;
    if (!g.read_front(NULL, 0, &w, &h) || w <= 0 || h <= 0 || w > FR_W || h > FR_H) return;
    g.read_front(g.frame[k], FR_W * 4, &w, &h);
    g.read_ns += now_ns() - r0;
    g.fw[k] = w; g.fh[k] = h;
    __atomic_store_n(&g.newest, k, __ATOMIC_RELEASE);
    g.reads++;
}

/* the run log's rate line, every 5 s while frames come (G4 comparisons) */
static void rate_line(int w, int h)
{
    static UINT64 t0, s0, c0, b0, d0, r0;
    UINT64 now = now_ns() / 1000000;
    if (!t0 || now - t0 > 30000) { t0 = now; s0 = g.swaps; c0 = g.calls; b0 = g.bell_ns; d0 = g.read_ns; r0 = g.reads; }
    else if (now - t0 >= 5000) {
        UINT64 dt = now - t0;
        serial_printf("[glidept] %lu swaps/s · %lu calls/s · %dx%d · host in calls %lu ms/s · read-back %lu/s %lu ms/s\n",
                      (UINT64)((g.swaps - s0) * 1000 / dt), (UINT64)((g.calls - c0) * 1000 / dt), w, h,
                      (UINT64)((g.bell_ns - b0) / 1000 / dt), (UINT64)((g.reads - r0) * 1000 / dt),
                      (UINT64)((g.read_ns - d0) / 1000 / dt));
        t0 = now; s0 = g.swaps; c0 = g.calls; b0 = g.bell_ns; d0 = g.read_ns; r0 = g.reads;
    }
}

static UINT32 run_call(UINT32 op, UINT32 reg, UINT32 val)
{
    if (op == OP_WRITE_READ) glidept_write(reg, val);
    UINT32 r = glidept_read(reg);
    if (g.swap_pending) {
        g.swap_pending = FALSE;
        g.swaps++;
        __atomic_store_n(&g.unread, 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g.newest, __ATOMIC_ACQUIRE) < 0) read_out();   /* the first frame of a window: at once */
        int k = __atomic_load_n(&g.newest, __ATOMIC_ACQUIRE);
        if (k >= 0) rate_line(g.fw[k], g.fh[k]);
    }
    return r;
}

static void *thread_main(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "osa-glide");
    osa_thread_drawing();
    pthread_mutex_lock(&g.mx);
    for (;;) {
        while (!g.job && !g.read_req) pthread_cond_wait(&g.cv, &g.mx);
        if (g.read_req) {                                 /* before a waiting call: §vbl — a swap let in first replaced
                                                           * the frame the display just asked for (7 of 60 a second) */
            g.read_req = FALSE;
            pthread_mutex_unlock(&g.mx);
            if (__atomic_load_n(&g.shown, __ATOMIC_ACQUIRE) && __atomic_load_n(&g.unread, __ATOMIC_ACQUIRE)) read_out();
            pthread_mutex_lock(&g.mx);
            continue;
        }
        UINT32 op = g.job_op, reg = g.job_reg, val = g.job_val;
        pthread_mutex_unlock(&g.mx);
        UINT32 r = run_call(op, reg, val);
        pthread_mutex_lock(&g.mx);
        g.job_ret = r; g.job = FALSE; g.done = TRUE;
        pthread_cond_broadcast(&g.cv);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* the OpenGL thread                                                    */
/* ------------------------------------------------------------------ */
static void m_on_shown(int on)
{
    if (__atomic_exchange_n(&m.shown, on, __ATOMIC_ACQ_REL) != on)
        serial_printf("[mesapt] picture -> %s\n", on ? "3D" : "VGA");
}
static void m_on_swapped(void) { m.swaps++; }
static void m_screen(int *w, int *h)
{
    UINT32 v = g.hdr->m_screen;
    *w = (int)(v & 0xFFFF); *h = (int)(v >> 16);
}
/* §pt-hold — the VGA's display mode, settled: a new signature counts once it held for 3 frames (a mode set walks the
 * registers; a frame caught half-way must not read as «the guest changed mode»).  VGA thread writes · OpenGL thread reads. */
static UINT64 g_vga_mode;
void glidept_vga_mode(UINT64 sig)
{
    static UINT64 last;
    static int n;
    if (sig != last) { last = sig; n = 0; }
    else if (n < 3 && ++n == 3) __atomic_store_n(&g_vga_mode, sig, __ATOMIC_RELEASE);
}
/* §vbl — the retrace: the display took this frame's picture (glidept_scanout ran).  A swap with an interval waits for the
 * count to move (OPENGL32.DLL osaVblWait), so it is written last. */
void glidept_vbl(void)
{
    if (g.hdr) __atomic_store_n(&g.hdr->m_vbl, g.hdr->m_vbl + 1, __ATOMIC_RELEASE);
}
/* one OpenGL program at a time (SPEC §8): Windows only says that OPENGL32.DLL would not start, as if the file were bad */
void glidept_ui_tick(void)
{
    if (!g.hdr || !g.hdr->m_refused) return;
    g.hdr->m_refused = 0;
    serial_printf("[mesapt] a second OpenGL program was turned away (one at a time)\n");
    ui_toast_show("OpenGL: another program is using it - close that one first");
}
static uint64_t m_vga_mode(void) { return __atomic_load_n(&g_vga_mode, __ATOMIC_ACQUIRE); }
/* §win — a program in the desktop's mode draws in a window: its frame goes to the guest, which draws it with GDI */
static void m_client(int *w, int *h)
{
    UINT32 v = g.hdr->m_client;
    *w = (int)(v & 0xFFFF); *h = (int)((v >> 16) & 0x7FFF);
}
static int m_client_full(void) { return g.hdr->m_client >> 31; }   /* §win-full */
static uint8_t *m_wframe(size_t *cap) { *cap = GP_WFRAME_MAX; return g.mem + GP_OFF_WFRAME; }
static void m_wframe_ready(int w, int h) { g.hdr->m_wframe = ((UINT32)h << 16) | ((UINT32)w & 0xFFFF); }
static const mesapt_cntx_ops_t k_mops = { .shown = m_on_shown, .swapped = m_on_swapped, .screen = m_screen,
                                          .vga_mode = m_vga_mode, .client = m_client, .client_full = m_client_full, .wframe = m_wframe,
                                          .wframe_ready = m_wframe_ready };

/* §bell-ioev (2026-12-20 · B3) — who runs an OpenGL call, and who waits.
 *
 * The OpenGL thread owns the mailbox: a call is there when m_seq differs from m_done_seq.  It watches the header a little
 * after each call (§bell-spin: a frame rings 10–50 times and most calls take a few µs — sleeping between them cost more than
 * the calls), then sleeps on its eventfd.
 *   HV engine — KVM signals that eventfd itself (ioeventfd): the guest does not leave for us, and its OPENGL32.DLL watches
 *     m_done_seq as it does with osa-glided.  Its CPU stays its own: interrupts · other programs run during a long call.
 *   JIT engine (a kernel without ioeventfd · MESAPT_IOEV=0) — the Doorbell write comes to bell_mesa(), which wakes the thread
 *     and holds the vCPU until the call is done.
 * MESAPT_SPIN_US=<n> = how long each side watches before it sleeps (default 50 · 0 = at once); 0 on a host of fewer than 4 CPUs. */
static UINT64 m_spin_ns(void)
{
    static INT64 v = -1;                                    /* both threads come to the same value */
    if (v < 0) {
        const char *e = getenv("MESAPT_SPIN_US");
        v = (e && *e ? atoi(e) : sysconf(_SC_NPROCESSORS_ONLN) >= 4 ? 50 : 0) * 1000ll;
    }
    return (UINT64)v;
}
static BOOLEAN m_pending(void) { return __atomic_load_n(&g.hdr->m_seq, __ATOMIC_ACQUIRE) != g.hdr->m_done_seq; }
static BOOLEAN m_is_done(UINT32 seq) { return __atomic_load_n(&g.hdr->m_done_seq, __ATOMIC_ACQUIRE) == seq; }

#ifndef _WIN32
static void m_kick(void) { UINT64 one = 1; if (write(m.ev, &one, sizeof one) < 0) { /* full = already signalled */ } }
static void m_sleep(int ms)
{
    struct pollfd p = { .fd = m.ev, .events = POLLIN };
    UINT64 n;
    if (poll(&p, 1, ms) > 0 && read(m.ev, &n, sizeof n) < 0) { /* taken already */ }
}
#else
static void m_kick(void) { pthread_mutex_lock(&m.mx); m.kicked = TRUE; pthread_cond_broadcast(&m.cv); pthread_mutex_unlock(&m.mx); }
static void m_sleep(int ms)
{
    const struct timespec t = mono_deadline(ms);
    pthread_mutex_lock(&m.mx);
    while (!m.kicked) if (cond_wait_until(&m.cv, &m.mx, &t) == ETIMEDOUT) break;
    m.kicked = FALSE;
    pthread_mutex_unlock(&m.mx);
}
#endif

/* §mpt-rate — the OpenGL twin of rate_line, every 5 s while frames come.  An average hides a stutter, so: the frame
 * intervals (longest · how many over 33 / 50 ms) and, for the longest, where it went — in the host GL or outside it (the
 * guest's own time and the hand-over) — with its longest single call.  On the OpenGL thread: with §bell-ioev the vCPU never
 * comes to us, so this thread is the only one that sees every call. */
static void mesa_rate(UINT64 c0, UINT64 c1, UINT32 reg, UINT32 val)
{
    static UINT64 t0, busy, f_t, f_busy, f_top, w_dt, w_busy, w_top;
    static UINT32 n, calls, o33, o50, sw0, f_calls, w_calls, f_top_id, w_top_id;
    const UINT64 d = c1 - c0;
    busy += d; calls++; f_calls++;
    if (d > f_top) { f_top = d; f_top_id = reg == 0xFC0 ? val : 0x10000u | reg; }
    if ((UINT32)m.swaps == sw0) return;
    sw0 = (UINT32)m.swaps;
    const UINT64 dt = c1 - f_t;
    if (!f_t || dt > 5000000000ull) {                        /* first frame, or the program was away */
        t0 = c1; busy = 0; n = calls = o33 = o50 = 0; w_dt = 0;
    } else {
        n++; if (dt > 33400000ull) o33++;
        if (dt > 50000000ull) o50++;
        if (dt > w_dt) { w_dt = dt; w_busy = busy - f_busy; w_calls = f_calls; w_top = f_top; w_top_id = f_top_id; }
        if (c1 - t0 >= 5000000000ull) {
            const UINT64 ms = (c1 - t0) / 1000000u;
            serial_printf("[mesapt] %lu swaps/s · %lu calls/s · in the host GL %lu ms/s · frames over 33 ms %lu · 50 ms %lu of %lu · "
                          "longest %lu ms = host GL %lu (%lu calls · top %lu ms id %lx) + guest %lu\n",
                          (UINT64)n * 1000u / ms, (UINT64)calls * 1000u / ms, busy / 1000u / ms,
                          (UINT64)o33, (UINT64)o50, (UINT64)n, w_dt / 1000000u, w_busy / 1000000u, (UINT64)w_calls,
                          w_top / 1000000u, (UINT64)w_top_id, (w_dt - (w_busy < w_dt ? w_busy : w_dt)) / 1000000u);
            static bufo_stat_t b0[3];
            for (int k = 0; k < 3; k++) {                        /* the map read-back (wrFillBufObj), per second */
                const bufo_stat_t b = g_bufo_stat[k], a = b0[k];
                b0[k] = b;
                if (b.n != a.n)
                    serial_printf("[mesapt]   map read-back %s: %lu/s · %lu KB each · wait %lu + copy %lu ms/s\n",
                                  k == 0 ? "invalidate" : k == 1 ? "unsync" : "sync", (b.n - a.n) * 1000u / ms,
                                  (b.bytes - a.bytes) / (b.n - a.n) / 1024u, (b.wait_ns - a.wait_ns) / 1000u / ms, (b.copy_ns - a.copy_ns) / 1000u / ms);
            }
            t0 = c1; busy = 0; n = calls = o33 = o50 = 0; w_dt = 0;
        }
    }
    f_t = c1; f_busy = busy; f_calls = 0; f_top = 0;
}

static void m_run(void)
{
    volatile gp_hdr_t *h = g.hdr;
    const UINT32 seq = __atomic_load_n(&h->m_seq, __ATOMIC_ACQUIRE);
    const UINT32 op = h->m_op, reg = h->m_reg, val = h->m_val;
    UINT32 r = 0;
    UINT64 c0 = 0, c1 = 0;
    if ((op == OP_WRITE_READ || op == OP_READ) && reg < 0x1000 && !(reg & 3)) {
        static int stats = -1;
        if (stats < 0) stats = getenv("MESAPT_STATS") != NULL;
        if (stats) {                                        /* MESAPT_STATS=1: calls · frames · top FEnums · registers every 5 s */
            static UINT64 t0; struct timespec n; clock_gettime(CLOCK_MONOTONIC, &n);
            UINT64 ms = (UINT64)n.tv_sec * 1000u + (UINT64)n.tv_nsec / 1000000u;
            static UINT32 hist[4096];
            static UINT32 regs[1024];
            if (op == OP_WRITE_READ && reg == 0xFC0 && val < 4096) hist[val]++;
            else regs[(reg >> 2) & 1023]++;
            if (ms - t0 >= 5000) {
                t0 = ms; serial_printf("[mesapt] stats calls %u frames %u shown %d top:", (UINT64)m.calls, (UINT64)m.swaps, (INT64)m.shown);
                for (int k = 0; k < 6; k++) {
                    UINT32 bi = 0; for (UINT32 j = 1; j < 4096; j++) if (hist[j] > hist[bi]) bi = j;
                    if (!hist[bi]) break;
                    serial_printf(" %u=%u", (UINT64)bi, (UINT64)hist[bi]); hist[bi] = 0;
                }
                serial_printf(" regs:");
                for (int j = 0; j < 1024; j++) if (regs[j]) serial_printf(" %x=%u", (UINT64)(j << 2), (UINT64)regs[j]);
                memset(regs, 0, sizeof regs);
                memset(hist, 0, sizeof hist); serial_printf("\n");
            }
        }
        c0 = now_ns();
        if (op == OP_WRITE_READ) mesapt_write(reg, val);
        r = mesapt_read(reg);
        c1 = now_ns();
        if (g_mtrace) mtrace_job(c1 - c0, reg == 0xFC0 ? val : 0x10000u | reg, m.swaps);
        m.calls++;
    }
    h->m_ret = r;
    __atomic_store_n(&h->m_done_seq, seq, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&m.waiting, __ATOMIC_SEQ_CST)) {   /* bell_mesa() sleeps */
        pthread_mutex_lock(&m.mx);
        pthread_cond_broadcast(&m.cv);
        pthread_mutex_unlock(&m.mx);
    }
    if (c0) mesa_rate(c0, c1, reg, val);                    /* after the answer: the guest does not wait for it */
    mesapt_exec_tick(); mesapt_cntx_tick();
}

static void *mesa_main(void *arg)
{
    (void)arg;
    mtrace_open();
    pthread_setname_np(pthread_self(), "osa-mesa");
    osa_thread_drawing();
    UINT64 last = 0;                                        /* the end of the last call */
    for (;;) {
        if (m_pending()) { m_run(); last = now_ns(); continue; }
        if (last && now_ns() - last < m_spin_ns()) { for (int i = 0; i < 16; i++) __builtin_ia32_pause(); continue; }
        __atomic_store_n(&m.asleep, 1, __ATOMIC_SEQ_CST);
        if (!m_pending()) m_sleep(100);
        __atomic_store_n(&m.asleep, 0, __ATOMIC_SEQ_CST);
        if (!m_pending()) {                                 /* the display timers, while the guest is quiet */
            mesapt_exec_tick(); mesapt_cntx_tick();
            if (g_mtrace) fflush(g_mtrace);
        }
    }
    return NULL;
}

static void bell_mesa(void)                                  /* vCPU thread — the guest waits here (JIT engine) */
{
    const UINT32 seq = g.hdr->m_seq;
    if (!m.up) { g.hdr->m_ret = 0; g.hdr->m_done_seq = seq; return; }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);                /* the guest's m_seq before our look at asleep */
    if (m_is_done(seq)) return;                             /* a repeated doorbell · the thread saw it first */
    if (__atomic_load_n(&m.asleep, __ATOMIC_SEQ_CST)) m_kick();
    for (const UINT64 t0 = now_ns(); now_ns() - t0 < m_spin_ns(); ) {
        if (m_is_done(seq)) return;
        for (int i = 0; i < 16; i++) __builtin_ia32_pause();
    }
    pthread_mutex_lock(&m.mx);
    __atomic_store_n(&m.waiting, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&g.hdr->m_done_seq, __ATOMIC_SEQ_CST) != seq) pthread_cond_wait(&m.cv, &m.mx);
    __atomic_store_n(&m.waiting, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&m.mx);
}

/* ------------------------------------------------------------------ */
/* the doorbell (vCPU thread)                                           */
/* ------------------------------------------------------------------ */
static void bell_run(UINT32 val)
{
    if ((val & 0xFFFF) == GP_VEC_MESA) { bell_mesa(); return; }   /* SPEC §8 — vector 1 = the OpenGL mailbox */
    volatile gp_hdr_t *h = g.hdr;
    UINT32 seq = h->seq;
    if (seq == h->done_seq) return;                         /* SPEC §3 — a repeated doorbell */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    UINT32 op = h->op, reg = h->reg, v = h->val, r = 0;
    if ((op == OP_WRITE_READ || op == OP_READ) && (reg == 0xFC0 || reg == 0xFBC || reg == 0xFB8 || reg == 0xFB0)) {
        UINT64 c0 = now_ns();
        pthread_mutex_lock(&g.mx);
        g.job_op = op; g.job_reg = reg; g.job_val = v; g.done = FALSE; g.job = TRUE;
        pthread_cond_broadcast(&g.cv);
        while (!g.done) pthread_cond_wait(&g.cv, &g.mx);
        r = g.job_ret;
        pthread_mutex_unlock(&g.mx);
        g.calls++;
        g.bell_ns += now_ns() - c0;
    }
    h->ret = r;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    h->done_seq = seq;
}
static void bell(void *ctx, UINT32 val)
{
    (void)ctx;                                              /* peer: we are the only one */
    rtc_cpu_stall(TRUE);                                    /* §rtc-owed — the guest takes no interrupt until we are back */
    bell_run(val);
    rtc_cpu_stall(FALSE);
}

/* ------------------------------------------------------------------ */
/* the picture (VGA frame end)                                          */
/* ------------------------------------------------------------------ */
/* a window is open and pass-through is on — the VGA picture is not drawn meanwhile (vga_passthru_owns) */
BOOLEAN glidept_shown(void)
{
    return __atomic_load_n(&g.shown, __ATOMIC_ACQUIRE) != 0 || __atomic_load_n(&m.shown, __ATOMIC_ACQUIRE) != 0;
}

/* SPEC §8 — an OpenGL context drawing: its newest frame (a Glide window open at the same time wins below) */
static BOOLEAN mesa_scanout(surface_t *inner)
{
    int w = 0, h = 0;
    if (!mesapt_cntx_read_front(inner->pixels, (int)inner->stride, (int)inner->w, (int)inner->h, &w, &h)) return FALSE;
    inner->used.x = 0; inner->used.y = 0; inner->used.w = (UINT32)w; inner->used.h = (UINT32)h;
    inner->dirty = inner->used;
    return TRUE;
}

BOOLEAN glidept_scanout(surface_t *inner)
{
    if (!__atomic_load_n(&g.shown, __ATOMIC_ACQUIRE))
        return __atomic_load_n(&m.shown, __ATOMIC_ACQUIRE) ? mesa_scanout(inner) : FALSE;
    int k = __atomic_load_n(&g.newest, __ATOMIC_ACQUIRE);
    if (k < 0) return FALSE;
    UINT32 w = (UINT32)g.fw[k], h = (UINT32)g.fh[k];
    if (w > inner->w) w = inner->w;
    if (h > inner->h) h = inner->h;
    for (UINT32 y = 0; y < h; y++) {
        const UINT32 *src = g.frame[k] + (UINTN)y * FR_W;
        UINT32 *dst = inner->pixels + (UINTN)y * inner->stride;
        for (UINT32 x = 0; x < w; x++) dst[x] = src[x] | 0xFF000000u;
    }
    inner->used.x = 0; inner->used.y = 0; inner->used.w = w; inner->used.h = h;
    inner->dirty = inner->used;
    /* §glpt-rb — this frame is out; ask for the next one if the game swapped since (read lands in the other buffer) */
    if (__atomic_load_n(&g.unread, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g.mx);
        g.read_req = TRUE;
        pthread_cond_broadcast(&g.cv);
        pthread_mutex_unlock(&g.mx);
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* snapshot — refused while a guest DLL is loaded                       */
/* ------------------------------------------------------------------ */
static UINT32 snap_size(void) { return 4; }
static EFI_STATUS snap_save(struct meta_file *f)
{
    if (glidept_exec_loaded() || mesapt_exec_loaded()) {
        serial_printf("[glidept] ★snapshot refused — a Glide or OpenGL program is running (its state is the host's GL)\n");
        return EFI_UNSUPPORTED;
    }
    UINT32 z = 0;
    return meta_write(f, &z, 4);
}
static EFI_STATUS snap_load(struct meta_file *f, UINT32 size)
{
    UINT32 z; UINTN got = 0;
    if (size != 4 || EFI_ERROR(meta_read(f, &z, 4, &got)) || got != 4) return EFI_COMPROMISED_DATA;
    return EFI_SUCCESS;
}
static snapshot_device_ops_t k_snap = {
    .name = "glidept", .magic = 0x54504C47U /* 'GLPT' */, .version = 1,
    .size = snap_size, .save_stream = snap_save, .load_stream = snap_load,
};

/* ------------------------------------------------------------------ */
/* init                                                                 */
/* ------------------------------------------------------------------ */
/* The host library: $OSA_GLIDE_LIB · <exe dir>/glide/libglide2x.so · <exe dir>/../build/glide/ (dev box) · the soname. */
static void *load_lib(void)
{
    char exe[PATH_MAX], path[PATH_MAX + 64];
    const char *env = getenv("OSA_GLIDE_LIB");
    void *h = NULL;
    if (env && *env && (h = dlopen(env, RTLD_NOW | RTLD_GLOBAL))) return h;
#ifdef _WIN32
    /* Windows (DESIGN-WINDOWS-PORT 할 일 12): tools/glide-host/build-win.sh → libglide2x.dll next to the exe · in glide\.
     * The module name is what q3dfx's init_glide2x asks for again (LoadLibrary finds the loaded one by name). */
    (void)exe; (void)path;
    const char *p = osa_win_tool("libglide2x.dll");
    if (!p) p = osa_win_tool("glide\\libglide2x.dll");
    if (p && (h = dlopen(p, RTLD_NOW))) return h;
    h = dlopen("libglide2x.dll", RTLD_NOW);
    if (!h) serial_printf("[glidept] ★no host Glide library (%a) — Glide programs will not start\n", dlerror());
    return h;
#endif
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        char *s = strrchr(exe, '/'); if (s) *s = 0;
        snprintf(path, sizeof path, "%s/glide/libglide2x.so", exe);
        if ((h = dlopen(path, RTLD_NOW | RTLD_GLOBAL))) return h;
        snprintf(path, sizeof path, "%s/../build/glide/libglide2x.so", exe);
        if ((h = dlopen(path, RTLD_NOW | RTLD_GLOBAL))) return h;
    }
    h = dlopen("libglide2x.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) serial_printf("[glidept] ★no host Glide library (%a) — Glide programs will not start\n", dlerror());
    return h;
}

/* openglide keeps its log and ini in $OPENGLIDE_DIR: a folder of ours, with the frame buffer size the MiniGL era
 * knows (SPEC §5 — 3dfxgl accepts 2 / 4 MB only).  Under $TMPDIR · /tmp · /run — the appliance has no /tmp, /run is
 * where its init keeps state.  0 = no writable folder: the library stays out (its defaults are fbRam 8, refused). */
static int prepare_dir(void)
{
    const char *dir = getenv("OPENGLIDE_DIR");
    static char d[PATH_MAX];
    if (!dir || !*dir) {
#ifdef _WIN32
        const char *base[] = { getenv("TEMP"), getenv("TMP") };
#else
        const char *base[] = { getenv("TMPDIR"), "/tmp", "/run" };
#endif
        dir = NULL;
        for (unsigned i = 0; i < sizeof base / sizeof base[0] && !dir; i++) {
            if (!base[i] || !*base[i]) continue;
            snprintf(d, sizeof d, "%s/osa-glide-%d", base[i], (int)getpid());
            if (mkdir(d, 0700) == 0 || errno == EEXIST) dir = d;
        }
        if (!dir) { serial_printf("[glidept] ★no writable folder for OpenGLide (TMPDIR · /tmp · /run)\n"); return 0; }
        setenv("OPENGLIDE_DIR", dir, 1);
    }
    char ini[PATH_MAX + 32];
    snprintf(ini, sizeof ini, "%s/OpenGLid.ini", dir);
    FILE *fp = fopen(ini, "w");
    /* OpenGLide takes the file only when its Version= is its own (else rewrites it with defaults: fbRam 8, which
     * 3dfxgl refuses) — 0.09rc9 = the qemu-xtra commit tools/glide-host/build.sh pins */
    if (!fp) { serial_printf("[glidept] ★cannot write %s\n", ini); return 0; }
    fprintf(fp, "Version=0.09rc9\n\n[Options]\nFrameBufferMemorySize=%d\nNoSplash=1\n", glidept_wnd_fbram());
    fclose(fp);
    return 1;
}

/* A soft reset (Win9x «restart»: 8042 · port 92 · CF9 RCPU=0) keeps the device and BAR2: the OpenGL owner's PID would
 * outlive its process — and a 9x PID (an obfuscated address) can name a live process of the next boot, refusing every
 * OpenGL program.  The owner word is the guest's bookkeeping: free it. */
void glidept_soft_reset(void)
{
    if (g.hdr && g.hdr->m_owner) {
        serial_printf("[glidept] soft reset — the OpenGL owner %x freed\n", (UINT64)g.hdr->m_owner);
        g.hdr->m_owner = 0;
    }
}

void glidept_init(void)
{
    if (machine_get()->bus != MACHINE_BUS_PCI) { serial_printf("[glidept] needs a PCI board — not fitted\n"); return; }
    g.mem = mmap(NULL, GP_BAR2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (g.mem == MAP_FAILED) { g.mem = NULL; serial_printf("[glidept] ★no memory for BAR2\n"); return; }
    g.frame[0] = malloc((size_t)FR_W * FR_H * 4);
    g.frame[1] = malloc((size_t)FR_W * FR_H * 4);
    if (!g.frame[0] || !g.frame[1]) { serial_printf("[glidept] ★no memory for frames\n"); return; }

    g.hdr = (volatile gp_hdr_t *)g.mem;
    g.hdr->magic[0] = 0x4741534Fu;                          /* "OSAG" */
    g.hdr->magic[1] = 0x4544494Cu;                          /* "LIDE" */
    g.hdr->proto = GP_PROTO;
    g.hdr->host_peer = 0;
    g.hdr->flags = GP_FLAG_INLINE | GP_FLAG_MESA | GP_FLAG_VBL;
    g.hdr->fbram_mb = (UINT32)glidept_wnd_fbram();
    snprintf((char *)g.hdr->host_id, sizeof g.hdr->host_id, "OS Adapter VMM");

    g.lib = prepare_dir() ? load_lib() : NULL;
    if (g.lib) g.read_front = (int (*)(void *, int, int *, int *))dlsym(g.lib, "osaGlideReadFront");
    glidept_exec_attach(g.mem + GP_OFF_FIFO, g.mem + GP_OFF_SHLFB);
    glidept_wnd_set_ops(&k_ops);

    if (pthread_create(&g.thr, NULL, thread_main, NULL)) { serial_printf("[glidept] ★cannot start the thread\n"); return; }
    mesapt_exec_attach(g.mem + GP_OFF_MFIFO, g.mem + GP_OFF_FBTM);
    mesapt_cntx_set_ops(&k_mops);
#ifndef _WIN32
    m.ev = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m.ev < 0) { serial_printf("[mesapt] ★no eventfd — no OpenGL\n"); return; }
#endif
    if (pthread_create(&m.thr, NULL, mesa_main, NULL)) serial_printf("[mesapt] ★cannot start the thread — no OpenGL\n");
    else m.up = TRUE;
    g.iv = ivshmem_create("glidept", GP_SUBSYS, VM_REGION_GLIDEPT, g.mem, GP_BAR2, bell, NULL);
    if (!g.iv) return;
    const char *io = getenv("MESAPT_IOEV");
    if (m.up && m.ev >= 0 && !(io && *io == '0')) ivshmem_bell_eventfd(g.iv, GP_VEC_MESA, m.ev);   /* §bell-ioev */
    snapshot_register(&k_snap);
    serial_printf("[glidept] Glide + OpenGL pass-through · proto %u · BAR2 %u MB · host Glide library %a · fbRam %d MB\n",
                  (UINT64)GP_PROTO, (UINT64)(GP_BAR2 >> 20), g.lib ? "loaded" : "★absent", (INT64)glidept_wnd_fbram());
}
