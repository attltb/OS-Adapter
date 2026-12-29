#ifndef DEV_LPT_H
#define DEV_LPT_H

#include <efi.h>
#include "guest/port/port_dev.h"

/* ==================================================================
 * Parallel port — SPP now, ECP surface in M3.
 *
 * Reference: 86Box tools/86box/src/src/device/lpt.c (lpt_port_device).
 * Scope table: docs/device/DESIGN-SERIAL-LPT.md §2.2.
 * ================================================================== */

#define LPT1_ADDR 0x0378
#define LPT1_IRQ  7

/* `enabled` is the ini's parallel_enabled.  See com_dev_init. */
void lpt_dev_init(BOOLEAN enabled);

lpt_port_t *lpt_port_get(int port);

/* See com_decodes. */
BOOLEAN lpt_decodes(UINT16 addr);

void lpt_port_setup(lpt_port_t *p, UINT16 addr, UINT8 irq);

/* Mode gates, driven by the super I/O (guest/port/superio.c).
 *
 * ★These are NOT properties of the port — they are decisions the super I/O
 * makes, which is why they arrive as setters rather than as configuration.
 * A W83877F powers up with both off (CR09 bit7 clear), so a plain SPP port is
 * the default and ECP/EPP appear only when firmware asks for them.
 *
 * `ext` is the Winbond "extended" mode that changes the status register's
 * open-bus bits and routes the IRQ as a level; ECP additionally decodes a
 * second window at base+0x400 (0x778-0x77A for a port at 0x378), which is what
 * Win95 probes before it will call the port an ECP printer port. */
void lpt_set_ext(lpt_port_t *p, BOOLEAN on);
void lpt_set_ecp(lpt_port_t *p, BOOLEAN on);
void lpt_set_epp(lpt_port_t *p, BOOLEAN on);
/* CNFGB bits 5:0 — the super I/O part owns them (W83877F: ECP-IRQ
 * selector), so it hands them down here.  See lpt.c §CNFGA/CNFGB. */
void lpt_set_cnfgb_readout(lpt_port_t *p, UINT8 v);
void lpt_set_fifo_threshold(lpt_port_t *p, UINT8 n);
void lpt_port_remove(lpt_port_t *p);
void lpt_port_reset(lpt_port_t *p);

#endif /* DEV_LPT_H */
