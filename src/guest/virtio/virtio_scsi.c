/*
 * virtio_scsi.c — virtio SCSI host adapter (VIRTIO 1.x §5.6 · DESIGN-PARAVIRT-DEVICES V1e · §virtio-scsi).
 *
 * One PCI device (created at machine init when any topology position `virtio_scsiN` holds a disk) with up to four
 * targets — target N-1 = position `virtio_scsiN`, LUN 0 only.  A target is an HDD (SBC: 512-byte blocks · the disk
 * layer's disk_read/write_sectors, as virtio-blk and ATA) or a CD/DVD drive (MMC: 2048-byte blocks · the CD backend ·
 * READ TOC / GET CONFIGURATION / READ DVD STRUCTURE built by mmc.c, the same code ATAPI answers from).  The point of
 * this device is the CD: virtio-blk has no removable media, so a VirtIO machine needs it to put its CD drive on VirtIO.
 *
 * Queues: 0 control (task management · async-notify queries — answered, nothing to abort: requests complete inside the
 * notify) · 1 event (the driver's buffers wait; no events are sent — media changes reach the driver as a UNIT ATTENTION
 * on its next command, as on a parallel-SCSI drive) · 2 the one request queue.
 * Request = virtio_scsi_cmd_req (lun[8] id task_attr prio crn cdb[32] = 51 B) · data-out ‖ virtio_scsi_cmd_resp
 * (sense_len resid status_qualifier status response sense[96] = 108 B) · data-in.  The chain is read as two byte streams
 * as in virtio-blk (ANY_LAYOUT).  Sense and CDB sizes stay at the defaults (the driver may write others; the ones
 * we know of don't).
 *
 * Not here (yet): CD audio (PLAY AUDIO · READ CD · READ SUB-CHANNEL — ILLEGAL OPCODE), MODE SELECT, multiple LUNs, hotplug
 * events.  State that is not in guest RAM = each target's pending unit attention — not snapshotted (a restore loses at
 * most one «medium may have changed»).
 */
#include "guest/virtio/virtio.h"
#include "guest/disk/disk_internal.h"
#include "guest/disk/topology.h"
#include "guest/disk/mmc.h"
#include "guest/disk/cd_pass.h"
#include "guest/sound/cdda.h"
#include "guest/ata_spec.h"
#include "config/setup_cfg.h"
#include "guest/pci/pci_emu.h"
#include "tools/serial.h"
#include "tools/timer.h"
#include "host/disk_optical.h"   /* §cd-tray */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SCSI_TARGETS    4
#define SCSI_QMAX       128
#define SCSI_SEG_MAX    (SCSI_QMAX - 2)
#define SCSI_REQ_MAX    (4u * 1024u * 1024u)        /* data bytes in one command (max_sectors below says so to the driver) */
#define SCSI_CDB_SIZE   32u
#define SCSI_SENSE_SIZE 96u
#define REQ_HDR         (8u + 8u + 3u + SCSI_CDB_SIZE)            /* 51 */
#define RESP_HDR        (4u + 4u + 2u + 1u + 1u + SCSI_SENSE_SIZE) /* 108 */

/* virtio_scsi_cmd_resp.response */
#define VS_OK           0u
#define VS_ABORTED      2u
#define VS_BAD_TARGET   3u
#define VS_FAILURE      9u
/* control queue */
#define VS_T_TMF        0u
#define VS_T_AN_QUERY   1u
#define VS_T_AN_SUBSCRIBE 2u
#define VS_TMF_COMPLETE 0u

/* SCSI status */
#define ST_GOOD         0x00u
#define ST_BUSY         0x08u
#define ST_CHECK        0x02u
/* sense keys · ASC */
#define SK_NONE         0x00u
#define SK_NOT_READY    0x02u
#define SK_MEDIUM_ERR   0x03u
#define SK_ILLEGAL      0x05u
#define SK_UA           0x06u
#define SK_PROTECT      0x07u
#define ASC_INV_OPCODE  0x20u
#define ASC_LBA_RANGE   0x21u
#define ASC_INV_CDB     0x24u
#define ASC_LUN_NS      0x25u
#define ASC_WP          0x27u
#define ASC_MEDIUM_CHG  0x28u
#define ASC_NO_MEDIUM   0x3Au
#define ASC_UNREC_READ  0x11u
#define ASC_WRITE_ERR   0x0Cu

typedef struct {
    emu_disk_t *disk;
    BOOLEAN     cd;
    BOOLEAN     ua;                 /* CD: «medium may have changed» pending (not snapshotted) */
} tgt_t;

typedef struct {
    virtio_dev_t *dev;
    tgt_t         t[SCSI_TARGETS];
    UINT64        n_cmd, n_check, n_err;
} vscsi_t;

static vscsi_t g_vs;
static UINT8  *g_buf;               /* bounce buffer, SCSI_REQ_MAX (one command at a time — vCPU thread) */

/* ---- device config (§5.6.4) ---- */
static UINT8 vs_cfg_read(virtio_dev_t *d, UINT32 off)
{
    (void)d;
    UINT8 cfg[36];
    UINT32 v;
    memset(cfg, 0, sizeof cfg);
    v = 1;                    memcpy(cfg + 0,  &v, 4);    /* num_queues (request queues) */
    v = SCSI_SEG_MAX;         memcpy(cfg + 4,  &v, 4);
    v = SCSI_REQ_MAX / 512u;  memcpy(cfg + 8,  &v, 4);    /* max_sectors */
    v = SCSI_QMAX;            memcpy(cfg + 12, &v, 4);    /* cmd_per_lun */
    v = 0;                    memcpy(cfg + 16, &v, 4);    /* event_info_size */
    v = SCSI_SENSE_SIZE;      memcpy(cfg + 20, &v, 4);
    v = SCSI_CDB_SIZE;        memcpy(cfg + 24, &v, 4);
    {   UINT16 mc = 0, mt = SCSI_TARGETS - 1; memcpy(cfg + 28, &mc, 2); memcpy(cfg + 30, &mt, 2); }
    v = 0;                    memcpy(cfg + 32, &v, 4);    /* max_lun */
    return off < sizeof cfg ? cfg[off] : 0;
}

/* ---- the chain as two byte streams (as virtio_blk.c) ---- */
typedef struct { const virtq_chain_t *c; BOOLEAN wr; UINT16 i; UINT32 at; } stream_t;
static void st_init(stream_t *s, const virtq_chain_t *c, BOOLEAN wr) { s->c = c; s->wr = wr; s->i = 0; s->at = 0; }
static UINT64 st_total(const virtq_chain_t *c, BOOLEAN wr)
{
    UINT64 n = 0;
    for (UINT16 i = 0; i < c->n; i++) if (c->b[i].write == wr) n += c->b[i].len;
    return n;
}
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

/* ---- one command on one target ---- */
typedef struct {
    UINT8   status;
    UINT8   sense[18];
    UINT32  in_len;                 /* bytes of data-in produced in g_buf */
    UINT32  out_used;               /* bytes of data-out consumed */
    BOOLEAN pass;                   /* §cd-pass: … has done the packet */
    BOOLEAN wait;                   /* §cd-tray: answered when this computer's drive has opened or refused */
} cmd_res_t;

static UINT32 be16(const UINT8 *p) { return ((UINT32)p[0] << 8) | p[1]; }
static UINT32 be32(const UINT8 *p) { return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) | ((UINT32)p[2] << 8) | p[3]; }
static UINT64 be64(const UINT8 *p) { return ((UINT64)be32(p) << 32) | be32(p + 4); }
static void put32(UINT8 *p, UINT32 v) { p[0] = (UINT8)(v >> 24); p[1] = (UINT8)(v >> 16); p[2] = (UINT8)(v >> 8); p[3] = (UINT8)v; }
static void put64(UINT8 *p, UINT64 v) { put32(p, (UINT32)(v >> 32)); put32(p + 4, (UINT32)v); }

static void check(cmd_res_t *r, UINT8 key, UINT8 asc)
{
    r->status = ST_CHECK;
    memset(r->sense, 0, sizeof r->sense);
    r->sense[0] = 0x70; r->sense[2] = key; r->sense[7] = 10; r->sense[12] = asc;
    r->in_len = 0;
}

static cd_backend_t *tgt_cd(const tgt_t *t) { return t->cd && t->disk ? t->disk->cd_backend : NULL; }
static BOOLEAN tgt_media(const tgt_t *t)
{
    if (!t->cd) return t->disk != NULL;
    cd_backend_t *cd = tgt_cd(t);
    return cd && cd->is_media_present(cd);
}
static UINT32 tgt_block(const tgt_t *t) { return t->cd ? 2048u : 512u; }
static UINT64 tgt_blocks(const tgt_t *t)
{
    if (t->cd) { cd_backend_t *cd = tgt_cd(t); return cd && cd->is_media_present(cd) ? cd->sector_count : 0; }
    if (!t->disk) return 0;
    UINT32 bs = disk_drive_block_size(t->disk) ? disk_drive_block_size(t->disk) : 512u;
    return disk_drive_total_sectors(t->disk) * (UINT64)bs / 512u;
}

static void inquiry(const tgt_t *t, int idx, const UINT8 *cdb, cmd_res_t *r)
{
    UINT8 *b = g_buf;
    UINT32 alloc = be16(cdb + 3);
    memset(b, 0, 256);
    const UINT8 type = t->cd ? 0x05 : 0x00;
    if (cdb[1] & 1) {                                   /* EVPD */
        char sn[20];
        int n = snprintf(sn, sizeof sn, "OSA-VSCSI%d", idx + 1);
        b[0] = type; b[1] = cdb[2];
        switch (cdb[2]) {
        case 0x00: b[3] = 3; b[4] = 0x00; b[5] = 0x80; b[6] = 0x83; r->in_len = 7; break;
        case 0x80: b[3] = (UINT8)n; memcpy(b + 4, sn, (size_t)n); r->in_len = 4u + (UINT32)n; break;
        case 0x83:                                      /* one T10 vendor-id descriptor: "OSA     " + serial */
            b[4] = 0x02; b[5] = 0x01; b[7] = (UINT8)(8 + n);
            memcpy(b + 8, "OSA     ", 8); memcpy(b + 16, sn, (size_t)n);
            b[3] = (UINT8)(4 + 8 + n); r->in_len = 4u + 4u + 8u + (UINT32)n; break;
        default: check(r, SK_ILLEGAL, ASC_INV_CDB); return;
        }
    } else {
        if (cdb[2]) { check(r, SK_ILLEGAL, ASC_INV_CDB); return; }
        b[0] = type;
        b[1] = t->cd ? 0x80 : 0x00;                     /* RMB */
        b[2] = 0x05;                                    /* SPC-3 */
        b[3] = 0x02;                                    /* response data format 2 */
        b[4] = 31;
        b[7] = 0x02;                                    /* CmdQue */
        memcpy(b + 8,  "OSA     ", 8);
        memcpy(b + 16, t->cd ? (cd_drive_is_writer(tgt_cd(t)) ? "VIRTIO DVD-RW   " : mmc_drive_is_dvd(tgt_cd(t)) ? "VIRTIO DVD-ROM  " : "VIRTIO CD-ROM   ") : "VIRTIO DISK     ", 16);
        memcpy(b + 32, "1.0 ", 4);
        r->in_len = 36;
    }
    if (r->in_len > alloc) r->in_len = alloc;
}

/* MODE SENSE(6/10).  Disk: caching page 08 (write cache off — writes reach the backing synchronously).  CD: page 2A
 * (capabilities) in ATAPI's bytes (ata.c atapi_ms_default + its speed/loader fix-ups) — the CD's read-only state. */
static void mode_sense(const tgt_t *t, const UINT8 *cdb, cmd_res_t *r)
{
    const BOOLEAN ms10 = cdb[0] == 0x5A;
    const UINT32 alloc = ms10 ? be16(cdb + 7) : cdb[4];
    const UINT8 pc = cdb[2] >> 6, page = cdb[2] & 0x3F;
    UINT8 *b = g_buf;
    UINT32 hdr = ms10 ? 8u : 4u, pos = hdr;
    memset(b, 0, 512);
    if (t->cd) {
        if (page != 0x2A && page != 0x3F) { check(r, SK_ILLEGAL, ASC_INV_CDB); return; }
        static const UINT8 p2a[20] = { 0x2A, 0x12, 0x07, 0x00, 0x7F, 0x01, 0x2D, 0x03,      /* tray loader (byte 6 bit 5) */
                                       0x0B, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0B, 0x00,      /* 16x (16 × 176 KB/s) max · current — ATAPI's fix-up */
                                       0x00, 0x00, 0x00, 0x00 };
        if (pc == 1) { b[pos] = 0x2A; b[pos + 1] = 0x12; }              /* nothing changeable */
        else memcpy(b + pos, p2a, sizeof p2a);
        if (pc != 1 && cd_drive_is_writer(tgt_cd(t))) { b[pos + 2] = 0x3F; b[pos + 3] = 0x37; }      /* §cd-pass */
        else if (pc != 1 && mmc_drive_is_dvd(tgt_cd(t))) b[pos + 2] |= 0x08;       /* §dvd-caps — DVD-ROM read */
        pos += sizeof p2a;
        UINT8 medium = 0x70;
        cd_backend_t *cd = tgt_cd(t);
        if (cd && cd->is_media_present(cd)) {
            medium = 0x01;
            for (UINT8 i = 0; i < cd->track_count; i++) if (!(cd->tracks[i].adr_ctrl & 0x04)) { medium = 0x03; break; }
        }
        b[ms10 ? 2 : 1] = medium;
    } else {
        if (page != 0x08 && page != 0x3F) { check(r, SK_ILLEGAL, ASC_INV_CDB); return; }
        b[pos] = 0x08; b[pos + 1] = 0x12;               /* caching page · WCE = 0 · nothing changeable */
        pos += 20;
    }
    if (ms10) { b[0] = (UINT8)((pos - 2) >> 8); b[1] = (UINT8)(pos - 2); }
    else b[0] = (UINT8)(pos - 1);
    r->in_len = pos < alloc ? pos : alloc;
}

static void gesn(const tgt_t *t, const UINT8 *cdb, cmd_res_t *r)
{
    /* As ATAPI §gesn (ata.c): polled · media class only · NEW MEDIA while the unit attention is pending. */
    if (!t->cd || !(cdb[1] & 1)) { check(r, SK_ILLEGAL, ASC_INV_CDB); return; }
    UINT8 *b = g_buf;
    UINT32 alloc = be16(cdb + 7), used;
    BOOLEAN in = tgt_media(t);
    memset(b, 0, 8);
    b[3] = 1u << 4;
    if (cdb[4] & (1u << 4)) { b[2] = 4; b[4] = (in && t->ua) ? 2 : 0; b[5] = in ? 0x02 : 0x00; used = 8; }
    else { b[2] = 0x80; used = 4; }
    b[1] = (UINT8)(used - 4);
    r->in_len = used < alloc ? used : alloc;
}

static void rw(tgt_t *t, const UINT8 *cdb, BOOLEAN write, UINT32 out_len, stream_t *rd, cmd_res_t *r)
{
    UINT64 lba; UINT32 n;
    switch (cdb[0]) {
    case 0x08: case 0x0A: lba = ((UINT32)(cdb[1] & 0x1F) << 16) | be16(cdb + 2); n = cdb[4] ? cdb[4] : 256u; break;
    case 0x28: case 0x2A: lba = be32(cdb + 2); n = be16(cdb + 7); break;
    case 0xA8: case 0xAA: lba = be32(cdb + 2); n = be32(cdb + 6); break;
    default:              lba = be64(cdb + 2); n = be32(cdb + 10); break;    /* 88 · 8A */
    }
    if (write && t->cd) { check(r, SK_PROTECT, ASC_WP); return; }
    const UINT32 bs = tgt_block(t);
    if (lba + n > tgt_blocks(t)) { check(r, SK_ILLEGAL, ASC_LBA_RANGE); return; }
    if ((UINT64)n * bs > SCSI_REQ_MAX) { check(r, SK_ILLEGAL, ASC_INV_CDB); return; }
    if (!n) return;
    const UINT32 len = n * bs;
    disk_io_drain();                                    /* ATA's async batches first — one order on the disk */
    if (write) {
        if (out_len < len || !st_xfer(rd, g_buf, len)) { check(r, SK_ILLEGAL, ASC_INV_CDB); return; }
        r->out_used = len;
        if (EFI_ERROR(disk_write_sectors(t->disk, lba, n, g_buf))) { check(r, SK_MEDIUM_ERR, ASC_WRITE_ERR); return; }
    } else if (t->cd) {
        cd_backend_t *cd = tgt_cd(t);
        if (EFI_ERROR(cd->read_sectors(cd, lba, n, g_buf))) { check(r, SK_MEDIUM_ERR, ASC_UNREC_READ); return; }
        r->in_len = len;
    } else {
        if (EFI_ERROR(disk_read_sectors(t->disk, lba, n, g_buf))) { check(r, SK_MEDIUM_ERR, ASC_UNREC_READ); return; }
        r->in_len = len;
    }
}

/* §cd-pass — the packets the real drive answers itself (cd_pass.h).  TRUE = dealt with: r->wait = the answer comes later. */
static BOOLEAN pass_in_flight(void);
static BOOLEAN one_in_flight(void);
static BOOLEAN pass(tgt_t *t, const UINT8 *cdb, UINT32 out_len, stream_t *rd, cmd_res_t *r)
{
    cd_backend_t *cd = tgt_cd(t);
    const BOOLEAN audio = cd && cdda_current_backend() == cd && (cdda_is_playing() || cdda_is_paused());
    cd_pass_shape_t s;
    if (cd && cd->real && cdb[0] == 0x1B && pass_in_flight()) { r->status = ST_BUSY; return TRUE; }
    if (!cd_pass_wants(cd, cdb, audio, FALSE, &s)) return FALSE;
    if (cdb[0] == 0x03 && t->ua) return FALSE;
    UINT8 *b = one_in_flight() ? NULL : cd_pass_buf();
    if (!b) { r->status = ST_BUSY; return TRUE; }                       /* one at a time: the guest sends it again */
    if (s.out) { cd_pass_fix_len(cdb, &s, out_len); if (s.len > out_len) s.len = out_len; }
    else if (s.len > r->in_len) s.len = r->in_len;                      /* the room the guest gave */
    r->in_len = 0;
    if (s.len > CD_PASS_BUF || (s.out && s.len && !st_xfer(rd, b, s.len))) { check(r, SK_ILLEGAL, ASC_INV_CDB); return TRUE; }
    r->out_used = s.out ? s.len : 0;
    if (!cd_pass_send(cdb, &s)) { r->out_used = 0; r->status = ST_BUSY; return TRUE; }
    r->wait = r->pass = TRUE;
    return TRUE;
}

static void exec(tgt_t *t, int idx, const UINT8 *cdb, UINT32 out_len, stream_t *rd, cmd_res_t *r)
{
    const UINT8 op = cdb[0];
    const UINT32 room = r->in_len;
    r->status = ST_GOOD; r->in_len = 0; r->out_used = 0; r->wait = r->pass = FALSE;
    /* a pending «medium may have changed» answers every command but these (SPC: INQUIRY · REPORT LUNS · REQUEST SENSE ·
     * and MMC's GESN, which reports it as NEW MEDIA) */
    if (t->ua && op != 0x12 && op != 0xA0 && op != 0x03 && op != 0x4A) {
        t->ua = FALSE; check(r, SK_UA, ASC_MEDIUM_CHG); return;
    }
    r->in_len = room;
    if (t->cd && pass(t, cdb, out_len, rd, r)) return;
    r->in_len = 0;
    switch (op) {
    case 0x12: inquiry(t, idx, cdb, r); return;
    case 0xA0: {                                        /* REPORT LUNS — LUN 0 */
        UINT32 alloc = be32(cdb + 6);
        memset(g_buf, 0, 16); g_buf[3] = 8;
        r->in_len = alloc < 16 ? alloc : 16; return;
    }
    case 0x03: {                                        /* REQUEST SENSE */
        cmd_res_t s; memset(&s, 0, sizeof s);
        if (t->ua) { t->ua = FALSE; check(&s, SK_UA, ASC_MEDIUM_CHG); }
        else if (!tgt_media(t)) check(&s, SK_NOT_READY, ASC_NO_MEDIUM);
        else { s.sense[0] = 0x70; s.sense[7] = 10; }
        memcpy(g_buf, s.sense, 18);
        r->in_len = cdb[4] < 18 ? cdb[4] : 18; return;
    }
    case 0x4A: gesn(t, cdb, r); return;
    case 0x46: case 0xAD: {                             /* GET CONFIGURATION · READ DVD STRUCTURE (mmc.c) */
        if (!t->cd) break;
        mmc_err_t e = { 0, 0 };
        r->in_len = op == 0x46 ? mmc_get_configuration(tgt_cd(t), cdb, g_buf, &e) : mmc_read_dvd_structure(tgt_cd(t), cdb, g_buf, &e);
        if (!r->in_len && e.key) check(r, e.key, e.asc);
        return;
    }
    case 0x1A: case 0x5A: mode_sense(t, cdb, r); return;
    case 0x1B: case 0x1E: case 0x35: case 0x91:         /* START STOP · PREVENT ALLOW · SYNCHRONIZE CACHE 10/16 */
        if (op == 0x35 || op == 0x91) disk_io_drain();
        if (op == 0x1B && (cdb[4] & 2) && t->cd && disk_cd_tray(tgt_cd(t), !(cdb[4] & 1))) r->wait = !(cdb[4] & 1);     /* §cd-tray */
        return;
    }
    /* the rest needs the medium */
    if (!tgt_media(t)) { check(r, SK_NOT_READY, ASC_NO_MEDIUM); return; }
    switch (op) {
    case 0x00: case 0x2F: return;                       /* TEST UNIT READY · VERIFY(10) */
    case 0x25: {                                        /* READ CAPACITY(10) */
        UINT64 last = tgt_blocks(t) - 1;
        put32(g_buf, last > 0xFFFFFFFFull ? 0xFFFFFFFFu : (UINT32)last); put32(g_buf + 4, tgt_block(t));
        r->in_len = 8; return;
    }
    case 0x9E:                                          /* SERVICE ACTION IN(16) · READ CAPACITY(16) */
        if ((cdb[1] & 0x1F) != 0x10) break;
        memset(g_buf, 0, 32);
        put64(g_buf, tgt_blocks(t) - 1); put32(g_buf + 8, tgt_block(t));
        r->in_len = be32(cdb + 10) < 32 ? be32(cdb + 10) : 32; return;
    case 0x43: {                                        /* READ TOC (mmc.c) */
        if (!t->cd) break;
        mmc_err_t e = { 0, 0 };
        r->in_len = mmc_read_toc(tgt_cd(t), cdb, g_buf, &e);
        if (!r->in_len) check(r, e.key ? e.key : SK_ILLEGAL, e.key ? e.asc : ASC_INV_CDB);
        return;
    }
    case 0x51:                                          /* READ DISC INFORMATION (mmc.c) */
        if (!t->cd) break;
        mmc_read_disc_info(tgt_cd(t), g_buf);
        r->in_len = be16(cdb + 7) < 34 ? be16(cdb + 7) : 34; return;
    case 0x28: case 0xA8: case 0x08: case 0x88:
        if (t->cd && (op == 0x08 || op == 0x88)) break;
        rw(t, cdb, FALSE, out_len, rd, r); return;
    case 0x2A: case 0xAA: case 0x0A: case 0x8A:
        rw(t, cdb, TRUE, out_len, rd, r); return;
    }
    check(r, SK_ILLEGAL, ASC_INV_OPCODE);
}

/* ---- §cd-tray: the one eject in flight (as ata.c ATA_PEND_ATAPI_TRAY — a drive that refuses must not say «done») ---- */
#define TRAY_POLL_US 20000ull
#define PASS_POLL_US 250ull
#define TRAY_POLLS   400u           /* 8 s: Windows gives the command 10 */
static struct { BOOLEAN on, pass; int tick; UINT16 polls; UINT32 out_len; virtq_chain_t c; } g_tray = { .tick = -1 };     /* pass: §cd-pass */
static BOOLEAN one_in_flight(void) { return g_tray.on; }
static BOOLEAN pass_in_flight(void) { return g_tray.on && g_tray.pass; }

static void pass_end(vscsi_t *v)
{
    UINT8 resp[RESP_HDR];
    stream_t wr;
    const UINT32 room = (UINT32)(st_total(&g_tray.c, TRUE) - RESP_HDR);
    UINT32 give = 0;
    memset(resp, 0, sizeof resp);
    resp[11] = VS_OK;
    if (!cd_pass_done()) resp[11] = VS_ABORTED;         /* the guest gave up on it, or a snapshot does not wait so long */
    else {
        const UINT8 *sense;
        UINT8 key, asc, ascq;
        give = cd_pass_result(&key, &asc, &ascq, &sense);
        if (key) {
            UINT32 sl = 18;
            memcpy(resp, &sl, 4); memcpy(resp + 12, sense, 18);
            resp[12] = 0x70; resp[12 + 2] = key; resp[12 + 7] = 10; resp[12 + 12] = asc; resp[12 + 13] = ascq;
            resp[10] = ST_CHECK;
            v->n_check++;
        }
        if (give > room) give = room;
        const UINT32 resid = g_tray.out_len ? 0 : room - give;
        memcpy(resp + 4, &resid, 4);
    }
    st_init(&wr, &g_tray.c, TRUE);
    if (!st_xfer(&wr, resp, RESP_HDR)) return;
    if (give && !st_xfer(&wr, cd_pass_buf(), give)) give = 0;
    virtq_push(v->dev, 2, g_tray.c.head, RESP_HDR + give);
    virtq_notify_guest(v->dev, 2);
}
static void tray_end(vscsi_t *v)    /* answers it as things stand · the device's lock held */
{
    UINT8 resp[RESP_HDR];
    stream_t wr;
    if (!g_tray.on) return;
    g_tray.on = FALSE;
    memset(resp, 0, sizeof resp);
    if (g_tray.pass) { pass_end(v); return; }
    if (host_optical_tray_state() == HOST_TRAY_REFUSED) {
        cmd_res_t r;
        UINT32 sl = 18;
        check(&r, SK_ILLEGAL, 0x53); r.sense[13] = 0x02;                /* MEDIUM REMOVAL PREVENTED */
        memcpy(resp, &sl, 4); memcpy(resp + 12, r.sense, 18);
        resp[10] = r.status;
        v->n_check++;
    }
    resp[11] = VS_OK;
    st_init(&wr, &g_tray.c, TRUE);
    if (!st_xfer(&wr, resp, RESP_HDR)) return;
    virtq_push(v->dev, 2, g_tray.c.head, RESP_HDR);
    virtq_notify_guest(v->dev, 2);
}
static void tray_tick(void *arg, UINT64 sched)
{
    (void)sched;
    vscsi_t *v = (vscsi_t *)arg;
    virtio_lock(v->dev);
    if (g_tray.on && (g_tray.pass ? cd_pass_done() : host_optical_tray_state() != HOST_TRAY_BUSY || !g_tray.polls--)) tray_end(v);
    if (g_tray.on && g_tray.pass && g_tray.polls < 1000 && ++g_tray.polls == 200) {      /* a long one: look less often */
        timer_unregister(g_tray.tick);
        g_tray.tick = timer_register_bsp(tray_tick, v, TRAY_POLL_US);
        if (g_tray.tick < 0) tray_end(v);
    }
    if (!g_tray.on && g_tray.tick >= 0) { timer_unregister(g_tray.tick); g_tray.tick = -1; }
    virtio_unlock(v->dev);
}
/* A snapshot does not wait for a tray (virtio_pci.c snap_save). */
void virtio_scsi_settle(void)
{
    if (!g_vs.dev) return;
    virtio_lock(g_vs.dev);
    for (int k = 0; pass_in_flight() && !cd_pass_done() && k < 2000; k++) usleep(1000);     /* most take milliseconds */
    tray_end(&g_vs);
    virtio_unlock(g_vs.dev);
}
/* A snapshot is loaded over this machine: what was under way is not the loaded one's — an answer would land in its queue. */
void virtio_scsi_drop(void)
{
    if (!g_vs.dev) return;
    virtio_lock(g_vs.dev);
    g_tray.on = FALSE;
    virtio_unlock(g_vs.dev);
}
static void vs_reset(virtio_dev_t *d) { (void)d; g_tray.on = FALSE; }      /* the queues are gone: nothing to answer */

/* ---- request queue ---- */
static void do_cmd(vscsi_t *v, const virtq_chain_t *c)
{
    stream_t rd, wr;
    UINT8 req[REQ_HDR], resp[RESP_HDR];
    const UINT64 wtot = st_total(c, TRUE), rtot = st_total(c, FALSE);
    st_init(&rd, c, FALSE); st_init(&wr, c, TRUE);
    memset(resp, 0, sizeof resp);
    if (wtot < RESP_HDR) { if (v->n_err++ < 8) serial_printf("[virtio-scsi] request without room for a response — dropped\n"); return; }
    UINT32 wrote = RESP_HDR;
    if (rtot < REQ_HDR || !st_xfer(&rd, req, REQ_HDR)) {
        resp[11] = VS_FAILURE;
    } else {
        const UINT8 *lun = req, *cdb = req + 19;
        const int idx = lun[1];
        const UINT32 lun_id = ((UINT32)(lun[2] & 0x3F) << 8) | lun[3];
        tgt_t *t = (lun[0] == 1 && idx < SCSI_TARGETS) ? &v->t[idx] : NULL;
        if (!t || !t->disk) {
            resp[11] = VS_BAD_TARGET;
        } else {
            cmd_res_t r;
            const UINT32 out_len = (UINT32)(rtot - REQ_HDR), in_cap = (UINT32)(wtot - RESP_HDR);
            if (lun_id) {                               /* LUN 0 only */
                r.status = ST_GOOD; r.out_used = 0; r.in_len = 0; r.wait = r.pass = FALSE;
                if (cdb[0] == 0x12) { memset(g_buf, 0, 36); g_buf[0] = 0x7F; r.in_len = cdb[4] < 36 ? cdb[4] : 36; }
                else check(&r, SK_ILLEGAL, ASC_LUN_NS);
            } else {
                r.in_len = in_cap;                      /* exec: the room there is · then what it gives */
                exec(t, idx, cdb, out_len, &rd, &r);
            }
            v->n_cmd++;
            if (r.wait) {
                tray_end(v);                            /* an older one still waiting */
                g_tray.c = *c; g_tray.polls = r.pass ? 0 : TRAY_POLLS; g_tray.on = TRUE; g_tray.pass = r.pass; g_tray.out_len = r.out_used;
                if (g_tray.tick >= 0) timer_unregister(g_tray.tick);
                g_tray.tick = timer_register_bsp(tray_tick, v, r.pass ? PASS_POLL_US : TRAY_POLL_US);
                if (g_tray.tick < 0) tray_end(v);       /* no timer left: answered now */
                return;
            }
            UINT32 give = r.in_len < in_cap ? r.in_len : in_cap;   /* data-in follows the response header */
            UINT32 resid;
            if (r.status == ST_CHECK) {
                UINT32 sl = 18; memcpy(&resp[0], &sl, 4); memcpy(resp + 12, r.sense, 18);
                if (v->n_check++ < 16)
                    serial_printf("[virtio-scsi] %d: cmd %x → CHECK %x/%x\n", (INT64)(idx + 1), (UINT64)cdb[0],
                                  (UINT64)r.sense[2], (UINT64)r.sense[12]);
            }
            resp[10] = r.status;
            resp[11] = VS_OK;
            resid = r.out_used ? (out_len - r.out_used) : (in_cap - give);
            memcpy(resp + 4, &resid, 4);
            /* write header, then data */
            if (!st_xfer(&wr, resp, RESP_HDR)) return;
            if (give && !st_xfer(&wr, g_buf, give)) give = 0;
            wrote = RESP_HDR + give;
            virtq_push(v->dev, 2, c->head, wrote);
            return;
        }
    }
    if (!st_xfer(&wr, resp, RESP_HDR)) return;
    virtq_push(v->dev, 2, c->head, wrote);
}

static void do_ctrl(vscsi_t *v, const virtq_chain_t *c)
{
    stream_t rd, wr;
    UINT8 in[4] = { 0 }, out[5] = { 0 };
    UINT32 n = 1;
    st_init(&rd, c, FALSE); st_init(&wr, c, TRUE);
    if (st_xfer(&rd, in, 4)) {
        UINT32 type; memcpy(&type, in, 4);
        if (type == VS_T_AN_QUERY || type == VS_T_AN_SUBSCRIBE) n = 5;   /* event_actual = 0 · response OK */
        else { tray_end(v); out[0] = VS_TMF_COMPLETE; }                  /* TMF: only an eject can be in flight — answered first */
    }
    UINT64 wtot = st_total(c, TRUE);
    if (n > wtot) n = (UINT32)wtot;
    if (n) (void)st_xfer(&wr, out, n);
    virtq_push(v->dev, 0, c->head, n);
}

static void vs_notify(virtio_dev_t *d, UINT16 q)
{
    vscsi_t *v = (vscsi_t *)d->priv;
    virtq_chain_t c;
    BOOLEAN any = FALSE;
    if (q == 1) return;                                 /* event buffers wait */
    while (virtq_pop(d, q, &c)) {
        if (q == 0) do_ctrl(v, &c); else do_cmd(v, &c);
        any = TRUE;
    }
    if (any) virtq_notify_guest(d, q);
}

static const virtio_dev_ops_t k_scsi = {
    .name = "scsi", .device_id = VIRTIO_ID_SCSI, .pci_class = 0x0100,
    .features = 0,
    .nq = 3, .qmax = SCSI_QMAX, .cfg_size = 36,
    .cfg_read = vs_cfg_read,
    .notify = vs_notify,
    .reset = vs_reset,
};

EFI_STATUS topology_init(void);
void virtio_scsi_init(void)
{
    const setup_cfg_t *sc = setup_cfg_get();
    if (!sc || !setup_virtio_on(sc)) return;
    if (!topology_get()) (void)topology_init();
    const topology_t *t = topology_get();
    if (!t) return;
    BOOLEAN any = FALSE;
    /* §stor-ctl — the controller is fitted when a target the machine has (Storage Controllers ▶ VirtIO SCSI) holds a drive */
    int n = setup_virtio_scsi_count(sc);
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++)
        if (t->hdd[i].present && TOPO_POS_IS_VSCSI(t->hdd[i].ide) && TOPO_POS_VSCSI_INDEX(t->hdd[i].ide) < n) any = TRUE;
    for (UINTN i = 0; i < TOPO_MAX_CD; i++)
        if (t->cd[i].present && TOPO_POS_IS_VSCSI(t->cd[i].ide) && TOPO_POS_VSCSI_INDEX(t->cd[i].ide) < n) any = TRUE;
    if (!any || g_vs.dev) return;
    if (!g_buf) { g_buf = (UINT8 *)malloc(SCSI_REQ_MAX); if (!g_buf) return; }
    g_vs.dev = virtio_pci_add(&k_scsi, &g_vs);
    if (g_vs.dev)
        serial_printf("[virtio-scsi] PCI %x:%x.0\n", (UINT64)g_vs.dev->pci->bus, (UINT64)g_vs.dev->pci->dev);
}

void virtio_scsi_bind(int idx, struct emu_disk *d)
{
    if (idx < 0 || idx >= SCSI_TARGETS) return;
    if (!g_vs.dev) {
        serial_printf("[virtio-scsi] ★%s.%d is placed on virtio_scsi%d, but the controller was not created (VirtIO off · no PCI bus · "
                      "or no slot) — not seen\n", d && d->kind == EMU_DISK_CD ? "cd" : "hdd", (INT64)(d ? d->topo_index : -1),
                      (INT64)(idx + 1));
        return;
    }
    tgt_t *t = &g_vs.t[idx];
    t->disk = d;
    t->cd = d && d->kind == EMU_DISK_CD;
    serial_printf("[virtio-scsi] target %d: %s %u MB\n", (INT64)idx, t->cd ? "CD" : "HDD",
                  (UINT64)((tgt_blocks(t) * tgt_block(t)) >> 20));
}

void virtio_scsi_media_changed(int idx)
{
    if (idx >= 0 && idx < SCSI_TARGETS && g_vs.t[idx].cd) g_vs.t[idx].ua = TRUE;
}

struct pci_device *virtio_scsi_pci(void)
{
    return g_vs.dev ? g_vs.dev->pci : NULL;
}
