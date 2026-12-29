/*
 * USB device side — what a host controller (uhci.c) hands a packet to.
 *
 * Shape after QEMU include/hw/usb/usb.h (USBPacket · USBDevice · USB_RET_*),
 * cut to what a SYNCHRONOUS device needs: every device we emulate (HID,
 * mass storage on an image) answers a token on the spot — ACK with data, NAK,
 * or STALL.  QEMU's asynchronous path (USB_RET_ASYNC + per-endpoint queues)
 * is not needed for the first device that cannot — host pass-through
 * (usb_host.c · DESIGN-P4-CLASS §3 U9): it answers NAK until the real device has
 * answered.  For that it is told how much the guest asks for in one go (want).
 *
 * The device model itself (control state machine, descriptors, addressing,
 * HID, BOT) is U3+.
 */
#ifndef GUEST_USB_USB_H
#define GUEST_USB_USB_H

#include <efi.h>

/* Token PIDs (USB 1.1 Table 8-1) — the low byte of a UHCI TD token. */
#define USB_TOKEN_SETUP  0x2D
#define USB_TOKEN_IN     0x69
#define USB_TOKEN_OUT    0xE1

/* Packet outcome (QEMU USB_RET_* values). */
#define USB_RET_SUCCESS   0
#define USB_RET_NODEV    (-1)     /* no function at that address → TD timeout */
#define USB_RET_NAK      (-2)
#define USB_RET_STALL    (-3)
#define USB_RET_BABBLE   (-4)
#define USB_RET_IOERROR  (-5)

#define USB_SPEED_LOW    0
#define USB_SPEED_FULL   1
#define USB_SPEED_HIGH   2     /* USB 2.0 — on an EHCI-owned port only (guest/usb/ehci.c) */

#define USB_MAX_PACKET   1280     /* a UHCI TD's MaxLen tops out at 0x4FF + 1 */

typedef struct usb_packet {
    UINT8   pid;              /* USB_TOKEN_* */
    UINT8   ep;               /* endpoint number 0..15 */
    UINT8  *buf;              /* OUT/SETUP: the bytes · IN: where the device writes */
    UINT16  len;              /* buffer size = the TD's MaxLen */
    UINT16  actual;           /* IN: bytes the device returned */
    INT16   status;           /* USB_RET_* */
    /* §usb-pass — filled in for a device with wants_queue: the bytes the guest's transfer still
     * asks for from this packet on (this one included), and which descriptor asks (the same
     * value while the same packet is retried). */
    UINT32  want, tag;
} usb_packet_t;

typedef struct usb_device usb_device_t;
struct usb_device {
    UINT8   addr;             /* bus address (0 until SET_ADDRESS) */
    UINT8   speed;            /* USB_SPEED_* — PORTSC.LSDA · set by the port that resets it (§usb-hs) */
    UINT8   hs_capable;       /* §usb-hs — answers a high-speed chirp: HIGH behind an EHCI port, FULL elsewhere */
    void  (*handle_packet)(usb_device_t *d, usb_packet_t *p);
    void  (*reset)(usb_device_t *d);      /* port reset / global reset */
    UINT8   wants_queue;      /* §usb-pass — fill usb_packet_t.want / tag */
    void   *opaque;
};

#endif /* GUEST_USB_USB_H */
