/*
 * USB HID keyboard / mouse — DESIGN-P4-CLASS §3 U4.  See usb_hid.c.
 *
 * One device per root port (§in-sink): which host keyboard / mouse feeds it is
 * Devices ▶ USB Configuration's pick (setup_input_sink) — a host device goes to
 * one guest device, PS/2 or a USB port.
 */
#ifndef GUEST_USB_USB_HID_H
#define GUEST_USB_USB_HID_H

#include "guest/usb/usb.h"

/* The keyboard (mouse = 0) / mouse (1) on root port `port` (0 / 1) — created on
 * first call.  Its input is the host keyboard / mouse routed to that port's sink
 * (§in-sink · setup_input_sink). */
usb_device_t *usb_hid_device(int port, int mouse);

/* §usb-live — unplugged: the next usb_hid_device makes a fresh one (of either kind). */
void usb_hid_remove(int port);

#endif /* GUEST_USB_USB_HID_H */
