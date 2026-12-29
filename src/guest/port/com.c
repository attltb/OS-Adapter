#define _GNU_SOURCE   /* PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP */
/*
 * src/guest/port/com.c — 16550A UART.
 *
 * Reference: 86Box device/serial.c (ns16550_device).  Bit-level semantics
 * below are mirrored from it; where we deliberately differ, the comment says
 * so and why.  docs/device/DESIGN-SERIAL-LPT.md §2.1 is the scope table.
 *
 * ★TRANSMISSION IS INSTANTANEOUS HERE, and that is a scoped decision, not an
 * oversight (DESIGN-SERIAL-LPT §7 Q2).  A real UART clocks a byte out over
 * ~10 bit times, and 86Box models that with a transmit timer whose period
 * comes from the divisor latch.  We hold the divisor and report it back, but
 * a written byte reaches its destination before the OUT instruction retires,
 * so THRE re-asserts immediately.  Nothing in the detection paths depends on
 * the delay (SeaBIOS polls THRE, DOS INT 14h polls THRE), and with no device
 * attached there is no second party whose timing could disagree.  A device that
 * does have a pace says so itself (com_dev_ops_t.tx_state): THRE/TEMT follow it.
 */

#include "tools/evpoint.h"   /* com.line (DESIGN-MACRO §5.3) */
#include "guest/port/com.h"
#include "guest/ioport.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/snapshot.h"

#include <pthread.h>

/* int_status bits — the CONDITIONS, kept separate from IIR because several
 * conditions can be true at once and IIR only shows the winner.  Same split
 * and same bit assignment as 86Box (serial.c:41). */
#define COM_INT_LSR      0x01
#define COM_INT_TIMEOUT  0x02
#define COM_INT_RECEIVE  0x04
#define COM_INT_TRANSMIT 0x08
#define COM_INT_MSR      0x10

#define COM_FIFO_SIZE 16

struct com_port_s {
    UINT8   index;          /* 0 = COM1 */
    BOOLEAN populated;      /* the chassis has this port at all */
    UINT16  addr;           /* 0xFFFF = not decoded */
    UINT8   irq;            /* 0xFF = no interrupt line */

    /* Register file. */
    UINT8   ier, iir, lcr, mcr, lsr, msr, scratch, fcr;
    UINT16  divisor;        /* DLL/DLM behind LCR.DLAB */
    UINT8   int_status;
    UINT8   msr_set;        /* line levels a layer-3 device drives */

    /* Receive path.  Non-FIFO mode uses `rbr` + LSR.DR; FIFO mode uses the
     * ring.  Both exist because FCR bit 0 flips between them at run time. */
    BOOLEAN fifo_enabled;
    UINT8   rx[COM_FIFO_SIZE];
    UINT8   rx_head, rx_count, rx_trigger;
    UINT8   rbr;

    BOOLEAN irq_state;      /* what we last drove onto the PIC line */

    const com_dev_ops_t *ops;
    void                *priv;
};

static com_port_t g_com[COM_PORT_MAX];

/* port_dev.h — the vCPU, a device's thread and Setup (plug / unplug) meet here.  Order: com → pic. */
static pthread_mutex_t g_com_mtx = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
void com_lock(void)   { pthread_mutex_lock(&g_com_mtx); }
void com_unlock(void) { pthread_mutex_unlock(&g_com_mtx); }

static void com_update_ints(com_port_t *p);

/* ------------------------------------------------------------------ */
/* Port <-> address lookup                                             */
/*                                                                     */
/* Our ioport dispatcher hands a handler the port number and nothing    */
/* else — there is no priv pointer — so the register block has to be    */
/* found from the address.  A linear scan over four slots is cheaper    */
/* than a 64K side table and stays correct when a super I/O relocates   */
/* a port (M3), which a table built at init would not.                  */
/* ------------------------------------------------------------------ */
static com_port_t *com_by_addr(UINT16 port)
{
    for (int i = 0; i < COM_PORT_MAX; i++) {
        com_port_t *p = &g_com[i];
        if (p->populated && p->addr != 0xFFFF && (port & ~7u) == p->addr)
            return p;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Interrupt resolution                                                 */
/* ------------------------------------------------------------------ */

/* Priority-encode the pending conditions into IIR and drive the line.
 *
 * The two tables are 86Box's (serial.c:141), kept in the same order so a
 * line-by-line trace diff against the oracle stays meaningful.  Reading
 * down: line status, character timeout, received-data-available,
 * transmitter-holding-register-empty, modem status. */
static void com_update_ints(com_port_t *p)
{
    static const UINT8 ier_map[5] = { 0x04, 0x01, 0x01, 0x02, 0x08 };
    static const UINT8 iir_map[5] = { 0x06, 0x0c, 0x04, 0x02, 0x00 };

    p->iir = (p->iir & 0xF0) | 0x01;    /* 0x01 = "no interrupt pending" */

    for (int i = 0; i < 5; i++) {
        if ((p->ier & ier_map[i]) && (p->int_status & (1u << i))) {
            p->iir = (p->iir & 0xF0) | iir_map[i];
            break;
        }
    }

    /* ★The PIC line is gated by MCR.OUT2, but IIR is NOT.  On a PC the UART's
     * INTRPT pin reaches the bus only through the OUT2 tri-state buffer, so a
     * driver that has not set OUT2 sees the condition in IIR while the 8259
     * sees nothing.  SeaBIOS's detect_serial depends on exactly that half: it
     * reads IIR to identify the chip without ever enabling the interrupt. */
    BOOLEAN want = !(p->iir & 0x01) && (p->mcr & 0x08);

    if (p->irq == 0xFF || want == p->irq_state)
        return;

    /* 16450 and later hold INTRPT asserted for as long as the condition
     * stands, so this is a level, not a pulse (86Box picks level for
     * type >= SERIAL_16450 in serial_do_irq). */
    if (want) gsi_raise(p->irq);
    else      gsi_lower(p->irq);
    p->irq_state = want;
}

/* ------------------------------------------------------------------ */
/* Receive                                                              */
/* ------------------------------------------------------------------ */

static void com_rx_deliver(com_port_t *p, UINT8 b)
{
    if (p->fifo_enabled) {
        if (p->rx_count >= COM_FIFO_SIZE) {
            p->lsr |= 0x02;                 /* overrun */
            p->int_status |= COM_INT_LSR;
        } else {
            p->rx[(p->rx_head + p->rx_count) % COM_FIFO_SIZE] = b;
            p->rx_count++;
        }
        p->lsr |= 0x01;                     /* data ready */
        if (p->rx_count >= p->rx_trigger)
            p->int_status |= COM_INT_RECEIVE;
        else
            /* ★Below the trigger level the FIFO raises no RDA, and without a
             * character timeout the bytes would sit there invisible to an
             * interrupt-driven driver.  A real 16550 starts a 4-character
             * idle timer; we have no baud clock to measure it against, so the
             * condition is raised as soon as the line goes idle — which, with
             * instantaneous transmission, is immediately.  Same observable
             * outcome (CTI fires, IIR reads 0x0C), no time axis needed. */
            p->int_status |= COM_INT_TIMEOUT;
    } else {
        if (p->lsr & 0x01) {                /* previous byte never read */
            p->lsr |= 0x02;
            p->int_status |= COM_INT_LSR;
        }
        p->rbr = b;
        p->lsr |= 0x01;
        p->int_status |= COM_INT_RECEIVE;
    }
    com_update_ints(p);
}

void com_rx_push(com_port_t *p, UINT8 b)
{
    /* In loopback the receiver is wired to our own transmitter, so anything
     * arriving from outside is not on the wire at all (86Box serial.c:257). */
    if (!p || (p->mcr & 0x10))
        return;
    com_rx_deliver(p, b);
}

void com_rx_push_err(com_port_t *p, UINT8 b, UINT8 lsr_err)
{
    if (!p || (p->mcr & 0x10))
        return;
    if (lsr_err & 0x1C) {
        p->lsr |= lsr_err & 0x1C;
        p->int_status |= COM_INT_LSR;
    }
    com_rx_deliver(p, b);
}

BOOLEAN com_rx_room(com_port_t *p)
{
    if (p->mcr & 0x10) return FALSE;
    return p->fifo_enabled ? p->rx_count < COM_FIFO_SIZE : !(p->lsr & 0x01);
}

void com_get_setup(com_port_t *p, UINT8 *lcr, UINT32 *baud, UINT8 *mcr)
{
    *lcr  = p->lcr;
    *mcr  = p->mcr;
    *baud = p->divisor ? (1843200u / 16u) / p->divisor : 0;
}

void com_set_line(com_port_t *p, com_line_t line, BOOLEAN asserted)
{
    if (!p)
        return;

    static const UINT8 bit[4] = { 0x10, 0x20, 0x40, 0x80 };  /* CTS DSR RI DCD */
    UINT8 b = bit[line];
    if (p->mcr & 0x10) {                    /* loopback owns MSR meanwhile; the level shows after it */
        p->msr_set = (UINT8)((p->msr_set & ~b) | (asserted ? b : 0));
        return;
    }
    BOOLEAN was = !!(p->msr & b);

    p->msr = (UINT8)((p->msr & ~b) | (asserted ? b : 0));
    p->msr_set = (UINT8)((p->msr_set & ~b) | (asserted ? b : 0));

    /* Delta bits sit in the low nibble in the same order as the level bits
     * sit in the high nibble.  RI is the odd one: its delta means "trailing
     * edge", so it latches on 1->0 while the others latch on any change. */
    if (line == COM_LINE_RI) {
        if (was && !asserted) p->msr |= 0x04;
    } else if (was != !!asserted) {
        p->msr |= (UINT8)(b >> 4);
    }

    if (p->msr & 0x0F) {
        p->int_status |= COM_INT_MSR;
        com_update_ints(p);
    }
}

/* ------------------------------------------------------------------ */
/* Transmit                                                             */
/* ------------------------------------------------------------------ */

/* §mac-events com.line — the guest's output, a line at a time, only while a macro watches.  CR is dropped, a line
 * ends at LF or at 120 characters. */
static void com_line_note(com_port_t *p, UINT8 val)
{
    static char   line[COM_PORT_MAX][121];
    static UINT32 n[COM_PORT_MAX];
    const UINT32 i = (UINT32)(p - g_com);
    if (i >= COM_PORT_MAX) return;
    if (!evp_on(EVP_COM_LINE)) { n[i] = 0; return; }
    if (val == '\r') return;
    if (val != '\n') line[i][n[i]++] = (char)(val >= 0x20 || val == '\t' ? val : '?');
    if (val == '\n' || n[i] >= sizeof line[i] - 1) {
        line[i][n[i]] = 0;
        evp_fire(EVP_COM_LINE, (INT64)i + 1, 0, 0, line[i]);
        n[i] = 0;
    }
}

static void com_transmit(com_port_t *p, UINT8 val)
{
    if (p->mcr & 0x10) {
        /* Loopback: the transmitter shift register feeds the receiver
         * directly.  This is the path the whole M2 verification plan stands
         * on — it is what lets an unconnected port exercise its own data
         * path, FIFO, IIR and IRQ (DESIGN-SERIAL-LPT §3.1). */
        com_rx_deliver(p, val);
        return;
    }
    com_line_note(p, val);
    if (p->ops && p->ops->tx_byte)
        p->ops->tx_byte(p, p->priv, val);
    /* else: nothing is plugged in, so the byte goes onto a wire that ends in
     * air.  Dropping it IS the emulation. */
}

/* THRE / TEMT as the device on the wire has them; without a say of its own a byte is gone
 * at once.  `edge` = raise the THRE interrupt even if THRE was up (a byte was just written). */
static void com_tx_show(com_port_t *p, BOOLEAN edge)
{
    com_tx_t st = (p->ops && p->ops->tx_state && !(p->mcr & 0x10)) ? p->ops->tx_state(p, p->priv) : COM_TX_EMPTY;
    BOOLEAN was = !!(p->lsr & 0x20);
    p->lsr = (UINT8)((p->lsr & ~0x60) | (st == COM_TX_EMPTY ? 0x60 : st == COM_TX_ROOM ? 0x20 : 0));
    if (st == COM_TX_FULL)      p->int_status &= (UINT8)~COM_INT_TRANSMIT;
    else if (edge || !was)      p->int_status |= COM_INT_TRANSMIT;
    com_update_ints(p);
}

void com_tx_ready(com_port_t *p) { com_tx_show(p, FALSE); }

/* ------------------------------------------------------------------ */
/* Register access                                                      */
/* ------------------------------------------------------------------ */

static UINT8 com_reg_read(com_port_t *p, UINT8 reg)
{
    UINT8 ret = 0;

    switch (reg) {
        case 0:                             /* RBR / DLL */
            if (p->lcr & 0x80) { ret = (UINT8)(p->divisor & 0xFF); break; }
            if (p->fifo_enabled) {
                if (p->rx_count) {
                    ret = p->rx[p->rx_head];
                    p->rx_head = (UINT8)((p->rx_head + 1) % COM_FIFO_SIZE);
                    p->rx_count--;
                }
                /* Reading below the trigger level retires RDA; the timeout
                 * condition survives only while bytes remain. */
                if (p->rx_count < p->rx_trigger)
                    p->int_status &= (UINT8)~COM_INT_RECEIVE;
                if (p->rx_count == 0) {
                    p->lsr &= (UINT8)~0x01;
                    p->int_status &= (UINT8)~COM_INT_TIMEOUT;
                }
            } else {
                ret = p->rbr;
                p->lsr &= (UINT8)~0x01;
                p->int_status &= (UINT8)~COM_INT_RECEIVE;
            }
            com_update_ints(p);
            if (p->ops && p->ops->rx_space)
                p->ops->rx_space(p, p->priv);
            break;

        case 1:                             /* IER / DLM */
            ret = (p->lcr & 0x80) ? (UINT8)(p->divisor >> 8) : p->ier;
            break;

        case 2:                             /* IIR */
            ret = p->iir;
            /* Reading IIR while it shows THRE retires that condition — the
             * one interrupt a 16550 acknowledges by being looked at. */
            if ((ret & 0x0E) == 0x02) {
                p->int_status &= (UINT8)~COM_INT_TRANSMIT;
                com_update_ints(p);
            }
            if (p->fcr & 0x01)
                ret |= 0xC0;                /* FIFOs enabled indicator */
            break;

        case 3: ret = p->lcr; break;
        case 4: ret = p->mcr; break;

        case 5:                             /* LSR */
            ret = p->lsr;
            /* The error bits are read-to-clear. */
            p->lsr &= (UINT8)~0x1E;
            p->int_status &= (UINT8)~COM_INT_LSR;
            com_update_ints(p);
            break;

        case 6:                             /* MSR */
            /* In loopback the levels are synthesised from MCR and the
             * device-driven levels must not show through. */
            ret = (p->mcr & 0x10) ? p->msr : (UINT8)(p->msr | p->msr_set);
            p->msr &= (UINT8)~0x0F;         /* delta bits are read-to-clear */
            p->int_status &= (UINT8)~COM_INT_MSR;
            com_update_ints(p);
            break;

        case 7: ret = p->scratch; break;
        default: break;
    }
    return ret;
}

static void com_reg_write(com_port_t *p, UINT8 reg, UINT8 val)
{
    switch (reg) {
        case 0:                             /* THR / DLL */
            if (p->lcr & 0x80) {
                p->divisor = (UINT16)((p->divisor & 0xFF00) | val);
                break;
            }
            /* See the file header: the byte leaves before this returns, so
             * THRE never drops (unless the device says otherwise).  int_status is
             * re-raised so a driver that acknowledged the previous THRE gets
             * another one. */
            com_transmit(p, val);
            com_tx_show(p, TRUE);
            break;

        case 1:                             /* IER / DLM */
            if (p->lcr & 0x80) {
                p->divisor = (UINT16)((p->divisor & 0x00FF) | ((UINT16)val << 8));
                break;
            }
            /* Enabling the THRE interrupt while THR is already empty must
             * raise it right away — this is the edge SeaBIOS's detect_serial
             * depends on (it writes IER=0x02 and expects IIR to read 0x02). */
            if ((val & 0x02) && (p->lsr & 0x20))
                p->int_status |= COM_INT_TRANSMIT;
            p->ier = val & 0x0F;
            com_update_ints(p);
            break;

        case 2:                             /* FCR */
            if ((val ^ p->fcr) & 0x01) {    /* FIFO enable toggled -> reset */
                p->rx_head = p->rx_count = 0;
                p->lsr &= (UINT8)~0x01;
                p->int_status &= (UINT8)~(COM_INT_RECEIVE | COM_INT_TIMEOUT);
            }
            p->fcr = val & 0xF9;
            p->fifo_enabled = !!(val & 0x01);
            if (val & 0x02) {               /* clear receive FIFO */
                p->rx_head = p->rx_count = 0;
                p->lsr &= (UINT8)~0x01;
                p->int_status &= (UINT8)~(COM_INT_RECEIVE | COM_INT_TIMEOUT);
                if (p->ops && p->ops->rx_flush)
                    p->ops->rx_flush(p, p->priv);
            }
            switch ((val >> 6) & 3) {
                case 0: p->rx_trigger = 1;  break;
                case 1: p->rx_trigger = 4;  break;
                case 2: p->rx_trigger = 8;  break;
                default: p->rx_trigger = 14; break;
            }
            com_update_ints(p);
            break;

        case 3:                             /* LCR */
            p->lcr = val;
            if (p->ops && p->ops->line_changed) {
                /* Resolve the divisor here so a device never has to know the
                 * UART's 1.8432 MHz input clock. */
                UINT32 baud = p->divisor ? (1843200u / 16u) / p->divisor : 0;
                p->ops->line_changed(p, p->priv, p->lcr, baud);
            }
            break;

        case 4: {                           /* MCR */
            UINT8 old = p->mcr;
            p->mcr = val & 0x1F;

            if ((old ^ val) & 0x10) {
                /* Entering or leaving loopback re-plumbs the receiver, so the
                 * data it was holding is no longer from a coherent source. */
                p->rx_head = p->rx_count = 0;
                p->lsr &= (UINT8)~0x01;
                p->int_status &= (UINT8)~(COM_INT_RECEIVE | COM_INT_TIMEOUT);
            }

            if (val & 0x10) {
                /* Loopback wires the four outputs to the four inputs:
                 *   RTS  -> CTS    DTR  -> DSR
                 *   OUT1 -> RI     OUT2 -> DCD
                 * Deltas latch for whatever changed. */
                UINT8 nm = (UINT8)((val & 0x0C) << 4);      /* OUT1->RI, OUT2->DCD */
                if (val & 0x02) nm |= 0x10;                 /* RTS -> CTS */
                if (val & 0x01) nm |= 0x20;                 /* DTR -> DSR */
                if ((p->msr ^ nm) & 0x10) nm |= 0x01;
                if ((p->msr ^ nm) & 0x20) nm |= 0x02;
                if ((p->msr ^ nm) & 0x80) nm |= 0x08;
                if ((p->msr & 0x40) && !(nm & 0x40)) nm |= 0x04;
                p->msr = nm;
                if (p->msr & 0x0F)
                    p->int_status |= COM_INT_MSR;
            } else if ((old & 0x10) && p->ops) {
                p->msr = p->msr_set;        /* the pins are back: the device's levels, not loopback's */
            }

            if (p->ops && p->ops->mctrl_changed)
                p->ops->mctrl_changed(p, p->priv, old, p->mcr);

            com_update_ints(p);
            if ((old ^ val) & 0x10) com_tx_show(p, FALSE);
            break;
        }

        case 5:                             /* LSR — writable on a real part */
            p->lsr = (UINT8)((p->lsr & 0xE0) | (val & 0x1F));
            if (p->lsr & 0x01) p->int_status |= COM_INT_RECEIVE;
            if (p->lsr & 0x1E) p->int_status |= COM_INT_LSR;
            com_update_ints(p);
            break;

        case 6:
            /* The condition bits are read-only but the delta bits are
             * undocumentedly writable, and period BIOSes use them to raise a
             * modem-status interrupt (86Box serial.c:683). */
            p->msr = (UINT8)((p->msr & 0xF0) | (val & 0x0F));
            if (p->msr & 0x0F) p->int_status |= COM_INT_MSR;
            com_update_ints(p);
            break;

        case 7: p->scratch = val; break;
        default: break;
    }
}

/* ------------------------------------------------------------------ */
/* I/O dispatch                                                         */
/* ------------------------------------------------------------------ */

static UINT8 com_io_read(UINT16 port)
{
    com_port_t *p = com_by_addr(port);
    if (!p) return 0xFF;
    com_lock();
    UINT8 ret = com_reg_read(p, (UINT8)(port & 7));
    com_unlock();
    debug_printf(DBG_CLS_PORT, "[COM%d] read reg=%d val=%x\n",
                 (INT64)(p->index + 1), (INT64)(port & 7), (INT64)ret);
    return ret;
}

static void com_io_write(UINT16 port, UINT8 val)
{
    com_port_t *p = com_by_addr(port);
    if (!p) return;
    debug_printf(DBG_CLS_PORT, "[COM%d] write reg=%d val=%x\n",
                 (INT64)(p->index + 1), (INT64)(port & 7), (INT64)val);
    com_lock();
    com_reg_write(p, (UINT8)(port & 7), val);
    com_unlock();
}

/* ------------------------------------------------------------------ */
/* Slot management                                                      */
/* ------------------------------------------------------------------ */

void com_port_remove(com_port_t *p)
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
    /* A port that stops decoding must not leave its interrupt asserted. */
    if (p->irq != 0xFF && p->irq_state) {
        gsi_lower(p->irq);
        p->irq_state = FALSE;
    }
    p->addr = 0xFFFF;
}

void com_port_setup(com_port_t *p, UINT16 addr, UINT8 irq)
{
    if (!p) return;
    com_port_remove(p);
    p->irq = irq;
    if (addr == 0xFFFF) return;
    p->addr = addr;
    for (UINT16 i = 0; i < 8; i++) {
        ioport_set_read8 ((UINT16)(addr + i), com_io_read);
        ioport_set_write8((UINT16)(addr + i), com_io_write);
    }
    debug_printf(DBG_CLS_PORT, "[COM%d] setup addr=%x irq=%x\n",
                 (INT64)(p->index + 1), (INT64)addr, (INT64)irq);
}

void com_port_reset(com_port_t *p)
{
    if (!p) return;
    p->ier = p->iir = p->lcr = p->fcr = p->mcr = 0;
    p->msr = p->msr_set = 0;
    p->scratch = 0;
    p->int_status = 0;
    p->fifo_enabled = FALSE;
    p->rx_head = p->rx_count = 0;
    p->rx_trigger = 1;
    p->rbr = 0;
    p->divisor = 0;
    /* Both the holding register and the shift register start empty, which is
     * what a powered-up UART reports (86Box serial_reset_port: lsr = 0x60). */
    p->lsr = 0x60;
    com_update_ints(p);
    p->irq_state = FALSE;
}

com_port_t *com_port_get(int port)
{
    if (port < 0 || port >= COM_PORT_MAX) return NULL;
    return g_com[port].populated ? &g_com[port] : NULL;
}

BOOLEAN com_decodes(UINT16 addr)
{
    for (int i = 0; i < COM_PORT_MAX; i++)
        if (g_com[i].populated && g_com[i].addr == addr) return TRUE;
    return FALSE;
}

BOOLEAN com_attach(int port, const com_dev_ops_t *ops, void *priv)
{
    com_port_t *p = com_port_get(port);
    if (!p || p->ops) return FALSE;
    com_lock();
    p->ops  = ops;
    p->priv = priv;
    com_unlock();
    return TRUE;
}

void com_detach(int port)
{
    com_port_t *p = com_port_get(port);
    if (!p) return;
    /* Pulling the cable drops whatever the device held up — the guest sees the
     * CTS/DSR/DCD falling (and RI's trailing edge) as on the real wire.  Live
     * since 2026-11-18: Devices ▶ Serial Port Configuration is a cable. */
    com_lock();
    if (p->ops) {
        com_set_line(p, COM_LINE_CTS, FALSE);
        com_set_line(p, COM_LINE_DSR, FALSE);
        com_set_line(p, COM_LINE_DCD, FALSE);
        com_set_line(p, COM_LINE_RI,  FALSE);
    }
    p->ops = NULL;
    p->priv = NULL;
    com_tx_show(p, FALSE);                  /* nothing holds THRE down any more */
    com_unlock();
}

/* ------------------------------------------------------------------ */
/* Snapshot                                                             */
/*                                                                      */
/* ★A UART carries real state across a save: an interrupt-driven driver */
/* has an IER it programmed, a FIFO trigger level, and — after a super  */
/* I/O has moved it — an ADDRESS that is not the power-on one.  None of */
/* that is derivable from anywhere else, and a module that skipped it   */
/* would come back as a port at 0x3F8 with everything zeroed while the  */
/* guest goes on talking to 0x3E8.                                      */
/*                                                                      */
/* Fixed byte layout rather than a struct dump: com_port_t holds an ops */
/* pointer and a priv pointer, which are host addresses and must never  */
/* reach the file.                                                      */
/* ------------------------------------------------------------------ */

#define COM_SNAP_SLOT  48
#define COM_SNAP_SIZE  (COM_SNAP_SLOT * COM_PORT_MAX)

/* Release a span without touching the PIC.
 *
 * ★com_port_remove() would ALSO lower the interrupt line, and on the load path
 * that is wrong: the PIC module has already restored its own registers by the
 * time we run, so lowering here would erase a request the saved machine really
 * had pending.  The line's level rides in `irq_state`, which we restore as
 * data — the PIC and the port are both restoring the same instant, and neither
 * has to re-derive it from the other. */
static void com_unmap_span(UINT16 addr)
{
    /* 0xFFFF = 「슬롯 없음」 sentinel.  ★0 도 주소가 아니다 — 그 자리(0x00-0x07)는
     * 8237 이다.  lpt.c 의 같은 자리와 같은 이유이고, 같은 결함이 있었다. */
    if (addr == 0xFFFF || addr == 0) return;
    for (UINT16 i = 0; i < 8; i++) {
        ioport_set_read8 ((UINT16)(addr + i), NULL);
        ioport_set_write8((UINT16)(addr + i), NULL);
    }
}

static UINT32 com_snap_size(void) { return COM_SNAP_SIZE; }

/* The chassis, not the run-time placement: which slots exist at all.  A save
 * taken with two UARTs must not load into a machine that has none. */
static UINT32 com_snap_fingerprint(void)
{
    UINT32 fp = 0;
    for (int i = 0; i < COM_PORT_MAX; i++)
        if (g_com[i].populated) fp |= (1u << i);
    return fp;
}

static void com_snap_save(void *buf)
{
    UINT8 *b = (UINT8 *)buf;
    for (UINTN i = 0; i < COM_SNAP_SIZE; i++) b[i] = 0;

    for (int i = 0; i < COM_PORT_MAX; i++) {
        const com_port_t *p = &g_com[i];
        UINT8 *s = b + (UINTN)i * COM_SNAP_SLOT;

        /* §canonical — 없는 슬롯은 «전부 0» 이다.  여기서 우리 내부 표현
         * (addr=0xFFFF, irq=0xFF, 파워온 iir/lsr)을 흘리면 상대 축은 그 포트를
         * 아예 안 들고 있어서 0 을 쓰고, 교차 왕복 대조가 영구 잡음을 낸다.
         * populated=0 이면 나머지 바이트는 정보가 아니다 — 그러니 안 싣는다. */
        if (!p->populated) continue;

        s[0]  = 1;
        s[1]  = (UINT8)(p->addr & 0xFF);
        s[2]  = (UINT8)(p->addr >> 8);
        s[3]  = p->irq;
        s[4]  = p->ier;   s[5]  = p->iir;   s[6]  = p->lcr;  s[7]  = p->mcr;
        s[8]  = p->lsr;   s[9]  = p->msr;   s[10] = p->scratch; s[11] = p->fcr;
        s[12] = (UINT8)(p->divisor & 0xFF);
        s[13] = (UINT8)(p->divisor >> 8);
        s[14] = p->int_status;
        s[15] = p->msr_set;
        s[16] = p->fifo_enabled ? 1 : 0;
        s[17] = 0;                  /* §canonical — 아래에서 head 를 0 으로 편다 */
        s[18] = p->rx_count;
        s[19] = p->rx_trigger;
        s[20] = p->rbr;
        s[21] = p->irq_state ? 1 : 0;
        /* §canonical — 링을 «가장 오래된 것부터» 선형으로 싣고 큐 밖은 0 으로
         * 둔다.  전에는 배열을 통째로 베껴서 (a) head 가 0 이 아니면 같은 큐가
         * 다른 바이트열이 되고 (b) 다 읽어간 뒤에도 옛 바이트가 남아, 상대 축이
         * 같은 상태를 실어도 페이로드가 갈렸다.  로더는 head 를 그대로 읽으므로
         * 이 인코딩과 호환된다. */
        for (int k = 0; k < p->rx_count && k < COM_FIFO_SIZE; k++)
            s[22 + k] = p->rx[(p->rx_head + k) % COM_FIFO_SIZE];
    }
}

static EFI_STATUS com_snap_load(const void *buf, UINT32 size)
{
    if (size != COM_SNAP_SIZE) return EFI_COMPROMISED_DATA;
    const UINT8 *b = (const UINT8 *)buf;

    for (int i = 0; i < COM_PORT_MAX; i++) {
        com_port_t *p = &g_com[i];
        const UINT8 *s = b + (UINTN)i * COM_SNAP_SLOT;

        /* Tear the machine we are replacing down first — a port that decoded
         * somewhere the saved machine did not must stop answering there. */
        com_unmap_span(p->addr);

        p->populated = s[0] ? TRUE : FALSE;
        /* §canonical 의 역변환 — lpt.c 의 같은 자리와 같은 이유.  없는 슬롯의 메모리
         * 표기는 0 이 아니라 0xFFFF (com_dev_init 의 sentinel) 다.  0 을 실어 두면
         * 다음 로드의 unmap 이 0x00-0x07 을 지운다. */
        p->addr      = p->populated
                     ? (UINT16)(s[1] | ((UINT16)s[2] << 8))
                     : 0xFFFF;
        p->irq       = s[3];
        p->ier = s[4];  p->iir = s[5];  p->lcr = s[6];  p->mcr = s[7];
        p->lsr = s[8];  p->msr = s[9];  p->scratch = s[10]; p->fcr = s[11];
        p->divisor    = (UINT16)(s[12] | ((UINT16)s[13] << 8));
        p->int_status = s[14];
        p->msr_set    = s[15];
        p->fifo_enabled = s[16] ? TRUE : FALSE;
        p->rx_head    = s[17];
        p->rx_count   = s[18];
        p->rx_trigger = s[19];
        p->rbr        = s[20];
        p->irq_state  = s[21] ? TRUE : FALSE;
        for (int k = 0; k < COM_FIFO_SIZE; k++) p->rx[k] = s[22 + k];

        if (p->populated && p->addr != 0xFFFF) {
            for (UINT16 k = 0; k < 8; k++) {
                ioport_set_read8 ((UINT16)(p->addr + k), com_io_read);
                ioport_set_write8((UINT16)(p->addr + k), com_io_write);
            }
        }

        /* The device plugged in now — not necessarily the one of the save — learns how the restored
         * guest has the port set, and THRE is its answer: a save taken while another held it down
         * must not leave the guest waiting for ever. */
        if (p->populated) {
            com_lock();
            if (p->ops && p->ops->line_changed)
                p->ops->line_changed(p, p->priv, p->lcr & 0x7F, p->divisor ? (1843200u / 16u) / p->divisor : 0);
            if (p->ops && p->ops->mctrl_changed)
                p->ops->mctrl_changed(p, p->priv, (UINT8)~p->mcr & 0x03, p->mcr);
            com_tx_show(p, FALSE);
            com_unlock();
        }
    }
    return EFI_SUCCESS;
}

static snapshot_device_ops_t com_snap_ops = {
    .name        = "com",
    .magic       = 0x204D4F43U,      /* 'COM ' */
    .version     = 1,
    .size        = com_snap_size,
    .fingerprint = com_snap_fingerprint,
    .save        = com_snap_save,
    .load        = com_snap_load,
};

void com_dev_init(BOOLEAN enabled)
{
    static const UINT16 def_addr[2] = { COM1_ADDR, COM2_ADDR };
    static const UINT8  def_irq [2] = { COM1_IRQ,  COM2_IRQ  };

    for (int i = 0; i < COM_PORT_MAX; i++) {
        com_port_t *p = &g_com[i];
        p->index = (UINT8)i;
        p->addr  = 0xFFFF;
        p->irq   = 0xFF;
        p->ops   = NULL;
        p->priv  = NULL;
        /* The chassis carries two UARTs (a W83877F has exactly two).  Slots
         * 2 and 3 exist so the array matches the architectural maximum, but
         * nothing populates them — an unpopulated slot never decodes. */
        p->populated = enabled && (i < 2);
        com_port_reset(p);
        if (p->populated)
            com_port_setup(p, def_addr[i], def_irq[i]);
    }

    snapshot_register(&com_snap_ops);

    serial_printf("[COM] %a (COM1 %a, COM2 %a)\n",
                  enabled ? "enabled" : "disabled — no serial port in this chassis",
                  enabled ? "3F8/IRQ4" : "absent",
                  enabled ? "2F8/IRQ3" : "absent");
}
