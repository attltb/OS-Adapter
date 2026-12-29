/*
 * EHCI host controller — registers, root ports with companion routing, frame
 * index, and the periodic / asynchronous schedules (DESIGN-P4-CLASS §7A · E2).
 *
 * Reference: Intel EHCI Specification rev 1.0 (2002-03-12) — §2.3 registers,
 * §4.2 port routing, §3.5-3.6 qTD/QH, §4.10 the queue-head walk.  Independent
 * axis: QEMU hw/usb/hcd-ehci.c (MIT) — ehci_port_write / handle_port_owner_write /
 * ehci_opreg_write are its shape here.
 *
 * ── 동기 장치 · 단순한 엔진 ───────────────────────────────────────────────
 * QEMU 의 EHCI 는 장치가 비동기로 답할 수 있어 큐마다 패킷 상태기계를 둔다
 * (EHCIQueue · EHCIPacket · fetch/execute/writeback 상태).  우리 장치는 토큰에
 * 그 자리에서 답한다 (usb.h — UHCI 와 같은 계약 · 실물 패스스루도 답이 올 때까지 NAK).  그래서 엔진은 스펙 §4.10 의
 * 걷기를 그대로 한 번에 한다: QH 의 overlay 가 Active 면 실행하고, 아니면 다음
 * qTD 를 overlay 로 싣는다 — NAK 이면 그 QH 는 다음 틱으로.
 *
 * ── 포트 소유 (§4.2) ────────────────────────────────────────────────────
 * CONFIGFLAG = 0 이면 모든 포트가 보조 (UHCI) 것이다 (PortOwner = 1) — BIOS ·
 * EHCI 를 모르는 OS 는 이 상태로 USB 1.1 만 쓴다.  드라이버가 CF = 1 을 쓰면 포트가
 * EHCI 로 온다.  고속 장치는 포트 리셋 끝에 Enabled 가 되고, 저속·전속 장치는
 * Enabled 가 안 되어 드라이버가 PortOwner = 1 로 보조에게 넘긴다 — 그때 장치를
 * 보조의 루트 포트에 다시 꽂는다 (QEMU handle_port_owner_write 와 같다).
 *
 * FRINDEX 는 G 시계가 센다 (UHCI FRNUM 과 같은 꼴 · 125 µs 마이크로프레임).
 * 스케줄 타이머는 1 ms — 주기 목록은 프레임마다 한 번 걷는다 (S-mask 의 어느
 * 마이크로프레임이든 그 프레임에 한 번: 1 ms 보다 촘촘한 고속 인터럽트 끝점은
 * 덜 불린다).  iTD (고속 등시 · §usb-iso) 는 그 프레임의 8 트랜잭션을 한꺼번에 한다.
 * siTD (고속 허브 뒤의 전속 등시) 는 건너뛴다 — 게스트의 고속 허브가 없다.
 */

#include "guest/usb/ehci.h"
#include <string.h>
#include <stdlib.h>   /* getenv — EHCI_TRACE */
#include "guest/command.h"   /* mem_read* / mem_write* — DMA */
#include "guest/mmio.h"
#include "guest/pci/pci_irq.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/timer.h"
#include "tools/gtime.h"
#include "tools/tsc.h"

#define EHCI_MAX_INSTANCES 1
static ehci_t g_ehci[EHCI_MAX_INSTANCES];
static int    g_trace;      /* EHCI_TRACE — armed when the OS first moves the BAR (after the firmware) */
static UINTN  g_ehci_count;

/* USBCMD */
#define CMD_RS      0x00000001u
#define CMD_HCRESET 0x00000002u
#define CMD_FLS     0x0000000Cu
#define CMD_PSE     0x00000010u
#define CMD_ASE     0x00000020u
#define CMD_IAAD    0x00000040u
#define CMD_LHCR    0x00000080u
#define CMD_ITC_DEF 0x00080000u      /* interrupt threshold 8 µframes (reset value) */
/* USBSTS */
#define STS_USBINT  0x0001u
#define STS_ERRINT  0x0002u
#define STS_PCD     0x0004u
#define STS_FLR     0x0008u
#define STS_HSE     0x0010u
#define STS_IAA     0x0020u
#define STS_HALT    0x1000u
#define STS_RECL    0x2000u
#define STS_PSS     0x4000u
#define STS_ASS     0x8000u
#define STS_W1C     0x003Fu
/* PORTSC */
#define PS_CCS      0x00000001u
#define PS_CSC      0x00000002u
#define PS_PED      0x00000004u
#define PS_PEDC     0x00000008u
#define PS_OCA      0x00000010u
#define PS_OCC      0x00000020u
#define PS_FPR      0x00000040u
#define PS_SUSP     0x00000080u
#define PS_PR       0x00000100u
#define PS_LS_K     0x00000400u      /* line status 01b = K-state: a low-speed device (§2.3.9) */
#define PS_LS_MASK  0x00000C00u
#define PS_PP       0x00001000u
#define PS_PO       0x00002000u
#define PS_W1C      (PS_CSC | PS_PEDC | PS_OCC)
/* the bits software may write (besides W1C and PED-clear): FPR SUSP PR PO PIC PTC WK* (PP is RO: PPC = 0) */
#define PS_RW       (PS_FPR | PS_SUSP | PS_PR | 0x0000C000u | 0x000F0000u | 0x00700000u)

static void ehci_timer_stop(ehci_t *e);
static void ehci_timer_start(ehci_t *e);
static void ehci_timer_urgency(ehci_t *e);

/* ================================================================== */
/* Interrupt                                                           */
/* ================================================================== */

static void ehci_irq_refresh(ehci_t *e)
{
    BOOLEAN lv = (e->usbsts & e->usbintr & STS_W1C) != 0;
    if (lv == e->irq_level) return;
    e->irq_level = lv;
    debug_printf(DBG_CLS_USB, "[%a] IRQ %a (STS=%x INTR=%x)\n", e->name, lv ? "up" : "down",
                 (UINT64)e->usbsts, (UINT64)e->usbintr);
    pci_irq_set_level(e->pci, e->irq_pin, lv);
}

static void ehci_raise(ehci_t *e, UINT32 bits)
{
    e->usbsts |= bits;
    ehci_irq_refresh(e);
}

/* ================================================================== */
/* Frame index (§ehci-frindex)                                          */
/* ================================================================== */

static BOOLEAN ehci_running(const ehci_t *e) { return (e->usbcmd & CMD_RS) != 0; }

static UINT32 ehci_frindex_now(const ehci_t *e)
{
    if (!ehci_running(e)) return e->fi_base & 0x3FFF;
    UINT64 t125 = tsc_per_us * 125u;
    UINT64 uf = t125 ? (guest_now() - e->fi_t0) / t125 : 0;
    return (UINT32)((e->fi_base + uf) & 0x3FFF);
}

/* ================================================================== */
/* Root ports and their routing (§4.2)                                  */
/* ================================================================== */

static BOOLEAN ehci_port_ours(const ehci_t *e, int n) { return !(e->portsc[n] & PS_PO); }

/* The device shows up on whichever side owns the port now. */
static void port_connect(ehci_t *e, int n)
{
    usb_device_t *d = e->port_dev[n];
    if (!d) return;
    if (!ehci_port_ours(e, n)) {
        if (d->hs_capable) d->speed = USB_SPEED_FULL;   /* §usb-hs — no chirp on a companion's port */
        if (e->cc[n]) uhci_attach(e->cc[n], e->cc_port[n], d);
        return;
    }
    if (d->reset) d->reset(d);
    e->portsc[n] |= PS_CCS | PS_CSC;
    e->portsc[n] = (e->portsc[n] & ~PS_LS_MASK) | (d->speed == USB_SPEED_LOW ? PS_LS_K : 0);
    ehci_raise(e, STS_PCD);
}

static void port_disconnect(ehci_t *e, int n)
{
    if (!ehci_port_ours(e, n)) {
        if (e->cc[n]) uhci_detach(e->cc[n], e->cc_port[n]);
        return;
    }
    if (!e->port_dev[n] && !(e->portsc[n] & PS_CCS)) return;
    if (e->portsc[n] & PS_CCS) e->portsc[n] |= PS_CSC;
    if (e->portsc[n] & PS_PED) e->portsc[n] |= PS_PEDC;
    e->portsc[n] &= ~(PS_CCS | PS_PED | PS_SUSP | PS_LS_MASK);
    ehci_raise(e, STS_PCD);
}

/* QEMU handle_port_owner_write: the device leaves one side and arrives on the other. */
static void port_set_owner(ehci_t *e, int n, BOOLEAN companion)
{
    if (!e->cc[n]) return;                               /* no companion: PO is RO 0 */
    if (!!(e->portsc[n] & PS_PO) == !!companion) return;
    port_disconnect(e, n);
    if (companion) e->portsc[n] |= PS_PO;
    else           e->portsc[n] &= ~PS_PO;
    /* §4.2.2 — a port handed to the companion reads «nothing connected» here */
    if (companion) e->portsc[n] &= ~(PS_CCS | PS_PED | PS_LS_MASK);
    port_connect(e, n);
    serial_printf("[%a] port %d → %a\n", e->name, (INT64)(n + 1), companion ? "companion" : "EHCI");   /* rare: driver load · handoff */
}

void ehci_attach(ehci_t *e, int n, usb_device_t *d)
{
    if (n < 0 || n >= EHCI_PORTS || !d) return;
    e->port_dev[n] = d;
    port_connect(e, n);
    ehci_timer_urgency(e);
}

BOOLEAN ehci_port_connected(ehci_t *e, int n)
{
    if (ehci_port_ours(e, n)) return (e->portsc[n] & PS_CCS) != 0;
    return e->cc[n] && uhci_port_connected(e->cc[n], e->cc_port[n]);
}

/* §usb-live — also a port that only READS connected, as uhci_detach. */
void ehci_detach(ehci_t *e, int n)
{
    if (n < 0 || n >= EHCI_PORTS || (!e->port_dev[n] && !ehci_port_connected(e, n))) return;
    port_disconnect(e, n);
    /* §4.2.2 «When a disconnect occurs … the port ownership is returned immediately to the EHCI» (QEMU) */
    if (e->cc[n] && e->configflag) e->portsc[n] &= ~PS_PO;
    e->port_dev[n] = NULL;
    ehci_timer_urgency(e);
}

void ehci_set_companion(ehci_t *e, int n, uhci_t *u, int up)
{
    if (n < 0 || n >= EHCI_PORTS) return;
    e->cc[n] = u;
    e->cc_port[n] = (UINT8)up;
}

static usb_device_t *ehci_find_device(ehci_t *e, UINT8 addr)
{
    for (int n = 0; n < EHCI_PORTS; n++) {
        usb_device_t *d = e->port_dev[n];
        if (d && ehci_port_ours(e, n) && (e->portsc[n] & PS_PED) && d->addr == addr) return d;
    }
    return NULL;
}

static BOOLEAN ehci_any_device(const ehci_t *e)
{
    for (int n = 0; n < EHCI_PORTS; n++) if (e->port_dev[n] && ehci_port_ours(e, n)) return TRUE;
    return FALSE;
}

/* ================================================================== */
/* Reset (§2.3.1 HCRESET · §4.1)                                        */
/* ================================================================== */

void ehci_reset(ehci_t *e)
{
    /* Take the devices off whichever side holds them, then put them back on the
     * side the reset ports give (PortOwner = 1 where there is a companion). */
    for (int n = 0; n < EHCI_PORTS; n++) port_disconnect(e, n);
    ehci_timer_stop(e);
    e->usbcmd = CMD_ITC_DEF;
    e->usbsts = STS_HALT;
    e->usbintr = e->ctrldsseg = e->periodic_base = e->async_addr = e->configflag = 0;
    e->fi_base = 0;
    e->fi_next = 0;
    e->pending_sts = 0;
    for (int n = 0; n < EHCI_PORTS; n++)
        e->portsc[n] = PS_PP | (e->cc[n] ? PS_PO : 0);
    e->usbsts &= ~STS_PCD;
    for (int n = 0; n < EHCI_PORTS; n++) port_connect(e, n);
    e->usbsts &= ~STS_PCD;            /* a reset is not a port change the driver must see */
    ehci_irq_refresh(e);
}

/* ================================================================== */
/* Schedule (§4.8-4.10) — synchronous devices                          */
/* ================================================================== */

/* qTD token (§3.5.3) */
#define TOK_PING     0x00000001u
#define TOK_XACTERR  0x00000008u
#define TOK_BABBLE   0x00000010u
#define TOK_DBERR    0x00000020u
#define TOK_HALT     0x00000040u
#define TOK_ACTIVE   0x00000080u
#define TOK_PID(t)   (((t) >> 8) & 3u)
#define TOK_CERR_SH  10
#define TOK_CPAGE(t) (((t) >> 12) & 7u)
#define TOK_IOC      0x00008000u
#define TOK_BYTES(t) (((t) >> 16) & 0x7FFFu)
#define TOK_DT       0x80000000u

/* QH dwords (§3.6): 0 horizontal link · 1 endpoint characteristics · 2 capabilities ·
 * 3 current qTD · 4-11 the transfer overlay (next · alt next · token · buffer 0-4). */
#define QH_DW        12

enum { X_DONE, X_NAK, X_HALT };

static void dma_read(UINT32 gpa, UINT8 *dst, UINT32 n)  { mem_read_block(gpa, dst, n); }     /* §dma-bulk */
static void dma_write(UINT32 gpa, const UINT8 *s, UINT32 n) { mem_write_block(gpa, s, n); }

/* Move `n` bytes between the qTD's buffer (pages buf[cpage..4] from `off`) and `data`. */
static void qtd_buf_xfer(const UINT32 *ov, UINT32 *cpage, UINT32 *off, UINT8 *data, UINT32 n, BOOLEAN to_guest)
{
    while (n) {
        if (*cpage > 4) return;
        UINT32 page = ov[7 + *cpage] & ~0xFFFu;
        UINT32 room = 0x1000u - *off;
        UINT32 k = n < room ? n : room;
        if (to_guest) dma_write(page + *off, data, k);
        else          dma_read (page + *off, data, k);
        data += k; n -= k; *off += k;
        if (*off >= 0x1000u) { *off = 0; (*cpage)++; }
    }
}

/* Execute the overlay's transfer (ov = the QH's 12 dwords). */
static int ehci_execute(ehci_t *e, UINT32 *ov)
{
    static UINT8 buf[1024];
    UINT32 epchar = ov[1];
    UINT8  addr   = (UINT8)(epchar & 0x7F);
    UINT8  ep     = (UINT8)((epchar >> 8) & 0xF);
    UINT32 maxpkt = (epchar >> 16) & 0x7FF;
    UINT32 tok    = ov[6];
    UINT32 pidc   = TOK_PID(tok);
    UINT8  pid    = pidc == 0 ? USB_TOKEN_OUT : pidc == 1 ? USB_TOKEN_IN : USB_TOKEN_SETUP;
    UINT32 bytes  = TOK_BYTES(tok);
    UINT32 cpage  = TOK_CPAGE(tok);
    UINT32 off    = ov[7] & 0xFFFu;
    BOOLEAN dt    = (tok & TOK_DT) != 0;
    int moved = 0, result = X_DONE;
    BOOLEAN shrt = FALSE;

    if (maxpkt == 0 || maxpkt > sizeof buf) maxpkt = sizeof buf;
    usb_device_t *d = ehci_find_device(e, addr);
    if (!d) {
        tok = (tok & ~TOK_ACTIVE) | TOK_HALT | TOK_XACTERR;
        tok &= ~(3u << TOK_CERR_SH);
        ov[6] = tok;
        e->pending_sts |= STS_ERRINT;
        if (tok & TOK_IOC) e->pending_sts |= STS_USBINT;
        return X_HALT;
    }
    for (;;) {
        UINT32 len = pid == USB_TOKEN_SETUP ? 8u : (bytes < maxpkt ? bytes : maxpkt);
        UINT32 sc = cpage, so = off;
        if (pid != USB_TOKEN_IN) qtd_buf_xfer(ov, &sc, &so, buf, len, FALSE);
        usb_packet_t p = { .pid = pid, .ep = ep, .buf = buf, .len = (UINT16)len, .actual = 0,
                           .status = USB_RET_SUCCESS, .want = pid == USB_TOKEN_SETUP ? 8u : bytes, .tag = ov[3] };
        d->handle_packet(d, &p);
        if (p.status == USB_RET_NAK) { result = X_NAK; break; }
        if (p.status != USB_RET_SUCCESS) {
            tok |= TOK_HALT | (p.status == USB_RET_BABBLE ? TOK_BABBLE : p.status == USB_RET_STALL ? 0 : TOK_XACTERR);
            tok &= ~TOK_ACTIVE;
            if (p.status != USB_RET_STALL) tok &= ~(3u << TOK_CERR_SH);
            e->pending_sts |= STS_ERRINT;
            result = X_HALT;
            break;
        }
        UINT32 act = pid == USB_TOKEN_IN ? p.actual : len;
        if (act > len) act = len;
        if (pid == USB_TOKEN_IN) { sc = cpage; so = off; qtd_buf_xfer(ov, &sc, &so, buf, act, TRUE); }
        /* advance the current pointer by `act` */
        for (UINT32 a = act; a; ) {
            UINT32 room = 0x1000u - off, k = a < room ? a : room;
            a -= k; off += k;
            if (off >= 0x1000u) { off = 0; cpage++; }
        }
        bytes = bytes > act ? bytes - act : 0;
        dt = !dt;
        moved++;
        if (pid == USB_TOKEN_SETUP) break;
        if (pid == USB_TOKEN_IN && act < len) { shrt = TRUE; break; }
        if (bytes == 0) break;
        if (moved >= 256) { result = X_NAK; break; }    /* a very long qTD: the rest next tick */
    }
    if (result == X_NAK && moved == 0) return X_NAK;
    /* write the progress back into the overlay */
    tok = (tok & ~(0x7FFFu << 16) & ~(7u << 12) & ~TOK_DT & ~TOK_PING)
        | (bytes << 16) | ((cpage & 7u) << 12) | (dt ? TOK_DT : 0);
    if (result == X_DONE) {
        tok &= ~TOK_ACTIVE;
        if (tok & TOK_IOC) e->pending_sts |= STS_USBINT;
        if (shrt) e->pending_sts |= STS_USBINT;
    }
    ov[6] = tok;
    ov[7] = (ov[7] & ~0xFFFu) | off;
    return result;
}

/* §4.10 — one queue head: execute the overlay, retire it, load the next qTD, until a
 * qTD NAKs, halts, is inactive, or the queue ends.  TRUE = something was done. */
static BOOLEAN ehci_process_qh(ehci_t *e, UINT32 qh)
{
    UINT32 ov[QH_DW];
    BOOLEAN did = FALSE;
    for (int i = 0; i < QH_DW; i++) ov[i] = mem_read32(qh + 4u * i);
    for (int guard = 0; guard < 64; guard++) {
        UINT32 tok = ov[6];
        if (tok & TOK_HALT) break;
        if (tok & TOK_ACTIVE) {
            int r = ehci_execute(e, ov);
            mem_write32(qh + 4u * 6, ov[6]);
            mem_write32(qh + 4u * 7, ov[7]);
            if (r == X_NAK) break;
            did = TRUE;
            /* the qTD itself gets the final token too (§4.10.5 write-back) */
            if (!(ov[6] & TOK_ACTIVE) && !(ov[3] & 0x1Fu) && ov[3]) mem_write32((ov[3] & ~0x1Fu) + 8, ov[6]);
            if (r == X_HALT) break;
            continue;
        }
        /* advance (§4.10.2): a short IN ending takes the alternate link when it is valid */
        UINT32 next = ov[4];
        if (TOK_PID(tok) == 1 && TOK_BYTES(tok) != 0 && !(ov[5] & 1)) next = ov[5];
        if (next & 1) break;
        next &= ~0x1Fu;
        UINT32 q[8];
        for (int i = 0; i < 8; i++) q[i] = mem_read32(next + 4u * i);
        if (!(q[2] & TOK_ACTIVE)) break;
        BOOLEAN dtc = (ov[1] >> 14) & 1;
        UINT32 keep_dt = ov[6] & TOK_DT;
        ov[3] = next;
        ov[4] = q[0];
        ov[5] = q[1] & ~0x1Eu;                           /* NakCnt = 0 */
        ov[6] = dtc ? q[2] : ((q[2] & ~TOK_DT) | keep_dt);
        ov[7] = q[3];
        ov[8] = q[4] & ~0xFFFu;                          /* C-prog-mask cleared */
        ov[9] = q[5] & ~0xFFFu;                          /* S-bytes / FrameTag cleared */
        ov[10] = q[6] & ~0xFFFu;
        ov[11] = q[7] & ~0xFFFu;
        for (int i = 3; i < QH_DW; i++) mem_write32(qh + 4u * i, ov[i]);
        did = TRUE;
    }
    return did;
}

/* The asynchronous list: a ring of QHs from ASYNCLISTADDR.  Round and round while
 * something moves — stop after a lap with no progress. */
static void ehci_walk_async(ehci_t *e)
{
    UINT32 start = e->async_addr & ~0x1Fu;
    if (!start) return;
    BOOLEAN lap_did = FALSE;
    UINT32 qh = start;
    for (int i = 0; i < 1024; i++) {
        if (ehci_process_qh(e, qh)) lap_did = TRUE;
        UINT32 link = mem_read32(qh);
        if ((link & 1) || ((link >> 1) & 3) != 1) break;    /* not a QH: the ring is broken */
        qh = link & ~0x1Fu;
        if (qh == start) {
            if (!lap_did) break;
            lap_did = FALSE;
        }
    }
}

/* §3.3 · §4.7 — one iTD: up to eight transactions, one per microframe.  dwords 0 link · 1-8 transactions (status 31:28 ·
 * length 27:16 · IOC 15 · page 14:12 · offset 11:0) · 9-15 buffer pages 0-6, with the endpoint, direction, packet size
 * and packets per microframe in the low bits of the first three. */
#define ITD_ACTIVE   0x80000000u
#define ITD_BABBLE   0x20000000u
#define ITD_XACTERR  0x10000000u
#define ITD_IOC      0x00008000u
#define ITD_MAX      3072
static void ehci_process_itd(ehci_t *e, UINT32 a)
{
    static UINT8 buf[ITD_MAX];
    UINT32 w[16];
    for (int i = 0; i < 16; i++) w[i] = mem_read32(a + 4u * i);
    const BOOLEAN in = (w[10] >> 11) & 1;
    const UINT32 mult = (w[11] & 3) ? (w[11] & 3) : 1;
    UINT32 cap = (w[10] & 0x7FF) * mult;
    if (cap > ITD_MAX) cap = ITD_MAX;
    usb_device_t *d = NULL;
    for (int i = 0; i < 8; i++) {
        UINT32 t = w[1 + i];
        if (!(t & ITD_ACTIVE)) continue;
        if (!d) d = ehci_find_device(e, (UINT8)(w[9] & 0x7F));
        UINT32 len = (t >> 16) & 0xFFF, pg = (t >> 12) & 7, off = t & 0xFFF;
        if (len > cap) len = cap;
        usb_packet_t p = { .pid = in ? USB_TOKEN_IN : USB_TOKEN_OUT, .ep = (UINT8)((w[9] >> 8) & 0xF), .buf = buf,
                           .len = (UINT16)len, .status = USB_RET_NODEV, .want = len, .tag = a };
        for (UINT32 n = 0, k; !in && n < len; n += k) {
            const UINT32 q = pg + ((off + n) >> 12), o = (off + n) & 0xFFF;
            k = 0x1000u - o < len - n ? 0x1000u - o : len - n;
            if (q > 6) memset(buf + n, 0, k); else dma_read((w[9 + q] & ~0xFFFu) + o, buf + n, k);
        }
        if (d) { p.status = USB_RET_SUCCESS; d->handle_packet(d, &p); }
        UINT32 act = p.status == USB_RET_SUCCESS && in ? (p.actual < len ? p.actual : len) : 0;
        for (UINT32 n = 0, k; n < act; n += k) {
            const UINT32 q = pg + ((off + n) >> 12), o = (off + n) & 0xFFF;
            k = 0x1000u - o < act - n ? 0x1000u - o : act - n;
            if (q <= 6) dma_write((w[9 + q] & ~0xFFFu) + o, buf + n, k);
        }
        t &= ~ITD_ACTIVE;
        if (p.status == USB_RET_BABBLE) t |= ITD_BABBLE;
        else if (p.status != USB_RET_SUCCESS && p.status != USB_RET_NAK) t |= ITD_XACTERR;
        if (in) t = (t & ~0x0FFF0000u) | (act << 16);
        if (t & ITD_IOC) e->pending_sts |= STS_USBINT;
        mem_write32(a + 4u * (1 + i), t);
    }
}

/* §2.3.1 USBCMD Frame List Size: 1024 · 512 · 256 entries.  (Linux picks 512 where the controller lets it — walking 1024
 * then found its isochronous transfers only every other time round.) */
static UINT32 ehci_list_len(const ehci_t *e)
{
    const UINT32 fls = (e->usbcmd & CMD_FLS) >> 2;
    return 1024u >> (fls < 3 ? fls : 0);
}


/* The periodic list for one frame: QHs with a non-zero S-mask run once, iTDs as above; siTD / FSTN are passed by their
 * next link. */
static void ehci_walk_periodic(ehci_t *e, UINT32 frame)
{
    UINT32 base = e->periodic_base & ~0xFFFu;
    if (!base) return;
    UINT32 link = mem_read32(base + ((frame & (ehci_list_len(e) - 1)) << 2));
    UINT32 seen[32]; int ns = 0;
    for (int i = 0; i < 256 && !(link & 1); i++) {
        UINT32 a = link & ~0x1Fu, type = (link >> 1) & 3;
        if (type == 0) ehci_process_itd(e, a);
        if (type == 1) {
            int dup = 0;
            for (int k = 0; k < ns; k++) if (seen[k] == a) dup = 1;
            if (dup) break;
            if (ns < 32) seen[ns++] = a;
            if (mem_read32(a + 8) & 0xFFu) ehci_process_qh(e, a);
        }
        link = mem_read32(a);                            /* QH horizontal · iTD/siTD/FSTN next */
    }
}

/* The periodic list up to and WITH frame `now`, which has just begun: the controller works a frame's list during that frame.
 * Done after it, a driver that looks in between finds isochronous transfers of a past frame still active — too late, it
 * counts them as lost (Linux ehci scan_isoc; a camera picture with one such microframe is thrown away).  FRINDEX is a clock
 * and the tick can be late, so a read of it comes here first: no frame it shows as past is undone. */
static void ehci_frames(ehci_t *e, UINT32 now)
{
    UINT32 behind = (now + 1 - e->fi_next) & 0x7FFu;
    if (behind > 0x400) behind = 0;                      /* this frame is done already (a tick a little early) */
    if (behind > 16) { e->fi_next = (now - 15) & 0x7FFu; behind = 16; }
    for (UINT32 i = 0; i < behind; i++) {
        UINT32 f = e->fi_next;
        if (e->usbcmd & CMD_PSE) ehci_walk_periodic(e, f);
        e->fi_next = (f + 1) & 0x7FFu;
        if ((e->fi_next & (ehci_list_len(e) - 1)) == 0) e->pending_sts |= STS_FLR;   /* frame list rollover */
    }
}

static void ehci_tick(void *arg, UINT64 sched)
{
    (void)sched;
    ehci_t *e = (ehci_t *)arg;
    if (!ehci_running(e)) { ehci_timer_stop(e); return; }
    ehci_frames(e, ehci_frindex_now(e) >> 3);
    if (e->usbcmd & CMD_ASE) ehci_walk_async(e);
    if (e->pending_sts) { ehci_raise(e, e->pending_sts); e->pending_sts = 0; }
}

static void ehci_timer_start(ehci_t *e)
{
    e->fi_next = ehci_frindex_now(e) >> 3;
    if (e->timer < 0) e->timer = timer_register_bsp(ehci_tick, e, 1000);
    ehci_timer_urgency(e);
}

/* With nothing on an EHCI-owned port and no rollover interrupt wanted, the tick need
 * not wake the vCPU (UHCI's §uhci-sched rule). */
static void ehci_timer_urgency(ehci_t *e)
{
    if (e->timer >= 0) timer_set_lazy(e->timer, !ehci_any_device(e) && !(e->usbintr & STS_FLR));
}

static void ehci_timer_stop(ehci_t *e)
{
    if (e->timer >= 0) timer_unregister(e->timer);
    e->timer = -1;
}

/* ================================================================== */
/* Register window                                                     */
/* ================================================================== */

static UINT32 ehci_reg_read(ehci_t *e, UINT32 o)
{
    switch (o) {
    case 0x00: return 0x01000010u;                       /* CAPLENGTH 10h · HCIVERSION 0100h */
    case 0x04: return e->hcsparams;
    case 0x08: return e->hccparams;
    case 0x0C: return 0;                                 /* HCSP-PORTROUTE (N_PCC/N_CC give the routing) */
    case 0x10: return e->usbcmd;
    case 0x14: return e->usbsts;
    case 0x18: return e->usbintr;
    case 0x1C: {
        const UINT32 v = ehci_frindex_now(e);
        if (ehci_running(e)) {
            ehci_frames(e, v >> 3);
            if (e->pending_sts) { ehci_raise(e, e->pending_sts); e->pending_sts = 0; }
        }
        return v;
    }
    case 0x20: return e->ctrldsseg;
    case 0x24: return e->periodic_base;
    case 0x28: return e->async_addr;
    case 0x50: return e->configflag;
    default:
        if (o >= 0x54 && o < 0x54 + 4u * EHCI_PORTS) return e->portsc[(o - 0x54) >> 2];
        return 0;
    }
}

static void ehci_set_halt(ehci_t *e)
{
    if (ehci_running(e)) { e->usbsts &= ~STS_HALT; return; }
    e->usbsts |= STS_HALT;
}

static void ehci_reg_write(ehci_t *e, UINT32 o, UINT32 v)
{
    switch (o) {
    case 0x10: {                                         /* USBCMD */
        if (v & CMD_HCRESET) { serial_printf("[%a] HCRESET\n", e->name); ehci_reset(e); return; }
        BOOLEAN was = ehci_running(e);
        UINT32 old = e->usbcmd;
        UINT32 fi = ehci_frindex_now(e);                 /* the count as it stands, before RS changes */
        e->usbcmd = v & ~(CMD_HCRESET | CMD_LHCR | (e->hccparams & 2 ? 0 : CMD_FLS));   /* HCCPARAMS bit 1: FLS is R/W */
        if ((e->usbcmd & CMD_RS) && !was) {
            e->fi_base = fi;
            e->fi_t0 = guest_now();
            ehci_timer_start(e);
        } else if (!(e->usbcmd & CMD_RS) && was) {
            e->fi_base = fi;                             /* a halted HC holds FRINDEX */
            ehci_timer_stop(e);
        }
        ehci_set_halt(e);
        /* PSS / ASS follow the enables (the HC's transition is instant here) */
        e->usbsts = (e->usbsts & ~(STS_PSS | STS_ASS)) | ((e->usbcmd & CMD_PSE) ? STS_PSS : 0)
                  | ((e->usbcmd & CMD_ASE) ? STS_ASS : 0);
        if (!ehci_running(e)) e->usbsts &= ~(STS_PSS | STS_ASS);
        /* Interrupt on Async Advance: nothing of the async list is cached here, so the
         * doorbell is answered at once (QEMU: «process IAAD immediately»). */
        if (e->usbcmd & CMD_IAAD) {
            if (ehci_running(e) && (e->usbcmd & CMD_ASE)) ehci_walk_async(e);
            e->usbcmd &= ~CMD_IAAD;
            e->pending_sts |= STS_IAA;
        }
        if ((e->usbcmd ^ old) & (CMD_RS | CMD_ASE | CMD_PSE))
            serial_printf("[%a] USBCMD %x\n", e->name, (UINT64)e->usbcmd);   /* run / schedule enables — rare */
        if (e->pending_sts) { ehci_raise(e, e->pending_sts); e->pending_sts = 0; }
        return;
    }
    case 0x14: e->usbsts &= ~(v & STS_W1C); ehci_irq_refresh(e); return;
    case 0x18: e->usbintr = v & 0x3Fu; ehci_irq_refresh(e); ehci_timer_urgency(e); return;
    case 0x1C: if (!ehci_running(e)) e->fi_base = v & 0x3FFFu; return;   /* writable only while halted */
    case 0x20: e->ctrldsseg = v; return;
    case 0x24: e->periodic_base = v & ~0xFFFu; return;
    case 0x28: e->async_addr = v & ~0x1Fu; return;
    case 0x50: {                                         /* CONFIGFLAG */
        UINT32 cf = v & 1u;
        if (cf == e->configflag) return;
        e->configflag = cf;
        serial_printf("[%a] CONFIGFLAG %d\n", e->name, (INT64)cf);
        for (int n = 0; n < EHCI_PORTS; n++) port_set_owner(e, n, !cf);
        ehci_timer_urgency(e);
        return;
    }
    default: break;
    }
    if (o < 0x54 || o >= 0x54 + 4u * EHCI_PORTS) return;
    int n = (int)((o - 0x54) >> 2);
    UINT32 ps = e->portsc[n];
    ps &= ~(v & PS_W1C);
    if (!(v & PS_PED)) ps &= ~PS_PED;                    /* software may clear, never set, PED */
    e->portsc[n] = ps;
    /* PortOwner (RO without a companion) */
    if (e->cc[n]) port_set_owner(e, n, (v & PS_PO) != 0);
    ps = e->portsc[n];
    usb_device_t *d = e->port_dev[n];
    if ((v & PS_PR) && !(ps & PS_PR)) ps &= ~PS_PED;    /* a reset disables the port */
    if (!(v & PS_PR) && (ps & PS_PR) && ehci_port_ours(e, n)) {
        /* end of reset: the device is reset; a high-speed one leaves the port enabled
         * (§2.3.9 Table 2-16 — full/low speed stays disabled: hand it to the companion) */
        if (d && (ps & PS_CCS)) {
            if (d->reset) d->reset(d);
            if (d->hs_capable) d->speed = USB_SPEED_HIGH;  /* §usb-hs — the chirp handshake succeeded */
            if (d->speed == USB_SPEED_HIGH) ps |= PS_PED;
            serial_printf("[%a] port %d reset done — %a\n", e->name, (INT64)(n + 1),
                          d->speed == USB_SPEED_HIGH ? "high speed, enabled" : "full/low speed, stays disabled (→ companion)");
        }
    }
    if (!(v & PS_FPR) && (ps & PS_FPR)) v &= ~PS_SUSP;   /* end of resume */
    ps = (ps & ~PS_RW) | (v & PS_RW);
    if (!(ps & PS_CCS)) ps &= ~PS_PR;
    e->portsc[n] = ps;
    debug_printf(DBG_CLS_USB, "[%a] PORTSC%d <- %x = %x\n", e->name, (INT64)(n + 1), (UINT64)v, (UINT64)ps);
}

/* Byte / word accesses: read-modify-write of the dword, with the W1C bits of the bytes
 * not written kept at 0 so a narrow write never clears what it did not name. */
static UINT32 w1c_mask(UINT32 o)
{
    if (o == 0x14) return STS_W1C;
    if (o >= 0x54 && o < 0x54 + 4u * EHCI_PORTS) return PS_W1C;
    return 0;
}

static UINT32 JIT_ABI ehci_mmio_read(void *ctx, UINT32 addr, UINT32 size)
{
    ehci_t *e = (ehci_t *)ctx;
    UINT32 o = addr & (EHCI_MMIO_BYTES - 1);
    UINT32 v = ehci_reg_read(e, o & ~3u) >> (8 * (o & 3));
    { static int n; if (g_trace && getenv("EHCI_TRACE") && n++ < 600) serial_printf("[%a] r %x = %x (%d)\n", e->name, (UINT64)o, (UINT64)v, (INT64)size); }
    return size >= 4 ? v : (v & ((1u << (8 * size)) - 1));
}

static void JIT_ABI ehci_mmio_write(void *ctx, UINT32 addr, UINT32 value, UINT32 size)
{
    ehci_t *e = (ehci_t *)ctx;
    UINT32 o = addr & (EHCI_MMIO_BYTES - 1), a = o & ~3u, sh = 8 * (o & 3);
    { static int n; if (g_trace && getenv("EHCI_TRACE") && n++ < 300) serial_printf("[%a] w %x <- %x (%d)\n", e->name, (UINT64)o, (UINT64)value, (INT64)size); }
    if (a < 0x10) return;                                /* capability registers are RO */
    UINT32 v = value;
    if (size < 4) {
        UINT32 mask = ((1u << (8 * size)) - 1) << sh;
        UINT32 cur = ehci_reg_read(e, a) & ~w1c_mask(a);
        v = (cur & ~mask) | ((value << sh) & mask);
    }
    ehci_reg_write(e, a, v);
}

/* BAR0 (256 bytes, memory) — the window lives where the guest put it while Command.MEM is on. */
void ehci_bar_changed(ehci_t *e)
{
    UINT32 base = pci_cfg_read32(e->pci->config, PCI_BAR0) & ~0xFFu;
    BOOLEAN on = (e->pci->config[PCI_COMMAND] & PCI_CMD_MEMORY) && base && e->pci->present;
    if (on && e->mmio >= 0 && base == e->mmio_base) return;
    if (e->mmio >= 0) { mmio_unregister(e->mmio); e->mmio = -1; serial_printf("[%a] registers off\n", e->name); g_trace = 1; }
    if (!on) return;
    e->mmio = mmio_register(base, EHCI_MMIO_BYTES, 0, e, ehci_mmio_read, ehci_mmio_write);
    e->mmio_base = base;
    serial_printf("[%a] registers @%x\n", e->name, (UINT64)base);
}

ehci_t *ehci_create(pci_device_t *pci, UINT8 irq_pin, const char *name, UINT32 hcsparams, UINT32 hccparams)
{
    if (!pci || g_ehci_count >= EHCI_MAX_INSTANCES) return NULL;
    ehci_t *e = &g_ehci[g_ehci_count++];
    e->pci = pci;
    e->irq_pin = irq_pin;
    e->name = name;
    e->mmio = -1;
    e->timer = -1;
    e->hcsparams = hcsparams;
    e->hccparams = hccparams;
    ehci_reset(e);
    return e;
}

/* ================================================================== */
/* Snapshot payload                                                    */
/* ================================================================== */

UINT32 ehci_snap_size(void) { return EHCI_SNAP_BYTES; }

static void put32(UINT8 *p, UINT32 v) { for (int i = 0; i < 4; i++) p[i] = (UINT8)(v >> (8 * i)); }
static UINT32 get32(const UINT8 *p) { return (UINT32)p[0] | (UINT32)p[1] << 8 | (UINT32)p[2] << 16 | (UINT32)p[3] << 24; }

void ehci_snap_save(ehci_t *e, void *buf)
{
    UINT8 *p = (UINT8 *)buf;
    UINT32 r[7] = { e->usbcmd, e->usbsts, e->usbintr, e->ctrldsseg, e->periodic_base, e->async_addr, e->configflag };
    for (int i = 0; i < 7; i++) put32(p + 4 * i, r[i]);
    for (int n = 0; n < EHCI_PORTS; n++) put32(p + 28 + 4 * n, e->portsc[n]);
    UINT8 *q = p + 28 + 4 * EHCI_PORTS;
    put32(q + 0, ehci_frindex_now(e));
    put32(q + 4, e->fi_next);
    /* the phase within the current microframe, ns (architectural, like UHCI's) */
    UINT32 ph = 0;
    if (ehci_running(e) && tsc_per_us) ph = (UINT32)(((guest_now() - e->fi_t0) % (tsc_per_us * 125u)) * 1000u / tsc_per_us);
    put32(q + 8, ph);
    q[12] = e->irq_level; q[13] = q[14] = q[15] = 0;
}

EFI_STATUS ehci_snap_load(ehci_t *e, const void *buf, UINT32 size)
{
    if (size != EHCI_SNAP_BYTES) return EFI_COMPROMISED_DATA;
    const UINT8 *p = (const UINT8 *)buf;
    ehci_timer_stop(e);
    e->usbcmd = get32(p);      e->usbsts = get32(p + 4);  e->usbintr = get32(p + 8);
    e->ctrldsseg = get32(p + 12); e->periodic_base = get32(p + 16); e->async_addr = get32(p + 20);
    e->configflag = get32(p + 24);
    for (int n = 0; n < EHCI_PORTS; n++) e->portsc[n] = get32(p + 28 + 4 * n);
    const UINT8 *q = p + 28 + 4 * EHCI_PORTS;
    e->fi_base = get32(q) & 0x3FFF;
    UINT32 ph = get32(q + 8);
    if (ph >= 125000u) ph = 0;
    e->fi_t0 = guest_now() - (UINT64)ph * tsc_per_us / 1000u;
    e->irq_level = q[12] != 0;                           /* the pin is pci_irq's snapshot */
    e->pending_sts = 0;
    /* §usb2-snap — the register window follows the loaded BAR0 / Command.  The PCI module restores
     * config space without the write hook and AFTER this module (§pci-loaded), so the card wrapper's
     * on_config_loaded calls ehci_bar_changed again.  Without it the window stayed where this
     * process's firmware put it (or nowhere): XP's EHCI interrupt handler read the unclaimed default
     * and the guest crawled at 0.07× (11-30). */
    ehci_bar_changed(e);                                 /* the BAR may not be back yet — on_config_loaded redoes it */
    /* §usb2-snap — the devices sit where the loaded PortOwner bits say, at the speed that side
     * gives them.  This process started with every port on its companion (CONFIGFLAG 0 at init) —
     * a high-speed disk there runs 64-byte packets, and a driver that set CF=1 before the save
     * then reads short transfers («sector not found» on FreeDOS, 11-30).  Only the pointers move:
     * the companion's own registers are its own snapshot module's. */
    for (int n = 0; n < EHCI_PORTS; n++) {
        usb_device_t *d = e->port_dev[n];
        if (!d) continue;
        if (ehci_port_ours(e, n)) {
            if (e->cc[n] && e->cc[n]->port_dev[e->cc_port[n]] == d) e->cc[n]->port_dev[e->cc_port[n]] = NULL;
            if (d->hs_capable) d->speed = USB_SPEED_HIGH;
        } else {
            if (e->cc[n]) e->cc[n]->port_dev[e->cc_port[n]] = d;
            if (d->hs_capable) d->speed = USB_SPEED_FULL;
        }
    }
    ehci_timer_urgency(e);
    if (ehci_running(e)) {
        ehci_timer_start(e);
        e->fi_next = get32(q + 4) & 0x7FFu;
    }
    return EFI_SUCCESS;
}
