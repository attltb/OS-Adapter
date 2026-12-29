/*
 * A real USB device of this computer on a guest port — §usb-pass (docs/device/DESIGN-P4-CLASS.md §3 U9).  See usb_host.c.
 */
#ifndef GUEST_USB_USB_HOST_H
#define GUEST_USB_USB_HOST_H

#include "guest/usb/usb.h"

/* Before the guest runs, once: the ports this machine has (a thread each).  want[p] = the id on that port ("" = none). */
void          usb_host_start(const BOOLEAN has[], const char *const want[], int ports);
void          usb_host_want(int port, const char *id);      /* vCPU: the port's device from now on ("" = none) */
/* The port that has this device — or is about to have it: one that came back as another product at the same place
 * (FOLLOW_MS) — or -1.  Any thread. */
struct usbdev_info;
int           usb_host_port_of(const struct usbdev_info *d);
UINT32        usb_host_gen(void);                           /* changes whenever the devices may have; 0 = not started */
void          usb_host_look(void);                          /* any thread: something about the devices changed — try again */
BOOLEAN       usb_host_ready(int port);                     /* it is here, ours, and can be plugged in */
usb_device_t *usb_host_device(int port);                    /* … and is: valid while on the port */
void          usb_host_remove(int port);                    /* it left the guest's port */
void          usb_host_name(int port, char *out, UINTN cap);

#endif
