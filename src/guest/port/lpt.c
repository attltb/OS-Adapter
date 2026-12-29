/*
 * src/guest/port/lpt.c — parallel port (SPP).
 *
 * Reference: 86Box device/lpt.c.  Scope: docs/device/DESIGN-SERIAL-LPT.md §2.2 —
 * SPP is complete here; the ECP register surface (ECR at base+0x402 and the
 * extended window) arrives with the super I/O in M3, because ECP is a mode
 * the super I/O turns on, not a mode the port powers up in.
 */

#include "guest/port/lpt.h"
#include "guest/ioport.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/snapshot.h"

#define LPT_FIFO_SIZE 16

struct lpt_port_s {
    UINT8   index;
    BOOLEAN populated;
    UINT16  addr;           /* 0xFFFF = not decoded */
    UINT8   irq;            /* 0xFF = no interrupt line */

    UINT8   dat;            /* data latch — what we last drove out */
    UINT8   in_dat;         /* what a device drove back at us */
    UINT8   ctrl;           /* raw control register as written */
    BOOLEAN strobe;
    BOOLEAN enable_irq;     /* control bit 4 */
    BOOLEAN irq_state;

    /* Mode gates the super I/O drives (see lpt.h). */
    BOOLEAN ext, ecp, epp;
    UINT8   ecr;            /* what the guest last wrote to the ECR */
    UINT8   cnfgb_readout;  /* CNFGB bits 5:0 — the SIO owns these (lpt.h) */
    UINT8   fifo_threshold; /* ECP service threshold — the SIO owns it too */
    BOOLEAN fifo_ready;     /* count crossed the threshold → ECR bit 2 */

    /* ECP FIFO — 16 bytes, the depth every 8-bit ECP part reports through
     * CNFGA.  It exists for the MODES that keep bytes (test FIFO), not for
     * transfers: see lpt_fifo_push. */
    UINT8   fifo[LPT_FIFO_SIZE];
    UINT8   fifo_head, fifo_count;

    const lpt_dev_ops_t *ops;
    void                *priv;
};

static lpt_port_t g_lpt[LPT_PORT_MAX];

static lpt_port_t *lpt_by_addr(UINT16 port)
{
    for (int i = 0; i < LPT_PORT_MAX; i++) {
        lpt_port_t *p = &g_lpt[i];
        if (!p->populated || p->addr == 0xFFFF)
            continue;
        if (port >= p->addr && port < (UINT16)(p->addr + (p->epp ? 8 : 3)))
            return p;
        /* ECP's second window sits 0x400 above the base — 0x778-0x77A for the
         * usual 0x378 port.  It exists only while ECP is enabled, which is
         * what makes "is this an ECP port?" answerable by probing. */
        if (p->ecp && port >= (UINT16)(p->addr + 0x400) &&
                      port <  (UINT16)(p->addr + 0x403))
            return p;
    }
    return NULL;
}

/* Raw control — what the port itself holds, before the read-back fixup.
 * The data-direction decision uses THIS, not what the guest reads back. */
static UINT8 lpt_ctrl_raw(const lpt_port_t *p)
{
    if (p->ops && p->ops->read_ctrl)
        return (UINT8)((p->ops->read_ctrl((lpt_port_t *)p, p->priv) & 0xEF) |
                       (p->enable_irq ? 0x10 : 0x00));
    return (UINT8)(0xC0 | p->ctrl);
}

/* What the guest reads at base+2.
 *
 * ★Bit 5 always reads back as 1 on a plain SPP port: there is no direction
 * control to report, the two top bits float high, and the guest is looking at
 * an open bus for them.  86Box does the same (lpt_get_ctrl adds 0x20 when
 * neither ECP nor EPP is on).  It matters — SeaBIOS's detect_parport clears
 * this bit and writes it back before probing the data latch, and a port that
 * reported it as 0 would answer a different question than a real one. */
static UINT8 lpt_ctrl_read(const lpt_port_t *p)
{
    /* In ECP the direction bit is real and reads back what was written, so the
     * SPP fixup must not apply — a guest that set the port to input would be
     * told it had not. */
    if (p->ecp)
        return (UINT8)((lpt_ctrl_raw(p) & 0xFC) | (p->ctrl & 0x03));
    if (p->epp)
        return lpt_ctrl_raw(p);
    return (UINT8)(lpt_ctrl_raw(p) | 0x20);
}

/* Status at base+1.
 *
 * ★The constant is the whole point of this file for M2.  With nothing
 * plugged in, the five status lines are pulled to their idle levels by the
 * port's own terminations: BUSY high (the register inverts it, so it reads
 * back as "not busy"), nACK high, PaperOut low, Select high, nError high.
 * That is 0xD8, and 86Box hardcodes exactly that for the no-device case
 * (lpt.c:801).  The low three bits are open bus and read as 1 on SPP.
 *
 * A port that returned 0x00 here would look "busy with a paper jam" to every
 * driver in the era; a port that returned 0xFF would look like it has an
 * interrupt pending.  Neither is a port with nothing attached. */
static UINT8 lpt_status_read(const lpt_port_t *p)
{
    /* ★The low three bits stop being open bus once the port is in an extended
     * mode: the ECP/EPP register set defines them (bit 0 = EPP timeout, bit 1
     * reserved, bit 2 = nIRQ).  So a guest can tell SPP from ECP by reading
     * status alone — which is exactly what a detection routine does. */
    UINT8 low_bits = 0x07;                  /* SPP: open bus */
    if (p->ext)
        low_bits = (UINT8)(0x03 | (p->irq_state ? 0x00 : 0x04));
    if (p->ecp || p->epp)
        low_bits = (UINT8)((p->epp ? 0x02 : 0x03) | 0x04);
    if (p->ops && p->ops->read_status)
        return (UINT8)((p->ops->read_status((lpt_port_t *)p, p->priv) & 0xF8) | low_bits);
    return (UINT8)(0xD8 | low_bits);
}

static void lpt_irq_update(lpt_port_t *p, BOOLEAN raise)
{
    if (p->irq == 0xFF) { p->irq_state = FALSE; return; }
    BOOLEAN want = raise && p->enable_irq;
    if (want == p->irq_state) return;
    if (want) gsi_raise(p->irq);
    else      gsi_lower(p->irq);
    p->irq_state = want;
}

void lpt_raise_ack(lpt_port_t *p)
{
    if (!p) return;
    /* nACK's trailing edge is the interrupt.  With no device attached there
     * is no source for it, which is why the IRQ path is exercised by the
     * negative control rather than by a passing test (DESIGN-SERIAL-LPT §3.2⑤). */
    lpt_irq_update(p, TRUE);
    lpt_irq_update(p, FALSE);
}

void lpt_set_status(lpt_port_t *p, UINT8 bit, BOOLEAN asserted)
{
    (void)p; (void)bit; (void)asserted;
    /* Status is sourced from the attached device's read_status callback, so
     * there is no port-side latch to poke.  The entry point exists so layer 3
     * has one shape to code against; it becomes real if a device ever needs
     * to push rather than be polled. */
}

void lpt_rx_push(lpt_port_t *p, UINT8 b)
{
    if (p) p->in_dat = b;
}

/* ------------------------------------------------------------------ */

/* ECR — the register that says "this is an ECP port".
 *
 * ★Bits 1..0 are NOT storage: they report the FIFO's fill state, and a
 * detection routine reads them to tell a real ECR from a register that merely
 * remembers bytes.  With no device attached our FIFO is permanently empty, so
 * they read 01 — which is also what the reference reports for every non-FIFO
 * mode (86Box device/lpt.c: `ret |= 0x01` when the mode is at or below PS/2).
 *
 * The upper three bits are the mode and read back as written.  Actual FIFO
 * TRANSFERS are out of scope while nothing is plugged in
 * (docs/device/DESIGN-SERIAL-LPT.md §7 Q1) — there is no second party to move bytes
 * to, so a FIFO that reported anything but "empty" would be lying. */
/* ---- ECP FIFO -------------------------------------------------------
 *
 * ★WHY THERE IS A FIFO HERE AT ALL, given that §7 Q1 scoped ECP TRANSFERS
 * out: because "is this an ECP port?" is answered by a FIFO, not by a
 * register.  Measured 2026-08-16 — Win95's DETECTLPT puts the ECR in mode 110
 * (test FIFO), writes one byte to base+0x400, and reads the ECR back expecting
 * the empty bit to have CLEARED.  While our FIFO did not exist it stayed set
 * and the port was filed as a plain *PNP0400 printer port.
 *
 * ★Test FIFO is exactly the mode that does NOT transfer — the ECP spec makes
 * it a self-test buffer, and the reference's drain timer skips it outright
 * (86Box lpt.c: `if ((dev->ecr & 0xe0) != 0xc0) switch (dev->state)`).  So a
 * port with nothing attached can exercise the whole thing, the same way
 * loopback lets an unconnected UART exercise its own data path.
 *
 * Forward mode (010) is the other half and it does NOT keep bytes here: with
 * no device attached the port sees a permanently ready peripheral (status
 * 0xD8 = not busy), so a byte clocks straight out and the FIFO reads empty.
 * That is the same instantaneous-transmission decision com.c documents. */

static BOOLEAN lpt_fifo_empty(const lpt_port_t *p) { return p->fifo_count == 0; }
static BOOLEAN lpt_fifo_full (const lpt_port_t *p) { return p->fifo_count >= LPT_FIFO_SIZE; }

/* §fifo-ready — ECR bit 2 (serviceIntr) is a STATUS the FIFO drives, not a bit
 * the guest's last write left behind, and it is edge-shaped: the reference sets
 * it when a push takes the count to the threshold and clears it when a pop
 * takes the count back under (86Box utils/fifo.c: `if (count >= trigger_len)
 * ready = 1` on write, `if (count < trigger_len) ready = 0` on read).  Keeping
 * the same asymmetry matters — evaluating `count >= threshold` fresh on every
 * ECR read would answer for the EMPTY fifo too, and with the W83877F's reset
 * threshold of 0 that is a different answer than the reference gives. */
static void lpt_fifo_reset(lpt_port_t *p)
{
    p->fifo_head = p->fifo_count = 0;
    p->fifo_ready = FALSE;
}

static void lpt_fifo_push(lpt_port_t *p, UINT8 v)
{
    if (lpt_fifo_full(p)) return;
    p->fifo[(p->fifo_head + p->fifo_count) % LPT_FIFO_SIZE] = v;
    p->fifo_count++;
    if (p->fifo_count >= p->fifo_threshold)
        p->fifo_ready = TRUE;
}

static UINT8 lpt_fifo_pop(lpt_port_t *p)
{
    if (lpt_fifo_empty(p)) return 0xFF;
    UINT8 v = p->fifo[p->fifo_head];
    p->fifo_head = (UINT8)((p->fifo_head + 1) % LPT_FIFO_SIZE);
    p->fifo_count--;
    if (p->fifo_count < p->fifo_threshold)
        p->fifo_ready = FALSE;
    return v;
}

/* ECR bits 1..0 are the FIFO's fill state, and only the modes that HAVE a
 * FIFO report it — 000/001 always read "empty" (86Box: `else ret |= 0x01`). */
static UINT8 lpt_ecr_read(const lpt_port_t *p)
{
    UINT8 ret = (UINT8)(p->ecr & 0xFC);

    if ((p->ecr & 0xE0) > 0x20) {
        /* Bit 2 = serviceIntr.  Not storage either: the FIFO drives it, and
         * which way round depends on which side of the FIFO needs servicing —
         * data waiting to be READ (test FIFO 110, reverse 011, or the control
         * direction bit set) versus room waiting to be FILLED.  Same split and
         * the same dmaEn gate as 86Box lpt.c lpt_fifo_d_ready_evt():
         *
         *     if (!(ecr & 0x08)) {
         *         if (mode==110 || mode==010 || (ctrl & 0x20))
         *             fifo_stat = ready ? 0x04 : 0x00;
         *         else
         *             fifo_stat = ready ? 0x00 : 0x04;
         *     }
         *     ... ret |= fifo_stat | (dma_stat & 0x04)     [lpt.c:935]
         *
         * ORed on top of the written bit, exactly as the reference does — we
         * have no DMA path, so dma_stat contributes nothing.
         *
         * Measured 2026-08-21 (win95-virge-sysanalysis): Win95's DETECTLPT sits
         * in mode 110 pushing bytes at base+0x400 to size the FIFO.  Both axes
         * already agreed on the depth — full sets on the 16th push — but the
         * oracle read D4/D6 against our D0/D1/D2, the difference being this bit
         * alone.  The W83877F's reset threshold is 0 (regs[0x05] & 0x0F, and
         * its reset leaves 0x05 clear), so one pushed byte is enough. */
        UINT8 mode = (UINT8)(p->ecr & 0xE0);
        if (!(p->ecr & 0x08)) {
            BOOLEAN read_side = (mode == 0xC0) || (mode == 0x40) ||
                                (lpt_ctrl_raw(p) & 0x20);
            if (read_side ? p->fifo_ready : !p->fifo_ready)
                ret |= 0x04;
        }
        if (lpt_fifo_full(p))  ret |= 0x02;
        if (lpt_fifo_empty(p)) ret |= 0x01;
    } else
        ret |= 0x01;

    return ret;
}

/* CNFGA / CNFGB — the two registers that exist ONLY in configuration mode
 * (ECR mode 111), and the ones a period OS uses to decide "is this really an
 * ECP port?".  Measured 2026-08-16: Win95's DETECTLPT writes ECR=0xF4 (mode
 * 111), reads base+0x400 and base+0x401, and puts the port down as a plain
 * *PNP0400 printer port when they read back as open bus — which is what we
 * were returning.  The reference answers 0x10 / 0x00 (86Box device/lpt.c
 * lpt_init: cnfga_readout = 0x10, cnfgb_readout = 0x00; the W83877F leaves
 * both at those defaults, unlike the PC87306/82091AA which override them).
 *
 * 0x10 is impID = 1 = "8-bit implementation, PWord = 1 byte", the only value
 * an 8-bit ECP port can honestly report.  CNFGB's bit 6 mirrors the current
 * interrupt line so a driver can see which IRQ the port is on without
 * triggering one.
 *
 * ★CNFGB's 0x00 above was the wrong half of the reference and it read back as
 * a measured difference for four months.  86Box's device/lpt.c lpt_init does
 * default it to 0x00 — but that is the GENERIC port, and every super I/O then
 * overrides it for its own part.  Ours is the W83877F, and sio_w83877.c:206
 * computes it from the chip's own ECP-IRQ selector:
 *
 *     lpt_set_cnfgb_readout(dev->lpt, ((dev->regs[0x27] & 0xe0) >> 2) | 0x07);
 *
 * with regs[0x27] resetting to 0x65 (ECPIRQ = bits 7:5 = 3), i.e. CNFGB reads
 * 0x1F.  We already model that register — superio.c:503 sets 0x65 with the
 * same meaning — we simply never handed it to this layer.  Measured 2026-08-21
 * (win95-virge-sysanalysis, both axes from one snapshot): Win95's DETECTLPT
 * writes ECR=0xF4, reads CNFGA (0x10 on both) and then CNFGB — 0x1F on the
 * oracle, 0x00 on us.  This is [[feedback_a_copy_of_the_machine_rots_silently]]
 * in one line: a constant copied out of the reference's generic layer instead
 * of asking the chip we claim to be.
 *
 * So the constant below is only the power-on value for a port nobody has
 * configured; the SIO owns it through lpt_set_cnfgb_readout(). */
#define LPT_CNFGA_READOUT  0x10
#define LPT_CNFGB_READOUT  0x00

static BOOLEAN lpt_in_config_mode(const lpt_port_t *p)
{
    return p->ecp && ((p->ecr & 0xE0) == 0xE0);
}

static UINT8 lpt_reg_read(lpt_port_t *p, UINT8 reg)
{
    switch (reg) {
        case 0: return (lpt_ctrl_raw(p) & 0x20) ? p->in_dat : p->dat;
        case 1: return lpt_status_read(p);
        case 2: return lpt_ctrl_read(p);

        /* Extended window, base+0x400.. — only reachable while ECP is on.
         *
         * ★base+0x400 and base+0x401 are MODE-DEPENDENT: in configuration mode
         * they are CNFGA/CNFGB, and in the FIFO modes they are the FIFO data
         * port, which we do not model (docs/device/DESIGN-SERIAL-LPT.md §7 Q1 — there
         * is nothing on the other end to move bytes to).  Open bus for the
         * modes we do not implement is the honest answer; answering CNFGA in
         * every mode would tell a driver the FIFO is a config register. */
        case 0x00 + 0x40:
            /* Mode decides what this address IS: CNFGA in configuration mode,
             * the FIFO data port in the modes that move bytes, open bus in the
             * rest.  Same dispatch the reference does (86Box `switch (dev->ecr
             * >> 5)` at case 0x0400). */
            if (lpt_in_config_mode(p))            return (UINT8)LPT_CNFGA_READOUT;
            if ((p->ecr & 0xE0) == 0x60 ||        /* 011 ECP reverse */
                (p->ecr & 0xE0) == 0xC0)          /* 110 test FIFO   */
                return lpt_fifo_empty(p) ? (UINT8)0xFF : lpt_fifo_pop(p);
            return 0xFF;
        case 0x01 + 0x40:
            return lpt_in_config_mode(p)
                     ? (UINT8)(p->cnfgb_readout | (p->irq_state ? 0x40 : 0x00))
                     : (UINT8)0xFF;
        case 0x02 + 0x40: return lpt_ecr_read(p);

        /* EPP address (base+3) and data (base+4..7).  §2.2 decided these get
         * "register read-back only" — the cycle has nowhere to go, so what
         * comes back is the input latch, exactly what the reference returns
         * (86Box lpt.c case 0x0003 / 0x0004...0x0007 → `dev->in_dat`; with no
         * peripheral attached its epp_request_read callback never fires and the
         * latch stays 0).  The decision was made and the window was then left
         * falling through to open bus, which is a different answer.
         *
         * Measured 2026-08-17, win95-predetect-trio64, Win95 Setup detection:
         *
         *     in b(37C..37F)   ours FF (4/321/1/5)   oracle 00 (4/1/1/5)
         *
         * — all samples, both axes.  The 0x37D column is the cost: the guest
         * probed it 321 times against our FF where one read of 00 satisfied the
         * oracle.  ★86Box's lpt_read starts at `ret = 0xff`, so 00 is not its
         * default — it is the latch, which is what says this window is decoded.
         *
         * EPP-active mirrors the reference's lpt_is_epp(): the super I/O gate,
         * or ECP parked in its EPP mode (ECR 100). */
        case 3: case 4: case 5: case 6: case 7:
            return (p->epp || (p->ecp && (p->ecr & 0xE0) == 0x80))
                     ? p->in_dat : (UINT8)0xFF;

        default: return 0xFF;
    }
}

static void lpt_reg_write(lpt_port_t *p, UINT8 reg, UINT8 val)
{
    switch (reg) {
        case 0: {
            /* Drive the data lines, unless the port is turned around.
             *
             * ★«Turned around» exists only where there is a direction to turn:
             * the bidirectional modes (Winbond ext / EPP), and in ECP the ECR
             * modes that honour it (000 SPP never, 001 PS/2 by CONTROL bit 5).
             * A plain SPP port has no direction — bit 5 is storage that reads
             * back as 1 — so it always drives.  86Box lpt_write (DTR / DATAR)
             * makes the same cut.  This used to gate on bit 5 everywhere, and
             * it showed the moment a printer was plugged in: SeaBIOS's INT 17h
             * reads CONTROL (bit 5 = 1 on SPP) and writes it back with STROBE,
             * the printer reports that bit back, and from then on no byte
             * reached the printer — it printed the last latched byte instead. */
            BOOLEAN drive;
            if (p->ecp) {
                UINT8 m = p->ecr & 0xE0;
                drive = !(p->ecr & 0xC0) && (m != 0x20 || !(lpt_ctrl_raw(p) & 0x20));
            } else {
                drive = !(p->ext || p->epp) || !(lpt_ctrl_raw(p) & 0x20);
            }
            if (drive && p->ops && p->ops->write_data)
                p->ops->write_data(p, p->priv, val);
            p->dat = val;
            break;
        }

        case 2: {
            if (p->ops && p->ops->write_ctrl)
                p->ops->write_ctrl(p, p->priv, val);
            /* STROBE is reported separately from the control write because a
             * printer latches the data byte on the strobe edge, not on the
             * data write (86Box lpt_strobe, lpt.c:477). */
            if (p->ops && p->ops->strobe)
                p->ops->strobe(p, p->priv, (UINT8)(p->strobe ? 1 : 0), val);
            p->strobe     = !!(val & 0x01);
            p->ctrl       = val;
            p->enable_irq = !!(val & 0x10);
            if (!p->enable_irq)
                lpt_irq_update(p, FALSE);
            break;
        }

        case 0x00 + 0x40:                   /* FIFO data port */
            if ((p->ecr & 0xE0) == 0xC0) {  /* 110 test FIFO — keeps bytes */
                lpt_fifo_push(p, val);
            } else if ((p->ecr & 0xE0) == 0x40) {
                /* 010 forward: straight out to whatever is attached, so the
                 * FIFO stays empty — see the block comment.  The port runs the
                 * handshake itself here: data, then a STROBE pulse, which is
                 * what a printer latches on (86Box lpt_fifo_out_callback:
                 * write_data, lpt_strobe(1), lpt_strobe(0)). */
                if (p->ops && p->ops->write_data)
                    p->ops->write_data(p, p->priv, val);
                if (p->ops && p->ops->strobe) {
                    p->ops->strobe(p, p->priv, 0, (UINT8)(p->ctrl | 0x01));
                    p->ops->strobe(p, p->priv, 1, (UINT8)(p->ctrl & ~0x01));
                }
            }
            break;

        case 0x02 + 0x40:                   /* ECR */
            /* The mode bits and the service/DMA bits are writable; the FIFO
             * status bits are not, and lpt_ecr_read supplies them.
             *
             * ★Leaving a FIFO mode empties the FIFO.  86Box does the same on
             * the transition to standard/PS-2, and it is what makes a probe's
             * second pass start from a known state instead of finding its own
             * leftovers. */
            if ((p->ecr & 0xC0) && !(val & 0xC0))
                lpt_fifo_reset(p);
            p->ecr = val;
            break;

        default:
            break;                          /* base+1 (status) is read-only */
    }
}

/* Register index for a decoded port: 0..7 in the primary window, and 0x40..0x42
 * for the ECP window 0x400 above it.  Folding the second window into the same
 * index space keeps one switch instead of two parallel ones. */
static UINT8 lpt_reg_index(const lpt_port_t *p, UINT16 port)
{
    UINT16 off = (UINT16)(port - p->addr);
    return (off >= 0x400) ? (UINT8)(0x40 + (off - 0x400)) : (UINT8)off;
}

static UINT8 lpt_io_read(UINT16 port)
{
    lpt_port_t *p = lpt_by_addr(port);
    if (!p) return 0xFF;
    UINT8 ret = lpt_reg_read(p, lpt_reg_index(p, port));
    debug_printf(DBG_CLS_PORT, "[LPT%d] read reg=%x val=%x\n",
                 (INT64)(p->index + 1), (INT64)lpt_reg_index(p, port), (INT64)ret);
    return ret;
}

static void lpt_io_write(UINT16 port, UINT8 val)
{
    lpt_port_t *p = lpt_by_addr(port);
    if (!p) return;
    debug_printf(DBG_CLS_PORT, "[LPT%d] write reg=%x val=%x\n",
                 (INT64)(p->index + 1), (INT64)lpt_reg_index(p, port), (INT64)val);
    lpt_reg_write(p, lpt_reg_index(p, port), val);
}

/* ------------------------------------------------------------------ */

/* Claim or release every address this port currently decodes.
 *
 * ★The width is a function of the MODE, so it has to be recomputed on every
 * mode change and not just at setup: turning ECP off while its 0x778 window
 * stayed registered would leave three addresses answering for a feature the
 * port no longer has, and the guest would keep detecting an ECP port. */
static void lpt_map(lpt_port_t *p, BOOLEAN on)
{
    if (!p || p->addr == 0xFFFF) return;
    UINT16 n = p->epp ? 8 : 3;
    for (UINT16 i = 0; i < n; i++) {
        ioport_set_read8 ((UINT16)(p->addr + i), on ? lpt_io_read : NULL);
        ioport_set_write8((UINT16)(p->addr + i), on ? lpt_io_write : NULL);
    }
    if (p->ecp) {
        for (UINT16 i = 0; i < 3; i++) {
            ioport_set_read8 ((UINT16)(p->addr + 0x400 + i), on ? lpt_io_read : NULL);
            ioport_set_write8((UINT16)(p->addr + 0x400 + i), on ? lpt_io_write : NULL);
        }
    }
}

/* Re-lay the decode after a mode change, keeping the address. */
static void lpt_remap(lpt_port_t *p)
{
    /* ★주소 0 은 포트가 아니다 — 0x00-0x07 은 8237 이 산다.  「없음」 표기가 두 개
     * (0xFFFF sentinel, 페이로드의 0) 이고 한쪽만 걸렀다가 로드가 남의 장치를 조용히
     * 지운 적이 있다 (92f4dbd4).  로더 쪽은 고쳤지만 방어는 여기에도 둔다 — 이 자리는
     * 「릴리즈할 주소」를 변수로 받는 곳이고, 그런 자리는 전부 같은 규칙이어야 한다. */
    if (!p || p->addr == 0xFFFF || p->addr == 0) return;
    /* Release the WIDEST possible span rather than the current one: the mode
     * that was in force when the old span was claimed may already be gone. */
    for (UINT16 i = 0; i < 8; i++) {
        ioport_set_read8 ((UINT16)(p->addr + i), NULL);
        ioport_set_write8((UINT16)(p->addr + i), NULL);
    }
    for (UINT16 i = 0; i < 3; i++) {
        ioport_set_read8 ((UINT16)(p->addr + 0x400 + i), NULL);
        ioport_set_write8((UINT16)(p->addr + 0x400 + i), NULL);
    }
    lpt_map(p, TRUE);
}

void lpt_set_ext(lpt_port_t *p, BOOLEAN on) { if (p) p->ext = on; }

/* CNFGB bits 5:0 belong to the super I/O part, bits 7:6 to the port itself
 * (bit 6 is the live interrupt line, added at read time).  Same split and the
 * same mask as the reference's lpt_set_cnfgb_readout(). */
/* ECP FIFO service threshold — the super I/O's, not the port's (W83877F:
 * CR05 bits 3:0).  Reference: 86Box lpt_set_fifo_threshold(). */
void lpt_set_fifo_threshold(lpt_port_t *p, UINT8 n)
{
    if (p) p->fifo_threshold = n;
}

void lpt_set_cnfgb_readout(lpt_port_t *p, UINT8 v)
{
    if (!p) return;
    p->cnfgb_readout = (UINT8)((p->cnfgb_readout & 0xC0) | (v & 0x3F));
}

void lpt_set_ecp(lpt_port_t *p, BOOLEAN on)
{
    if (!p || p->ecp == !!on) return;
    p->ecp = !!on;
    if (!p->ecp) p->ecr = 0x15;
    lpt_remap(p);
    debug_printf(DBG_CLS_PORT, "[LPT%d] ecp=%d\n",
                 (INT64)(p->index + 1), (INT64)p->ecp);
}

void lpt_set_epp(lpt_port_t *p, BOOLEAN on)
{
    if (!p || p->epp == !!on) return;
    p->epp = !!on;
    lpt_remap(p);
    debug_printf(DBG_CLS_PORT, "[LPT%d] epp=%d\n",
                 (INT64)(p->index + 1), (INT64)p->epp);
}

void lpt_port_remove(lpt_port_t *p)
{
    /* ★주소 0 은 포트가 아니다 — 0x00-0x07 은 8237 이 산다.  「없음」 표기가 두 개
     * (0xFFFF sentinel, 페이로드의 0) 이고 한쪽만 걸렀다가 로드가 남의 장치를 조용히
     * 지운 적이 있다 (92f4dbd4).  로더 쪽은 고쳤지만 방어는 여기에도 둔다 — 이 자리는
     * 「릴리즈할 주소」를 변수로 받는 곳이고, 그런 자리는 전부 같은 규칙이어야 한다. */
    if (!p || p->addr == 0xFFFF || p->addr == 0) return;
    for (UINT16 i = 0; i < 8; i++) {
        ioport_set_read8 ((UINT16)(p->addr + i), NULL);
        ioport_set_write8((UINT16)(p->addr + i), NULL);
    }
    for (UINT16 i = 0; i < 3; i++) {
        ioport_set_read8 ((UINT16)(p->addr + 0x400 + i), NULL);
        ioport_set_write8((UINT16)(p->addr + 0x400 + i), NULL);
    }
    if (p->irq != 0xFF && p->irq_state) {
        gsi_lower(p->irq);
        p->irq_state = FALSE;
    }
    p->addr = 0xFFFF;
}

void lpt_port_setup(lpt_port_t *p, UINT16 addr, UINT8 irq)
{
    if (!p) return;
    lpt_port_remove(p);
    p->irq = irq;
    if (addr == 0xFFFF) return;
    p->addr = addr;
    lpt_map(p, TRUE);
    debug_printf(DBG_CLS_PORT, "[LPT%d] setup addr=%x irq=%x\n",
                 (INT64)(p->index + 1), (INT64)addr, (INT64)irq);
}

void lpt_port_reset(lpt_port_t *p)
{
    if (!p) return;
    p->dat = p->in_dat = 0;
    p->ctrl = 0;
    p->strobe = FALSE;
    p->enable_irq = FALSE;
    p->irq_state = FALSE;
    /* ★ECR powers up at 0x15, not 0: mode 000 (SPP), serviceIntr and
     * nErrIntrEn set, FIFO empty.  Same value the reference resets to
     * (86Box lpt.c: dev->ecr = 0x15).  Zero would tell a driver the ECP
     * interrupts are armed on a port that cannot raise them. */
    p->ecr = 0x15;
    p->cnfgb_readout = LPT_CNFGB_READOUT;
    lpt_fifo_reset(p);
    /* ext/ecp/epp are NOT cleared here: they are the super I/O's decision, not
     * port state, and a port reset must not silently undo the chip's mode. */
}

lpt_port_t *lpt_port_get(int port)
{
    if (port < 0 || port >= LPT_PORT_MAX) return NULL;
    return g_lpt[port].populated ? &g_lpt[port] : NULL;
}

BOOLEAN lpt_decodes(UINT16 addr)
{
    for (int i = 0; i < LPT_PORT_MAX; i++)
        if (g_lpt[i].populated && g_lpt[i].addr == addr) return TRUE;
    return FALSE;
}

BOOLEAN lpt_attach(int port, const lpt_dev_ops_t *ops, void *priv)
{
    lpt_port_t *p = lpt_port_get(port);
    if (!p || p->ops) return FALSE;
    p->ops  = ops;
    p->priv = priv;
    return TRUE;
}

void lpt_detach(int port)
{
    lpt_port_t *p = lpt_port_get(port);
    if (!p) return;
    p->ops = NULL;
    p->priv = NULL;
}

/* ------------------------------------------------------------------ */
/* Snapshot                                                             */
/*                                                                      */
/* ★The MODE is the part that matters here.  ecp/epp decide how many    */
/* addresses this port decodes, so a load that restored the registers   */
/* but not the mode would come back as a port whose 0x778 window has    */
/* vanished — and the guest, which detected an ECP printer port before  */
/* the save, would be talking to nothing.  They arrive from the super   */
/* I/O at run time and are not re-derivable from the port alone, which  */
/* is exactly why they have to travel.                                  */
/* ------------------------------------------------------------------ */

#define LPT_SNAP_SLOT  48
#define LPT_SNAP_SIZE  (LPT_SNAP_SLOT * LPT_PORT_MAX)

/* Release the widest span this port could hold, without touching the PIC —
 * see the same note in com.c: the line level travels as data. */
static void lpt_unmap_span(UINT16 addr)
{
    /* 0xFFFF = 「슬롯 없음」 sentinel.  ★0 도 주소가 아니다 — ISA LPT 는 0x0000 에
     * 디코드하지 않고, 그 자리(0x00-0x07)는 8237 의 주소/카운트 레지스터다.  겉보기가
     * 같은 두 「없음」 표기를 그대로 통과시키면 남의 장치를 조용히 지운다. */
    if (addr == 0xFFFF || addr == 0) return;
    for (UINT16 i = 0; i < 8; i++) {
        ioport_set_read8 ((UINT16)(addr + i), NULL);
        ioport_set_write8((UINT16)(addr + i), NULL);
    }
    for (UINT16 i = 0; i < 3; i++) {
        ioport_set_read8 ((UINT16)(addr + 0x400 + i), NULL);
        ioport_set_write8((UINT16)(addr + 0x400 + i), NULL);
    }
}

static UINT32 lpt_snap_size(void) { return LPT_SNAP_SIZE; }

static UINT32 lpt_snap_fingerprint(void)
{
    UINT32 fp = 0;
    for (int i = 0; i < LPT_PORT_MAX; i++)
        if (g_lpt[i].populated) fp |= (1u << i);
    return fp;
}

static void lpt_snap_save(void *buf)
{
    UINT8 *b = (UINT8 *)buf;
    for (UINTN i = 0; i < LPT_SNAP_SIZE; i++) b[i] = 0;

    for (int i = 0; i < LPT_PORT_MAX; i++) {
        const lpt_port_t *p = &g_lpt[i];
        UINT8 *s = b + (UINTN)i * LPT_SNAP_SLOT;

        /* §canonical — com.c 의 같은 주석 참조.  없는 슬롯은 전부 0. */
        if (!p->populated) continue;

        s[0]  = 1;
        s[1]  = (UINT8)(p->addr & 0xFF);
        s[2]  = (UINT8)(p->addr >> 8);
        s[3]  = p->irq;
        s[4]  = p->dat;
        s[5]  = p->in_dat;
        s[6]  = p->ctrl;
        s[7]  = p->strobe ? 1 : 0;
        s[8]  = p->enable_irq ? 1 : 0;
        s[9]  = p->irq_state ? 1 : 0;
        s[10] = p->ext ? 1 : 0;
        s[11] = p->ecp ? 1 : 0;
        s[12] = p->epp ? 1 : 0;
        s[13] = p->ecr;
        s[14] = 0;                  /* §canonical — head 를 0 으로 편다 */
        s[15] = p->fifo_count;
        for (int k = 0; k < p->fifo_count && k < LPT_FIFO_SIZE; k++)
            s[16 + k] = p->fifo[(p->fifo_head + k) % LPT_FIFO_SIZE];
    }
}

static EFI_STATUS lpt_snap_load(const void *buf, UINT32 size)
{
    if (size != LPT_SNAP_SIZE) return EFI_COMPROMISED_DATA;
    const UINT8 *b = (const UINT8 *)buf;

    for (int i = 0; i < LPT_PORT_MAX; i++) {
        lpt_port_t *p = &g_lpt[i];
        const UINT8 *s = b + (UINTN)i * LPT_SNAP_SLOT;

        lpt_unmap_span(p->addr);

        p->populated  = s[0] ? TRUE : FALSE;
        /* §canonical 의 역변환.  페이로드에서 「없는 슬롯」은 전부 0 이지만 메모리
         * 안의 「없음」은 0 이 아니라 0xFFFF (lpt_dev_init 이 쓰는 sentinel) 다.
         * 0 을 그대로 실으면 「I/O 0x0000 에 놓인 LPT」가 되고, ★다음 로드가 이
         * 슬롯을 unmap 하면서 0x00-0x07 의 핸들러를 지운다 — 거기 사는 것은 8237 이다.
         *
         * ★부팅 로드만 멀쩡했던 이유가 정확히 이것이다: 그때는 lpt_dev_init 이 방금
         * 0xFFFF 를 넣어 둔 뒤라 unmap 이 no-op 이고, 터지는 것은 두 번째 로드부터다.
         * (증상: SR 의 음악이 중간 로드에서만 무한반복.  게스트가 in al,0x03 으로
         * 미점유 0xFF 를 받아 재생 위치를 「버퍼 크기」라는 불가능한 값으로 계산하고,
         * 「앞으로 채울 여유」산술이 영구히 틀어져 믹서를 다시 안 돌렸다.) */
        p->addr       = p->populated
                      ? (UINT16)(s[1] | ((UINT16)s[2] << 8))
                      : 0xFFFF;
        p->irq        = s[3];
        p->dat        = s[4];
        p->in_dat     = s[5];
        p->ctrl       = s[6];
        p->strobe     = s[7] ? TRUE : FALSE;
        p->enable_irq = s[8] ? TRUE : FALSE;
        p->irq_state  = s[9] ? TRUE : FALSE;
        p->ext        = s[10] ? TRUE : FALSE;
        p->ecp        = s[11] ? TRUE : FALSE;
        p->epp        = s[12] ? TRUE : FALSE;
        p->ecr        = s[13];
        p->fifo_head  = s[14];
        p->fifo_count = s[15];
        for (int k = 0; k < LPT_FIFO_SIZE; k++) p->fifo[k] = s[16 + k];

        /* Mode is restored before the claim, so lpt_map lays down the span the
         * mode calls for — the same ordering superio.c's lpt_handler uses. */
        if (p->populated && p->addr != 0xFFFF)
            lpt_map(p, TRUE);
    }
    return EFI_SUCCESS;
}

static snapshot_device_ops_t lpt_snap_ops = {
    .name        = "lpt",
    .magic       = 0x2054504CU,      /* 'LPT ' */
    .version     = 2,               /* v2: ECP FIFO */
    .size        = lpt_snap_size,
    .fingerprint = lpt_snap_fingerprint,
    .save        = lpt_snap_save,
    .load        = lpt_snap_load,
};

void lpt_dev_init(BOOLEAN enabled)
{
    for (int i = 0; i < LPT_PORT_MAX; i++) {
        lpt_port_t *p = &g_lpt[i];
        p->index = (UINT8)i;
        p->addr  = 0xFFFF;
        p->irq   = 0xFF;
        p->ops   = NULL;
        p->priv  = NULL;
        p->populated = enabled && (i == 0);   /* a W83877F carries one LPT */
        lpt_port_reset(p);
        if (p->populated)
            lpt_port_setup(p, LPT1_ADDR, LPT1_IRQ);
    }

    snapshot_register(&lpt_snap_ops);

    serial_printf("[LPT] %a\n",
                  enabled ? "enabled (LPT1 378/IRQ7)"
                          : "disabled — no parallel port in this chassis");
}
