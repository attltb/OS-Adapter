#ifndef DEV_PORT_DEV_H
#define DEV_PORT_DEV_H

#include <efi.h>

/* ================================================================== */
/* COM / LPT — the seam between a PORT and a DEVICE PLUGGED INTO IT.   */
/*                                                                     */
/* Three layers, and this header is only the boundary between the top  */
/* two (docs/device/DESIGN-SERIAL-LPT.md §1):                                 */
/*                                                                     */
/*   3. connected device   serial mouse, modem, printer, passthrough   */
/*        ^  this header                                               */
/*   2. port slot          com_ports[] / lpt_ports[]                   */
/*   1. port (chip)        16550A UART / LPT SPP+ECP register model    */
/*        ^                                                            */
/*      W83877F Super I/O decides each port's address, IRQ and mode     */
/*                                                                     */
/* Layer 3 today: prt_escp.c (LPT) and com_pass.c (COM).  A port        */
/* with nothing plugged in is a first-class state: it answers reads     */
/* with its floating/idle defaults, which is exactly what lets a guest  */
/* DETECT the port.  POST's "Serial Port(s)" line, SeaBIOS's BDA table  */
/* and Win95's *PNP0500 / *PNP0401 nodes are all produced by probing an */
/* EMPTY port.  86Box models the same thing the same way — with no      */
/* device attached its LPT status read returns a constant (lpt.c:801).  */
/*                                                                     */
/* ★Why callbacks in a struct: the                                     */
/* SHAPE of the seam is the part that is expensive to change later, and */
/* the reference shows the bill: 86Box passes callbacks as a positional */
/* argument list, so adding one forced a second entry point            */
/* (serial_attach_ex -> serial_attach_ex_2, for a single dtr_callback), */
/* and the LPT one has grown to nine arguments with the EPP pair bolted */
/* on the end.  Taking an ops STRUCT instead makes a later callback a   */
/* source-compatible addition.                                          */
/* ================================================================== */

/* Opaque — the register models own their state (layer 1). */
typedef struct com_port_s com_port_t;
typedef struct lpt_port_s lpt_port_t;

/* Port slots.  The chassis provides two UARTs and one parallel port
 * (a W83877F), but the arrays are sized like the architectural maximum
 * so a slot is a slot; the ones we do not populate stay disabled. */
#define COM_PORT_MAX 4
#define LPT_PORT_MAX 4

/* ------------------------------------------------------------------ */
/* Serial                                                              */
/* ------------------------------------------------------------------ */

/* Modem-control lines, as they sit in MCR.  A device sees them through
 * mctrl_changed; it drives the OTHER direction (the MSR inputs) with
 * com_set_line() below. */
#define COM_MCR_DTR       0x01
#define COM_MCR_RTS       0x02
#define COM_MCR_OUT1      0x04
#define COM_MCR_OUT2      0x08
#define COM_MCR_LOOPBACK  0x10

/* Modem-status inputs a device can assert.  These are the lines the
 * guest reads back in MSR; the UART itself synthesises them from MCR
 * while COM_MCR_LOOPBACK is set, and a device must not fight that. */
typedef enum {
    COM_LINE_CTS = 0,
    COM_LINE_DSR,
    COM_LINE_RI,
    COM_LINE_DCD,
} com_line_t;

typedef enum {
    COM_TX_EMPTY = 0,       /* THRE + TEMT */
    COM_TX_ROOM,            /* THRE: a FIFO's worth more is fine */
    COM_TX_FULL,            /* neither */
} com_tx_t;

typedef struct {
    /* The UART shifted a byte out — the device receives it.  This is the
     * only mandatory callback; a device that never transmits is a device
     * the guest cannot tell apart from an empty port. */
    void (*tx_byte)(com_port_t *p, void *priv, UINT8 b);

    /* MCR changed.  Both edges are given because every real consumer
     * wants an EDGE, not a level: a serial mouse resets on RTS rising,
     * a modem hangs up on DTR falling.  ★This one callback is what
     * 86Box splits into rcr_callback (RTS 0->1, serial.c:627) and
     * dtr_callback (DTR change, serial.c:636) — the split is why that
     * API needed a second attach entry point. */
    void (*mctrl_changed)(com_port_t *p, void *priv, UINT8 old, UINT8 mcr);

    /* Line settings changed: LCR (word length / stop bits / parity) or
     * the divisor.  baud_hz is already resolved from the divisor latch,
     * so a device never has to know the UART's input clock. */
    void (*line_changed)(com_port_t *p, void *priv, UINT8 lcr, UINT32 baud_hz);

    /* The guest drained the receive FIFO and can take more.  Optional:
     * a device that pushes unsolicited data ignores it. */
    void (*rx_space)(com_port_t *p, void *priv);

    /* The guest cleared the receive FIFO (FCR).  Optional. */
    void (*rx_flush)(com_port_t *p, void *priv);

    /* How far the device is with what it was sent — it is what LSR.THRE and
     * TEMT show.  Optional: without it a byte is gone the moment it is written.
     * A device that answered less than EMPTY calls com_tx_ready when it gets on. */
    com_tx_t (*tx_state)(com_port_t *p, void *priv);
} com_dev_ops_t;

/* Plug a device into COM<port+1>.  `port` is 0-based and EXPLICIT — do
 * not copy 86Box's lpt_attach macro, which derives the port from the
 * device-manager instance counter and so only works inside that
 * framework (lpt.h:152).
 *
 * FALSE if the slot is disabled or already occupied; one device per
 * port, no daisy chain (nothing in the target era needs one). */
BOOLEAN com_attach(int port, const com_dev_ops_t *ops, void *priv);
void    com_detach(int port);

/* Device -> port.  Pushing when the FIFO is full sets the overrun bit,
 * which is what the wire would do. */
void com_rx_push(com_port_t *p, UINT8 b);
void com_rx_push_err(com_port_t *p, UINT8 b, UINT8 lsr_err);   /* + LSR PE 04 · FE 08 · BI 10 */
BOOLEAN com_rx_room(com_port_t *p);     /* one more byte would not overrun */
void com_tx_ready(com_port_t *p);       /* tx_state may have changed */
/* What the guest has set the port to (baud 0 = no divisor yet). */
void com_get_setup(com_port_t *p, UINT8 *lcr, UINT32 *baud, UINT8 *mcr);

/* A device with a thread of its own: every call into the port, and its own state its callbacks
 * share, under this lock (recursive; the callbacks run with it held).  Such a thread also stands
 * in guest_dev_enter/leave (guest/quiesce.h) around it — enter first, then lock. */
void com_lock(void);
void com_unlock(void);
void com_set_line(com_port_t *p, com_line_t line, BOOLEAN asserted);

/* ------------------------------------------------------------------ */
/* Parallel                                                            */
/* ------------------------------------------------------------------ */

/* Status inputs, in their STATUS-register bit positions.  Note these
 * are the register's own polarity, not the wire's — BUSY is inverted
 * on the connector and the port model has already undone that. */
#define LPT_STAT_ERROR     0x08
#define LPT_STAT_SELECT    0x10
#define LPT_STAT_PAPEROUT  0x20
#define LPT_STAT_ACK       0x40
#define LPT_STAT_BUSY      0x80

typedef struct {
    void  (*write_data)(lpt_port_t *p, void *priv, UINT8 val);
    void  (*write_ctrl)(lpt_port_t *p, void *priv, UINT8 val);

    /* STROBE edge, separately, because a printer latches on the strobe
     * and not on the data write.  old/val are the CONTROL register. */
    void  (*strobe)(lpt_port_t *p, void *priv, UINT8 old, UINT8 val);

    /* Status/control the device drives.  NULL means "not driven" and
     * the port falls back to its unconnected defaults — that fallback
     * is the behaviour an empty port relies on, so it is not an
     * afterthought. */
    UINT8 (*read_status)(lpt_port_t *p, void *priv);
    UINT8 (*read_ctrl)(lpt_port_t *p, void *priv);

    /* EPP address/data cycles.  Optional; SPP-only devices leave these
     * NULL and the port reports an EPP timeout, as real hardware does
     * when nothing answers. */
    void  (*epp_write)(lpt_port_t *p, void *priv, BOOLEAN is_addr, UINT8 val);
    void  (*epp_read)(lpt_port_t *p, void *priv, BOOLEAN is_addr);
} lpt_dev_ops_t;

BOOLEAN lpt_attach(int port, const lpt_dev_ops_t *ops, void *priv);
void    lpt_detach(int port);

/* Device -> port.  ACK is the IRQ source: a rising edge raises the
 * port's IRQ when the guest has enabled it in CONTROL bit 4. */
void lpt_raise_ack(lpt_port_t *p);
void lpt_set_status(lpt_port_t *p, UINT8 bit, BOOLEAN asserted);

/* Byte the device sends back on a read cycle (bidirectional SPP /
 * EPP / ECP reverse channel). */
void lpt_rx_push(lpt_port_t *p, UINT8 b);

#endif /* DEV_PORT_DEV_H */
