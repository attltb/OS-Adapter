/*
 * input_sink.h — where a host keyboard / mouse goes in the guest (§in-sink ·
 * DESIGN-P4-CLASS §3 U7, 2026-11-27 user): the PS/2 keyboard / mouse, or the
 * USB keyboard / mouse on a root port (1-4 · P3b), or nowhere (this app's own UI only).
 * kbd_dev and mouse_dev keep one queue per sink; host/evdev.c picks the sink per
 * host device (host_input_route); the SDL dev-box and the test harness feed the
 * default sink (the (auto) owner).
 */
#ifndef DRIVER_INPUT_SINK_H
#define DRIVER_INPUT_SINK_H

#define INPUT_SINK_PS2    0
#define INPUT_SINK_USB1   1        /* root port 1 · port p = INPUT_SINK_USB1 + p */
#define INPUT_SINK_USB2   2
#define INPUT_SINK_USB3   3        /* ICH2 USB #2 (P3b) */
#define INPUT_SINK_USB4   4
                                   /* 5-8 = the USB 2.0 card's ports 1-4 (Setup ports 5-8 · §7A E1) */
#define INPUT_SINKS       9        /* = 1 + SETUP_USB_PORTS */
#define INPUT_SINK_HOST   0xFF     /* not the guest's — host UI only */

#endif
