/*
 * VIA VT6212 USB 2.0 PCI card — an add-in card (DESIGN-P4-CLASS §7A · E1).
 * Function 0-1 = UHCI companions (1106:3038), function 2 = EHCI (1106:3104).
 * Fitted by [ports] usb2_card = on; its four root ports are Setup's USB ports 5-8.
 */
#ifndef GUEST_PCI_USB2_CARD_H
#define GUEST_PCI_USB2_CARD_H

#include <efi.h>

void usb2_card_init(void);
/* The card's PCI device number (0xFF = not fitted — 0 is a real slot on the i845 board) — fw_cfg's boot paths. */
UINT8 usb2_card_slot(void);

#endif
