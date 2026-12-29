/*
 * virtio_gpu.c — virtio-gpu, 2D (VIRTIO 1.x §5.7) — the GPU half of virtio-vga (§v2 · DESIGN-PARAVIRT-DEVICES V2b).
 *
 * The VGA card owns the PCI function (vga_device.c, video = virtio_vga) and attaches this with virtio_pci_attach:
 * modern-only 1AF4:1050, class 0300h, the card's VGA MMIO (EDID · VGA ports · DISPI · QEXT) in the first 4 KB of BAR2,
 * the virtio regions after it, MSI-X on BAR4 — QEMU hw/display/virtio-vga.c's shape, which is what the drivers
 * (Linux virtio_gpu · virtio-win viogpudo) are written against.
 *
 * Two queues: controlq (every command answers with a header, fenced or not) and cursorq (no answer but the ring).
 * Resources are host copies (width × height × 4 bytes in the guest's format); the guest's backing pages are only
 * read on TRANSFER_TO_HOST_2D, as on QEMU.  Scanout 0 is what the screen shows while it holds a resource; with none
 * the VGA (DISPI / text) shows through — QEMU's rule, and the reason the firmware and the boot loader still draw.
 */
#include "guest/virtio/virtio.h"
#include "guest/virtio/virtio_gpu.h"
#include "guest/virtio/virtio_gpu_proto.h"
#include "host/virgl.h"             /* §v3 — the 3D mode */
#include "render/ext_scanout.h"     /* §v3d — the scanout as a dma-buf (host/virgl.c exports it) */
#include "vm.h"                     /* §v3c VM_REGION_VGPU_HOSTMEM */
#include "tools/timer.h"
#include "guest/command.h"          /* guest_pages · gpa_in_ram */
#include "guest/vga/ddc.h"          /* the EDID of the one virtual monitor */
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "fs/meta.h"                /* meta_write / meta_read — the streamed snapshot */
#include <stdlib.h>
#include <string.h>

#define GPU_QMAX          256
#define GPU_MAX_RES       512        /* live resources (Linux: one per framebuffer / cursor / dumb buffer) */
#define GPU_MAX_BACKING   65536      /* entries per resource (one per page of a 256 MB buffer) */
#define GPU_MAX_DIM       8192

typedef gpu_hdr_t  hdr_t;
typedef gpu_rect_t grect_t;
typedef struct { UINT64 addr; UINT32 len; } backing_t;

typedef struct {
    UINT32     id;                 /* 0 = free slot */
    UINT32     fmt, w, h;
    UINT8     *img;                /* w × h × 4, the guest's byte order */
    backing_t *bk;
    UINT32     nbk;
} res_t;

static virtio_dev_t *g_gpu;
static res_t   g_res[GPU_MAX_RES];
static UINT32  g_events;           /* config events_read (bit 0 = DISPLAY) */
static struct { UINT32 res; grect_t r; } g_scan;            /* scanout 0 */
static struct {
    BOOLEAN on; INT32 x, y; UINT32 hx, hy;
    UINT32  img[GPU_CURSOR * GPU_CURSOR];                   /* 0xAARRGGBB */
} g_cur;
static volatile int g_lock;        /* the resource table — vCPU (commands) vs render worker */
static UINT64 g_st_cmds, g_st_xfer_bytes;
/* §v3 — 3D mode (VIRTIO_GPU_F_VIRGL): every command but the monitor's runs on host/virgl.c's thread; what lives here
 * is the scanout picture it reads back (g_f3) and the delivery of its answers (a BSP timer it wakes). */
static BOOLEAN g_3d;
static struct { UINT32 res, w, h, fmt; UINT8 *img; size_t cap; } g_f3;
static int g_3d_tick = -1;
static volatile int g_3d_urgent, g_3d_edge;

/* A scanout going on / off changes whether the VGA blanking rules apply (vga_display_blanked) — an edge (§blank-line). */
extern void vga_raster_note_blank(void);
static void lock(void)   { while (__sync_lock_test_and_set(&g_lock, 1)) __builtin_ia32_pause(); }
static void unlock(void) { __sync_lock_release(&g_lock); }

/* The display we offer: the virtual monitor's preferred mode (EDID detailed timing 1), else 1024 × 768. */
static void preferred_mode(UINT32 *w, UINT32 *h)
{
    *w = 1024; *h = 768;
    if (ddc_edid_byte(0) == 0x00 && ddc_edid_byte(1) == 0xFF) {
        UINT32 pw = ddc_edid_byte(54 + 2) | ((ddc_edid_byte(54 + 4) & 0xF0u) << 4);
        UINT32 ph = ddc_edid_byte(54 + 5) | ((ddc_edid_byte(54 + 7) & 0xF0u) << 4);
        if (pw >= 320 && ph >= 200) { *w = pw; *h = ph; }
    }
}

/* Guest RAM → host, page by page (the backing of a framebuffer is megabytes; mem_read8 per byte is not). */
static BOOLEAN gread(UINT64 gpa, UINT8 *dst, UINT32 n)
{
    while (n) {
        if (gpa >= 0x100000000ull || !gpa_in_ram((UINT32)gpa, 1)) return FALSE;
        UINT32 in = 0x1000u - (UINT32)(gpa & 0xFFF), k = n < in ? n : in;
        memcpy(dst, guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFF), k);
        gpa += k; dst += k; n -= k;
    }
    return TRUE;
}

static res_t *res_find(UINT32 id)
{
    if (!id) return NULL;
    for (UINT32 i = 0; i < GPU_MAX_RES; i++) if (g_res[i].id == id) return &g_res[i];
    return NULL;
}
static void res_free(res_t *r)
{
    free(r->img); free(r->bk);
    memset(r, 0, sizeof *r);
}

/* The backing scatter list, from byte `off`, into dst (iov_to_buf). */
static void backing_copy(const res_t *r, UINT64 off, UINT8 *dst, UINT32 n)
{
    for (UINT32 i = 0; i < r->nbk && n; i++) {
        if (off >= r->bk[i].len) { off -= r->bk[i].len; continue; }
        UINT32 k = r->bk[i].len - (UINT32)off;
        if (k > n) k = n;
        if (!gread(r->bk[i].addr + off, dst, k)) return;
        dst += k; n -= k; off = 0;
    }
}

static BOOLEAN fmt_ok(UINT32 f)
{
    switch (f) { case 1: case 2: case 3: case 4: case 67: case 68: case 121: case 134: return TRUE; default: return FALSE; }
}
/* One guest pixel (as a little-endian dword) → 0x00RRGGBB. */
static inline UINT32 to_rgb(UINT32 fmt, UINT32 v)
{
    switch (fmt) {
    case 1: case 2:  return v & 0xFFFFFFu;                                   /* B8G8R8A8 / X8 — bytes B G R x */
    case 3: case 4:  return __builtin_bswap32(v) & 0xFFFFFFu;               /* A8R8G8B8 / X8 — bytes x R G B */
    case 67: case 134: return ((v & 0xFF) << 16) | (v & 0xFF00) | ((v >> 16) & 0xFF);   /* R8G8B8A8 / X8 — R G B x */
    default: { UINT32 b = __builtin_bswap32(v);                             /* X8B8G8R8 / A8 — x B G R */
               return ((b & 0xFF) << 16) | (b & 0xFF00) | ((b >> 16) & 0xFF); }
    }
}
/* ------------------------------------------------------------------ */
/* commands                                                             */
/* ------------------------------------------------------------------ */
static UINT32 cmd_create(const UINT8 *q, UINT32 n)
{
    if (n < 24 + 16) return RESP_ERR_UNSPEC;
    UINT32 id, fmt, w, h;
    memcpy(&id, q + 24, 4); memcpy(&fmt, q + 28, 4); memcpy(&w, q + 32, 4); memcpy(&h, q + 36, 4);
    if (!id || res_find(id)) return RESP_ERR_INVALID_RESOURCE;
    if (!fmt_ok(fmt) || !w || !h || w > GPU_MAX_DIM || h > GPU_MAX_DIM) return RESP_ERR_INVALID_PARAM;
    res_t *r = NULL;
    for (UINT32 i = 0; i < GPU_MAX_RES; i++) if (!g_res[i].id) { r = &g_res[i]; break; }
    if (!r) return RESP_ERR_OUT_OF_MEMORY;
    UINT8 *img = calloc((size_t)w * h, 4);
    if (!img) return RESP_ERR_OUT_OF_MEMORY;
    lock();
    r->id = id; r->fmt = fmt; r->w = w; r->h = h; r->img = img; r->bk = NULL; r->nbk = 0;
    unlock();
    return RESP_OK_NODATA;
}

static UINT32 cmd_unref(const UINT8 *q, UINT32 n)
{
    if (n < 24 + 4) return RESP_ERR_UNSPEC;
    UINT32 id; memcpy(&id, q + 24, 4);
    res_t *r = res_find(id);
    if (!r) return RESP_ERR_INVALID_RESOURCE;
    lock();
    if (g_scan.res == id) g_scan.res = 0;
    res_free(r);
    unlock();
    return RESP_OK_NODATA;
}

static UINT32 cmd_set_scanout(const UINT8 *q, UINT32 n)
{
    if (n < 24 + 24) return RESP_ERR_UNSPEC;
    grect_t rc; UINT32 sid, id;
    memcpy(&rc, q + 24, 16); memcpy(&sid, q + 40, 4); memcpy(&id, q + 44, 4);
    if (sid != 0) return RESP_ERR_INVALID_SCANOUT;
    if (!id) { lock(); g_scan.res = 0; unlock(); vga_raster_note_blank(); return RESP_OK_NODATA; }   /* scanout off — the VGA shows again */
    res_t *r = res_find(id);
    if (!r) return RESP_ERR_INVALID_RESOURCE;
    if (!rc.w || !rc.h || rc.x + rc.w > r->w || rc.y + rc.h > r->h || rc.x + rc.w < rc.x || rc.y + rc.h < rc.y)
        return RESP_ERR_INVALID_PARAM;
    lock();
    if (g_scan.res != id || g_scan.r.w != rc.w || g_scan.r.h != rc.h)
        serial_printf("[virtio-gpu] scanout 0 = resource %u (%ux%u fmt %u) %ux%u+%u+%u\n", (UINT64)id, (UINT64)r->w,
                      (UINT64)r->h, (UINT64)r->fmt, (UINT64)rc.w, (UINT64)rc.h, (UINT64)rc.x, (UINT64)rc.y);
    g_scan.res = id; g_scan.r = rc;
    unlock();
    vga_raster_note_blank();
    return RESP_OK_NODATA;
}

static UINT32 cmd_transfer(const UINT8 *q, UINT32 n)
{
    if (n < 24 + 32) return RESP_ERR_UNSPEC;
    grect_t rc; UINT64 off; UINT32 id;
    memcpy(&rc, q + 24, 16); memcpy(&off, q + 40, 8); memcpy(&id, q + 48, 4);
    res_t *r = res_find(id);
    if (!r) return RESP_ERR_INVALID_RESOURCE;
    if (!r->nbk) return RESP_ERR_UNSPEC;
    if (rc.x + rc.w > r->w || rc.y + rc.h > r->h || rc.x + rc.w < rc.x || rc.y + rc.h < rc.y) return RESP_ERR_INVALID_PARAM;
    UINT32 stride = r->w * 4u;
    lock();
    if (!off && !rc.x && !rc.y && rc.w == r->w) {
        backing_copy(r, 0, r->img, stride * rc.h);
    } else {
        for (UINT32 y = 0; y < rc.h; y++)                           /* QEMU: src = offset + stride·row */
            backing_copy(r, off + (UINT64)stride * y, r->img + (size_t)(rc.y + y) * stride + rc.x * 4u, rc.w * 4u);
    }
    unlock();
    g_st_xfer_bytes += (UINT64)rc.w * rc.h * 4u;
    return RESP_OK_NODATA;
}

static UINT32 cmd_attach(const UINT8 *q, UINT32 n)
{
    if (n < 24 + 8) return RESP_ERR_UNSPEC;
    UINT32 id, ne;
    memcpy(&id, q + 24, 4); memcpy(&ne, q + 28, 4);
    res_t *r = res_find(id);
    if (!r) return RESP_ERR_INVALID_RESOURCE;
    if (!ne || ne > GPU_MAX_BACKING || n < 32 + ne * 16u) return RESP_ERR_INVALID_PARAM;
    backing_t *bk = malloc((size_t)ne * sizeof *bk);
    if (!bk) return RESP_ERR_OUT_OF_MEMORY;
    for (UINT32 i = 0; i < ne; i++) { memcpy(&bk[i].addr, q + 32 + 16 * i, 8); memcpy(&bk[i].len, q + 40 + 16 * i, 4); }
    lock();
    free(r->bk); r->bk = bk; r->nbk = ne;
    unlock();
    return RESP_OK_NODATA;
}

static UINT32 cmd_detach(const UINT8 *q, UINT32 n)
{
    if (n < 24 + 4) return RESP_ERR_UNSPEC;
    UINT32 id; memcpy(&id, q + 24, 4);
    res_t *r = res_find(id);
    if (!r) return RESP_ERR_INVALID_RESOURCE;
    lock();
    free(r->bk); r->bk = NULL; r->nbk = 0;
    unlock();
    return RESP_OK_NODATA;
}

/* Cursor (cursorq): UPDATE copies the image now (QEMU does), MOVE only moves.  The bytes are ARGB32 whatever
 * format the resource was created with — Linux's legacy cursor ioctl hands a dumb buffer, and dumb buffers are
 * B8G8R8X8; honouring the X there made the cursor a 64×64 opaque square.  QEMU memcpy()s the raw data too. */
static void cmd_cursor(const UINT8 *q, UINT32 n)
{
    if (n < 24 + 32) return;
    UINT32 type, sid, id, hx, hy; INT32 x, y;
    memcpy(&type, q, 4); memcpy(&sid, q + 24, 4); memcpy(&x, q + 28, 4); memcpy(&y, q + 32, 4);
    memcpy(&id, q + 40, 4); memcpy(&hx, q + 44, 4); memcpy(&hy, q + 48, 4);
    if (sid != 0) return;
    lock();
    g_cur.x = x; g_cur.y = y;
    if (type == CMD_UPDATE_CURSOR) {
        res_t *r = res_find(id);
        g_cur.on = r != NULL;
        g_cur.hx = hx; g_cur.hy = hy;
        if (r) {
            for (UINT32 cy = 0; cy < GPU_CURSOR; cy++)
                for (UINT32 cx = 0; cx < GPU_CURSOR; cx++) {
                    UINT32 v = 0;
                    if (cx < r->w && cy < r->h) memcpy(&v, r->img + ((size_t)cy * r->w + cx) * 4u, 4);
                    g_cur.img[cy * GPU_CURSOR + cx] = v;   /* raw ARGB32 whatever the resource format (QEMU) */
                }
        }
    }
    unlock();
}

/* Gather a chain's device-readable bytes (the request) — header + payload, any number of descriptors. */
static UINT8 *gather(const virtq_chain_t *c, UINT32 *len)
{
    UINT32 n = 0;
    for (UINT16 i = 0; i < c->n; i++) if (!c->b[i].write) n += c->b[i].len;
    if (n > 32 + GPU_MAX_BACKING * 16u) n = 32 + GPU_MAX_BACKING * 16u;
    UINT8 *buf = malloc(n ? n : 1);
    if (!buf) { *len = 0; return NULL; }
    UINT32 at = 0;
    for (UINT16 i = 0; i < c->n && at < n; i++) {
        if (c->b[i].write) continue;
        UINT32 k = c->b[i].len < n - at ? c->b[i].len : n - at;
        if (!gread(c->b[i].addr, buf + at, k)) break;
        at += k;
    }
    *len = at;
    return buf;
}
/* Scatter the response over the device-writable descriptors. */
static UINT32 respond(const virtq_chain_t *c, const UINT8 *r, UINT32 n)
{
    UINT32 at = 0;
    for (UINT16 i = 0; i < c->n && at < n; i++) {
        if (!c->b[i].write) continue;
        UINT32 k = c->b[i].len < n - at ? c->b[i].len : n - at;
        if (!virtio_write_guest(c->b[i].addr, r + at, k)) break;
        at += k;
    }
    return at;
}

static void ctrl_one(virtio_dev_t *d, const virtq_chain_t *c)
{
    UINT32 n;
    UINT8 *q = gather(c, &n);
    static UINT8 resp[24 + 1024 + 8];
    UINT32 rlen = 24;
    memset(resp, 0, sizeof resp);
    hdr_t h; memset(&h, 0, sizeof h);
    if (q && n >= 24) memcpy(&h, q, 24);
    UINT32 code = RESP_ERR_UNSPEC;
    g_st_cmds++;
    if (q && n >= 24) switch (h.type) {
    case CMD_GET_DISPLAY_INFO: {
        UINT32 w, ht; preferred_mode(&w, &ht);
        UINT32 pm[6] = { 0, 0, w, ht, 1, 0 };                   /* rect · enabled · flags — scanout 0 only */
        memcpy(resp + 24, pm, sizeof pm);
        rlen = 24 + 16 * 24;
        code = RESP_OK_DISPLAY_INFO;
        break; }
    case CMD_GET_EDID: {
        UINT32 sid = 0; if (n >= 28) memcpy(&sid, q + 24, 4);
        if (sid != 0) { code = RESP_ERR_INVALID_SCANOUT; break; }
        UINT32 sz = 128u * (1u + ddc_edid_byte(126));           /* base block + extensions */
        if (sz > 256) sz = 256;
        memcpy(resp + 24, &sz, 4);
        for (UINT32 i = 0; i < sz; i++) resp[32 + i] = ddc_edid_byte(i);
        rlen = 24 + 8 + 1024;
        code = RESP_OK_EDID;
        break; }
    case CMD_RESOURCE_CREATE_2D:      code = cmd_create(q, n); break;
    case CMD_RESOURCE_UNREF:          code = cmd_unref(q, n); break;
    case CMD_SET_SCANOUT:             code = cmd_set_scanout(q, n); break;
    case CMD_RESOURCE_FLUSH:          code = res_find(n >= 44 ? *(UINT32 *)(q + 40) : 0) ? RESP_OK_NODATA : RESP_ERR_INVALID_RESOURCE; break;
    case CMD_TRANSFER_TO_HOST_2D:     code = cmd_transfer(q, n); break;
    case CMD_RESOURCE_ATTACH_BACKING: code = cmd_attach(q, n); break;
    case CMD_RESOURCE_DETACH_BACKING: code = cmd_detach(q, n); break;
    case CMD_GET_CAPSET_INFO: case CMD_GET_CAPSET: code = RESP_ERR_INVALID_PARAM; break;   /* num_capsets = 0 */
    default:
        serial_printf("[virtio-gpu] ★unhandled command %x\n", (UINT64)h.type);
        break;
    }
    free(q);
    hdr_t rh; memset(&rh, 0, sizeof rh);
    rh.type = code;
    if (h.flags & FLAG_FENCE) {                                 /* fences complete at once — every command is synchronous */
        rh.flags = FLAG_FENCE; rh.fence_id = h.fence_id; rh.ctx_id = h.ctx_id; rh.ring_idx = h.ring_idx;
    }
    memcpy(resp, &rh, 24);
    virtq_push(d, 0, c->head, respond(c, resp, rlen));
}

/* §v3 — answers the virgl thread finished: write them into the guest's buffers (vCPU: mem_write hooks), push, interrupt. */
static void deliver_3d(void)
{
    if (__atomic_exchange_n(&g_3d_edge, 0, __ATOMIC_SEQ_CST)) vga_raster_note_blank();
    BOOLEAN qn[2] = { FALSE, FALSE };
    vgl_job_t *j;
    while ((j = host_virgl_take())) {
        UINT32 at = 0;
        for (UINT32 i = 0; i < j->nw && j->resp && at < j->resplen; i++) {
            UINT32 k = j->w[i].len < j->resplen - at ? j->w[i].len : j->resplen - at;
            if (!virtio_write_guest(j->w[i].addr, j->resp + at, k)) break;
            at += k;
        }
        virtq_push(g_gpu, j->q, j->head, at);
        qn[j->q & 1] = TRUE;
        host_virgl_free(j);
    }
    if (qn[0]) virtq_notify_guest(g_gpu, 0);
    if (qn[1]) virtq_notify_guest(g_gpu, 1);
}
static void wake_3d(void)                                   /* virgl thread */
{
    if (g_3d_tick >= 0 && !__atomic_exchange_n(&g_3d_urgent, 1, __ATOMIC_SEQ_CST)) timer_fire_now(g_3d_tick);   /* §fire-now — not the next 1 ms tick */
}
static void tick_3d(void *arg, UINT64 sched)                /* BSP */
{
    (void)arg; (void)sched;
    timer_set_lazy(g_3d_tick, TRUE);                        /* a wake after the store below re-arms it */
    __atomic_store_n(&g_3d_urgent, 0, __ATOMIC_SEQ_CST);
    if (!g_gpu) return;
    virtio_lock(g_gpu);                                     /* §virtio-lock — the queues (the notify path has it already) */
    deliver_3d();
    virtio_unlock(g_gpu);
}
/* The driver kicked a queue: hand each chain to the virgl thread (the monitor's two queries answer here). */
static void notify_3d(virtio_dev_t *d, UINT16 qi)
{
    virtq_chain_t *c = malloc(sizeof *c);
    if (!c) return;
    BOOLEAN sync = FALSE;
    while (virtq_pop(d, qi, c)) {
        UINT32 n; UINT8 *q = gather(c, &n);
        UINT32 type = 0;
        if (q && n >= 4) memcpy(&type, q, 4);
        if (qi == 0 && (type == CMD_GET_DISPLAY_INFO || type == CMD_GET_EDID)) { free(q); ctrl_one(d, c); sync = TRUE; continue; }
        UINT32 nw = 0;
        for (UINT16 i = 0; i < c->n; i++) if (c->b[i].write) nw++;
        vgl_job_t *j = calloc(1, sizeof *j + nw * sizeof(vgl_wbuf_t));
        if (!j || !q) { free(q); free(j); virtq_push(d, qi, c->head, 0); sync = TRUE; continue; }
        j->q = qi; j->head = c->head; j->req = q; j->reqlen = n;
        for (UINT16 i = 0; i < c->n; i++)
            if (c->b[i].write) { j->w[j->nw].addr = c->b[i].addr; j->w[j->nw].len = c->b[i].len; j->nw++; }
        g_st_cmds++;
        host_virgl_submit(j);
    }
    free(c);
    if (sync) virtq_notify_guest(d, qi);
    deliver_3d();
}

static void gpu_notify(virtio_dev_t *d, UINT16 qi)
{
    if (g_3d) { notify_3d(d, qi); return; }
    virtq_chain_t *c = malloc(sizeof *c);
    if (!c) return;
    BOOLEAN any = FALSE;
    while (virtq_pop(d, qi, c)) {
        if (qi == 0) ctrl_one(d, c);
        else {
            UINT32 n; UINT8 *q = gather(c, &n);
            if (q) cmd_cursor(q, n);
            free(q);
            virtq_push(d, qi, c->head, 0);
        }
        any = TRUE;
    }
    free(c);
    if (any) virtq_notify_guest(d, qi);
}

static void gpu_reset(virtio_dev_t *d)
{
    (void)d;
    if (g_3d) host_virgl_reset();                           /* drops what is in flight · virgl's contexts and resources */
    lock();
    for (UINT32 i = 0; i < GPU_MAX_RES; i++) if (g_res[i].id) res_free(&g_res[i]);
    g_scan.res = 0; g_cur.on = FALSE; g_events = 0; g_f3.res = 0;
    unlock();
}

/* Device config (§5.7.4): events_read · events_clear · num_scanouts · num_capsets */
static UINT8 gpu_cfg_read(virtio_dev_t *d, UINT32 off)
{
    (void)d;
    UINT32 v = off < 4 ? g_events : off < 8 ? 0 : off < 12 ? 1 : (g_3d ? host_virgl_num_capsets() : 0);
    return (UINT8)(v >> (8 * (off & 3)));
}
static void gpu_cfg_write(virtio_dev_t *d, UINT32 off, UINT8 val)
{
    (void)d;
    if (off >= 4 && off < 8) g_events &= ~((UINT32)val << (8 * (off - 4)));
}

static virtio_dev_ops_t k_gpu = {
    .name = "gpu", .device_id = VIRTIO_ID_GPU, .pci_class = 0x0300,
    .features = 1ull << F_EDID, .nq = 2, .qmax = GPU_QMAX, .cfg_size = 16,
    .cfg_read = gpu_cfg_read, .cfg_write = gpu_cfg_write,
    .notify = gpu_notify, .reset = gpu_reset,
};

/* ------------------------------------------------------------------ */
/* display                                                              */
/* ------------------------------------------------------------------ */
BOOLEAN virtio_gpu_scanout_on(void) { return g_gpu && (g_3d ? g_f3.res : g_scan.res) != 0; }

/* §v3 — from the virgl thread (host/virgl.h) */
void virtio_gpu_3d_scanout(UINT32 res, UINT32 w, UINT32 h)
{
    lock();
    size_t need = (size_t)w * h * 4u;
    if (res && need > g_f3.cap) {
        UINT8 *p = realloc(g_f3.img, need);
        if (!p) res = 0; else { g_f3.img = p; g_f3.cap = need; memset(p, 0, need); }
    }
    BOOLEAN edge = (g_f3.res != 0) != (res != 0);
    g_f3.res = res; g_f3.w = w; g_f3.h = h;
    unlock();
    if (edge) { __atomic_store_n(&g_3d_edge, 1, __ATOMIC_SEQ_CST); wake_3d(); }   /* vga_raster_note_blank — on the vCPU */
}
void virtio_gpu_3d_frame(const UINT8 *px, UINT32 w, UINT32 h, UINT32 fmt)
{
    lock();
    if (g_f3.res && w == g_f3.w && h == g_f3.h && (size_t)w * h * 4u <= g_f3.cap) {
        memcpy(g_f3.img, px, (size_t)w * h * 4u);
        g_f3.fmt = fmt;
    }
    unlock();
}
void virtio_gpu_3d_cursor(const UINT32 *argb64, UINT32 hx, UINT32 hy, INT32 x, INT32 y, BOOLEAN update)
{
    lock();
    g_cur.x = x; g_cur.y = y;
    if (update) {
        g_cur.on = argb64 != NULL; g_cur.hx = hx; g_cur.hy = hy;
        if (argb64) memcpy(g_cur.img, argb64, sizeof g_cur.img);
    }
    unlock();
    ext_scanout_cursor(argb64, hx, hy, x, y, update, argb64 != NULL);   /* §v3d — the dma-buf path's cursor plane */
}

BOOLEAN virtio_gpu_pointer(INT32 *x, INT32 *y)      /* the pointer itself, not the image's corner */
{
    lock();
    const BOOLEAN on = g_cur.on != 0;
    *x = g_cur.x; *y = g_cur.y;
    unlock();
    return on;
}

void virtio_gpu_render(surface_t *dst)
{
    if (!dst || !dst->pixels) return;
    lock();
    const UINT8 *img; UINT32 w, h, fmt, pitch, sx, sy;
    if (g_3d) {                                                 /* §v3 — the read-back scanout rect */
        if (!g_f3.res || !g_f3.img) { unlock(); return; }
        ext_scanout_note_rendered();                            /* §v3d — the presenter may draw the dma-buf instead */
        img = g_f3.img; w = g_f3.w; h = g_f3.h; fmt = g_f3.fmt; pitch = g_f3.w; sx = sy = 0;
    } else {
        res_t *r = res_find(g_scan.res);
        if (!r) { unlock(); return; }
        img = r->img; w = g_scan.r.w; h = g_scan.r.h; fmt = r->fmt; pitch = r->w; sx = g_scan.r.x; sy = g_scan.r.y;
    }
    if (w > dst->w || h > dst->h) { unlock(); return; }
    surface_set_used(dst, w, h);
    for (UINT32 y = 0; y < h; y++) {
        const UINT32 *s = (const UINT32 *)(img + ((size_t)(sy + y) * pitch + sx) * 4u);
        UINT32 *o = dst->pixels + (size_t)y * dst->stride;
        if (fmt == 1 || fmt == 2) for (UINT32 x = 0; x < w; x++) o[x] = s[x] & 0xFFFFFFu;
        else                      for (UINT32 x = 0; x < w; x++) o[x] = to_rgb(fmt, s[x]);
    }
    if (g_cur.on) {                                             /* the cursor plane, alpha-blended */
        INT32 ox = g_cur.x - (INT32)g_cur.hx, oy = g_cur.y - (INT32)g_cur.hy;
        for (INT32 cy = 0; cy < GPU_CURSOR; cy++) {
            INT32 y = oy + cy; if (y < 0 || y >= (INT32)h) continue;
            UINT32 *o = dst->pixels + (size_t)y * dst->stride;
            for (INT32 cx = 0; cx < GPU_CURSOR; cx++) {
                INT32 x = ox + cx; if (x < 0 || x >= (INT32)w) continue;
                UINT32 p = g_cur.img[cy * GPU_CURSOR + cx], a = p >> 24;
                if (!a) continue;
                if (a == 0xFF) { o[x] = p & 0xFFFFFFu; continue; }
                UINT32 b = o[x], rr = (((p >> 16) & 0xFF) * a + ((b >> 16) & 0xFF) * (255 - a)) / 255,
                       gg = (((p >> 8) & 0xFF) * a + ((b >> 8) & 0xFF) * (255 - a)) / 255,
                       bb = ((p & 0xFF) * a + (b & 0xFF) * (255 - a)) / 255;
                o[x] = (rr << 16) | (gg << 8) | bb;
            }
        }
    }
    unlock();
    surface_dirty_mark(dst, 0, h);
}

/* ------------------------------------------------------------------ */
/* snapshot — resources (images + backing lists) · scanout · cursor      */
/* ------------------------------------------------------------------ */
typedef struct { UINT32 id, fmt, w, h, nbk; } rsnap_t;
static UINT32 snap_size(void)
{
    UINT64 n = 4 + 4 + sizeof g_scan + sizeof g_cur;
    for (UINT32 i = 0; i < GPU_MAX_RES; i++)
        if (g_res[i].id) n += sizeof(rsnap_t) + (UINT64)g_res[i].nbk * sizeof(backing_t) + (UINT64)g_res[i].w * g_res[i].h * 4u;
    return (UINT32)n;
}
static EFI_STATUS put(struct meta_file *f, const void *p, UINT32 n) { return n ? meta_write(f, p, n) : EFI_SUCCESS; }
static EFI_STATUS get(struct meta_file *f, void *p, UINT32 n, UINT32 *left)
{
    UINTN got = 0;
    if (n > *left) return EFI_COMPROMISED_DATA;
    if (n && (EFI_ERROR(meta_read(f, p, n, &got)) || got != n)) return EFI_COMPROMISED_DATA;
    *left -= n;
    return EFI_SUCCESS;
}
/* Streamed (a framebuffer resource alone is megabytes). */
static EFI_STATUS snap_save(struct meta_file *f)
{
    if (g_3d) {                                                 /* §v3 — virgl's state is host GPU state (QEMU: a migration blocker) */
        serial_printf("[virtio-gpu] ★snapshot refused — the 3D mode (virgl) keeps its state in the host GPU\n");
        return EFI_UNSUPPORTED;
    }
    UINT32 cnt = 0;
    for (UINT32 i = 0; i < GPU_MAX_RES; i++) if (g_res[i].id) cnt++;
    EFI_STATUS st = put(f, &cnt, 4);
    if (!EFI_ERROR(st)) st = put(f, &g_events, 4);
    if (!EFI_ERROR(st)) st = put(f, &g_scan, sizeof g_scan);
    if (!EFI_ERROR(st)) st = put(f, &g_cur, sizeof g_cur);
    for (UINT32 i = 0; i < GPU_MAX_RES && !EFI_ERROR(st); i++) {
        const res_t *r = &g_res[i];
        if (!r->id) continue;
        rsnap_t s = { r->id, r->fmt, r->w, r->h, r->nbk };
        st = put(f, &s, sizeof s);
        if (!EFI_ERROR(st)) st = put(f, r->bk, (UINT32)(r->nbk * sizeof(backing_t)));
        if (!EFI_ERROR(st)) st = put(f, r->img, r->w * r->h * 4u);
    }
    return st;
}
static EFI_STATUS snap_load(struct meta_file *f, UINT32 size)
{
    UINT32 cnt, left = size;
    gpu_reset(NULL);
    if (EFI_ERROR(get(f, &cnt, 4, &left)) || cnt > GPU_MAX_RES || EFI_ERROR(get(f, &g_events, 4, &left)) ||
        EFI_ERROR(get(f, &g_scan, sizeof g_scan, &left)) || EFI_ERROR(get(f, &g_cur, sizeof g_cur, &left)))
        return EFI_COMPROMISED_DATA;
    for (UINT32 i = 0; i < cnt; i++) {
        rsnap_t s;
        if (EFI_ERROR(get(f, &s, sizeof s, &left)) || s.nbk > GPU_MAX_BACKING || s.w > GPU_MAX_DIM || s.h > GPU_MAX_DIM)
            return EFI_COMPROMISED_DATA;
        res_t *r = &g_res[i];
        size_t bkb = (size_t)s.nbk * sizeof(backing_t), imb = (size_t)s.w * s.h * 4u;
        r->bk = s.nbk ? malloc(bkb) : NULL; r->img = malloc(imb ? imb : 4);
        if ((s.nbk && !r->bk) || !r->img) return EFI_OUT_OF_RESOURCES;
        r->id = s.id; r->fmt = s.fmt; r->w = s.w; r->h = s.h; r->nbk = s.nbk;
        if (EFI_ERROR(get(f, r->bk, (UINT32)bkb, &left)) || EFI_ERROR(get(f, r->img, (UINT32)imb, &left)))
            return EFI_COMPROMISED_DATA;
    }
    return left ? EFI_COMPROMISED_DATA : EFI_SUCCESS;
}
static snapshot_device_ops_t k_snap = {
    .name = "virtio-gpu", .magic = 0x55504756U /* 'VGPU' */, .version = 1,
    .size = snap_size, .save_stream = snap_save, .load_stream = snap_load,
};

void virtio_gpu_attach(struct pci_device *pci, mmio_read_fn lo_read, mmio_write_fn lo_write, BOOLEAN want_3d)
{
    virtio_pci_layout_t lay = { .mod_bar = 2, .msix_bar = 4, .lo_size = 0x1000, .lo_read = lo_read, .lo_write = lo_write };
    g_3d = want_3d && host_virgl_start(wake_3d);               /* before the device exists: its features depend on it */
    if (g_3d) k_gpu.features |= 1ull << F_VIRGL;
    if (g_3d && host_virgl_venus()) {                          /* §v3c Venus — blobs · context init · the host-visible region */
        k_gpu.features |= 1ull << F_RESOURCE_BLOB | 1ull << F_CONTEXT_INIT;
        lay.msix_bar = 1;                                      /* QEMU virtio-gpu with hostmem: MSI-X BAR1 · hostmem BAR4 (64-bit) */
        lay.shm_bar = 4; lay.shm_id = SHM_ID_HOST_VISIBLE; lay.shm_region = VM_REGION_VGPU_HOSTMEM;
        lay.shm_hva = host_virgl_hostmem(&lay.shm_size);
    }
    g_gpu = virtio_pci_attach(pci, &k_gpu, NULL, &lay);
    if (!g_gpu) return;
    snapshot_register(&k_snap);
    if (g_3d) {
        g_3d_tick = timer_register_bsp(tick_3d, NULL, 1000);   /* fired by an answer (§fire-now) · lazy otherwise */
        if (g_3d_tick >= 0) timer_set_lazy(g_3d_tick, TRUE);
    }
    UINT32 w, h; preferred_mode(&w, &h);
    serial_printf("[virtio-gpu] %a · scanout 0 = %ux%u (EDID preferred) · cursor %ux%u\n",
                  g_3d ? (host_virgl_venus() ? "3D (virgl · Venus)" : "3D (virgl)") : want_3d ? "2D (3D asked for, virgl unavailable)" : "2D",
                  (UINT64)w, (UINT64)h, (UINT64)GPU_CURSOR, (UINT64)GPU_CURSOR);
}
