/*
 * virtio_blk.c — virtio block device (VIRTIO 1.x §5.2 · DESIGN-PARAVIRT-DEVICES V1).
 *
 * One PCI device per topology position `virtio_blkN` that holds an HDD (`virtio_blk1 = hdd x`
 * in the ini — the same shape as an IDE slot).  The device exists from machine init (the PCI slot has to be there before
 * the firmware enumerates); the disk is bound at controller attach (disk.c) and every request goes to the same disk layer
 * the ATA and USB storage paths use (`disk_read_sectors` / `disk_write_sectors` — image file or passthrough).
 *
 * One queue (requestq).  A request = a 16-byte header (type · reserved · sector) · data · a 1-byte status (§5.2.6).
 * Legacy drivers put each part in its own descriptor; a VERSION_1 driver may merge or split them (ANY_LAYOUT is implied), so
 * the chain is read as two byte streams — the device-readable one (header, then OUT data) and the device-writable one
 * (IN data, then the status byte last).  Requests complete synchronously inside the notify (no request outlives it), so the
 * transport's snapshot (queue indices) is the whole device state.
 *
 * Features: SEG_MAX · BLK_SIZE (512) · FLUSH.  A write the disk layer refuses comes back IOERR (no RO bit — the host disk
 * carries no «writable» fact; read-only media go through the image overlay).  Types: IN · OUT · FLUSH · GET_ID
 * (anything else → UNSUPP).  Sector = 512 bytes regardless of the backing's own block size (§5.2.6: «sector» is 512 B).
 */
#include "guest/virtio/virtio.h"
#include "guest/disk/disk_internal.h"
#include "guest/disk/topology.h"
#include "config/setup_cfg.h"
#include "guest/pci/pci_emu.h"
#include "tools/serial.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLK_DEVS        4
#define BLK_QMAX        128
#define BLK_SEG_MAX     (BLK_QMAX - 2)             /* header + status take two of the chain's descriptors · a chain ≤ the queue size */
#define BLK_REQ_MAX     (4u * 1024u * 1024u)       /* bytes of data in one request — larger → IOERR (Linux asks ≤ 1.25 MB) */

#define VIRTIO_BLK_F_SEG_MAX   2
#define VIRTIO_BLK_F_BLK_SIZE  6
#define VIRTIO_BLK_F_FLUSH     9

#define T_IN      0u
#define T_OUT     1u
#define T_FLUSH   4u
#define T_GET_ID  8u
#define S_OK      0u
#define S_IOERR   1u
#define S_UNSUPP  2u

typedef struct {
    virtio_dev_t *dev;
    emu_disk_t   *disk;
    int           idx;
    UINT64        n_in, n_out, n_flush, n_err;
} blk_t;

static blk_t  g_blk[BLK_DEVS];
static UINT8 *g_buf;                               /* bounce buffer, BLK_REQ_MAX (one request at a time — vCPU thread) */

static UINT64 blk_sectors(const blk_t *b)
{
    if (!b->disk) return 0;
    UINT64 bytes = disk_drive_total_sectors(b->disk) * (UINT64)(disk_drive_block_size(b->disk) ? disk_drive_block_size(b->disk) : 512u);
    return bytes / 512u;
}

/* ---- device config (§5.2.4): capacity u64 @0 · size_max @8 · seg_max @12 · geometry @16 · blk_size @20 ---- */
static UINT8 blk_cfg_read(virtio_dev_t *d, UINT32 off)
{
    const blk_t *b = (const blk_t *)d->priv;
    UINT8 cfg[24];
    UINT64 cap = blk_sectors(b);
    memset(cfg, 0, sizeof cfg);
    memcpy(cfg + 0, &cap, 8);
    {   UINT32 seg = BLK_SEG_MAX; memcpy(cfg + 12, &seg, 4); }
    {   UINT32 bs = 512u; memcpy(cfg + 20, &bs, 4); }
    return off < sizeof cfg ? cfg[off] : 0;
}

/* ---- the chain as two byte streams ---- */
typedef struct { const virtq_chain_t *c; BOOLEAN wr; UINT16 i; UINT32 at; } stream_t;
static void st_init(stream_t *s, const virtq_chain_t *c, BOOLEAN wr) { s->c = c; s->wr = wr; s->i = 0; s->at = 0; }
static UINT64 st_total(const virtq_chain_t *c, BOOLEAN wr)
{
    UINT64 n = 0;
    for (UINT16 i = 0; i < c->n; i++) if (c->b[i].write == wr) n += c->b[i].len;
    return n;
}
/* move `n` bytes between the stream and `p` (read from a readable stream · write into a writable one) */
static BOOLEAN st_xfer(stream_t *s, UINT8 *p, UINT32 n)
{
    while (n) {
        while (s->i < s->c->n && (s->c->b[s->i].write != s->wr || s->at >= s->c->b[s->i].len)) { s->i++; s->at = 0; }
        if (s->i >= s->c->n) return FALSE;
        const virtq_buf_t *v = &s->c->b[s->i];
        UINT32 k = v->len - s->at; if (k > n) k = n;
        BOOLEAN ok = s->wr ? virtio_write_guest(v->addr + s->at, p, k) : virtio_read_guest(v->addr + s->at, p, k);
        if (!ok) return FALSE;
        s->at += k; p += k; n -= k;
    }
    return TRUE;
}

/* §blk-wb (12-10) — write-behind: an OUT's data is copied into a slot and handed to the disk layer's I/O worker
 * (disk.c §disk-async · FIFO); the guest sees the request done at once.  That is the volatile write cache
 * VIRTIO_BLK_F_FLUSH tells the driver about: FLUSH (reset · snapshot save · a read that overlaps a queued write) drains it
 * first, so the disk has one order.  Why: the host pwrite was ~1/5 of the vCPU thread's host time in a copy
 * (BENCH-COMPARISON H3 §blk-wb) — QEMU's default does it on a worker thread too.  ATA PIO writes do the same
 * (ata.c pio_wr).  A write that fails afterwards is logged by the worker («게스트는 이미 완료를 봤다»).
 * `VIRTIO_BLK_WB=0` = written on the vCPU as before. */
#define WB_SLOTS 64                                /* 8 filled up behind one slow host write (§wb-edge · 12-16) · buffers are made on first use */
static struct { disk_io_req_t io; UINT8 *buf; UINT32 cap; BOOLEAN on; } g_wb[WB_SLOTS];
static UINT32 g_wb_next;
static int    g_wb_mode = -1;
static BOOLEAN wb_on(void)
{
    if (g_wb_mode < 0) { const char *e = getenv("VIRTIO_BLK_WB"); g_wb_mode = !(e && atoi(e) == 0); }
    return g_wb_mode != 0;
}
/* page-aligned buffers (O_DIRECT images) — the Windows CRT has no aligned_alloc · its _aligned_malloc pairs with _aligned_free */
#ifdef _WIN32
#include <malloc.h>
#define WB_ALLOC(n) _aligned_malloc((n), 4096)
#define WB_FREE(p)  _aligned_free(p)
#else
#define WB_ALLOC(n) aligned_alloc(4096, (n))
#define WB_FREE(p)  free(p)
#endif
/* one more write behind: the slot's previous write finished first (the worker is FIFO — usually long done) */
static BOOLEAN wb_write(emu_disk_t *disk, UINT64 sector, stream_t *rd, UINT32 len)
{
    disk_write_soon(disk, sector, len / 512u);     /* §wb-edge — before a wait for the slot: the read starts now */
    typeof(g_wb[0]) *w = &g_wb[g_wb_next % WB_SLOTS];
    if (w->on) { disk_io_wait(&w->io); w->on = FALSE; }
    if (w->cap < len) {
        WB_FREE(w->buf); w->cap = 0;
        if (!(w->buf = (UINT8 *)WB_ALLOC((len + 4095u) & ~4095u))) return FALSE;
        w->cap = (len + 4095u) & ~4095u;
    }
    if (!st_xfer(rd, w->buf, len)) return FALSE;
    w->io.disk = disk; w->io.lba = sector; w->io.count = len / 512u; w->io.buf = w->buf;
    w->io.is_write = TRUE; w->io.cd = NULL; w->io.cd_raw = FALSE;
    disk_io_submit(&w->io);
    w->on = TRUE;
    g_wb_next++;
    return TRUE;
}

/* one request → the status byte; *wrote = bytes put in device-writable buffers (data + status) */
static UINT8 blk_do(blk_t *b, const virtq_chain_t *c, UINT32 *wrote)
{
    stream_t rd, wr;
    UINT8 hdr[16];
    UINT64 wtot = st_total(c, TRUE);
    *wrote = 0;
    st_init(&rd, c, FALSE); st_init(&wr, c, TRUE);
    if (wtot < 1 || !st_xfer(&rd, hdr, 16)) return S_IOERR;
    UINT32 type; UINT64 sector;
    memcpy(&type, hdr, 4); memcpy(&sector, hdr + 8, 8);
    const UINT64 cap = blk_sectors(b);
    if (!b->disk) return S_IOERR;
    switch (type) {
    case T_IN: {
        UINT64 len = wtot - 1;                                  /* the writable stream minus the status byte */
        if (len % 512u || len > BLK_REQ_MAX || sector + len / 512u > cap) return S_IOERR;
        if (len) {
            if (EFI_ERROR(disk_read_past_writes(b->disk, sector, (UINTN)(len / 512u), g_buf))) return S_IOERR;
            if (!st_xfer(&wr, g_buf, (UINT32)len)) return S_IOERR;
            *wrote = (UINT32)len;
        }
        b->n_in++;
        return S_OK;
    }
    case T_OUT: {
        UINT64 len = st_total(c, FALSE) - 16u;
        if (len % 512u || len > BLK_REQ_MAX || sector + len / 512u > cap) return S_IOERR;
        if (len && wb_on()) {                                   /* §blk-wb */
            if (!wb_write(b->disk, sector, &rd, (UINT32)len)) return S_IOERR;
        } else if (len) {
            if (!st_xfer(&rd, g_buf, (UINT32)len)) return S_IOERR;
            disk_io_drain();
            if (EFI_ERROR(disk_write_sectors(b->disk, sector, (UINTN)(len / 512u), g_buf))) return S_IOERR;
        }
        b->n_out++;
        return S_OK;
    }
    case T_FLUSH:
        disk_io_drain();                                        /* §blk-wb — the writes behind (and ATA's) reach the backing */
        b->n_flush++;
        return S_OK;
    case T_GET_ID: {                                            /* 20 bytes, NUL-padded serial */
        char id[20];
        memset(id, 0, sizeof id);
        snprintf(id, sizeof id, "OSA-VIRTIO-BLK%d", b->idx + 1);
        UINT32 n = wtot - 1 < 20 ? (UINT32)(wtot - 1) : 20u;
        if (n && !st_xfer(&wr, (UINT8 *)id, n)) return S_IOERR;
        *wrote = n;
        return S_OK;
    }
    default:
        return S_UNSUPP;
    }
}

static void blk_notify(virtio_dev_t *d, UINT16 q)
{
    blk_t *b = (blk_t *)d->priv;
    virtq_chain_t c;
    BOOLEAN any = FALSE;
    while (virtq_pop(d, q, &c)) {
        UINT32 wrote = 0;
        UINT8 st = blk_do(b, &c, &wrote);
        if (st != S_OK && b->n_err++ < 8)
            serial_printf("[virtio-blk] %d: request failed (status %u)\n", (INT64)(b->idx + 1), (UINT64)st);
        /* the status byte is the LAST byte of the writable stream — find the descriptor that holds byte wtot-1 */
        {   const UINT64 wtot = st_total(&c, TRUE);
            UINT64 acc = 0;
            for (UINT16 i = 0; wtot && i < c.n; i++) {
                if (!c.b[i].write) continue;
                if (acc + c.b[i].len >= wtot) { (void)virtio_write_guest(c.b[i].addr + (wtot - 1 - acc), &st, 1); break; }
                acc += c.b[i].len;
            }
            virtq_push(d, q, c.head, wtot ? wrote + 1u : 0u);
        }
        any = TRUE;
    }
    if (any) virtq_notify_guest(d, q);
}

static const virtio_dev_ops_t k_blk = {
    .name = "blk", .device_id = VIRTIO_ID_BLOCK, .pci_class = 0x0100,   /* mass storage · SCSI (as QEMU) */
    .features = (1ull << VIRTIO_BLK_F_SEG_MAX) | (1ull << VIRTIO_BLK_F_BLK_SIZE) | (1ull << VIRTIO_BLK_F_FLUSH),
    .nq = 1, .qmax = BLK_QMAX, .cfg_size = 24,
    .cfg_read = blk_cfg_read,
    .notify = blk_notify,
};

EFI_STATUS topology_init(void);
void virtio_blk_init(void)
{
    /* The machine is built before the guest storage pass loads the topology (vmm_attach_storage_guest) — but a PCI device
     * has to exist before the firmware enumerates, so read /TOPOLOGY.INI now (a pure load; the storage pass reads it again). */
    const setup_cfg_t *sc = setup_cfg_get();
    if (!sc || !setup_virtio_on(sc)) return;     /* §virtio-opt — Machine ▶ Board & BIOS ▶ VirtIO off: the disks there wait */
    if (!topology_get()) (void)topology_init();
    const topology_t *t = topology_get();
    if (!t) return;
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++) {
        if (!t->hdd[i].present || !TOPO_POS_IS_VIRTIO(t->hdd[i].ide)) continue;
        int idx = TOPO_POS_VIRTIO_INDEX(t->hdd[i].ide);
        if (idx >= setup_virtio_blk_count(sc)) continue;   /* §stor-ctl — Storage Controllers ▶ VirtIO Block: not fitted */
        blk_t *b = &g_blk[idx];
        if (b->dev) continue;
        if (!g_buf) { g_buf = (UINT8 *)malloc(BLK_REQ_MAX); if (!g_buf) return; }
        b->idx = idx;
        b->dev = virtio_pci_add(&k_blk, b);
        if (b->dev)
            serial_printf("[virtio-blk] %d: PCI %x:%x.0 (hdd.%d)\n", (INT64)(idx + 1),
                          (UINT64)b->dev->pci->bus, (UINT64)b->dev->pci->dev, (INT64)i);
    }
}

void virtio_blk_bind(int idx, struct emu_disk *d)
{
    if (idx < 0 || idx >= BLK_DEVS) return;
    blk_t *b = &g_blk[idx];
    if (!b->dev) {
        serial_printf("[virtio-blk] ★hdd.%d is placed on virtio_blk%d, but that device was not created (VirtIO off · no PCI bus · or no slot) "
                      "— the disk is not seen\n", (INT64)(d ? d->topo_index : -1), (INT64)(idx + 1));
        return;
    }
    b->disk = d;
    serial_printf("[virtio-blk] %d: %u MB\n", (INT64)(idx + 1), (UINT64)(blk_sectors(b) >> 11));
}

struct pci_device *virtio_blk_pci(int idx)
{
    return (idx >= 0 && idx < BLK_DEVS && g_blk[idx].dev) ? g_blk[idx].dev->pci : NULL;
}
