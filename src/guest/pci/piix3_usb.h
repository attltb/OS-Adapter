/*
 * Intel 82371SB (PIIX3) USB Host Controller — Device 0:1.2
 *
 * UHCI register file only.  There is no host-side USB stack behind it yet:
 * this is the same staging COM/LPT went through, where the port surface is
 * complete and honest first and a backend attaches to it later.  A guest that
 * enumerates the controller finds it, programs it, and sees two ports with
 * nothing plugged in — which is the truth about this machine.
 */

#ifndef GUEST_PCI_PIIX3_USB_H
#define GUEST_PCI_PIIX3_USB_H

#include <efi.h>

/* Register the function.  It is added HIDDEN — PIIX3 ships with USB off and
 * the BIOS turns it on through function 0's CR 0x6A bit 4, which piix3.c
 * routes here (piix3_usb_set_enabled). */
void piix3_usb_init(void);

/* Function-0 CR 0x6A bit 4 — show/hide this function on the bus. */
void piix3_usb_set_enabled(BOOLEAN on);

/* P3 — the ICH2's USB #1 (00:1F.2) and #2 (00:1F.4): present at reset, hidden by the LPC's FUNC_DIS. */
void ich2_usb_init(void);
void ich2_usb_func_dis(UINT8 func_dis_lo);   /* LPC F2h — bit 2 / bit 4 */

#endif /* GUEST_PCI_PIIX3_USB_H */
