/*
 * UHCI host controller — register file, reset and frame counter, per instance.
 *
 * Reference: Intel UHCI Design Guide rev 1.1 (docs/ref/datasheets/
 * Intel-UHCI-Design-Guide-r1.1-1996-03) for the register semantics; QEMU
 * hw/usb/hcd-uhci.c (MIT) as the independent axis — 86Box usb.c is a register
 * shell only and cannot be the oracle here (DESIGN-P4-CLASS §3).
 *
 * ── 왜 인스턴스인가 (U1) ────────────────────────────────────────────────
 * PIIX3 에는 컨트롤러가 하나지만 ICH2 에는 둘이다 (1F.2 · 1F.4).  레지스터 파일이
 * 파일 전역이던 시절의 코드를 둘째 함수에 그대로 붙이면 두 함수가 같은 USBCMD 를
 * 쓰게 된다.  그래서 컨트롤러 = uhci_t 하나, 칩 껍데기 (piix3_usb.c) 가 함수마다
 * 하나씩 만든다.
 *
 * I/O 처리기는 포트만 받는다 (pci_emu 의 BAR 처리기 꼴).  인스턴스는 그 포트가
 * 어느 인스턴스의 BAR4 창에 드는지로 찾는다 — 인스턴스가 많아야 둘이라 비교 두 번이고,
 * PCI 코어의 처리기 꼴을 모든 장치에서 바꾸지 않아도 된다.
 *
 * ── 스케줄 (U2 · §uhci-sched) ────────────────────────────────────────────
 * 프레임마다 프레임 리스트 → QH/TD 를 걷는다 — QEMU uhci_process_frame /
 * uhci_handle_td / uhci_complete_td / uhci_handle_td_error 의 꼴 그대로 (QH 루프
 * 감지 · 프레임당 1280 바이트 · 깊이 우선 · NAK/STALL/BABBLE/TIMEOUT · SPD · IOC).
 * ★다른 점 하나: 비동기 패킷 큐 (UHCIQueue/UHCIAsync) 가 없다.  우리 장치는
 * 토큰에 그 자리에서 답한다 (usb.h).  호스트 패스스루가 오면 그때 붙인다.
 *
 * FRNUM 은 G 시계가 센다 (§uhci-frnum).  프레임 타이머는 1 ms 마다 그 번호까지
 * 밀린 프레임을 걷는다 (fr_next → FRNUM) — 따라잡기 상한은 QEMU 와 같다.
 * 포트에 장치가 하나도 없으면 타이머는 vCPU 를 깨우지 않는다 (timer_set_lazy):
 * 빈 루트 허브의 스케줄은 비활성 TD 의 IOC 말고는 할 일이 없고, Win98 처럼
 * 컨트롤러를 늘 돌리는 게스트에서 1 kHz 선점은 HV 축 비용이다.
 */

#include "guest/usb/uhci.h"
#include "guest/command.h"   /* mem_read* / mem_write* — DMA (dc_note_write 포함) */
#include "guest/pci/pci_irq.h"
#include "tools/debug/debug_printf.h"
#include "tools/timer.h"
#include "tools/gtime.h"     /* guest_now — §uhci-frnum */
#include "tools/tsc.h"       /* tsc_per_us */

static uhci_t  g_uhci[UHCI_MAX_INSTANCES];
static UINTN   g_uhci_count;
static UINT8   g_uhci_bar[UHCI_MAX_INSTANCES];

/* ================================================================== */
/* Register file (BAR4, 32 I/O bytes)                                  */
/* ================================================================== */
/*
 *   00  USBCMD    (w)   02  USBSTS   (w)   04  USBINTR (w)   06  FRNUM (w)
 *   08  FRBASEADD (l)   0C  SOFMOD   (b)   10  PORTSC1 (w)   12  PORTSC2 (w)
 *
 * ★Reset values are not all zero and the ones that are not carry meaning:
 * SOFMOD powers up at 0x40 (the 1 ms frame divisor), each PORTSC reads 0x0080
 * because bit 7 is hardwired 1 on a UHCI port (a port that read 0x0000 would
 * tell a driver the register is not there), and USBSTS.HCHalted is 1 because
 * Run/Stop is 0.
 */

/* §uhci-frnum — the frame counter.  A running HC advances FRNUM once per 1 ms
 * frame (SOFMOD 64 = the nominal 12000 bit times; the ±1/12000 trim is not
 * modelled).  It is kept LAZILY on the guest clock rather than by a 1 kHz
 * timer: while Run/Stop=1, FRNUM = fr_base + whole ms since fr_t0.  r[6..7]
 * holds the value whenever the HC is halted.  The schedule itself is not walked
 * yet (U2) — with no device attached a walk could only retire inactive TDs, so
 * the counter is the whole visible behaviour of a running, empty root hub.
 * SeaBIOS's uhci_waittick (usb-uhci.c) is what showed it missing: «Timeout at
 * uhci_waittick» on every boot. */
static BOOLEAN uhci_halted(const uhci_t *u) { return (u->r[0x03] & 0x20) != 0; }

static UINT16 uhci_frnum_now(const uhci_t *u)
{
    if (uhci_halted(u))                                   /* halted: latched */
        return (UINT16)((u->r[0x06] | ((UINT16)u->r[0x07] << 8)) & 0x7FF);
    UINT64 tpm = tsc_per_us * 1000u;
    UINT64 ms  = tpm ? (guest_now() - u->fr_t0) / tpm : 0;
    return (UINT16)((u->fr_base + ms) & 0x7FF);
}

/* §usb-snap — ns elapsed in the current frame (running HC). */
static UINT32 uhci_frame_phase_ns(const uhci_t *u)
{
    UINT64 tpm = tsc_per_us * 1000u;
    if (!tpm) return 0;
    UINT64 in = (guest_now() - u->fr_t0) % tpm;
    return (UINT32)(in * 1000u / tsc_per_us);
}

static void uhci_frnum_latch(uhci_t *u)
{
    UINT16 f = uhci_frnum_now(u);
    u->r[0x06] = (UINT8)(f & 0xFF);
    u->r[0x07] = (UINT8)(f >> 8);
}

static void uhci_frnum_start(uhci_t *u)
{
    u->fr_base = (UINT16)((u->r[0x06] | ((UINT16)u->r[0x07] << 8)) & 0x7FF);
    u->fr_t0   = guest_now();
}

/* §uhci-reset — the power-on / HCRESET / GRESET state (UHCI 1.1 §2.1.1, QEMU
 * hcd-uhci.c uhci_reset): command 0, HCHalted set (Run/Stop is 0, so the HC
 * is stopped — a driver that polls HCHalted after a reset must see it), every
 * other register 0, SOFMOD 64, ports «no device, disabled».  ★When devices
 * exist (U3) a reset port with a device re-attaches (CCS/CSC/LSDA) — §2.1.1:
 * HCRESET reads as a disconnect, then «about 64 bit times» later a connect. */
static void uhci_timer_stop(uhci_t *u);
static void uhci_port_reattach(uhci_t *u);

void uhci_reset(uhci_t *u)
{
    uhci_timer_stop(u);
    for (UINTN i = 0; i < UHCI_REG_BYTES; i++) u->r[i] = 0;
    u->r[0x03] = 0x20;                       /* USBSTS.HCHalted */
    u->r[0x0C] = 0x40;                       /* SOFMOD */
    u->r[0x10] = u->r[0x12] = 0x80;          /* PORTSC1/2 bit 7 = 1 */
    u->status2 = 0;
    u->pending_int = 0;
    uhci_port_reattach(u);
    uhci_irq_refresh(u);
}


/* ================================================================== */
/* Interrupt pin                                                       */
/* ================================================================== */

/* USBSTS bits */
#define STS_USBINT   0x01
#define STS_USBERR   0x02
#define STS_RD       0x04
#define STS_HSERR    0x08
#define STS_HCPERR   0x10
#define STS_HALTED   0x20

static UINT16 uhci_sts(const uhci_t *u)  { return (UINT16)(u->r[0x02] | ((UINT16)u->r[0x03] << 8)); }
static UINT8  uhci_intr(const uhci_t *u) { return (UINT8)(u->r[0x04] & 0x0F); }

/* QEMU uhci_update_irq: IOC & INTR.2 · SPD & INTR.3 · USBERR & INTR.0 ·
 * RD & INTR.1 · HSERR · HCPERR (the last two are not maskable). */
void uhci_irq_refresh(uhci_t *u)
{
    UINT16 st = uhci_sts(u);
    UINT8  ie = uhci_intr(u);
    BOOLEAN lv = ((u->status2 & 1) && (ie & 4)) || ((u->status2 & 2) && (ie & 8))
              || ((st & STS_USBERR) && (ie & 1)) || ((st & STS_RD) && (ie & 2))
              || (st & STS_HSERR) || (st & STS_HCPERR);
    if (lv && u->irq_routed && !u->irq_routed(u)) lv = FALSE;   /* PIIX LEGSUP.13 */
    if (lv == u->irq_level) return;
    u->irq_level = lv;
    debug_printf(DBG_CLS_USB, "[%a] IRQ %a (STS=%x INTR=%x st2=%x)\n", u->name, lv ? "up" : "down",
                 (UINT64)st, (UINT64)ie, (UINT64)u->status2);
    pci_irq_set_level(u->pci, u->irq_pin, lv ? TRUE : FALSE);   /* §pci-bridge — by the function */
}

/* ================================================================== */
/* Root ports                                                          */
/* ================================================================== */

#define PORT_CCS   0x0001
#define PORT_CSC   0x0002
#define PORT_EN    0x0004
#define PORT_ENC   0x0008
#define PORT_LSDA  0x0100

static UINT16 port_get(const uhci_t *u, int n)
{
    UINT16 o = (UINT16)(0x10 + n * 2);
    return (UINT16)(u->r[o] | ((UINT16)u->r[o + 1] << 8));
}
static void port_put(uhci_t *u, int n, UINT16 v)
{
    UINT16 o = (UINT16)(0x10 + n * 2);
    u->r[o] = (UINT8)v; u->r[o + 1] = (UINT8)(v >> 8);
}

/* After a reset the ports read «no device» (§uhci-reset); a device that is
 * still plugged in then connects again (UHCI 1.1 §2.1.1 HCRESET: «About 64 bit
 * times after HCReset goes to 0, the connect and low-speed detect will take
 * place») — QEMU uhci_reset → usb_port_reset → attach. */
static void uhci_port_reattach(uhci_t *u)
{
    for (int n = 0; n < UHCI_PORTS; n++) {
        usb_device_t *d = u->port_dev[n];
        if (!d) continue;
        if (d->reset) d->reset(d);
        UINT16 v = (UINT16)(port_get(u, n) | PORT_CCS | PORT_CSC);
        v = (UINT16)(d->speed == USB_SPEED_LOW ? v | PORT_LSDA : v & ~PORT_LSDA);
        port_put(u, n, v);
    }
}

/* Resume signalling when the bus is globally suspended (QEMU uhci_resume):
 * a connect / disconnect / remote wakeup while EGSM is set raises Force
 * Global Resume and Resume Detect. */
static void uhci_resume(uhci_t *u)
{
    if (u->r[0x00] & 0x08) {                 /* EGSM */
        u->r[0x00] |= 0x10;                  /* FGR */
        u->r[0x02] |= 0x04;                  /* USBSTS.RD */
        uhci_irq_refresh(u);
    }
}

static void uhci_timer_urgency(uhci_t *u);

void uhci_attach(uhci_t *u, int n, usb_device_t *d)
{
    if (n < 0 || n >= UHCI_PORTS || !d) return;
    u->port_dev[n] = d;
    if (d->reset) d->reset(d);
    UINT16 v = (UINT16)(port_get(u, n) | PORT_CCS | PORT_CSC);
    v = (UINT16)(d->speed == USB_SPEED_LOW ? v | PORT_LSDA : v & ~PORT_LSDA);
    port_put(u, n, v);
    uhci_resume(u);
    uhci_timer_urgency(u);
}

BOOLEAN uhci_port_connected(uhci_t *u, int n) { return (port_get(u, n) & PORT_CCS) != 0; }

/* §usb-live — also a port that only READS connected (a snapshot of a guest that had something there). */
void uhci_detach(uhci_t *u, int n)
{
    if (n < 0 || n >= UHCI_PORTS || (!u->port_dev[n] && !(port_get(u, n) & PORT_CCS))) return;
    u->port_dev[n] = NULL;
    UINT16 v = port_get(u, n);
    if (v & PORT_CCS) v = (UINT16)((v & ~PORT_CCS) | PORT_CSC);
    if (v & PORT_EN)  v = (UINT16)((v & ~PORT_EN) | PORT_ENC);
    port_put(u, n, v);
    uhci_resume(u);
    uhci_timer_urgency(u);
}

static usb_device_t *uhci_find_device(uhci_t *u, UINT8 addr)
{
    for (int n = 0; n < UHCI_PORTS; n++) {
        usb_device_t *d = u->port_dev[n];
        if (d && (port_get(u, n) & PORT_EN) && d->addr == addr) return d;
    }
    return NULL;
}

static BOOLEAN uhci_any_device(const uhci_t *u)
{
    for (int n = 0; n < UHCI_PORTS; n++) if (u->port_dev[n]) return TRUE;
    return FALSE;
}

/* ================================================================== */
/* Schedule (§uhci-sched) — QEMU hcd-uhci.c, synchronous devices       */
/* ================================================================== */

#define TD_CTRL_SPD      (1u << 29)
#define TD_CTRL_ERR_SH   27
#define TD_CTRL_IOS      (1u << 25)
#define TD_CTRL_IOC      (1u << 24)
#define TD_CTRL_ACTIVE   (1u << 23)
#define TD_CTRL_STALL    (1u << 22)
#define TD_CTRL_BABBLE   (1u << 20)
#define TD_CTRL_NAK      (1u << 19)
#define TD_CTRL_TIMEOUT  (1u << 18)

enum { TD_STOP_FRAME = 10, TD_COMPLETE, TD_NEXT_QH };

#define FRAME_MAX_LOOPS      256
#define UHCI_MAX_QUEUES      128     /* QH loop detection */
#define FRAME_BANDWIDTH      1280    /* USB 1.1 full speed, bytes per frame */
#define MAX_FRAMES_PER_TICK  16      /* QEMU */
#define MAX_FRAMES_BEHIND    128     /* QEMU maxframes — older ones are skipped */

typedef struct { UINT32 link, ctrl, token, buffer; } uhci_td_t;

static void td_read(uhci_td_t *td, UINT32 link)
{
    UINT32 a = link & ~0xFu;
    td->link = mem_read32(a);  td->ctrl   = mem_read32(a + 4);
    td->token = mem_read32(a + 8); td->buffer = mem_read32(a + 12);
}

static void dma_read(UINT32 gpa, UINT8 *dst, UINT32 n)   { mem_read_block(gpa, dst, n); }     /* §dma-bulk */
static void dma_write(UINT32 gpa, const UINT8 *src, UINT32 n) { mem_write_block(gpa, src, n); }

static void uhci_halt(uhci_t *u)
{
    if (uhci_halted(u)) return;
    uhci_frnum_latch(u);
    u->r[0x00] &= (UINT8)~0x01;              /* Run/Stop */
    u->r[0x03] |= STS_HALTED;
    uhci_timer_stop(u);
}

static int uhci_td_error(uhci_t *u, uhci_td_t *td, int status, UINT8 *int_mask)
{
    int ret;
    switch (status) {
    case USB_RET_NAK:
        td->ctrl |= TD_CTRL_NAK;
        return TD_NEXT_QH;                   /* stays active — retried next frame */
    case USB_RET_STALL:
        td->ctrl |= TD_CTRL_STALL;
        ret = TD_NEXT_QH;
        break;
    case USB_RET_BABBLE:
        td->ctrl |= TD_CTRL_BABBLE | TD_CTRL_STALL;
        ret = TD_STOP_FRAME;                 /* frame interrupted */
        break;
    case USB_RET_IOERROR:
    case USB_RET_NODEV:
    default:
        td->ctrl |= TD_CTRL_TIMEOUT;
        td->ctrl &= ~(3u << TD_CTRL_ERR_SH);
        ret = TD_NEXT_QH;
        break;
    }
    td->ctrl &= ~TD_CTRL_ACTIVE;
    debug_printf(DBG_CLS_USB, "[%a] TD error %d token=%x ctrl=%x\n", u->name, (INT64)status,
                 (UINT64)td->token, (UINT64)td->ctrl);
    u->r[0x02] |= STS_USBERR;
    if (td->ctrl & TD_CTRL_IOC) *int_mask |= 0x01;
    uhci_irq_refresh(u);
    return ret;
}

/* §usb-pass — the bytes the guest's transfer asks for from this TD on: the TDs behind it in the queue that go to the
 * same endpoint, up to the end of the transfer (the TD that interrupts · a short one · for IN one without SPD: a short
 * packet there does not stop the queue).  Never past it: a device may answer the next transfer only after this one. */
#define QUEUE_WANT_MAX 16384
static UINT32 uhci_queue_want(const uhci_td_t *td, UINT32 max_len)
{
    UINT32 want = max_len, link = td->link, ctrl = td->ctrl;
    const BOOLEAN in = (td->token & 0xFF) == USB_TOKEN_IN;
    for (int i = 0; i < 256 && want < QUEUE_WANT_MAX && !(link & 3) && !(ctrl & TD_CTRL_IOC) && (!in || (ctrl & TD_CTRL_SPD)); i++) {
        uhci_td_t t;
        td_read(&t, link);
        if (!(t.ctrl & TD_CTRL_ACTIVE) || ((t.token ^ td->token) & 0x7FFFF)) break;   /* PID · address · endpoint */
        const UINT32 l = ((t.token >> 21) + 1) & 0x7FF;
        if (l > max_len) break;
        want += l;
        if (l < max_len) break;
        link = t.link; ctrl = t.ctrl;
    }
    return want;
}

static int uhci_handle_td(uhci_t *u, uhci_td_t *td, UINT32 link, UINT8 *int_mask)
{
    static UINT8 buf[USB_MAX_PACKET];
    UINT8 pid   = (UINT8)(td->token & 0xFF);
    UINT8 ep    = (UINT8)((td->token >> 15) & 0xF);
    UINT8 addr  = (UINT8)((td->token >> 8) & 0x7F);

    if (!(td->ctrl & TD_CTRL_ACTIVE)) {
        /* «Even if the Active bit in the TD is already cleared when the TD is
         * fetched ... an IOC interrupt is generated» (QEMU, citing the spec). */
        if (td->ctrl & TD_CTRL_IOC) *int_mask |= 0x01;
        return TD_NEXT_QH;
    }
    if (!(pid == USB_TOKEN_OUT || pid == USB_TOKEN_IN || (pid == USB_TOKEN_SETUP && ep == 0))) {
        /* invalid PID: Host Controller Process Error, the HC stops */
        u->r[0x02] |= STS_HCPERR;
        uhci_halt(u);
        uhci_irq_refresh(u);
        return TD_STOP_FRAME;
    }

    usb_device_t *d = uhci_find_device(u, addr);
    if (!d) return uhci_td_error(u, td, USB_RET_NODEV, int_mask);

    UINT32 max_len = ((td->token >> 21) + 1) & 0x7FF;
    if (max_len > USB_MAX_PACKET) max_len = USB_MAX_PACKET;   /* MaxLen > 0x4FF is illegal */
    usb_packet_t p = { .pid = pid, .ep = ep, .buf = buf, .len = (UINT16)max_len,
                       .actual = 0, .status = USB_RET_SUCCESS };
    if (d->wants_queue) { p.want = ep ? uhci_queue_want(td, max_len) : max_len; p.tag = link; }
    if (pid != USB_TOKEN_IN) dma_read(td->buffer, buf, max_len);
    d->handle_packet(d, &p);
    if (p.status == USB_RET_SUCCESS && pid != USB_TOKEN_IN) p.actual = (UINT16)max_len;

    /* uhci_complete_td */
    if (td->ctrl & TD_CTRL_IOS) td->ctrl &= ~TD_CTRL_ACTIVE;
    if (p.status != USB_RET_SUCCESS) return uhci_td_error(u, td, p.status, int_mask);
    UINT32 len = p.actual;
    td->ctrl = (td->ctrl & ~0x7FFu) | ((len - 1) & 0x7FF);
    /* The NAK bit may be left from an earlier frame — cleared on success
     * («win2k relies on this», QEMU). */
    td->ctrl &= ~(TD_CTRL_ACTIVE | TD_CTRL_NAK);
    if (td->ctrl & TD_CTRL_IOC) *int_mask |= 0x01;
    if (pid == USB_TOKEN_IN) {
        dma_write(td->buffer, buf, len);
        if ((td->ctrl & TD_CTRL_SPD) && len < max_len) {
            *int_mask |= 0x02;               /* short packet: the QH is not advanced */
            return TD_NEXT_QH;
        }
    }
    return TD_COMPLETE;
}

static void uhci_process_frame(uhci_t *u, UINT16 frnum)
{
    UINT32 fl_base = (UINT32)(u->r[0x08] | ((UINT32)u->r[0x09] << 8)
                            | ((UINT32)u->r[0x0A] << 16) | ((UINT32)u->r[0x0B] << 24)) & ~0xFFFu;
    UINT32 link = mem_read32(fl_base + ((UINT32)(frnum & 0x3FF) << 2));
    UINT32 qh_link = 0, qh_el = 0, curr_qh = 0, td_count = 0;
    UINT32 qhdb[UHCI_MAX_QUEUES]; int qhn = 0;
    UINT8  int_mask = 0;

    for (int cnt = FRAME_MAX_LOOPS; !(link & 1) && cnt; cnt--) {
        if (u->frame_bytes >= FRAME_BANDWIDTH) break;   /* USB 1.1 bandwidth */
        if (link & 2) {                                   /* QH */
            int seen = 0;
            for (int i = 0; i < qhn; i++) if (qhdb[i] == link) { seen = 1; break; }
            if (!seen && qhn >= UHCI_MAX_QUEUES) seen = 1;
            if (seen) {
                /* Going in circles — allowed (bandwidth reclamation), but stop
                 * if nothing was done since we were here last. */
                if (td_count == 0) break;
                td_count = 0; qhn = 0;
            }
            qhdb[qhn++] = link;
            qh_link = mem_read32(link & ~0xFu);
            qh_el   = mem_read32((link & ~0xFu) + 4);
            if (qh_el & 1) { curr_qh = 0; link = qh_link; }       /* QH without elements */
            else           { curr_qh = link; link = qh_el; }
            continue;
        }

        uhci_td_t td;                                     /* TD */
        td_read(&td, link);
        UINT32 old_ctrl = td.ctrl;
        int ret = uhci_handle_td(u, &td, link, &int_mask);
        if (old_ctrl != td.ctrl) mem_write32((link & ~0xFu) + 4, td.ctrl);

        if (ret == TD_STOP_FRAME) break;
        if (ret == TD_NEXT_QH) { link = curr_qh ? qh_link : td.link; continue; }
        /* TD_COMPLETE */
        link = td.link;
        td_count++;
        u->frame_bytes += (td.ctrl & 0x7FF) + 1;
        if (curr_qh) {
            qh_el = link;                                 /* advance the QH element link */
            mem_write32((curr_qh & ~0xFu) + 4, qh_el);
            if (!(link & 4)) { curr_qh = 0; link = qh_link; }   /* breadth first: next QH */
        }
    }
    u->pending_int |= int_mask;
}

/* Walk every frame from fr_next up to and with `now`, the one that has just begun, then latch the causes into USBSTS
 * (QEMU uhci_frame_timer).  WITH it: the controller works a frame's list during that frame.  FRNUM is a clock; done after
 * the frame, a driver that looks in between finds an isochronous packet of a past frame still active and gives it up as
 * missed (XP, a USB microphone while a camera runs: one 1 ms packet lost about once a second).  The tick can be late, so a
 * read of FRNUM comes here first: no frame it shows as past is undone. */
static void uhci_frames(uhci_t *u, UINT16 now)
{
    UINT16 behind = (UINT16)((now + 1 - u->fr_next) & 0x7FF);
    if (behind > 0x400) behind = 0;                  /* this frame is done already (a tick a little early) */
    if (behind > MAX_FRAMES_BEHIND) {
        u->fr_next = (UINT16)((u->fr_next + behind - MAX_FRAMES_BEHIND) & 0x7FF);
        behind = MAX_FRAMES_BEHIND;
    }
    if (behind > MAX_FRAMES_PER_TICK) behind = MAX_FRAMES_PER_TICK;
    for (UINT16 i = 0; i < behind && !uhci_halted(u); i++) {
        u->frame_bytes = 0;
        uhci_process_frame(u, u->fr_next);
        u->fr_next = (UINT16)((u->fr_next + 1) & 0x7FF);
    }
    if (u->pending_int) {
        u->status2 |= u->pending_int;
        u->r[0x02] |= STS_USBINT;
        uhci_irq_refresh(u);
    }
    u->pending_int = 0;
}

static void uhci_frame_tick(void *arg, UINT64 sched)
{
    (void)sched;
    uhci_t *u = (uhci_t *)arg;
    if (uhci_halted(u)) { uhci_timer_stop(u); return; }
    uhci_frames(u, uhci_frnum_now(u));
}

static UINT16 uhci_frnum_read(uhci_t *u)
{
    const UINT16 f = uhci_frnum_now(u);
    if (!uhci_halted(u)) uhci_frames(u, f);
    return f;
}

/* First tick `first_us` from now, then every frame.  Run/Stop 0→1 starts the
 * frame here (first_us = 1000); a snapshot load resumes mid-frame (§usb-snap).
 * A first fire too close to come would register a near-zero period (the
 * wheel's FAST alarm) — that tick folds into the next frame's, which walks
 * both (the catch-up loop). */
static void uhci_timer_start_at(uhci_t *u, UINT32 first_us)
{
    u->fr_next = uhci_frnum_now(u);
    if (first_us < 200) first_us += 1000;
    if (u->timer < 0) {
        u->timer = timer_register_bsp(uhci_frame_tick, u, first_us);
        if (u->timer >= 0 && first_us != 1000) timer_set_interval(u->timer, 1000);
    }
    if (u->timer >= 0) timer_set_lazy(u->timer, !uhci_any_device(u));
}

static void uhci_timer_start(uhci_t *u) { uhci_timer_start_at(u, 1000); }

/* With a device on a port the frame timer must keep time (interrupt
 * endpoints are polled by the schedule); with none it need not wake the vCPU. */
static void uhci_timer_urgency(uhci_t *u)
{
    if (u->timer >= 0) timer_set_lazy(u->timer, !uhci_any_device(u));
}

static void uhci_timer_stop(uhci_t *u)
{
    if (u->timer >= 0) timer_unregister(u->timer);
    u->timer = -1;
}

/* Which instance's BAR4 window holds `port` (see the file comment). */
static uhci_t *uhci_at(UINT16 port)
{
    for (UINTN i = 0; i < g_uhci_count; i++) {
        uhci_t *u = &g_uhci[i];
        UINT8 off = (UINT8)(PCI_BAR0 + g_uhci_bar[i] * 4);
        UINT16 base = (UINT16)(pci_cfg_read32(u->pci->config, off) & 0xFFE0);
        if (base && port >= base && port < base + UHCI_REG_BYTES)
            return u;
    }
    return NULL;
}

static UINT16 uhci_off(UINT16 port) { return (UINT16)(port & 0x1F); }

static UINT8 uhci_read8(UINT16 port)
{
    uhci_t *u = uhci_at(port);
    if (!u) return 0xFF;
    UINT16 o = uhci_off(port);
    if (o == 0x06 || o == 0x07) {
        UINT16 f = uhci_frnum_read(u);
        return (UINT8)(o == 0x06 ? f & 0xFF : f >> 8);
    }
    return u->r[o];
}

static UINT16 uhci_read16(UINT16 port)
{
    uhci_t *u = uhci_at(port);
    if (!u) return 0xFFFF;
    UINT16 o = uhci_off(port);
    if (o == 0x06) return uhci_frnum_read(u);
    return (UINT16)(u->r[o] | ((UINT16)u->r[(UINT16)((o + 1) & 0x1F)] << 8));
}

/* Byte writes.  Everything not listed is READ-ONLY — that is the reference's
 * shape (86Box uhci_reg_write has a bare `default: break;`) and it is what
 * makes the register file a decoder rather than a scratchpad. */
static void uhci_write8_u(uhci_t *u, UINT16 o, UINT8 val)
{
    switch (o) {
    case 0x02:                                               /* USBSTS: W1C */
        u->r[0x02] &= (UINT8)~(val & 0x3F);
        /* QEMU: «the chip spec is not coherent, so we add a hidden register
         * to distinguish between IOC and SPD» — cleared with USBINT. */
        if (val & STS_USBINT) u->status2 = 0;
        uhci_irq_refresh(u);
        break;
    case 0x04:  u->r[0x04] = (UINT8)(val & 0x0F); uhci_irq_refresh(u); break;   /* USBINTR */
    case 0x09:  u->r[0x09] = (UINT8)(val & 0xF0);   break;   /* FRBASEADD 4K-aligned */
    case 0x0A:
    case 0x0B:  u->r[o]    = val;                   break;
    case 0x0C:  u->r[0x0C] = (UINT8)(val & 0x7F);   break;   /* SOFMOD */
    default:    break;
    }
}

static void uhci_write8(UINT16 port, UINT8 val)
{
    uhci_t *u = uhci_at(port);
    if (u) uhci_write8_u(u, uhci_off(port), val);
}

static void uhci_write16_u(uhci_t *u, UINT16 o, UINT16 val)
{
    if (o == 0x00 || o == 0x10 || o == 0x12)
        debug_printf(DBG_CLS_USB, "[%a] w%x <- %x\n", u->name, (UINT64)o, (UINT64)val);
    switch (o) {
    case 0x00:
        /* USBCMD.  Run/Stop drives USBSTS.HCHalted (bit 5) — setting Run
         * clears it, clearing Run sets it.  A guest polls exactly that to
         * know the schedule stopped, so it cannot be left to the caller. */
        if ((val & 0x0001) && uhci_halted(u)) {
            u->r[0x03] &= (UINT8)~0x20;
            uhci_frnum_start(u);                 /* §uhci-frnum — counting from here */
            uhci_timer_start(u);                 /* §uhci-sched */
        } else if (!(val & 0x0001) && !uhci_halted(u)) {
            uhci_frnum_latch(u);                 /* §uhci-frnum — the stop holds the value */
            u->r[0x03] |= 0x20;
            uhci_timer_stop(u);
        }
        /* §uhci-reset — the two reset bits.  UHCI 1.1 §2.1.1:
         *   GRESET (bit 2): the HC «sends the global reset signal on the USB
         *     and then resets all its logic»; SOFTWARE clears the bit after
         *     ≥10 ms — so the logic resets on the 0→1 edge and the bit itself
         *     stays readable as 1 until the driver writes it back to 0.
         *   HCRESET (bit 1): resets the HC's timers, counters and state
         *     machines; «this bit is reset by the Host Controller when the
         *     reset process is complete» — ours completes at once, so it is
         *     never seen as 1 (a driver polls for it to drop: Linux uhci-hcd
         *     waits up to 10 ms).
         * Before U0 the byte was stored as written: HCRESET stuck at 1
         * forever and neither bit reset anything. */
        if ((val & 0x0004) && !(u->r[0x00] & 0x0004)) {
            uhci_reset(u);
            u->r[0x00] = 0x04;
            u->r[0x01] = 0;
            break;
        }
        if (val & 0x0002) {
            UINT8 gr = (UINT8)(u->r[0x00] & 0x04);   /* GRESET is software's to drop */
            uhci_reset(u);
            u->r[0x00] = gr;
            break;
        }
        u->r[0x00] = (UINT8)(val & 0xFD);
        u->r[0x01] = 0;
        break;
    case 0x06:                                   /* FRNUM: 11 bits */
        /* §uhci-frnum — «While Run/Stop=0, the FRNUM register can be
         * reprogrammed» (UHCI 1.1 Table 4); a running HC owns it.  QEMU
         * takes the write only while HCHalted — same. */
        if (!uhci_halted(u)) break;
        u->r[0x06] = (UINT8)(val & 0xFF);
        u->r[0x07] = (UINT8)((val >> 8) & 0x07);
        break;
    case 0x10:
    case 0x12: {
        /* PORTSC.  Three classes of bit in one register, which is why this
         * is not a plain masked store: 0x1244 are writable, 0x080A are
         * write-1-to-clear status, and the rest are hardwired or read-only.
         * Same expression as 86Box usb.c. */
        UINT16 old = (UINT16)(u->r[o] | ((UINT16)u->r[o + 1] << 8));
        /* §uhci-port-en — «Ports can be enabled by host software only» and
         * only onto a device: with Current Connect Status (bit 0) clear the
         * enable write is dropped (QEMU: «enabled may only be set if a device
         * is connected»).  No device can attach yet, so today a port never
         * enables — which is what an empty root port does. */
        if (!(old & 0x0001)) val = (UINT16)(val & ~0x0004);
        /* Port Reset 0→1 with a device: the device sees USB reset (QEMU). */
        {
            usb_device_t *d = u->port_dev[(o - 0x10) >> 1];
            if (d && (old & PORT_CCS) && (val & 0x0200) && !(old & 0x0200) && d->reset) d->reset(d);
        }
        UINT16 nv  = (UINT16)(((old & 0xEDBB) | (val & 0x1244)) & ~(val & 0x080A));
        u->r[o]     = (UINT8)(nv & 0xFF);
        u->r[o + 1] = (UINT8)(nv >> 8);
        break;
    }
    default:
        uhci_write8_u(u, o, (UINT8)(val & 0xFF));
        uhci_write8_u(u, (UINT16)((o + 1) & 0x1F), (UINT8)(val >> 8));
        break;
    }
}

static void uhci_write16(UINT16 port, UINT16 val)
{
    uhci_t *u = uhci_at(port);
    if (u) uhci_write16_u(u, uhci_off(port), val);
}

static UINT32 uhci_read32(UINT16 port)
{
    return (UINT32)uhci_read16(port) | ((UINT32)uhci_read16((UINT16)(port + 2)) << 16);
}

static void uhci_write32(UINT16 port, UINT32 val)
{
    uhci_write16(port, (UINT16)(val & 0xFFFF));
    uhci_write16((UINT16)(port + 2), (UINT16)(val >> 16));
}

/* ================================================================== */
/* Instances                                                           */
/* ================================================================== */

uhci_t *uhci_create(pci_device_t *pci, UINT8 bar_num, UINT8 irq_pin, const char *name)
{
    if (!pci || g_uhci_count >= UHCI_MAX_INSTANCES) return NULL;
    uhci_t *u = &g_uhci[g_uhci_count];
    g_uhci_bar[g_uhci_count] = bar_num;
    g_uhci_count++;
    u->pci     = pci;
    u->irq_pin = irq_pin;
    u->name    = name;
    u->timer   = -1;
    uhci_reset(u);

    pci_register_io_bar(pci, bar_num, UHCI_REG_BYTES);
    pci_bar_set_read8  (pci, bar_num, uhci_read8);
    pci_bar_set_write8 (pci, bar_num, uhci_write8);
    pci_bar_set_read16 (pci, bar_num, uhci_read16);
    pci_bar_set_write16(pci, bar_num, uhci_write16);
    pci_bar_set_read32 (pci, bar_num, uhci_read32);
    pci_bar_set_write32(pci, bar_num, uhci_write32);
    return u;
}

/* ================================================================== */
/* Snapshot payload                                                    */
/* ================================================================== */

UINT32 uhci_snap_size(void) { return UHCI_SNAP_BYTES; }

void uhci_snap_save(uhci_t *u, void *buf)
{
    UINT8 *p = (UINT8 *)buf;
    for (UINTN i = 0; i < UHCI_REG_BYTES; i++) p[i] = u->r[i];
    /* §uhci-sched — the hidden IOC/SPD cause, and the next frame to walk. */
    p[UHCI_REG_BYTES + 0] = u->status2;
    p[UHCI_REG_BYTES + 1] = u->irq_level;
    p[UHCI_REG_BYTES + 2] = (UINT8)(u->fr_next & 0xFF);
    p[UHCI_REG_BYTES + 3] = (UINT8)(u->fr_next >> 8);
    /* §uhci-frnum — a running counter lives in fr_base/fr_t0, not r[]:
     * the image carries the value it reads as now. */
    UINT16 f = uhci_frnum_now(u);
    p[0x06] = (UINT8)(f & 0xFF);
    p[0x07] = (UINT8)(f >> 8);
    /* §usb-snap (U6) — how far into that frame we are, in ns (architectural
     * units, as the PIT carries its count — not a host TSC value). */
    UINT32 ph = uhci_halted(u) ? 0 : uhci_frame_phase_ns(u);
    for (int i = 0; i < 4; i++) p[UHCI_REG_BYTES + 4 + i] = (UINT8)(ph >> (8 * i));
}

EFI_STATUS uhci_snap_load(uhci_t *u, const void *buf, UINT32 size)
{
    /* Older payloads: UHCI_REG_BYTES (U0/U1) = no hidden state, the engine
     * restarts at the saved FRNUM · UHCI_SNAP_BYTES_V2 (U2–U5) = no frame
     * phase, the frame boundary restarts at the load. */
    if (size != UHCI_REG_BYTES && size != UHCI_SNAP_BYTES_V2 && size != UHCI_SNAP_BYTES)
        return EFI_COMPROMISED_DATA;
    const UINT8 *p = (const UINT8 *)buf;
    uhci_timer_stop(u);
    for (UINTN i = 0; i < UHCI_REG_BYTES; i++) u->r[i] = p[i];
    u->status2 = 0;
    u->pending_int = 0;
    UINT32 phase_ns = 0;
    if (size == UHCI_SNAP_BYTES)
        for (int i = 0; i < 4; i++) phase_ns |= (UINT32)p[UHCI_REG_BYTES + 4 + i] << (8 * i);
    if (phase_ns >= 1000000u) phase_ns = 0;
    if (!uhci_halted(u)) {                      /* §uhci-frnum — running: count on from the saved value */
        uhci_frnum_start(u);
        u->fr_t0 -= (UINT64)phase_ns * tsc_per_us / 1000u;   /* …that far into the frame */
    }
    BOOLEAN lv = FALSE;
    u->fr_next = uhci_frnum_now(u);
    if (size != UHCI_REG_BYTES) {
        u->status2 = p[UHCI_REG_BYTES + 0];
        lv         = p[UHCI_REG_BYTES + 1] != 0;
        u->fr_next = (UINT16)((p[UHCI_REG_BYTES + 2] | ((UINT16)p[UHCI_REG_BYTES + 3] << 8)) & 0x7FF);
    }
    /* The pin's level is part of pci_irq's own snapshot; take it as saved so
     * the refresh below does not assert/deassert twice. */
    u->irq_level = lv;
    if (!uhci_halted(u)) {
        UINT16 keep = u->fr_next;
        uhci_timer_start_at(u, 1000u - phase_ns / 1000u);   /* tick on the frame boundary, as before the save */
        u->fr_next = keep;
    }
    debug_printf(DBG_CLS_PCI,
                 "[%a] snap load: CMD=%x STS=%x FRNUM=%x PORTSC=%x/%x\n", u->name,
                 (UINT64)u->r[0x00], (UINT64)u->r[0x02],
                 (UINT64)(u->r[0x06] | ((UINT16)u->r[0x07] << 8)),
                 (UINT64)(u->r[0x10] | ((UINT16)u->r[0x11] << 8)),
                 (UINT64)(u->r[0x12] | ((UINT16)u->r[0x13] << 8)));
    return EFI_SUCCESS;
}
