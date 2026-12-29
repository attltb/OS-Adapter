/*
 * virgl.c — the 3D half of virtio-gpu on virglrenderer (virgl.h · §v3 · DESIGN-PARAVIRT-DEVICES V3).
 *
 * Commands follow QEMU hw/display/virtio-gpu-virgl.c (the reference the Linux / Windows virgl drivers are tested
 * against): with VIRTIO_GPU_F_VIRGL every resource — 2D ones too — lives in virglrenderer; the guest's backing pages are
 * attached as iovecs (host pointers into guest RAM) and virgl moves the bytes on TRANSFER_*; SUBMIT_3D hands the guest's
 * Gallium command stream over as is.  Fenced commands answer when virgl's fence signals (write_fence).
 *
 * §v3c Venus: virglrenderer is started with VENUS · RENDER_SERVER · USE_EXTERNAL_BLOB (every mappable blob has an fd) when
 * the library and its render server can; capset 4 then joins virgl / virgl2.  Commands with FLAG_INFO_RING_IDX fence per
 * context (context_create_fence → write_context_fence).  RESOURCE_MAP_BLOB mmaps the blob's exported fd over the reserved
 * host-visible range at the guest's offset (MAP_FIXED); UNMAP puts anonymous memory back.
 *
 * §v3c-ring — a Venus ring must not fall asleep.  Its wake-up rests on two clocks agreeing: the guest driver (Mesa
 * vn_ring_submit) sends vkNotifyRingMESA at most once per 1 ms of GUEST time, and the render server's ring thread goes
 * IDLE after the ring's idleTimeout (Mesa: 1 ms) of HOST time without commands; the guest never notifies again while it
 * waits (vn_ring_wait_* only polls head).  When guest time runs slower than host time — JIT_ONLY (the G clock lags the
 * wall) or a guest paused under Setup — the guest skips the notify while the thread already sleeps (2026-12-02 JIT_ONLY:
 * vulkaninfo «stuck in ring seqno wait» · ring head 0x9e8 < tail 0xab4 · status IDLE · no notify after it).  A notify
 * from the host does not save it: vkWaitRingSeqnoMESA blocks the context's worker, which is the one that would read the
 * notify (vkcube: the worker waits on the ring · the ring sleeps · our socket write blocks).  So vkCreateRingMESA goes to
 * the server with idleTimeout = 2^62 ns: the thread never sleeps — it polls the tail, backing off (vkr_ring_relax:
 * 10 µs doubling), and the guest, never seeing IDLE, never needs to notify.
 *
 * §v3d — the scanout as a dma-buf: SET_SCANOUT exports the resource's texture once (EGL MESA_image_dma_buf_export in
 * virgl's own context — fourcc · stride · modifier) and publishes it on render/ext_scanout.h; a GL presenter imports it
 * and samples it directly.  The read-back into the guest surface then runs at most every 100 ms (screenshots · overlays ·
 * the CPU presenters), full rate again as soon as the presenter stops drawing the buffer or a recording wants every frame.
 * `VIRGL_NO_DMABUF=1` = read-back only.
 *
 * All virgl calls are on g.thr (the EGL context is current there).  Locking: g.mx guards the in / done / held lists and
 * the reset handshake; the job itself runs unlocked.
 */
#define _GNU_SOURCE                     /* pthread_setname_np */
#include "host/virgl.h"
#include "guest/virtio/virtio_gpu_proto.h"
#include "guest/command.h"          /* guest_pages · gpa_in_ram — iovecs into guest RAM */
#include "tools/serial.h"
#include "tools/tsc.h"
#include "render/ext_scanout.h"     /* §v3d */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define VIRGL_RENDERER_UNSTABLE_APIS    /* context_create_with_flags · blob · context fences (1.0 · stable in practice) */
#include <virgl/virglrenderer.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <linux/dma-buf.h>          /* §v3d — DMA_BUF_IOCTL_SYNC around the blob scanout's CPU read */
#include <pthread.h>
#include <poll.h>
#include <dlfcn.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

struct virgl_box { uint32_t x, y, z, w, h, d; };   /* virglrenderer virgl_hw.h — the header only forward-declares it */

#define VIRGL_CAPSET_VIRGL   1
#define VIRGL_CAPSET_VIRGL2  2
#define VIRGL_CAPSET_VENUS   4
#define HOSTMEM_SIZE         (256ull << 20)   /* §v3c host-visible region (the BAR) — Venus maps its host-visible VkDeviceMemory here */
#define PIPE_TEXTURE_2D      2
#define RES_FLAG_Y_0_TOP     1u     /* VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP */
#define MAX_RES_IOV          4096   /* resources with backing tracked for reset */

/* ------------------------------------------------------------------ */
/* the library (dlopen — no build or run dependency without 3D)         */
/* ------------------------------------------------------------------ */
static struct {
    int   (*init)(void *, int, struct virgl_renderer_callbacks *);
    void  (*poll)(void);
    int   (*get_poll_fd)(void);
    void  (*reset)(void);
    int   (*res_create)(struct virgl_renderer_resource_create_args *, struct iovec *, uint32_t);
    void  (*res_unref)(uint32_t);
    int   (*res_get_info)(int, struct virgl_renderer_resource_info *);
    int   (*attach_iov)(int, struct iovec *, int);
    void  (*detach_iov)(int, struct iovec **, int *);
    int   (*ctx_create)(uint32_t, uint32_t, const char *);
    void  (*ctx_destroy)(uint32_t);
    void  (*ctx_attach)(int, int);
    void  (*ctx_detach)(int, int);
    int   (*submit)(void *, int, int);
    int   (*xfer_read)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, struct virgl_box *, uint64_t, struct iovec *, int);
    int   (*xfer_write)(uint32_t, uint32_t, int, uint32_t, uint32_t, struct virgl_box *, uint64_t, struct iovec *, unsigned int);
    void  (*get_cap_set)(uint32_t, uint32_t *, uint32_t *);
    void  (*fill_caps)(uint32_t, uint32_t, void *);
    int   (*create_fence)(int, uint32_t);
    void *(*cursor_data)(uint32_t, uint32_t *, uint32_t *);
    void  (*set_log)(virgl_log_callback_type, void *, virgl_free_data_callback_type);
    /* §v3c — optional (Venus) */
    int   (*ctx_create_flags)(uint32_t, uint32_t, uint32_t, const char *);
    int   (*ctx_create_fence)(uint32_t, uint32_t, uint32_t, uint64_t);
    int   (*res_create_blob)(const struct virgl_renderer_resource_create_blob_args *);
    int   (*export_blob)(uint32_t, uint32_t *, int *);
    int   (*get_map_info)(uint32_t, uint32_t *);
    void  (*force_ctx_0)(void);                     /* §v3d — optional */
} V;

static BOOLEAN load_lib(void)
{
#ifdef _WIN32
    const char *names[] = { "libvirglrenderer-1.dll", "virglrenderer.dll" };   /* tools/virgl-win/build.sh · next to the exe */
#else
    const char *names[] = { "libvirglrenderer.so.1", "libvirglrenderer.so" };
#endif
    void *h = NULL;
    for (UINT32 i = 0; i < 2 && !h; i++) h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!h) { serial_printf("[virgl] ★libvirglrenderer not found (%a) — virtio-gpu stays 2D\n", dlerror()); return FALSE; }
#define SYM(f, n) if (!(*(void **)&V.f = dlsym(h, n))) { serial_printf("[virgl] ★%a missing in libvirglrenderer\n", n); return FALSE; }
    SYM(init, "virgl_renderer_init")            SYM(poll, "virgl_renderer_poll")
    SYM(get_poll_fd, "virgl_renderer_get_poll_fd") SYM(reset, "virgl_renderer_reset")
    SYM(res_create, "virgl_renderer_resource_create") SYM(res_unref, "virgl_renderer_resource_unref")
    SYM(res_get_info, "virgl_renderer_resource_get_info")
    SYM(attach_iov, "virgl_renderer_resource_attach_iov") SYM(detach_iov, "virgl_renderer_resource_detach_iov")
    SYM(ctx_create, "virgl_renderer_context_create") SYM(ctx_destroy, "virgl_renderer_context_destroy")
    SYM(ctx_attach, "virgl_renderer_ctx_attach_resource") SYM(ctx_detach, "virgl_renderer_ctx_detach_resource")
    SYM(submit, "virgl_renderer_submit_cmd")
    SYM(xfer_read, "virgl_renderer_transfer_read_iov") SYM(xfer_write, "virgl_renderer_transfer_write_iov")
    SYM(get_cap_set, "virgl_renderer_get_cap_set") SYM(fill_caps, "virgl_renderer_fill_caps")
    SYM(create_fence, "virgl_renderer_create_fence") SYM(cursor_data, "virgl_renderer_get_cursor_data")
#undef SYM
    *(void **)&V.set_log = dlsym(h, "virgl_set_log_callback");      /* 1.0+ — optional */
    *(void **)&V.ctx_create_flags = dlsym(h, "virgl_renderer_context_create_with_flags");
    *(void **)&V.ctx_create_fence = dlsym(h, "virgl_renderer_context_create_fence");
    *(void **)&V.res_create_blob  = dlsym(h, "virgl_renderer_resource_create_blob");
    *(void **)&V.export_blob      = dlsym(h, "virgl_renderer_resource_export_blob");
    *(void **)&V.get_map_info     = dlsym(h, "virgl_renderer_resource_get_map_info");
    *(void **)&V.force_ctx_0      = dlsym(h, "virgl_renderer_force_ctx_0");
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* state                                                                */
/* ------------------------------------------------------------------ */
static struct {
    pthread_t        thr;
    pthread_mutex_t  mx;
    pthread_cond_t   cv;
    int              efd;               /* wakes the thread (submit · reset) */
    int              init;              /* 0 running · 1 ok · −1 failed */
    void           (*wake)(void);
    vgl_job_t       *in, *in_tail;      /* submitted, not yet run */
    vgl_job_t       *done, *done_tail;  /* answered — the vCPU writes them back */
    vgl_job_t       *held;              /* fenced, waiting for the fence */
    UINT32           gen;
    BOOLEAN          reset_req;
    UINT32           ncapsets, capset_id[4];
    BOOLEAN          venus;             /* §v3c capset 4 up */
    UINT8           *hm;                /* §v3c host-visible range (HOSTMEM_SIZE · reserved) */
    struct blob { UINT32 res; UINT64 size, off, msize; BOOLEAN mapped; struct iovec *iov; int niov; } *blobs;
    UINT32           nblobs, cap_blobs;
    UINT32           st_maps;
    UINT32           st_rings;
    /* virgl thread only */
    struct { UINT32 res; gpu_rect_t r; UINT32 fmt; UINT8 *buf; BOOLEAN stale;    /* stale: SET_SCANOUT not read yet */
             BOOLEAN dirty; UINT32 dx0, dy0, dx1, dy1;                           /* flushed, read after the answers go out */
             BOOLEAN ext, flushed; UINT64 rb_tsc;                                /* §v3d: published as a dma-buf · last read */
             BOOLEAN blob; UINT32 bstride, boff;                                 /* §v3d SET_SCANOUT_BLOB: its layout */
             UINT8 *bmap; UINT64 bmsize; int bfd; } scan;                        /* · its dma-buf mapped for the CPU picture */
    struct { UINT32 res; struct iovec *iov; } iovs[MAX_RES_IOV];
    INT32            cur_x, cur_y;
    UINT64           st_jobs, st_submits, st_frames, st_errs;
} g = { .mx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .efd = -1, .scan.bfd = -1 };

static void put_done_locked(vgl_job_t *j)
{
    j->next = NULL;
    if (g.done_tail) g.done_tail->next = j; else g.done = j;
    g.done_tail = j;
}

void host_virgl_free(vgl_job_t *j)
{
    if (!j) return;
    free(j->req); free(j->resp); free(j);
}

/* Release every held job of one timeline whose fence is ≤ `fence` (virgl signals in order within a timeline; a fence
 * it merged away is covered by a later one).  per_ctx: the context's ring · else the global (context 0) timeline. */
static void release(BOOLEAN per_ctx, UINT32 ctx, UINT32 ring, UINT64 fence)
{
    BOOLEAN any = FALSE;
    pthread_mutex_lock(&g.mx);
    vgl_job_t **pp = &g.held;
    while (*pp) {
        vgl_job_t *j = *pp;
        BOOLEAN mine = per_ctx ? (j->fper_ctx && j->fctx == ctx && j->fring == ring) : !j->fper_ctx;
        if (mine && (per_ctx ? j->fence <= fence : (INT32)((UINT32)j->fence - (UINT32)fence) <= 0)) {
            *pp = j->next; put_done_locked(j); any = TRUE;
        } else pp = &j->next;
    }
    pthread_mutex_unlock(&g.mx);
    if (any && g.wake) g.wake();
}
/* A destroyed context's fences never signal — answer whatever still waits on them (else the guest kernel waits forever:
 * a Venus process killed mid-wait left vulkaninfo unkillable). */
static void release_ctx(UINT32 ctx)
{
    BOOLEAN any = FALSE;
    pthread_mutex_lock(&g.mx);
    vgl_job_t **pp = &g.held;
    while (*pp) {
        vgl_job_t *j = *pp;
        if (j->fper_ctx && j->fctx == ctx) { *pp = j->next; put_done_locked(j); any = TRUE; }
        else pp = &j->next;
    }
    pthread_mutex_unlock(&g.mx);
    if (any && g.wake) g.wake();
}
/* write_fence · write_context_fence — on the virgl thread, inside V.poll(). */
static void cb_write_fence(void *cookie, uint32_t fence) { (void)cookie; release(FALSE, 0, 0, fence); }
static void cb_write_ctx_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t fence) { (void)cookie; release(TRUE, ctx, ring, fence); }

static void cb_log(enum virgl_log_level_flags lvl, const char *msg, void *ud)
{
    (void)ud;
    if (lvl < VIRGL_LOG_LEVEL_WARNING) return;
    char line[256];
    snprintf(line, sizeof line, "%s", msg ? msg : "");
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    serial_printf("[virgl] lib: %a\n", line);
}

#ifdef _WIN32
/* Windows: no EGL / GLX winsys in virglrenderer — the GL contexts are ours (host/win/virgl_wgl.c · DESIGN-WINDOWS-PORT
 * 할 일 14 · 사용자 결정 12-06: virgl yes · Venus no · the scanout read back) */
int   virgl_wgl_up(void);
void *virgl_wgl_create(int major, int minor, int compat, int shared);
void  virgl_wgl_destroy(void *c);
int   virgl_wgl_make_current(void *c);
static virgl_renderer_gl_context cb_gl_create(void *cookie, int scanout, struct virgl_renderer_gl_ctx_param *p)
{ (void)cookie; (void)scanout; return virgl_wgl_create(p->major_ver, p->minor_ver, p->compat_ctx, p->shared); }
static void cb_gl_destroy(void *cookie, virgl_renderer_gl_context c) { (void)cookie; virgl_wgl_destroy(c); }
static int  cb_gl_current(void *cookie, int scanout, virgl_renderer_gl_context c) { (void)cookie; (void)scanout; return virgl_wgl_make_current(c); }
static struct virgl_renderer_callbacks k_cbs = { .version = 3, .write_fence = cb_write_fence,
                                                 .create_gl_context = cb_gl_create, .destroy_gl_context = cb_gl_destroy,
                                                 .make_current = cb_gl_current, .write_context_fence = cb_write_ctx_fence };
#else
static struct virgl_renderer_callbacks k_cbs = { .version = 3, .write_fence = cb_write_fence,
                                                 .write_context_fence = cb_write_ctx_fence };
#endif

/* ------------------------------------------------------------------ */
/* guest backing → iovecs                                               */
/* ------------------------------------------------------------------ */
static struct iovec *make_iov(const UINT8 *ent, UINT32 ne, int *nout)
{
    UINT32 cap = ne + 16, n = 0;
    struct iovec *iov = malloc(cap * sizeof *iov);
    if (!iov) return NULL;
    for (UINT32 i = 0; i < ne; i++) {
        UINT64 gpa; UINT32 len;
        memcpy(&gpa, ent + 16 * i, 8); memcpy(&len, ent + 16 * i + 8, 4);
        while (len) {
            if (gpa >= 0x100000000ull || !gpa_in_ram((UINT32)gpa, 1)) { free(iov); return NULL; }
            UINT32 in = 0x1000u - (UINT32)(gpa & 0xFFF), k = len < in ? len : in;
            UINT8 *p = guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFF);
            if (n && (UINT8 *)iov[n - 1].iov_base + iov[n - 1].iov_len == p) iov[n - 1].iov_len += k;
            else {
                if (n == cap) {
                    cap *= 2;
                    struct iovec *t = realloc(iov, cap * sizeof *iov);
                    if (!t) { free(iov); return NULL; }
                    iov = t;
                }
                iov[n].iov_base = p; iov[n].iov_len = k; n++;
            }
            gpa += k; len -= k;
        }
    }
    *nout = (int)n;
    return iov;
}

static void iov_note(UINT32 res, struct iovec *iov)
{
    for (UINT32 i = 0; i < MAX_RES_IOV; i++) if (!g.iovs[i].res) { g.iovs[i].res = res; g.iovs[i].iov = iov; return; }
    serial_printf("[virgl] ★backing table full (resource %u) — its iovec leaks at reset\n", (UINT64)res);
}
static void iov_forget(UINT32 res)
{
    for (UINT32 i = 0; i < MAX_RES_IOV; i++) if (g.iovs[i].res == res) { g.iovs[i].res = 0; g.iovs[i].iov = NULL; }
}
static void detach(UINT32 res)
{
    struct iovec *iov = NULL; int n = 0;
    V.detach_iov((int)res, &iov, &n);
    if (iov) free(iov);
    iov_forget(res);
}

/* §v3c blobs — size (for MAP) and where they are mapped */
static struct blob *blob_find(UINT32 res)
{
    for (UINT32 i = 0; i < g.nblobs; i++) if (g.blobs[i].res == res) return &g.blobs[i];
    return NULL;
}
static void blob_note(UINT32 res, UINT64 size)
{
    if (g.nblobs == g.cap_blobs) {
        UINT32 nc = g.cap_blobs ? g.cap_blobs * 2 : 64;
        struct blob *t = realloc(g.blobs, nc * sizeof *t);
        if (!t) return;
        g.blobs = t; g.cap_blobs = nc;
    }
    g.blobs[g.nblobs++] = (struct blob){ res, size, 0, 0, FALSE, NULL, 0 };
}
/* Anonymous memory back over a mapping (the hole the guest reads as zeros). */
static void hm_hole(UINT64 off, UINT64 size)
{
    if (mmap(g.hm + off, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        serial_printf("[virgl] ★host-visible hole at %lx (%lu B) failed\n", off, size);
}
static void blob_unmap(struct blob *b)
{
    if (!b->mapped) return;
    hm_hole(b->off, b->msize);
    b->mapped = FALSE;
}
static void blob_forget(UINT32 res)
{
    struct blob *b = blob_find(res);
    if (!b) return;
    blob_unmap(b);
    *b = g.blobs[--g.nblobs];
}

/* §v3c-ring — Venus rings (see the head comment).  Protocol: Mesa venus-protocol (vn_protocol_driver_transport.h). */
#define VN_CMD_CREATE_RING   188u
#define VN_ST_RING_CREATE    1000384000u
#define VN_ST_RING_MONITOR   1000384006u
#define VN_ST_RING_PRIORITY  1000384007u
#define VN_RING_NEVER_IDLE   (1ull << 62)            /* ns — far from overflowing the server's «last_submit + idleTimeout» */
/* the pNext chain of VkRingCreateInfoMESA: { pointer u64 · [sType u32 · chain · self] } — the two structs Mesa sends */
static BOOLEAN ring_skip_pnext(const UINT8 *b, UINT32 n, UINT32 *o, int depth)
{
    UINT64 ptr; UINT32 st;
    if (depth > 4 || *o + 8 > n) return FALSE;
    memcpy(&ptr, b + *o, 8); *o += 8;
    if (!ptr) return TRUE;
    if (*o + 4 > n) return FALSE;
    memcpy(&st, b + *o, 4); *o += 4;
    if (!ring_skip_pnext(b, n, o, depth + 1)) return FALSE;
    if (st != VN_ST_RING_MONITOR && st != VN_ST_RING_PRIORITY) return FALSE;   /* u32 maxReportingPeriod · i32 priority */
    *o += 4;
    return *o <= n;
}
/* A Venus SUBMIT_3D about to go to the server: vkCreateRingMESA (Mesa sends it alone · submit_simple) gets the
 * never-idle timeout.  { type · flags · ring u64 · pointer u64 · sType · pNext… · flags · resourceId · offset u64 ·
 * size u64 · idleTimeout u64 · … } */
static void ring_patch(UINT32 ctx, UINT8 *b, UINT32 n)
{
    UINT32 type, st, o = 28;
    UINT64 id, ptr, old;
    if (n < 28) return;
    memcpy(&type, b, 4);
    if (type != VN_CMD_CREATE_RING) return;
    memcpy(&id, b + 8, 8); memcpy(&ptr, b + 16, 8); memcpy(&st, b + 24, 4);
    if (!ptr || st != VN_ST_RING_CREATE || !ring_skip_pnext(b, n, &o, 0) || o + 32 > n) {
        if (g.st_errs++ < 16) serial_printf("[virgl] ★vkCreateRingMESA on context %u not understood — its ring may fall asleep\n", (UINT64)ctx);
        return;
    }
    memcpy(&old, b + o + 24, 8);
    const UINT64 never = VN_RING_NEVER_IDLE;
    memcpy(b + o + 24, &never, 8);
    if (g.st_rings++ < 8) serial_printf("[virgl] Venus ring %lx on context %u — idle timeout %lu ns → never (§v3c-ring)\n", id, (UINT64)ctx, old);
}

/* ------------------------------------------------------------------ */
/* the screen                                                           */
/* ------------------------------------------------------------------ */
/* Read the flushed part of the scanout resource back into g.scan.buf and hand the picture to the device. */
static void readback(const gpu_rect_t *fr)
{
    if (!g.scan.res || !g.scan.buf) return;
    UINT32 x0 = g.scan.r.x, y0 = g.scan.r.y, w = g.scan.r.w, h = g.scan.r.h;
    UINT32 fx = fr ? fr->x : x0, fy = fr ? fr->y : y0, fw = fr ? fr->w : w, fh = fr ? fr->h : h;
    if (fx < x0) { fw = fw > x0 - fx ? fw - (x0 - fx) : 0; fx = x0; }
    if (fy < y0) { fh = fh > y0 - fy ? fh - (y0 - fy) : 0; fy = y0; }
    if (fx + fw > x0 + w) fw = x0 + w > fx ? x0 + w - fx : 0;
    if (fy + fh > y0 + h) fh = y0 + h > fy ? y0 + h - fy : 0;
    if (g.scan.stale) { fx = x0; fy = y0; fw = w; fh = h; g.scan.stale = FALSE; }   /* a new scanout: the whole rect once */
    if (!fw || !fh) return;
    struct virgl_box box = { fx, fy, 0, fw, fh, 1 };
    struct iovec iov = { g.scan.buf, (size_t)w * h * 4u };
    UINT64 off = ((UINT64)(fy - y0) * w + (fx - x0)) * 4u;
    int rc = V.xfer_read(g.scan.res, 0, 0, w * 4u, 0, &box, off, &iov, 1);
    if (rc) { if (g.st_errs++ < 8) serial_printf("[virgl] ★readback of resource %u failed (%d)\n", (UINT64)g.scan.res, (INT64)rc); return; }
    g.st_frames++;
    virtio_gpu_3d_frame(g.scan.buf, w, h, g.scan.fmt);
}

/* ------------------------------------------------------------------ */
/* §v3d — the scanout as a dma-buf                                      */
/* ------------------------------------------------------------------ */
static struct {
    int                                     tried, ok;
    EGLDisplay                            (*cur_dpy)(void);
    EGLContext                            (*cur_ctx)(void);
    PFNEGLCREATEIMAGEKHRPROC                create;
    PFNEGLDESTROYIMAGEKHRPROC               destroy;
    PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC    query;
    PFNEGLEXPORTDMABUFIMAGEMESAPROC         export;
    void                                  (*flush)(void);
    struct xc { UINT32 res, id, fourcc, stride, offset, bw, bh; int fd; UINT64 mod; BOOLEAN flip; UINT64 used; } c[8];
    UINT32                                  serial;
    UINT64                                  tick;
} X;

static BOOLEAN x_load(void)
{
    if (X.tried) return X.ok;
    X.tried = 1;
    if (getenv("VIRGL_NO_DMABUF")) { serial_printf("[virgl] VIRGL_NO_DMABUF — the scanout is read back\n"); return FALSE; }
    void *h = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    __eglMustCastToProperFunctionPointerType (*gpa)(const char *) = NULL;
    if (h) {
        *(void **)&gpa       = dlsym(h, "eglGetProcAddress");
        *(void **)&X.cur_dpy = dlsym(h, "eglGetCurrentDisplay");
        *(void **)&X.cur_ctx = dlsym(h, "eglGetCurrentContext");
    }
    if (gpa) {
        X.create  = (PFNEGLCREATEIMAGEKHRPROC)gpa("eglCreateImageKHR");
        X.destroy = (PFNEGLDESTROYIMAGEKHRPROC)gpa("eglDestroyImageKHR");
        X.query   = (PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC)gpa("eglExportDMABUFImageQueryMESA");
        X.export  = (PFNEGLEXPORTDMABUFIMAGEMESAPROC)gpa("eglExportDMABUFImageMESA");
        *(void **)&X.flush = (void *)gpa("glFlush");
    }
    X.ok = gpa && X.cur_dpy && X.cur_ctx && X.create && X.destroy && X.query && X.export && X.flush;
    if (!X.ok) serial_printf("[virgl] no EGL dma-buf export (MESA_image_dma_buf_export) — the scanout is read back\n");
    return X.ok;
}

static void x_drop(struct xc *c) { if (c->res && c->fd >= 0) close(c->fd); memset(c, 0, sizeof *c); }

/* The resource is going away (UNREF · reset — 0 = all): its export too. */
static void x_forget(UINT32 res)
{
    for (UINT32 i = 0; i < 8; i++) if (X.c[i].res && (!res || X.c[i].res == res)) x_drop(&X.c[i]);
}

/* res's texture as a dma-buf (cached; fd < 0 = it cannot be exported — the read-back stays) */
static struct xc *x_export(UINT32 res, const struct virgl_renderer_resource_info *info)
{
    struct xc *c = NULL, *lru = &X.c[0];
    for (UINT32 i = 0; i < 8; i++) {
        if (X.c[i].res == res && X.c[i].bw == info->width && X.c[i].bh == info->height) { c = &X.c[i]; break; }
        if (X.c[i].used < lru->used) lru = &X.c[i];
    }
    if (c) { c->used = ++X.tick; return c; }
    c = lru;
    x_drop(c);
    c->res = res; c->fd = -1; c->bw = info->width; c->bh = info->height; c->used = ++X.tick;
    c->flip = (info->flags & RES_FLAG_Y_0_TOP) != 0;    /* QEMU: Y_0_TOP shows the GL texture as is (row 0 = bottom) */
    if (V.force_ctx_0) V.force_ctx_0();
    EGLDisplay d = X.cur_dpy();
    EGLContext x = X.cur_ctx();
    if (d == EGL_NO_DISPLAY || x == EGL_NO_CONTEXT || !info->tex_id) return c;
    EGLImageKHR img = X.create(d, x, EGL_GL_TEXTURE_2D_KHR, (EGLClientBuffer)(uintptr_t)info->tex_id, NULL);
    if (img == EGL_NO_IMAGE_KHR) { if (g.st_errs++ < 16) serial_printf("[virgl] ★resource %u: no EGL image of its texture\n", (UINT64)res); return c; }
    int fourcc = 0, planes = 0, fds[4] = { -1, -1, -1, -1 };
    EGLint strides[4] = { 0 }, offs[4] = { 0 };
    EGLuint64KHR mod = 0;
    if (!X.query(d, img, &fourcc, &planes, &mod) || planes != 1 || !X.export(d, img, fds, strides, offs) || fds[0] < 0) {
        for (int i = 0; i < 4; i++) if (fds[i] >= 0) close(fds[i]);
        if (g.st_errs++ < 16) serial_printf("[virgl] ★resource %u: dma-buf export refused (planes %d) — read back\n", (UINT64)res, (INT64)planes);
        X.destroy(d, img);
        return c;
    }
    X.destroy(d, img);                                   /* the fd keeps the buffer */
    c->fd = fds[0]; c->fourcc = (UINT32)fourcc; c->stride = (UINT32)strides[0]; c->offset = (UINT32)offs[0]; c->mod = mod;
    c->id = ++X.serial;
    static UINT32 logged;
    if (logged++ < 6)
        serial_printf("[virgl] resource %u exported: %ux%u fourcc %x pitch %u mod %lx%a\n", (UINT64)res, (UINT64)c->bw, (UINT64)c->bh,
                      (UINT64)c->fourcc, (UINT64)c->stride, c->mod, (UINT64)(UINTN)(c->flip ? " · y-flip" : ""));
    return c;
}

/* SET_SCANOUT → the presenter's board.  FALSE = not exportable (the read-back carries the picture). */
static BOOLEAN x_publish(UINT32 res, const struct virgl_renderer_resource_info *info, const gpu_rect_t *r)
{
    if (!x_load()) return FALSE;
    struct xc *c = x_export(res, info);
    if (!c || c->fd < 0) { ext_scanout_set(NULL); return FALSE; }
    ext_scanout_t s = { .fd = dup(c->fd), .w = r->w, .h = r->h, .x = r->x, .y = r->y, .bw = c->bw, .bh = c->bh,
                        .fourcc = c->fourcc, .stride = c->stride, .offset = c->offset, .modifier = c->mod, .y_flip = c->flip,
                        .id = c->id };
    if (s.fd < 0) { ext_scanout_set(NULL); return FALSE; }
    ext_scanout_set(&s);
    return TRUE;
}

static void x_off(void) { if (g.scan.ext) ext_scanout_set(NULL); g.scan.ext = FALSE; }

/* §v3d SET_SCANOUT_BLOB — a blob has no texture: shown from its own dma-buf (and read through a mapping of it), or
 * read from its guest pages (a guest-memory blob). */
static void scan_unblob(void)
{
    if (g.scan.bmap) { munmap(g.scan.bmap, g.scan.bmsize); close(g.scan.bfd); }
    g.scan.bmap = NULL; g.scan.bmsize = 0; g.scan.bfd = -1; g.scan.blob = FALSE;
}

static UINT32 fourcc_of(UINT32 fmt)                     /* virtio-gpu format (bytes in memory) → DRM fourcc */
{
#define FCC(a, b, c, d) ((UINT32)(a) | (UINT32)(b) << 8 | (UINT32)(c) << 16 | (UINT32)(d) << 24)
    switch (fmt) {
    case 1:   return FCC('A', 'R', '2', '4');           /* B8G8R8A8 = ARGB8888 */
    case 2:   return FCC('X', 'R', '2', '4');           /* B8G8R8X8 = XRGB8888 */
    case 3:   return FCC('B', 'A', '2', '4');           /* A8R8G8B8 = BGRA8888 */
    case 4:   return FCC('B', 'X', '2', '4');           /* X8R8G8B8 = BGRX8888 */
    case 67:  return FCC('A', 'B', '2', '4');           /* R8G8B8A8 = ABGR8888 */
    case 68:  return FCC('R', 'X', '2', '4');           /* X8B8G8R8 = RGBX8888 */
    case 121: return FCC('R', 'A', '2', '4');           /* A8B8G8R8 = RGBA8888 */
    case 134: return FCC('X', 'B', '2', '4');           /* R8G8B8X8 = XBGR8888 */
    }
    return 0;
#undef FCC
}

/* The blob's dma-buf (cached like a texture export; fd < 0 = none — not exportable, or a guest-memory blob). */
static struct xc *x_blob(UINT32 res, UINT32 w, UINT32 h, UINT32 cc, UINT32 stride, UINT32 off)
{
    struct xc *c = NULL, *lru = &X.c[0];
    for (UINT32 i = 0; i < 8; i++) {
        struct xc *e = &X.c[i];
        if (e->res == res && e->bw == w && e->bh == h && e->fourcc == cc && e->stride == stride && e->offset == off) { c = e; break; }
        if (e->used < lru->used) lru = e;
    }
    if (c) { c->used = ++X.tick; return c; }
    c = lru;
    x_drop(c);
    c->res = res; c->fd = -1; c->bw = w; c->bh = h; c->fourcc = cc; c->stride = stride; c->offset = off;
    c->mod = 0x00ffffffffffffffull;                    /* DRM_FORMAT_MOD_INVALID — the guest gave a plain layout */
    c->used = ++X.tick;
    uint32_t type = 0; int fd = -1;
    if (!V.export_blob || V.export_blob(res, &type, &fd) || fd < 0) return c;
    if (type != VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF) { close(fd); return c; }
    c->fd = fd; c->id = ++X.serial;
    return c;
}

/* The CPU picture of a blob scanout: its mapped dma-buf, or its guest pages. */
static void iov_read(const struct iovec *iov, int n, UINT64 off, UINT8 *dst, UINT64 len)
{
    for (int i = 0; i < n && len; i++) {
        if (off >= iov[i].iov_len) { off -= iov[i].iov_len; continue; }
        UINT64 k = iov[i].iov_len - off < len ? iov[i].iov_len - off : len;
        memcpy(dst, (const UINT8 *)iov[i].iov_base + off, k);
        dst += k; len -= k; off = 0;
    }
}
static void blob_readback(void)
{
    struct blob *b = blob_find(g.scan.res);
    g.scan.stale = FALSE;
    if (!b || !g.scan.buf) return;
    UINT32 w = g.scan.r.w, h = g.scan.r.h, st = g.scan.bstride;
    UINT64 base = g.scan.boff + (UINT64)g.scan.r.y * st + (UINT64)g.scan.r.x * 4u;
    if (g.scan.bmap) {
        struct dma_buf_sync sy = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
        ioctl(g.scan.bfd, DMA_BUF_IOCTL_SYNC, &sy);
        for (UINT32 y = 0; y < h; y++) memcpy(g.scan.buf + (size_t)y * w * 4u, g.scan.bmap + base + (UINT64)y * st, (size_t)w * 4u);
        sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        ioctl(g.scan.bfd, DMA_BUF_IOCTL_SYNC, &sy);
    } else if (b->iov) {
        for (UINT32 y = 0; y < h; y++) iov_read(b->iov, b->niov, base + (UINT64)y * st, g.scan.buf + (size_t)y * w * 4u, (UINT64)w * 4u);
    } else return;
    g.st_frames++;
    virtio_gpu_3d_frame(g.scan.buf, w, h, g.scan.fmt);
}

/* ------------------------------------------------------------------ */
/* commands                                                             */
/* ------------------------------------------------------------------ */
#define NEED(n) do { if (j->reqlen < (n)) return RESP_ERR_UNSPEC; } while (0)
static inline UINT32 rd32(const vgl_job_t *j, UINT32 off) { UINT32 v; memcpy(&v, j->req + off, 4); return v; }

static UINT32 cmd_create(vgl_job_t *j, BOOLEAN three_d)
{
    struct virgl_renderer_resource_create_args a; memset(&a, 0, sizeof a);
    if (three_d) {
        NEED(24 + 48);
        a.handle = rd32(j, 24); a.target = rd32(j, 28); a.format = rd32(j, 32); a.bind = rd32(j, 36);
        a.width = rd32(j, 40); a.height = rd32(j, 44); a.depth = rd32(j, 48); a.array_size = rd32(j, 52);
        a.last_level = rd32(j, 56); a.nr_samples = rd32(j, 60); a.flags = rd32(j, 64);
    } else {
        NEED(24 + 16);
        a.handle = rd32(j, 24); a.format = rd32(j, 28); a.width = rd32(j, 32); a.height = rd32(j, 36);
        a.target = PIPE_TEXTURE_2D; a.bind = VIRGL_RES_BIND_RENDER_TARGET; a.depth = 1; a.array_size = 1;
        a.flags = RES_FLAG_Y_0_TOP;
    }
    if (!a.handle) return RESP_ERR_INVALID_RESOURCE;
    return V.res_create(&a, NULL, 0) ? RESP_ERR_INVALID_PARAM : RESP_OK_NODATA;
}

static UINT32 cmd_unref(vgl_job_t *j)
{
    NEED(24 + 4);
    UINT32 res = rd32(j, 24);
    if (res == g.scan.res) { g.scan.res = 0; x_off(); scan_unblob(); virtio_gpu_3d_scanout(0, 0, 0); }
    x_forget(res);
    blob_forget(res);
    detach(res);
    V.res_unref(res);
    return RESP_OK_NODATA;
}

static UINT32 cmd_attach(vgl_job_t *j)
{
    NEED(24 + 8);
    UINT32 res = rd32(j, 24), ne = rd32(j, 28);
    if (!ne || ne > 1u << 20 || j->reqlen < 32 + ne * 16u) return RESP_ERR_INVALID_PARAM;
    int n = 0;
    struct iovec *iov = make_iov(j->req + 32, ne, &n);
    if (!iov) return RESP_ERR_UNSPEC;
    if (V.attach_iov((int)res, iov, n)) { free(iov); return RESP_ERR_INVALID_RESOURCE; }
    iov_note(res, iov);
    return RESP_OK_NODATA;
}

static UINT32 cmd_set_scanout(vgl_job_t *j)
{
    NEED(24 + 24);
    gpu_rect_t r; memcpy(&r, j->req + 24, 16);
    UINT32 sid = rd32(j, 40), res = rd32(j, 44);
    if (sid != 0) return RESP_ERR_INVALID_SCANOUT;
    if (!res || !r.w || !r.h) {
        if (g.scan.res) serial_printf("[virgl] scanout 0 off\n");
        g.scan.res = 0; x_off(); scan_unblob(); virtio_gpu_3d_scanout(0, 0, 0);
        return RESP_OK_NODATA;
    }
    struct virgl_renderer_resource_info info; memset(&info, 0, sizeof info);
    if (V.res_get_info((int)res, &info)) return RESP_ERR_INVALID_RESOURCE;
    if (r.x + r.w > info.width || r.y + r.h > info.height || r.w > 8192 || r.h > 8192) return RESP_ERR_INVALID_PARAM;
    if (g.scan.res != res || g.scan.r.w != r.w || g.scan.r.h != r.h)
        serial_printf("[virgl] scanout 0 = resource %u (%ux%u fmt %u flags %x) %ux%u+%u+%u\n", (UINT64)res,
                      (UINT64)info.width, (UINT64)info.height, (UINT64)info.virgl_format, (UINT64)info.flags,
                      (UINT64)r.w, (UINT64)r.h, (UINT64)r.x, (UINT64)r.y);
    if (!g.scan.buf || g.scan.r.w * g.scan.r.h < r.w * r.h) {
        free(g.scan.buf);
        g.scan.buf = calloc((size_t)r.w * r.h, 4);
        if (!g.scan.buf) { g.scan.res = 0; return RESP_ERR_OUT_OF_MEMORY; }
    }
    BOOLEAN same = g.scan.ext && !g.scan.blob && g.scan.res == res && !memcmp(&g.scan.r, &r, sizeof r);
    scan_unblob();
    g.scan.res = res; g.scan.r = r; g.scan.fmt = info.virgl_format;
    if (!same) g.scan.ext = x_publish(res, &info, &r);
    virtio_gpu_3d_scanout(res, r.w, r.h);
    g.scan.stale = TRUE;            /* read once, whole, after this batch (a page flip sends SET_SCANOUT + FLUSH together) */
    return RESP_OK_NODATA;
}

/* SET_SCANOUT_BLOB: { hdr · rect · scanout_id · resource_id · width · height · format · pad · strides[4] · offsets[4] } */
static UINT32 cmd_set_scanout_blob(vgl_job_t *j)
{
    NEED(24 + 72);
    gpu_rect_t r; memcpy(&r, j->req + 24, 16);
    UINT32 sid = rd32(j, 40), res = rd32(j, 44), w = rd32(j, 48), h = rd32(j, 52), fmt = rd32(j, 56);
    UINT32 stride = rd32(j, 64), off = rd32(j, 80);
    if (sid != 0) return RESP_ERR_INVALID_SCANOUT;
    if (!res || !r.w || !r.h) {
        if (g.scan.res) serial_printf("[virgl] scanout 0 off\n");
        g.scan.res = 0; x_off(); scan_unblob(); virtio_gpu_3d_scanout(0, 0, 0);
        return RESP_OK_NODATA;
    }
    struct blob *b = blob_find(res);
    UINT32 cc = fourcc_of(fmt);
    if (!b) return RESP_ERR_INVALID_RESOURCE;
    if (!cc || !w || !h || w > 8192 || h > 8192 || r.x + r.w > w || r.y + r.h > h || stride < w * 4u ||
        (UINT64)off + (UINT64)stride * (h - 1) + (UINT64)w * 4u > b->size)
        return RESP_ERR_INVALID_PARAM;
    BOOLEAN same = g.scan.blob && g.scan.res == res && !memcmp(&g.scan.r, &r, sizeof r) && g.scan.bstride == stride &&
                   g.scan.boff == off && g.scan.fmt == fmt;
    if (!same) {
        x_off(); scan_unblob();
        if (!g.scan.buf || g.scan.r.w * g.scan.r.h < r.w * r.h) {
            free(g.scan.buf);
            g.scan.r.w = g.scan.r.h = 0;
            g.scan.buf = calloc((size_t)r.w * r.h, 4);
            if (!g.scan.buf) { g.scan.res = 0; virtio_gpu_3d_scanout(0, 0, 0); return RESP_ERR_OUT_OF_MEMORY; }
        }
        struct xc *c = x_load() ? x_blob(res, w, h, cc, stride, off) : NULL;
        if (c && c->fd >= 0) {
            ext_scanout_t sc = { .fd = dup(c->fd), .w = r.w, .h = r.h, .x = r.x, .y = r.y, .bw = w, .bh = h, .fourcc = cc,
                                 .stride = stride, .offset = off, .modifier = c->mod, .y_flip = FALSE, .id = c->id };
            if (sc.fd >= 0) { ext_scanout_set(&sc); g.scan.ext = TRUE; }
            int mf = dup(c->fd);
            void *m = mf >= 0 ? mmap(NULL, b->size, PROT_READ, MAP_SHARED, mf, 0) : MAP_FAILED;
            if (m != MAP_FAILED) { g.scan.bmap = m; g.scan.bmsize = b->size; g.scan.bfd = mf; }
            else if (mf >= 0) close(mf);
        }
        if (!g.scan.bmap && !b->iov && !g.scan.ext) {
            if (g.st_errs++ < 16) serial_printf("[virgl] ★scanout blob %u: neither a dma-buf nor guest pages to show\n", (UINT64)res);
            g.scan.res = 0; virtio_gpu_3d_scanout(0, 0, 0);
            return RESP_ERR_UNSPEC;
        }
        serial_printf("[virgl] scanout 0 = blob %u (%ux%u fmt %u pitch %u +%u%a%a) %ux%u+%u+%u\n", (UINT64)res, (UINT64)w, (UINT64)h,
                      (UINT64)fmt, (UINT64)stride, (UINT64)off, (UINT64)(UINTN)(g.scan.ext ? " · dma-buf" : ""),
                      (UINT64)(UINTN)(g.scan.bmap ? " · mapped" : b->iov ? " · guest pages" : " · ★no CPU picture"),
                      (UINT64)r.w, (UINT64)r.h, (UINT64)r.x, (UINT64)r.y);
    }
    g.scan.res = res; g.scan.r = r; g.scan.fmt = fmt; g.scan.blob = TRUE; g.scan.bstride = stride; g.scan.boff = off;
    virtio_gpu_3d_scanout(res, r.w, r.h);
    g.scan.stale = TRUE;
    return RESP_OK_NODATA;
}

static UINT32 cmd_flush(vgl_job_t *j)
{
    NEED(24 + 24);
    gpu_rect_t r; memcpy(&r, j->req + 24, 16);
    if (rd32(j, 40) != g.scan.res || !r.w || !r.h) return RESP_OK_NODATA;
    g.scan.flushed = TRUE;
    /* Read back after this batch's answers are out (thread_main): a page flip's fence then completes without waiting for
     * glReadPixels, and the guest draws its next frame into the other buffer meanwhile.  Rects union until then. */
    if (!g.scan.dirty) { g.scan.dx0 = r.x; g.scan.dy0 = r.y; g.scan.dx1 = r.x + r.w; g.scan.dy1 = r.y + r.h; g.scan.dirty = TRUE; }
    else {
        if (r.x < g.scan.dx0) g.scan.dx0 = r.x;
        if (r.y < g.scan.dy0) g.scan.dy0 = r.y;
        if (r.x + r.w > g.scan.dx1) g.scan.dx1 = r.x + r.w;
        if (r.y + r.h > g.scan.dy1) g.scan.dy1 = r.y + r.h;
    }
    return RESP_OK_NODATA;
}

static UINT32 cmd_xfer_2d(vgl_job_t *j)
{
    NEED(24 + 32);
    gpu_rect_t r; UINT64 off;
    memcpy(&r, j->req + 24, 16); memcpy(&off, j->req + 40, 8);
    struct virgl_box box = { r.x, r.y, 0, r.w, r.h, 1 };
    V.xfer_write(rd32(j, 48), 0, 0, 0, 0, &box, off, NULL, 0);
    return RESP_OK_NODATA;
}

/* TRANSFER_{TO,FROM}_HOST_3D: { hdr · box (x y z w h d) · offset u64 · resource_id · level · stride · layer_stride } */
static UINT32 cmd_xfer_3d(vgl_job_t *j, const gpu_hdr_t *h, BOOLEAN to_host)
{
    NEED(24 + 24 + 8 + 16);
    struct virgl_box box; memcpy(&box, j->req + 24, 24);
    UINT64 off; memcpy(&off, j->req + 48, 8);
    UINT32 res = rd32(j, 56), level = rd32(j, 60), stride = rd32(j, 64), lstride = rd32(j, 68);
    if (to_host) V.xfer_write(res, h->ctx_id, (int)level, stride, lstride, &box, off, NULL, 0);
    else         V.xfer_read(res, h->ctx_id, level, stride, lstride, &box, off, NULL, 0);
    return RESP_OK_NODATA;
}

static UINT32 cmd_submit(vgl_job_t *j, const gpu_hdr_t *h)
{
    NEED(24 + 8);
    UINT32 size = rd32(j, 24);
    if (size & 3 || j->reqlen < 32 + size) return RESP_ERR_INVALID_PARAM;
    g.st_submits++;
    if (g.venus) ring_patch(h->ctx_id, j->req + 32, size);  /* §v3c-ring */
    if (V.submit(j->req + 32, (int)h->ctx_id, (int)(size / 4))) {
        if (g.st_errs++ < 8) serial_printf("[virgl] ★submit of %u bytes on context %u refused\n", (UINT64)size, (UINT64)h->ctx_id);
        return RESP_ERR_INVALID_PARAM;
    }
    return RESP_OK_NODATA;
}

static inline UINT64 rd64(const vgl_job_t *j, UINT32 off) { UINT64 v; memcpy(&v, j->req + off, 8); return v; }

/* RESOURCE_CREATE_BLOB: { hdr · resource_id · blob_mem · blob_flags · nr_entries · blob_id u64 · size u64 · entries[] } */
static UINT32 cmd_create_blob(vgl_job_t *j, const gpu_hdr_t *h)
{
    NEED(24 + 32);
    if (!V.res_create_blob) return RESP_ERR_UNSPEC;
    UINT32 res = rd32(j, 24), mem = rd32(j, 28), flags = rd32(j, 32), ne = rd32(j, 36);
    UINT64 id = rd64(j, 40), size = rd64(j, 48);
    if (!res || blob_find(res)) return RESP_ERR_INVALID_RESOURCE;
    struct iovec *iov = NULL; int n = 0;
    if (mem == VIRGL_RENDERER_BLOB_MEM_GUEST || mem == VIRGL_RENDERER_BLOB_MEM_HOST3D_GUEST) {
        if (!ne || ne > 1u << 20 || j->reqlen < 56 + ne * 16u) return RESP_ERR_INVALID_PARAM;
        if (!(iov = make_iov(j->req + 56, ne, &n))) return RESP_ERR_UNSPEC;
    }
    struct virgl_renderer_resource_create_blob_args a = {
        .res_handle = res, .ctx_id = h->ctx_id, .blob_mem = mem, .blob_flags = flags, .blob_id = id, .size = size,
        .iovecs = iov, .num_iovs = (uint32_t)n };
    int rc = V.res_create_blob(&a);
    if (rc) {
        free(iov);
        if (g.st_errs++ < 16) serial_printf("[virgl] ★create blob %u (mem %u flags %x id %lx size %lu) failed (%d)\n", (UINT64)res,
                                            (UINT64)mem, (UINT64)flags, id, size, (INT64)rc);
        return RESP_ERR_UNSPEC;
    }
    if (iov) iov_note(res, iov);
    blob_note(res, size);
    struct blob *nb = blob_find(res);
    if (nb) { nb->iov = iov; nb->niov = n; }         /* §v3d — a guest-memory blob's picture is read from here */
    return RESP_OK_NODATA;
}

/* RESOURCE_MAP_BLOB: { hdr · resource_id · pad · offset u64 } → RESP_OK_MAP_INFO { hdr · map_info · pad } */
static UINT32 cmd_map_blob(vgl_job_t *j)
{
    NEED(24 + 16);
    UINT32 res = rd32(j, 24);
    UINT64 off = rd64(j, 32);
    struct blob *b = blob_find(res);
    if (!b || !g.hm || !V.export_blob) return RESP_ERR_INVALID_RESOURCE;
    if (b->mapped) return RESP_ERR_INVALID_PARAM;
    UINT64 size = (b->size + 0xFFF) & ~0xFFFull;
    if ((off & 0xFFF) || !size || off > HOSTMEM_SIZE || size > HOSTMEM_SIZE - off) return RESP_ERR_INVALID_PARAM;
    uint32_t type = 0; int fd = -1;
    int rc = V.export_blob(res, &type, &fd);
    if (rc || fd < 0 || type == VIRGL_RENDERER_BLOB_FD_TYPE_OPAQUE) {
        if (fd >= 0) close(fd);
        if (g.st_errs++ < 16) serial_printf("[virgl] ★map blob %u: no mappable fd (rc %d · type %u)\n", (UINT64)res, (INT64)rc, (UINT64)type);
        return RESP_ERR_UNSPEC;
    }
    void *p = mmap(g.hm + off, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        hm_hole(off, size);                                 /* a failed MAP_FIXED may have taken the old pages away */
        if (g.st_errs++ < 16) serial_printf("[virgl] ★map blob %u at %lx (%lu B) failed\n", (UINT64)res, off, size);
        return RESP_ERR_UNSPEC;
    }
    b->mapped = TRUE; b->off = off; b->msize = size;
    uint32_t info = 0;
    if (V.get_map_info) V.get_map_info(res, &info);
    if (g.st_maps++ < 24) serial_printf("[virgl] map blob %u at +%lx (%lu B) fd type %u · map info %x\n", (UINT64)res, off, size,
                                        (UINT64)type, (UINT64)info);
    memcpy(j->resp + 24, &info, 4);
    j->resplen = 24 + 8;
    return RESP_OK_MAP_INFO;
}

static UINT32 cmd_unmap_blob(vgl_job_t *j)
{
    NEED(24 + 8);
    struct blob *b = blob_find(rd32(j, 24));
    if (!b || !b->mapped) return RESP_ERR_INVALID_PARAM;
    blob_unmap(b);
    return RESP_OK_NODATA;
}

static void capset_entry(UINT32 idx, UINT32 *id, UINT32 *ver, UINT32 *size)
{
    *id = g.capset_id[idx];
    *ver = *size = 0;
    V.get_cap_set(*id, ver, size);
}

static UINT32 cmd_capset_info(vgl_job_t *j)
{
    NEED(24 + 4);
    UINT32 idx = rd32(j, 24), v[4] = { 0, 0, 0, 0 };
    if (idx < g.ncapsets) capset_entry(idx, &v[0], &v[1], &v[2]);
    memcpy(j->resp + 24, v, 16);
    j->resplen = 24 + 16;
    return RESP_OK_CAPSET_INFO;
}

static UINT32 cmd_capset(vgl_job_t *j)
{
    NEED(24 + 8);
    UINT32 id = rd32(j, 24), ver = rd32(j, 28), mv = 0, ms = 0;
    V.get_cap_set(id, &mv, &ms);
    if (!ms) return RESP_ERR_INVALID_PARAM;
    UINT8 *r = realloc(j->resp, 24 + ms);
    if (!r) return RESP_ERR_OUT_OF_MEMORY;
    j->resp = r;
    memset(r + 24, 0, ms);
    V.fill_caps(id, ver, r + 24);
    j->resplen = 24 + ms;
    return RESP_OK_CAPSET;
}

static void cursor_job(vgl_job_t *j)
{
    if (j->reqlen < 24 + 32) return;
    UINT32 type = rd32(j, 0), sid = rd32(j, 24), res = rd32(j, 40), hx = rd32(j, 44), hy = rd32(j, 48);
    INT32 x = (INT32)rd32(j, 28), y = (INT32)rd32(j, 32);
    if (sid != 0) return;
    if (type != CMD_UPDATE_CURSOR) { virtio_gpu_3d_cursor(NULL, 0, 0, x, y, FALSE); return; }
    static UINT32 img[GPU_CURSOR * GPU_CURSOR];
    UINT32 w = 0, h = 0;
    UINT32 *data = res ? V.cursor_data(res, &w, &h) : NULL;
    memset(img, 0, sizeof img);
    static UINT32 logged;                                   /* the first few — which cursor the driver hands us */
    if (logged++ < 3)
        serial_printf("[virgl] cursor: resource %u · %ux%u · hot %u,%u%a\n", (UINT64)res, (UINT64)w, (UINT64)h, (UINT64)hx, (UINT64)hy,
                      res && !data ? " · ★no data" : "");
    if (data) {
        for (UINT32 cy = 0; cy < GPU_CURSOR && cy < h; cy++)
            for (UINT32 cx = 0; cx < GPU_CURSOR && cx < w; cx++) img[cy * GPU_CURSOR + cx] = data[cy * w + cx];
        free(data);
    }
    virtio_gpu_3d_cursor(data ? img : NULL, hx, hy, x, y, TRUE);
}

/* One control command.  The answer header goes into j->resp; fenced OK answers wait for virgl's fence. */
static void run(vgl_job_t *j)
{
    g.st_jobs++;
    if (j->q == 1) { cursor_job(j); return; }
    gpu_hdr_t h; memset(&h, 0, sizeof h);
    if (j->reqlen >= 24) memcpy(&h, j->req, 24);
    j->resp = calloc(1, 24 + 64);
    if (!j->resp) return;
    j->resplen = 24;
    UINT32 code = RESP_ERR_UNSPEC;
    if (j->reqlen >= 24) switch (h.type) {
    case CMD_CTX_CREATE: {
        if (j->reqlen < 24 + 8 + 64) break;
        UINT32 nlen = rd32(j, 24), init = rd32(j, 28);       /* context_init (CONTEXT_INIT): the capset id in bits 0–7 */
        if (nlen > 64) nlen = 64;
        int rc = init && V.ctx_create_flags ? V.ctx_create_flags(h.ctx_id, init, nlen, (const char *)j->req + 32)
                                            : V.ctx_create(h.ctx_id, nlen, (const char *)j->req + 32);
        if (rc && g.st_errs++ < 16) serial_printf("[virgl] ★context %u (init %x) refused (%d)\n", (UINT64)h.ctx_id, (UINT64)init, (INT64)rc);
        code = rc ? RESP_ERR_INVALID_CONTEXT : RESP_OK_NODATA;
        break; }
    case CMD_CTX_DESTROY:                                   /* §v3c — its timeline goes with it */
        V.ctx_destroy(h.ctx_id);
        release_ctx(h.ctx_id);
        code = RESP_OK_NODATA; break;
    case CMD_CTX_ATTACH_RESOURCE:     if (j->reqlen >= 28) { V.ctx_attach((int)h.ctx_id, (int)rd32(j, 24)); code = RESP_OK_NODATA; } break;
    case CMD_CTX_DETACH_RESOURCE:     if (j->reqlen >= 28) { V.ctx_detach((int)h.ctx_id, (int)rd32(j, 24)); code = RESP_OK_NODATA; } break;
    case CMD_RESOURCE_CREATE_2D:      code = cmd_create(j, FALSE); break;
    case CMD_RESOURCE_CREATE_3D:      code = cmd_create(j, TRUE); break;
    case CMD_RESOURCE_UNREF:          code = cmd_unref(j); break;
    case CMD_RESOURCE_ATTACH_BACKING: code = cmd_attach(j); break;
    case CMD_RESOURCE_DETACH_BACKING: if (j->reqlen >= 28) { detach(rd32(j, 24)); code = RESP_OK_NODATA; } break;
    case CMD_SET_SCANOUT:             code = cmd_set_scanout(j); break;
    case CMD_SET_SCANOUT_BLOB:        code = cmd_set_scanout_blob(j); break;
    case CMD_RESOURCE_FLUSH:          code = cmd_flush(j); break;
    case CMD_TRANSFER_TO_HOST_2D:     code = cmd_xfer_2d(j); break;
    case CMD_TRANSFER_TO_HOST_3D:     code = cmd_xfer_3d(j, &h, TRUE); break;
    case CMD_TRANSFER_FROM_HOST_3D:   code = cmd_xfer_3d(j, &h, FALSE); break;
    case CMD_SUBMIT_3D:               code = cmd_submit(j, &h); break;
    case CMD_GET_CAPSET_INFO:         code = cmd_capset_info(j); break;
    case CMD_GET_CAPSET:              code = cmd_capset(j); break;
    case CMD_RESOURCE_CREATE_BLOB:    code = cmd_create_blob(j, &h); break;
    case CMD_RESOURCE_MAP_BLOB:       code = cmd_map_blob(j); break;
    case CMD_RESOURCE_UNMAP_BLOB:     code = cmd_unmap_blob(j); break;
    default:
        serial_printf("[virgl] ★unhandled command %x\n", (UINT64)h.type);
        break;
    }
    gpu_hdr_t rh; memset(&rh, 0, sizeof rh);
    rh.type = code;
    if (h.flags & FLAG_FENCE) {
        rh.flags = FLAG_FENCE; rh.fence_id = h.fence_id; rh.ctx_id = h.ctx_id; rh.ring_idx = h.ring_idx;
        if (code < RESP_ERR_UNSPEC) {                       /* QEMU: only commands that succeeded wait for the fence */
            j->fenced = TRUE; j->fence = h.fence_id;
            if ((h.flags & FLAG_INFO_RING_IDX) && V.ctx_create_fence) {   /* §v3c per-context timeline */
                j->fper_ctx = TRUE; j->fctx = h.ctx_id; j->fring = h.ring_idx;
                rh.flags |= FLAG_INFO_RING_IDX;
            }
        }
    }
    memcpy(j->resp, &rh, 24);
}

/* ------------------------------------------------------------------ */
/* the thread                                                           */
/* ------------------------------------------------------------------ */
/* ★§v3-sync-thread (12-16) — virgl_renderer_reset() ends the library's fence thread and does not start it again (virglrenderer
 *   1.0.0 vrend_renderer_reset: «TODO respawn sync thread»), yet the poll fd stays open: nobody writes it any more.  The
 *   guest driver resets the device as it starts, so every guest ran that way and a fence nothing else woke us for waited
 *   out the loop's 100 ms (Debian · glmark2 off-screen 11 fps; 369 with a 2 ms wait).  So: a renderer no job has touched
 *   has nothing to reset — leave it, the thread lives; after a real reset g_pfd = -1 and the loop polls. */
static int     g_pfd = -1;                              /* virgl thread only, both */
static BOOLEAN g_used;
static void do_reset(void)
{
    pthread_mutex_lock(&g.mx);
    vgl_job_t *held = g.held; g.held = NULL;
    pthread_mutex_unlock(&g.mx);
    while (held) { vgl_job_t *n = held->next; host_virgl_free(held); held = n; }
    for (UINT32 i = 0; i < MAX_RES_IOV; i++) if (g.iovs[i].res) { detach(g.iovs[i].res); }
    for (UINT32 i = 0; i < g.nblobs; i++) blob_unmap(&g.blobs[i]);
    g.nblobs = 0;
    x_off();
    scan_unblob();
    x_forget(0);
    if (g_used) { V.reset(); g_pfd = -1; }
    if (g.scan.res) virtio_gpu_3d_scanout(0, 0, 0);
    g.scan.res = 0;
}

static void *thread_main(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "osa-virgl");
    if (V.set_log) V.set_log(cb_log, NULL, NULL);
    /* §v3c — Venus first (render server · every mappable blob exportable); without it the plain virgl renderer */
#ifdef _WIN32
    /* our WGL contexts (no winsys flag) · no THREAD_SYNC (an eventfd inside the library) — fences by V.poll() every 2 ms
     * while one waits (the loop below, pfd < 0) · no Venus (fork + Unix sockets + fd blobs) */
    const int base = 0;
    BOOLEAN try_venus = FALSE;
    if (!virgl_wgl_up()) {
        pthread_mutex_lock(&g.mx); g.init = -1; pthread_cond_broadcast(&g.cv); pthread_mutex_unlock(&g.mx);
        serial_printf("[virgl] ★no desktop OpenGL context here — virtio-gpu stays 2D\n");
        return NULL;
    }
#else
    const int base = VIRGL_RENDERER_USE_EGL | VIRGL_RENDERER_THREAD_SYNC;
    BOOLEAN try_venus = V.ctx_create_flags && V.ctx_create_fence && V.res_create_blob && V.export_blob && !getenv("VIRGL_NO_VENUS");
#endif
    int rc = -1;
    if (try_venus) {
        rc = V.init(&g, base | VIRGL_RENDERER_VENUS | VIRGL_RENDERER_RENDER_SERVER | VIRGL_RENDERER_USE_EXTERNAL_BLOB, &k_cbs);
        if (rc) serial_printf("[virgl] Venus init failed (%d) — virgl only\n", (INT64)rc);
    }
    if (rc) { try_venus = FALSE; rc = V.init(&g, base, &k_cbs); }
    UINT32 nc = 0;
    if (!rc) {
        UINT32 v = 0, s = 0;
        g.capset_id[nc++] = VIRGL_CAPSET_VIRGL;
        V.get_cap_set(VIRGL_CAPSET_VIRGL2, &v, &s);
        if (s) g.capset_id[nc++] = VIRGL_CAPSET_VIRGL2;     /* QEMU: virgl · virgl2 when the host has it */
        v = s = 0;
        if (try_venus) V.get_cap_set(VIRGL_CAPSET_VENUS, &v, &s);
        if (s) {
            void *hm = mmap(NULL, HOSTMEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (hm != MAP_FAILED) { g.hm = hm; g.venus = TRUE; g.capset_id[nc++] = VIRGL_CAPSET_VENUS; }
            else serial_printf("[virgl] ★cannot reserve the host-visible range — no Venus\n");
        } else if (try_venus) serial_printf("[virgl] Venus capset empty (no render server or host Vulkan) — virgl only\n");
    }
    pthread_mutex_lock(&g.mx);
    g.ncapsets = nc; g.init = rc ? -1 : 1;
    pthread_cond_broadcast(&g.cv);
    pthread_mutex_unlock(&g.mx);
    if (rc) { serial_printf("[virgl] ★virgl_renderer_init failed (%d) — virtio-gpu stays 2D\n", (INT64)rc); return NULL; }
    g_pfd = V.get_poll_fd();
    for (;;) {
        pthread_mutex_lock(&g.mx);
        if (g.reset_req) {
            pthread_mutex_unlock(&g.mx);
            do_reset();
            pthread_mutex_lock(&g.mx);
            g.reset_req = FALSE;
            pthread_cond_broadcast(&g.cv);
        }
        vgl_job_t *batch = g.in; g.in = g.in_tail = NULL;
        BOOLEAN fences = g.held != NULL;
        pthread_mutex_unlock(&g.mx);
        BOOLEAN any_done = FALSE;
        while (batch) {
            vgl_job_t *j = batch; batch = j->next; j->next = NULL;
            g_used = TRUE;                                  /* §v3-sync-thread */
            run(j);
            if (j->fenced) {
                if (j->fper_ctx) V.ctx_create_fence(j->fctx, VIRGL_RENDERER_FENCE_FLAG_MERGEABLE, j->fring, j->fence);
                else             V.create_fence((int)j->fence, 0);
            }
            pthread_mutex_lock(&g.mx);
            if (j->fenced) { j->next = g.held; g.held = j; }
            else { put_done_locked(j); any_done = TRUE; }
            pthread_mutex_unlock(&g.mx);
            fences |= j->fenced;
        }
        if (any_done && g.wake) g.wake();
        (V.poll)();                                         /* signalled fences → cb_write_fence (and wake) · (…): not
                                                             * Windows fdemu.h's poll() macro */
        if (g.scan.ext && g.scan.flushed) X.flush();       /* §v3d — the frame's GL work to the GPU before the presenter samples */
        g.scan.flushed = FALSE;
        UINT32 hold_ms = 0;
        if (g.scan.res && (g.scan.dirty || g.scan.stale)) { /* the picture, after the answers */
            UINT64 now = tsc_rdtsc(), since = tsc_to_us(now - g.scan.rb_tsc);
            if (g.scan.ext && ext_scanout_shown() && !ext_scanout_cpu_full() && since < 100000u)
                hold_ms = (UINT32)((100000u - since) / 1000u) + 1;   /* §v3d — the presenter shows the dma-buf: read later */
            else {
                gpu_rect_t r = { g.scan.dx0, g.scan.dy0, g.scan.dx1 - g.scan.dx0, g.scan.dy1 - g.scan.dy0 };
                if (g.scan.blob) blob_readback(); else readback(g.scan.dirty ? &r : NULL);
                g.scan.dirty = FALSE;
                g.scan.rb_tsc = now;
            }
        }
        pthread_mutex_lock(&g.mx);
        BOOLEAN more = g.in != NULL || g.reset_req;
        fences = g.held != NULL;
        pthread_mutex_unlock(&g.mx);
        if (more) continue;
        struct pollfd p[2] = { { g.efd, POLLIN, 0 }, { g_pfd, POLLIN, 0 } };
        /* Venus contexts retire their fences only in V.poll() (no poll fd) — 1 ms while any context fence waits */
        BOOLEAN ctx_fences = FALSE;
        if (fences && g.venus) {
            pthread_mutex_lock(&g.mx);
            for (vgl_job_t *h = g.held; h && !ctx_fences; h = h->next) ctx_fences = h->fper_ctx;
            pthread_mutex_unlock(&g.mx);
        }
        int tmo = ctx_fences ? 1 : fences ? (g_pfd >= 0 ? 100 : 2) : -1;
        if (hold_ms && (tmo < 0 || (int)hold_ms < tmo)) tmo = (int)hold_ms;   /* §v3d — the held read-back */
        poll(p, g_pfd >= 0 ? 2 : 1, tmo);
        if (p[0].revents & POLLIN) { UINT64 v; if (read(g.efd, &v, 8) < 0) { /* nothing */ } }
    }
    return NULL;
}

static void kick(void) { UINT64 one = 1; if (write(g.efd, &one, 8) < 0) { /* the thread polls anyway */ } }

BOOLEAN host_virgl_start(void (*wake)(void))
{
    if (g.init == 1) return TRUE;
    if (!load_lib()) return FALSE;
    g.wake = wake;
    g.efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (g.efd < 0 || pthread_create(&g.thr, NULL, thread_main, NULL)) {
        serial_printf("[virgl] ★cannot start the thread\n");
        return FALSE;
    }
    pthread_mutex_lock(&g.mx);
    while (!g.init) pthread_cond_wait(&g.cv, &g.mx);
    pthread_mutex_unlock(&g.mx);
#ifdef _WIN32
    if (g.init == 1) serial_printf("[virgl] virglrenderer up (WGL contexts · fences polled) — capsets %u%a\n", (UINT64)g.ncapsets,
#else
    if (g.init == 1) serial_printf("[virgl] virglrenderer up (EGL · render node) — capsets %u%a\n", (UINT64)g.ncapsets,
#endif
                                   g.venus ? " (virgl · Venus — host-visible 256 MB)" : "");
    return g.init == 1;
}

UINT32 host_virgl_num_capsets(void) { return g.init == 1 ? g.ncapsets : 0; }
BOOLEAN host_virgl_venus(void) { return g.init == 1 && g.venus; }
void *host_virgl_hostmem(UINT64 *size) { *size = g.venus ? HOSTMEM_SIZE : 0; return g.venus ? g.hm : NULL; }

void host_virgl_submit(vgl_job_t *j)
{
    pthread_mutex_lock(&g.mx);
    j->gen = g.gen; j->next = NULL;
    if (g.in_tail) g.in_tail->next = j; else g.in = j;
    g.in_tail = j;
    pthread_mutex_unlock(&g.mx);
    kick();
}

vgl_job_t *host_virgl_take(void)
{
    for (;;) {
        pthread_mutex_lock(&g.mx);
        vgl_job_t *j = g.done;
        if (j) { g.done = j->next; if (!g.done) g.done_tail = NULL; j->next = NULL; }
        UINT32 gen = g.gen;
        pthread_mutex_unlock(&g.mx);
        if (!j || j->gen == gen) return j;
        host_virgl_free(j);                                 /* answered after a reset — its ring is gone */
    }
}

void host_virgl_reset(void)
{
    if (g.init != 1) return;
    pthread_mutex_lock(&g.mx);
    g.gen++;
    vgl_job_t *in = g.in, *done = g.done;
    g.in = g.in_tail = NULL; g.done = g.done_tail = NULL;
    g.reset_req = TRUE;
    pthread_mutex_unlock(&g.mx);
    while (in)   { vgl_job_t *n = in->next; host_virgl_free(in); in = n; }
    while (done) { vgl_job_t *n = done->next; host_virgl_free(done); done = n; }
    kick();
    pthread_mutex_lock(&g.mx);
    while (g.reset_req) pthread_cond_wait(&g.cv, &g.mx);
    pthread_mutex_unlock(&g.mx);
}

void host_virgl_stats(UINT64 *jobs, UINT64 *submits, UINT64 *frames)
{
    *jobs = g.st_jobs; *submits = g.st_submits; *frames = g.st_frames;
}
