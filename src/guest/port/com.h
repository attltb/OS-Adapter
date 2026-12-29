#ifndef DEV_COM_H
#define DEV_COM_H

#include <efi.h>
#include "guest/port/port_dev.h"

/* ==================================================================
 * 16550A UART — the PORT (layer 1) and its SLOT (layer 2).
 *
 * Layer 3 (a device plugged into the port) meets it in port_dev.h.  An
 * empty port is a supported state, not a hole: it still answers, and the
 * guest's detection of the port is built entirely out of probing an
 * empty one.  docs/device/DESIGN-SERIAL-LPT.md.
 *
 * Reference: 86Box tools/86box/src/src/device/serial.c (ns16550_device),
 * which is what its w83877 super I/O hangs on COM1/COM2.
 * ================================================================== */

/* Standard slot assignments.  A super I/O may move any of them at run
 * time (com_port_setup) — these are only what the chassis powers up as. */
#define COM1_ADDR 0x03F8
#define COM1_IRQ  4
#define COM2_ADDR 0x02F8
#define COM2_IRQ  3

/* Populate the slots the chassis carries and register their ports.
 * `enabled` is the ini's serial_enabled: FALSE leaves every slot empty,
 * so nothing answers at 0x3F8/0x2F8 and the guest finds no COM port —
 * which is the chassis we shipped before this device existed. */
void com_dev_init(BOOLEAN enabled);

/* Slot accessor for the super I/O (layer 2 -> layer 1).  NULL when the
 * slot is not populated.  `port` is 0-based (0 = COM1). */
com_port_t *com_port_get(int port);

/* Does a populated port decode its registers at `addr` right now?  What a
 * BIOS's presence probe at that address would find (POST summary table). */
BOOLEAN com_decodes(UINT16 addr);

/* Map / unmap a port's 8 registers.  addr 0xFFFF or irq 0xFF means "no
 * decode" / "no interrupt", which is how a super I/O disables a port
 * without destroying its state. */
void com_port_setup(com_port_t *p, UINT16 addr, UINT8 irq);
void com_port_remove(com_port_t *p);

/* Power-on / reset the register file, keeping the mapping. */
void com_port_reset(com_port_t *p);

#endif /* DEV_COM_H */
