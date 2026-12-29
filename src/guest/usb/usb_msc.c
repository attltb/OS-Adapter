/*
 * USB mass storage — Bulk-Only Transport + a SCSI direct-access (disk) target.
 * DESIGN-P4-CLASS §3 U5.
 *
 * Reference: USB Mass Storage Class Bulk-Only Transport 1.0
 * (docs/ref/datasheets/USB-MSC-BulkOnly-1.0) — CBW/CSW §5, class requests §3,
 * the thirteen host/device cases §6.7; SCSI command set as SeaBIOS uses it
 * (third_party/seabios/src/hw/blockcmd.c) and as Windows' usbstor does.
 * Bochs usb_msc.cc / scsi_device.cc and QEMU dev-storage.c as shape references.
 *
 * ── 왜 SCSI 를 옮겨 오지 않았나 ────────────────────────────────────────
 * Bochs scsi_device.cc (1855 줄) 는 CD 까지 품고 Bochs 의 디스크 이미지 · 시크 타이머에
 * 묶여 있고, QEMU 판은 SCSI 버스 · 블록 층 (~6.4 천 줄 + AIO) 이다.  여기서 필요한 것은
 * 디스크 한 대를 보이는 열몇 개 명령이라, 우리 디스크 백엔드 (emu_disk · 이미지 풀 · 잠금 ·
 * 덧쓰기 · 호스트 디스크 패스스루) 위에 직접 짰다.  디스크는 토폴로지의 HDD 슬롯 —
 * 위치가 IDE 대신 USB 포트 (`usb_portN = storage` + `usb_portN_target`).
 *
 * 디스크 I/O 는 그 자리에서 (vCPU 의 프레임 타이머 안) 동기로 — 최대 64 섹터씩.  이미지
 * 파일은 페이지 캐시라 짧다.  장치가 토큰에 그 자리에서 답한다는 usb.h 의 약속과 같다.
 */

#include <pthread.h>
#include <string.h>
#include "guest/usb/usb_msc.h"
#include "guest/usb/usb_core.h"
#include "guest/disk/disk_internal.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/gtime.h"
#include "tools/tsc.h"
#include "config/setup_cfg.h"   /* SETUP_USB_PORTS */

#define MSC_PORTS        SETUP_USB_PORTS   /* P3b — the board's four · §7A E1 — the USB 2.0 card's four */
#define MSC_MPS          64              /* full-speed bulk max packet */
#define MSC_CHUNK_SECT   64              /* disk I/O unit (32 KB) */

#define ST_CBW      0
#define ST_DATA_IN  1
#define ST_DATA_OUT 2
#define ST_CSW      3

/* sense keys / ASC */
#define SK_NONE            0x00
#define SK_NOT_READY       0x02
#define SK_MEDIUM_ERROR    0x03
#define SK_ILLEGAL_REQUEST 0x05

typedef struct {
    usb_func_t  f;                       /* MUST be first */
    int         port;
    emu_disk_t *disk;

    UINT8   state;
    UINT32  tag, exp_len, done_len;      /* dCBWTag · dCBWDataTransferLength · bytes moved */
    UINT8   dir_in;                      /* CBW direction */
    UINT8   status;                      /* bCSWStatus being built */
    UINT8   sense_key, asc, ascq;

    /* data stage: either a small reply in buf, or a disk run */
    UINT8   buf[MSC_CHUNK_SECT * 512];
    UINT32  buf_len, buf_pos;
    UINT64  lba;                         /* next sector of a disk run */
    UINT32  sect_left;                   /* sectors still to read / to collect for writing */
    BOOLEAN disk_run, is_write;
    BOOLEAN want_flush;                  /* the command asks for everything on the disk: before its CSW */
    UINT64  wrote_at, dirty_at;          /* §usb-live — guest_now of the last / first write not pushed out yet (0 = none) */
} msc_dev_t;

/* §msc-async — the disk's side of a port: one thread, one request at a time.  The disk may be a real stick at 1 MB/s, and
 * the packets are answered on the vCPU: a read done there held the whole guest for its length (an old MP3 player on USB
 * 1.1: 0.1 s each, sound and mouse stopped with it).  Until the request is done the device answers NAK, as a slow stick
 * does.  Reads go one chunk ahead of the guest; a command's writes are on the disk before its CSW.
 * The thread touches only this struct.  op != NONE && !busy = finished, its result not taken yet. */
enum { IO_NONE, IO_READ, IO_WRITE, IO_FLUSH };
typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t  cv;
    BOOLEAN      up;                     /* the thread runs (else: done on the spot) */
    UINT8        op;
    BOOLEAN      drop;                   /* the command it was for is gone */
    volatile int busy;
    host_disk_t *hd;
    UINT64       lba;
    UINT32       n;
    EFI_STATUS   st;
    UINT8        buf[MSC_CHUNK_SECT * 512];
} msc_io_t;
static msc_io_t        g_io[MSC_PORTS];

static msc_dev_t       g_msc[MSC_PORTS];
static BOOLEAN         g_msc_on[MSC_PORTS];
static pthread_mutex_t msc_mtx = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------ */
/* Descriptors                                                          */
/* ------------------------------------------------------------------ */

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIAL1, STR_SERIAL2, STR_SERIAL3, STR_SERIAL4,
       STR_SERIAL5, STR_SERIAL6, STR_SERIAL7, STR_SERIAL8, STR_COUNT };
/* A BOT device must carry a serial number (BOT 1.0 §4.1.1 — 12+ hex digits);
 * one per port so two sticks are two devices to the host. */
static const char *const msc_strings[STR_COUNT] = {
    NULL, "OS Adapter", "OS Adapter USB Disk", "0SA000000001", "0SA000000002", "0SA000000003", "0SA000000004",
    "0SA000000005", "0SA000000006", "0SA000000007", "0SA000000008",
};

#define MSC_DEV_DESC(ser) { \
    18, 0x01, 0x10, 0x01, 0x00, 0x00, 0x00, MSC_MPS, \
    0x27, 0x06, 0x02, 0x00,  /* 0627:0002 */ \
    0x00, 0x01, STR_MANUFACTURER, STR_PRODUCT, (ser), 1 }
static const UINT8 msc_dev_desc[MSC_PORTS][18] = { MSC_DEV_DESC(STR_SERIAL1), MSC_DEV_DESC(STR_SERIAL2),
                                                   MSC_DEV_DESC(STR_SERIAL3), MSC_DEV_DESC(STR_SERIAL4),
                                                   MSC_DEV_DESC(STR_SERIAL5), MSC_DEV_DESC(STR_SERIAL6),
                                                   MSC_DEV_DESC(STR_SERIAL7), MSC_DEV_DESC(STR_SERIAL8) };

static const UINT8 msc_cfg_desc[32] = {
    9, 0x02, 32, 0, 1, 1, 0, 0x80 /* bus powered */, 50,
    9, 0x04, 0, 0, 2, 0x08 /* mass storage */, 0x06 /* SCSI transparent */, 0x50 /* BOT */, 0,
    7, 0x05, 0x81, 0x02 /* bulk */, MSC_MPS, 0, 0,     /* EP1 IN  */
    7, 0x05, 0x02, 0x02 /* bulk */, MSC_MPS, 0, 0,     /* EP2 OUT */
};

/* §usb-hs (§7A E3) — on the USB 2.0 card's ports the disk is a high-speed device: bcdUSB 2.00,
 * bulk max packet 512 at high speed (USB 2.0 §5.8.3 — the only legal value), 64 at full speed
 * (when a companion serves the port), and the device qualifier that says so. */
#define MSC_MPS_HS       512
static const UINT8 msc_cfg_desc_hs[32] = {
    9, 0x02, 32, 0, 1, 1, 0, 0x80, 50,
    9, 0x04, 0, 0, 2, 0x08, 0x06, 0x50, 0,
    7, 0x05, 0x81, 0x02, MSC_MPS_HS & 0xFF, MSC_MPS_HS >> 8, 0,
    7, 0x05, 0x02, 0x02, MSC_MPS_HS & 0xFF, MSC_MPS_HS >> 8, 0,
};
static const UINT8 msc_qualifier[10] = { 10, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 64, 1, 0 };
#define MSC_DEV_DESC_HS(ser) { \
    18, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 64, \
    0x27, 0x06, 0x02, 0x00, \
    0x00, 0x01, STR_MANUFACTURER, STR_PRODUCT, (ser), 1 }
static const UINT8 msc_dev_desc_hs[4][18] = { MSC_DEV_DESC_HS(STR_SERIAL5), MSC_DEV_DESC_HS(STR_SERIAL6),
                                              MSC_DEV_DESC_HS(STR_SERIAL7), MSC_DEV_DESC_HS(STR_SERIAL8) };

static UINT32 msc_mps(const msc_dev_t *m) { return m->f.dev.speed == USB_SPEED_HIGH ? MSC_MPS_HS : MSC_MPS; }

/* ------------------------------------------------------------------ */
/* SCSI                                                                 */
/* ------------------------------------------------------------------ */

static UINT64 capacity(const msc_dev_t *m) { return m->disk && m->disk->host ? m->disk->param.total_sectors : 0; }

static void sense(msc_dev_t *m, UINT8 key, UINT8 asc, UINT8 ascq)
{
    m->sense_key = key; m->asc = asc; m->ascq = ascq;
    if (key != SK_NONE) m->status = 1;           /* CHECK CONDITION → CSW «failed» */
}

static void be32(UINT8 *p, UINT32 v) { p[0] = (UINT8)(v >> 24); p[1] = (UINT8)(v >> 16); p[2] = (UINT8)(v >> 8); p[3] = (UINT8)v; }
static UINT32 rd32(const UINT8 *p) { return (UINT32)p[0] << 24 | (UINT32)p[1] << 16 | (UINT32)p[2] << 8 | p[3]; }

static void reply(msc_dev_t *m, const UINT8 *d, UINT32 n)
{
    if (n > sizeof(m->buf)) n = sizeof(m->buf);
    for (UINT32 i = 0; i < n; i++) m->buf[i] = d[i];
    m->buf_len = n; m->buf_pos = 0;
}

static BOOLEAN medium_ok(msc_dev_t *m)
{
    if (capacity(m)) return TRUE;
    sense(m, SK_NOT_READY, 0x3A, 0x00);            /* MEDIUM NOT PRESENT */
    return FALSE;
}

static void io_do(msc_io_t *io)
{
    io->st = io->op == IO_READ  ? host_disk_read_own(io->hd, io->lba, io->n, io->buf)
           : io->op == IO_WRITE ? host_disk_write_own(io->hd, io->lba, io->n, io->buf) : host_disk_flush_own(io->hd);
}

static void *io_thread(void *arg)
{
    msc_io_t *io = (msc_io_t *)arg;
    pthread_mutex_lock(&io->mtx);
    for (;;) {
        while (!io->busy) pthread_cond_wait(&io->cv, &io->mtx);
        pthread_mutex_unlock(&io->mtx);
        io_do(io);
        pthread_mutex_lock(&io->mtx);
        __atomic_store_n(&io->busy, 0, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&io->cv);
    }
    return NULL;
}

static BOOLEAN io_busy(const msc_io_t *io) { return __atomic_load_n(&io->busy, __ATOMIC_ACQUIRE) != 0; }

static void io_wait(msc_io_t *io)
{
    if (!io_busy(io)) return;
    pthread_mutex_lock(&io->mtx);
    while (io->busy) pthread_cond_wait(&io->cv, &io->mtx);
    pthread_mutex_unlock(&io->mtx);
}

/* Only with op == IO_NONE.  A write's data is in io->buf already. */
static void io_start(msc_dev_t *m, UINT8 op, UINT64 lba, UINT32 n)
{
    msc_io_t *io = &g_io[m->port];
    io->op = op; io->drop = FALSE; io->hd = m->disk ? m->disk->host : NULL; io->lba = lba; io->n = n;
    if (!io->up) { io_do(io); return; }
    pthread_mutex_lock(&io->mtx);
    io->busy = 1;
    pthread_cond_broadcast(&io->cv);
    pthread_mutex_unlock(&io->mtx);
}

/* Takes the result of a finished write or flush, and of anything given up.  TRUE = free for the next request. */
static BOOLEAN io_settle(msc_dev_t *m)
{
    msc_io_t *io = &g_io[m->port];
    if (io->op == IO_NONE) return TRUE;
    if (io_busy(io) || (io->op == IO_READ && !io->drop)) return FALSE;
    if (io->op == IO_WRITE) {
        m->wrote_at = guest_now();
        if (!m->dirty_at) m->dirty_at = m->wrote_at;
    }
    if (io->op != IO_READ && !io->drop && EFI_ERROR(io->st)) sense(m, SK_MEDIUM_ERROR, 0x0C, 0x00);   /* WRITE ERROR */
    io->op = IO_NONE; io->drop = FALSE;
    return TRUE;
}

static void io_giveup(msc_dev_t *m) { if (g_io[m->port].op != IO_NONE) { g_io[m->port].drop = TRUE; (void)io_settle(m); } }

static void read_ahead(msc_dev_t *m)
{
    if (m->disk_run && !m->is_write && m->sect_left && io_settle(m))
        io_start(m, IO_READ, m->lba, m->sect_left < MSC_CHUNK_SECT ? m->sect_left : MSC_CHUNK_SECT);
}

static void disk_run_start(msc_dev_t *m, UINT64 lba, UINT32 count, BOOLEAN write)
{
    if (!medium_ok(m)) return;
    if (lba + count > capacity(m)) { sense(m, SK_ILLEGAL_REQUEST, 0x21, 0x00); return; }  /* LBA OUT OF RANGE */
    m->disk_run = TRUE; m->is_write = write;
    m->lba = lba; m->sect_left = count;
    m->buf_len = m->buf_pos = 0;
    read_ahead(m);
}

static void scsi_command(msc_dev_t *m, const UINT8 *cb)
{
    UINT8 r[64];
    for (int i = 0; i < 64; i++) r[i] = 0;
    io_giveup(m);
    m->status = 0;
    m->buf_len = m->buf_pos = 0;
    m->disk_run = m->want_flush = FALSE;
    UINT8 op = cb[0];
    if (op != 0x03) { m->sense_key = SK_NONE; m->asc = m->ascq = 0; }   /* REQUEST SENSE reads the last one */

    switch (op) {
    case 0x00:                                     /* TEST UNIT READY */
        medium_ok(m);
        break;
    case 0x03: {                                   /* REQUEST SENSE — fixed format */
        r[0] = 0x70; r[2] = m->sense_key; r[7] = 10; r[12] = m->asc; r[13] = m->ascq;
        reply(m, r, 18);
        m->sense_key = SK_NONE; m->asc = m->ascq = 0;
        break;
    }
    case 0x12:                                     /* INQUIRY */
        if (cb[1] & 1) {                           /* EVPD */
            if (cb[2] == 0x00) {                   /* supported pages: 00, 80 */
                r[1] = 0x00; r[3] = 2; r[4] = 0x00; r[5] = 0x80;
                reply(m, r, 6);
            } else if (cb[2] == 0x80) {            /* unit serial number */
                const char *sn = msc_strings[STR_SERIAL1 + m->port];
                r[1] = 0x80; int n = 0;
                for (; sn[n]; n++) r[4 + n] = (UINT8)sn[n];
                r[3] = (UINT8)n;
                reply(m, r, (UINT32)(4 + n));
            } else sense(m, SK_ILLEGAL_REQUEST, 0x24, 0x00);
            break;
        }
        r[0] = 0x00;                               /* direct-access block device */
        r[1] = 0x80;                               /* removable medium (a USB stick) */
        r[2] = 0x02;                               /* SCSI-2 */
        r[3] = 0x02;                               /* response format */
        r[4] = 31;                                 /* additional length */
        { const char *v = "OSAdaptrUSB Disk        1.00";   /* 8 vendor · 16 product · 4 revision */
          for (int i = 0; i < 28; i++) r[8 + i] = (UINT8)v[i]; }
        reply(m, r, 36);
        break;
    case 0x1A: case 0x5A: {                        /* MODE SENSE(6) / (10) — header only, not write protected */
        if (op == 0x1A) { r[0] = 3; reply(m, r, 4); }
        else            { r[1] = 6; reply(m, r, 8); }
        break;
    }
    case 0x1B: case 0x35: case 0x91:               /* START STOP · SYNC CACHE(10/16) */
        /* §usb-live — «safe to remove»: answered when the disk really has it all */
        m->want_flush = m->disk && m->disk->host && !m->disk->host->is_guest_image && (m->dirty_at || g_io[m->port].op != IO_NONE);
        break;
    case 0x1E: case 0x2F:                          /* PREVENT ALLOW · VERIFY */
        break;
    case 0x23: {                                   /* READ FORMAT CAPACITIES */
        if (!medium_ok(m)) break;
        UINT64 n = capacity(m);
        r[3] = 8;
        be32(r + 4, n > 0xFFFFFFFFull ? 0xFFFFFFFFu : (UINT32)n);
        r[8] = 0x02;                               /* formatted media */
        r[10] = 0x02;                              /* block length 512 */
        reply(m, r, 12);
        break;
    }
    case 0x25: {                                   /* READ CAPACITY(10) */
        if (!medium_ok(m)) break;
        UINT64 last = capacity(m) - 1;
        be32(r, last > 0xFFFFFFFEull ? 0xFFFFFFFFu : (UINT32)last);
        be32(r + 4, 512);
        reply(m, r, 8);
        break;
    }
    case 0x9E:                                     /* SERVICE ACTION IN(16) */
        if ((cb[1] & 0x1F) != 0x10) { sense(m, SK_ILLEGAL_REQUEST, 0x24, 0x00); break; }
        if (!medium_ok(m)) break;
        { UINT64 last = capacity(m) - 1;
          be32(r, (UINT32)(last >> 32)); be32(r + 4, (UINT32)last); be32(r + 8, 512);
          reply(m, r, 32); }
        break;
    case 0xA0:                                     /* REPORT LUNS — LUN 0 only */
        r[3] = 8;
        reply(m, r, 16);
        break;
    case 0x08: case 0x0A: {                        /* READ(6) / WRITE(6) */
        UINT32 lba = ((UINT32)(cb[1] & 0x1F) << 16) | (UINT32)cb[2] << 8 | cb[3];
        UINT32 n = cb[4] ? cb[4] : 256;
        disk_run_start(m, lba, n, op == 0x0A);
        break;
    }
    case 0x28: case 0x2A:                          /* READ(10) / WRITE(10) */
        disk_run_start(m, rd32(cb + 2), (UINT32)cb[7] << 8 | cb[8], op == 0x2A);
        break;
    case 0xA8: case 0xAA:                          /* READ(12) / WRITE(12) */
        disk_run_start(m, rd32(cb + 2), rd32(cb + 6), op == 0xAA);
        break;
    case 0x88: case 0x8A:                          /* READ(16) / WRITE(16) */
        disk_run_start(m, (UINT64)rd32(cb + 2) << 32 | rd32(cb + 6), rd32(cb + 10), op == 0x8A);
        break;
    default:
        sense(m, SK_ILLEGAL_REQUEST, 0x20, 0x00);  /* INVALID COMMAND OPERATION CODE */
        break;
    }
    debug_printf(DBG_CLS_USB, "[%a] SCSI %x → status %d sense %x/%x reply %d run %d\n", m->f.name,
                 (UINT64)op, (INT64)m->status, (UINT64)m->sense_key, (UINT64)m->asc,
                 (INT64)m->buf_len, (INT64)(m->disk_run ? (INT64)m->sect_left : -1));
}

/* ------------------------------------------------------------------ */
/* Bulk-Only Transport                                                  */
/* ------------------------------------------------------------------ */

static void go_csw(msc_dev_t *m) { m->state = ST_CSW; }

static void on_cbw(msc_dev_t *m, usb_packet_t *p)
{
    const UINT8 *c = p->buf;
    UINT32 sig = (UINT32)c[0] | (UINT32)c[1] << 8 | (UINT32)c[2] << 16 | (UINT32)c[3] << 24;
    if (p->len != 31 || sig != 0x43425355u) {     /* not a valid CBW (§6.6.1): stall both pipes */
        m->f.halt_in  |= 1u << 1;
        m->f.halt_out |= 1u << 2;
        p->status = USB_RET_STALL;
        return;
    }
    m->tag     = (UINT32)c[4] | (UINT32)c[5] << 8 | (UINT32)c[6] << 16 | (UINT32)c[7] << 24;
    m->exp_len = (UINT32)c[8] | (UINT32)c[9] << 8 | (UINT32)c[10] << 16 | (UINT32)c[11] << 24;
    m->dir_in  = (c[12] & 0x80) != 0;
    m->done_len = 0;
    if ((c[13] & 0x0F) != 0) {                     /* only LUN 0 */
        m->status = 1; sense(m, SK_ILLEGAL_REQUEST, 0x25, 0x00);
        m->buf_len = 0; m->disk_run = FALSE;
    } else {
        scsi_command(m, c + 15);
    }
    if (m->exp_len == 0) go_csw(m);
    else m->state = m->dir_in ? ST_DATA_IN : ST_DATA_OUT;
}

/* Next bytes of the IN data stage into p (a disk run refills buf from the
 * disk).  When the device has less than the host asked for (Hi > Di, BOT
 * §6.7.2) the stage ends with a short packet — a zero-length one if the data
 * ran out exactly on a packet boundary — and the CSW residue says the rest. */
static void data_in(msc_dev_t *m, usb_packet_t *p)
{
    UINT32 mps = msc_mps(m);
    UINT32 want = p->len < mps ? p->len : mps;
    UINT32 left = m->exp_len - m->done_len;
    if (want > left) want = left;
    if (m->buf_pos >= m->buf_len && m->disk_run && m->sect_left && !m->is_write) {
        msc_io_t *io = &g_io[m->port];
        read_ahead(m);
        if (io->op != IO_READ || io->drop || io_busy(io)) { p->status = USB_RET_NAK; return; }
        const UINT32 n = io->n;
        if (EFI_ERROR(io->st)) {
            sense(m, SK_MEDIUM_ERROR, 0x11, 0x00);   /* UNRECOVERED READ ERROR */
            memset(m->buf, 0, n * 512);
        } else memcpy(m->buf, io->buf, n * 512);
        io->op = IO_NONE;
        m->lba += n; m->sect_left -= n;
        m->buf_len = n * 512; m->buf_pos = 0;
        read_ahead(m);
    }
    UINT32 have = m->buf_len - m->buf_pos;
    UINT32 n = want < have ? want : have;
    for (UINT32 i = 0; i < n; i++) p->buf[i] = m->buf[m->buf_pos + i];
    m->buf_pos += n;
    m->done_len += n;
    p->actual = (UINT16)n;
    if (m->done_len >= m->exp_len || n < mps) go_csw(m);   /* all of Hi, or a short packet */
}

static void data_out(msc_dev_t *m, usb_packet_t *p)
{
    UINT32 n = p->len;
    UINT32 left = m->exp_len - m->done_len;
    if (n > left) n = left;
    if (m->disk_run && m->is_write && m->sect_left) {
        const UINT32 will = (m->buf_len + n) / 512;
        if (will && (will >= MSC_CHUNK_SECT || will >= m->sect_left) && !io_settle(m)) { p->status = USB_RET_NAK; return; }
        for (UINT32 i = 0; i < n && m->buf_len < sizeof(m->buf); i++) m->buf[m->buf_len++] = p->buf[i];
        UINT32 whole = m->buf_len / 512;
        if (whole && (whole >= MSC_CHUNK_SECT || whole >= m->sect_left)) {
            if (whole > m->sect_left) whole = m->sect_left;
            memcpy(g_io[m->port].buf, m->buf, whole * 512);
            io_start(m, IO_WRITE, m->lba, whole);
            m->lba += whole; m->sect_left -= whole;
            UINT32 rest = m->buf_len - whole * 512;
            for (UINT32 i = 0; i < rest; i++) m->buf[i] = m->buf[whole * 512 + i];
            m->buf_len = rest;
        }
    }                                              /* else: data the command does not take — dropped (Ho > Do) */
    m->done_len += n;
    p->actual = (UINT16)n;
    if (m->done_len >= m->exp_len) go_csw(m);
}

static void send_csw(msc_dev_t *m, usb_packet_t *p)
{
    if (p->len < 13) { p->status = USB_RET_STALL; return; }
    msc_io_t *io = &g_io[m->port];
    if (io->op == IO_READ) io_giveup(m);             /* the host asked for less than the command reads */
    if ((m->want_flush || (io->op != IO_NONE && !io->drop)) && !io_settle(m)) { p->status = USB_RET_NAK; return; }
    if (m->want_flush) {
        m->want_flush = FALSE; m->dirty_at = 0;
        io_start(m, IO_FLUSH, 0, 0);
        if (!io_settle(m)) { p->status = USB_RET_NAK; return; }
    }
    UINT32 residue = m->exp_len - m->done_len;
    UINT8 *c = p->buf;
    c[0] = 'U'; c[1] = 'S'; c[2] = 'B'; c[3] = 'S';
    c[4] = (UINT8)m->tag; c[5] = (UINT8)(m->tag >> 8); c[6] = (UINT8)(m->tag >> 16); c[7] = (UINT8)(m->tag >> 24);
    c[8] = (UINT8)residue; c[9] = (UINT8)(residue >> 8); c[10] = (UINT8)(residue >> 16); c[11] = (UINT8)(residue >> 24);
    c[12] = m->status;
    p->actual = 13;
    m->state = ST_CBW;
}

static void msc_data(usb_func_t *f, usb_packet_t *p)
{
    msc_dev_t *m = (msc_dev_t *)f;
    if (p->pid == USB_TOKEN_OUT && p->ep == 2) {
        if (m->state == ST_CBW)           on_cbw(m, p);
        else if (m->state == ST_DATA_OUT) data_out(m, p);
        else p->status = USB_RET_STALL;          /* OUT where the device expects IN (§6.7 phase error) */
        return;
    }
    if (p->pid == USB_TOKEN_IN && p->ep == 1) {
        if (m->state == ST_DATA_IN)  { data_in(m, p); return; }
        if (m->state == ST_DATA_OUT) { p->status = USB_RET_STALL; return; }
        if (m->state == ST_CSW)      { send_csw(m, p); return; }
        p->status = USB_RET_NAK;                  /* nothing to send before a CBW */
        return;
    }
    p->status = USB_RET_STALL;
}

static int msc_control(usb_func_t *f, int request, int value, int index, int length, UINT8 *data)
{
    msc_dev_t *m = (msc_dev_t *)f;
    (void)value; (void)index; (void)length;
    switch (request) {
    case ClassInterfaceOutRequest | 0xFF:          /* Bulk-Only Mass Storage Reset (§3.1) */
        io_giveup(m);
        m->state = ST_CBW;
        return 0;
    case ClassInterfaceRequest | 0xFE:             /* Get Max LUN (§3.2) */
        data[0] = 0;
        return 1;
    default:
        return -1;
    }
}

static void msc_reset(usb_func_t *f)
{
    msc_dev_t *m = (msc_dev_t *)f;
    io_giveup(m);
    m->want_flush = FALSE;
    m->state = ST_CBW;
    m->sense_key = SK_NONE; m->asc = m->ascq = 0;
    m->disk_run = FALSE; m->buf_len = m->buf_pos = 0;
}

/* One lock for both ports: the frame timer (vCPU) is the only caller today,
 * but the binding can come from a disk reload. */
static void (*core_handle_packet)(usb_device_t *, usb_packet_t *);
static void (*core_reset)(usb_device_t *);
static void msc_packet_locked(usb_device_t *d, usb_packet_t *p)
{
    pthread_mutex_lock(&msc_mtx); core_handle_packet(d, p); pthread_mutex_unlock(&msc_mtx);
}
static void msc_reset_locked(usb_device_t *d)
{
    pthread_mutex_lock(&msc_mtx); core_reset(d); pthread_mutex_unlock(&msc_mtx);
}

/* ------------------------------------------------------------------ */
/* Snapshot (§usb-snap U6) — core state (EP0 machine included) + the whole
 * transport: the stage, the CBW being served (tag · expected length · bytes
 * moved · direction · status being built), the sense data, and the data stage
 * with its buffer — a reply, a read chunk not yet sent, or write data not yet
 * on the disk.  A save between two bulk packets of a command resumes on the
 * next packet.  The disk contents travel with the disk, not here.
 *
 * A pre-U6 payload (MSC_SNAP_BYTES_V1) carried only the sense data: the load
 * puts the transport back to «waiting for a CBW», and a host caught in a data
 * stage recovers by BOT reset (§5.3.4). */
#define MSC_HDR           64
#define MSC_SNAP_BYTES_V1 (USB_FUNC_SNAP_BYTES_V1 + 8)
#define MSC_SNAP_BYTES    (USB_FUNC_SNAP_BYTES + MSC_HDR + MSC_CHUNK_SECT * 512)

static void put32(UINT8 *p, UINT32 v) { p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); p[2] = (UINT8)(v >> 16); p[3] = (UINT8)(v >> 24); }
static UINT32 get32(const UINT8 *p) { return (UINT32)p[0] | (UINT32)p[1] << 8 | (UINT32)p[2] << 16 | (UINT32)p[3] << 24; }

static UINT32 msc_snap_size(void) { return MSC_SNAP_BYTES; }
static void msc_snap_save_port(int i, void *b)
{
    UINT8 *o = (UINT8 *)b;
    msc_dev_t *m = &g_msc[i];
    pthread_mutex_lock(&msc_mtx);
    io_wait(&g_io[i]);                               /* what is being written is on the disk; a chunk read ahead is not saved */
    (void)io_settle(m);
    usb_func_snap_save(&m->f, o);
    UINT8 *h = o + USB_FUNC_SNAP_BYTES;
    for (int k = 0; k < MSC_HDR; k++) h[k] = 0;
    h[0] = m->state; h[1] = m->dir_in; h[2] = m->status;
    h[3] = m->sense_key; h[4] = m->asc; h[5] = m->ascq;
    h[6] = m->disk_run ? 1 : 0; h[7] = m->is_write ? 1 : 0;
    put32(h + 8, m->tag); put32(h + 12, m->exp_len); put32(h + 16, m->done_len);
    put32(h + 20, m->buf_len); put32(h + 24, m->buf_pos); put32(h + 28, m->sect_left);
    put32(h + 32, (UINT32)m->lba); put32(h + 36, (UINT32)(m->lba >> 32));
    for (UINT32 k = 0; k < sizeof(m->buf); k++) h[MSC_HDR + k] = m->buf[k];
    pthread_mutex_unlock(&msc_mtx);
}
static EFI_STATUS msc_snap_load_port(int i, const void *b, UINT32 n)
{
    BOOLEAN v1 = n == MSC_SNAP_BYTES_V1;
    if (!v1 && n != MSC_SNAP_BYTES) return EFI_COMPROMISED_DATA;
    const UINT8 *in = (const UINT8 *)b;
    msc_dev_t *m = &g_msc[i];
    pthread_mutex_lock(&msc_mtx);
    io_wait(&g_io[i]);
    usb_func_snap_load(&m->f, in, v1);
    msc_reset(&m->f);
    const UINT8 *h = in + (v1 ? USB_FUNC_SNAP_BYTES_V1 : USB_FUNC_SNAP_BYTES);
    m->sense_key = v1 ? h[0] : h[3];
    m->asc       = v1 ? h[1] : h[4];
    m->ascq      = v1 ? h[2] : h[5];
    if (!v1) {
        UINT32 buf_len = get32(h + 20), buf_pos = get32(h + 24);
        BOOLEAN ok = h[0] <= ST_CSW && buf_len <= sizeof(m->buf) && buf_pos <= buf_len
                  && (!h[6] || capacity(m));         /* a disk run needs the disk bound */
        if (ok) {
            m->state = h[0]; m->dir_in = h[1]; m->status = h[2];
            m->disk_run = h[6] != 0; m->is_write = h[7] != 0;
            m->tag = get32(h + 8); m->exp_len = get32(h + 12); m->done_len = get32(h + 16);
            m->buf_len = buf_len; m->buf_pos = buf_pos; m->sect_left = get32(h + 28);
            m->lba = (UINT64)get32(h + 32) | (UINT64)get32(h + 36) << 32;
            for (UINT32 k = 0; k < sizeof(m->buf); k++) m->buf[k] = h[MSC_HDR + k];
        }
        serial_printf("[usb-msc] port %d snap load: stage=%d%s · %u/%u bytes · ep0=%d%s\n",
                      (INT64)(i + 1), (INT64)m->state, m->disk_run ? (m->is_write ? " (write run)" : " (read run)") : "",
                      (UINT64)m->done_len, (UINT64)m->exp_len, (INT64)m->f.setup_state,
                      ok ? "" : " — damaged, back to «waiting for a CBW»");
    }
    pthread_mutex_unlock(&msc_mtx);
    return EFI_SUCCESS;
}
#define MSC_SNAP_FN(i) \
    static void msc##i##_save(void *b) { msc_snap_save_port(i, b); } \
    static EFI_STATUS msc##i##_load(const void *b, UINT32 n) { return msc_snap_load_port(i, b, n); }
MSC_SNAP_FN(0) MSC_SNAP_FN(1) MSC_SNAP_FN(2) MSC_SNAP_FN(3) MSC_SNAP_FN(4) MSC_SNAP_FN(5) MSC_SNAP_FN(6) MSC_SNAP_FN(7)
#define MSC_SNAP_OPS(i, nm, mg) { .name = nm, .magic = mg, .version = 1, \
                                 .size = msc_snap_size, .save = msc##i##_save, .load = msc##i##_load }
static snapshot_device_ops_t msc_snap_ops[MSC_PORTS] = {
    MSC_SNAP_OPS(0, "usb_msc1", 0x31534D55U /* 'UMS1' */),
    MSC_SNAP_OPS(1, "usb_msc2", 0x32534D55U /* 'UMS2' */),
    MSC_SNAP_OPS(2, "usb_msc3", 0x33534D55U /* 'UMS3' */),
    MSC_SNAP_OPS(3, "usb_msc4", 0x34534D55U /* 'UMS4' */),
    MSC_SNAP_OPS(4, "usb_msc5", 0x35534D55U /* 'UMS5' */),
    MSC_SNAP_OPS(5, "usb_msc6", 0x36534D55U /* 'UMS6' */),
    MSC_SNAP_OPS(6, "usb_msc7", 0x37534D55U /* 'UMS7' */),
    MSC_SNAP_OPS(7, "usb_msc8", 0x38534D55U /* 'UMS8' */),
};

/* ------------------------------------------------------------------ */
/* Public                                                               */
/* ------------------------------------------------------------------ */

usb_device_t *usb_msc_device(int port)
{
    if (port < 0 || port >= MSC_PORTS) return NULL;
    msc_dev_t *m = &g_msc[port];
    if (!g_msc_on[port]) {
        m->port = port;
        usb_func_t *f = &m->f;
        static const char *const nm[MSC_PORTS] = { "usb-disk1", "usb-disk2", "usb-disk3", "usb-disk4",
                                                   "usb-disk5", "usb-disk6", "usb-disk7", "usb-disk8" };
        f->name     = nm[port];
        f->dev_desc = msc_dev_desc[port];
        f->cfg_desc = msc_cfg_desc;
        f->strings  = msc_strings;
        f->nstrings = STR_COUNT;
        f->handle_control = msc_control;
        f->handle_data    = msc_data;
        f->on_reset       = msc_reset;
        usb_func_init(f, USB_SPEED_FULL);
        if (port >= 4) {                           /* §usb-hs — the USB 2.0 card's ports (Setup 5-8) */
            f->dev_desc = msc_dev_desc_hs[port - 4];
            f->cfg_desc_hs = msc_cfg_desc_hs;
            f->qualifier = msc_qualifier;
            f->dev.hs_capable = 1;
        }
        m->dirty_at = 0;
        core_handle_packet = f->dev.handle_packet;
        core_reset         = f->dev.reset;
        f->dev.handle_packet = msc_packet_locked;
        f->dev.reset         = msc_reset_locked;
        snapshot_register(&msc_snap_ops[port]);
        g_msc_on[port] = TRUE;
    }
    return &m->f.dev;
}

void usb_msc_bind(int port, emu_disk_t *d)
{
    if (port < 0 || port >= MSC_PORTS) return;
    pthread_mutex_lock(&msc_mtx);
    io_wait(&g_io[port]);
    g_msc[port].port = port;
    io_giveup(&g_msc[port]);
    g_msc[port].disk = d;
    pthread_mutex_unlock(&msc_mtx);
    if (d) serial_printf("[usb-msc] port %d: hdd.%d · %d MB\n", (INT64)(port + 1), (INT64)d->topo_index,
                         (INT64)(d->param.total_sectors / 2048));
}

void usb_msc_remove(int port)
{
    if (port < 0 || port >= MSC_PORTS || !g_msc_on[port]) return;
    snapshot_unregister(&msc_snap_ops[port]);
    g_msc_on[port] = FALSE;
}

/* Before the guest runs (no thread can be made from inside the ring-0 VM — §usb-live). */
void usb_msc_start(void)
{
    for (int i = 0; i < MSC_PORTS; i++) {
        msc_io_t *io = &g_io[i];
        pthread_t t;
        if (io->up) continue;
        pthread_mutex_init(&io->mtx, NULL); pthread_cond_init(&io->cv, NULL);
        if (pthread_create(&t, NULL, io_thread, io)) { serial_print("[usb-msc] no thread: the disk is read on the vCPU\n"); return; }
        pthread_detach(t);
        io->up = TRUE;
    }
}

/* The write under way is on the disk (disk_pool_close_all: the image's size and time are final). */
void usb_msc_drain(void) { for (int i = 0; i < MSC_PORTS; i++) if (g_io[i].up) io_wait(&g_io[i]); }

BOOLEAN usb_msc_flush_due(int port)
{
    msc_dev_t *m = &g_msc[port];
    UINT64 now = guest_now();
    return m->dirty_at && (now - m->wrote_at >= 100000ull * tsc_per_us || now - m->dirty_at >= 1000000ull * tsc_per_us);
}

void usb_msc_flushing(int port) { g_msc[port].dirty_at = 0;
}
