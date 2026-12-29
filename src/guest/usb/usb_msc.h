/*
 * USB mass storage (Bulk-Only Transport, SCSI transparent) — DESIGN-P4-CLASS
 * §3 U5.  See usb_msc.c.
 */
#ifndef GUEST_USB_USB_MSC_H
#define GUEST_USB_USB_MSC_H

#include "guest/usb/usb.h"

struct emu_disk;

/* The storage device for root port `port` (0 … 7) — created on the first call after a removal. */
usb_device_t *usb_msc_device(int port);
void usb_msc_start(void);     /* the ports' disk threads (§msc-async) — before the guest runs */

/* The disk behind it: the topology HDD slot whose position is that USB port
 * (guest/disk/disk.c attach).  NULL = no medium. */
void usb_msc_bind(int port, struct emu_disk *d);

/* §usb-live — unplugged: the device's state is dropped (usb_msc_device makes a fresh one). */
void usb_msc_remove(int port);
/* TRUE when writes of the guest should be pushed out to the disk itself: 0.1 s after the last one, or 1 s into a long
 * run of them.  usb_msc_flushing: that has been started. */
BOOLEAN usb_msc_flush_due(int port);
void usb_msc_flushing(int port);

#endif /* GUEST_USB_USB_MSC_H */
