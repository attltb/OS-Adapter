#ifndef DEV_SUPERIO_H
#define DEV_SUPERIO_H

#include <efi.h>

/* ==================================================================
 * Winbond W83877F Super I/O.
 *
 * This is the chip that DECIDES where the COM and LPT ports live.  The
 * ports themselves (guest/port/com.c, guest/port/lpt.c) know how to
 * decode at an address; they do not know which one.  On the instrument
 * machine the period Award ROM programs that through this chip's
 * configuration space, and a machine without the chip leaves the ports
 * at their legacy addresses.
 *
 * Reference: 86Box tools/86box/src/src/sio/sio_w83877.c, instantiated by
 * m_at_socket7.c as `W83877F | W83877_3F0`.  We model that ONE variant:
 * HEFRAS=1, so the configuration window is at 0x3F0/0x3F1 and the unlock
 * key is 0x87 written twice.
 *
 * ★It owns 0x3F0/0x3F1, which the FDC would otherwise claim.  That is
 * how the real board is wired and how 86Box models it (floppy/fdc.c
 * registers from `base + 2` when a super I/O is present), and it is the
 * reason the period BIOS's several hundred configuration writes have
 * been going nowhere on our axis — see docs/device/DESIGN-SERIAL-LPT.md §0.
 * ================================================================== */

/* Configuration window when HEFRAS=1. */
#define SUPERIO_CFG_INDEX 0x03F0
#define SUPERIO_CFG_DATA  0x03F1

/* Install the chip: claim the configuration window and apply its
 * power-on register file (which is what puts COM1/COM2/LPT1 at their
 * legacy addresses on this board).  Call AFTER com_dev_init/lpt_dev_init
 * so the slots exist to be pointed somewhere. */
void superio_w83877_init(void);

/* TRUE once superio_w83877_init has run.  fdc_dev_ioport_init asks so it
 * can stand down from 0x3F0/0x3F1. */
BOOLEAN superio_present(void);

#endif /* DEV_SUPERIO_H */
