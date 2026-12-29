/*
 * USB function core — what every emulated USB device shares (DESIGN-P4-CLASS
 * §3 U3): the default control pipe's state machine (SETUP → DATA → STATUS),
 * the standard requests of USB 1.1 §9.4 (addressing, descriptors,
 * configuration, status, features), endpoint halt, and the port-reset state.
 *
 * Shape after QEMU hw/usb/core.c (do_token_setup / do_token_in / do_token_out)
 * and hw/usb/desc.c (usb_desc_handle_control), with descriptors kept as the
 * raw bytes a device sends rather than QEMU's descriptor tree: our devices are
 * few and fixed, and the bytes ARE what the guest reads.
 *
 * A device embeds usb_func_t FIRST (so a usb_device_t * is a usb_func_t *),
 * fills the descriptor pointers and hooks, and calls usb_func_init().
 */
#ifndef GUEST_USB_USB_CORE_H
#define GUEST_USB_USB_CORE_H

#include "guest/usb/usb.h"

/* bmRequestType << 8 | bRequest (QEMU naming) */
#define USB_DIR_IN                0x80
#define DeviceRequest             ((USB_DIR_IN | 0x00) << 8)
#define DeviceOutRequest          ((0x00) << 8)
#define InterfaceRequest          ((USB_DIR_IN | 0x01) << 8)
#define InterfaceOutRequest       ((0x01) << 8)
#define EndpointRequest           ((USB_DIR_IN | 0x02) << 8)
#define EndpointOutRequest        ((0x02) << 8)
#define ClassInterfaceRequest     ((USB_DIR_IN | 0x20 | 0x01) << 8)
#define ClassInterfaceOutRequest  ((0x20 | 0x01) << 8)

#define USB_REQ_GET_STATUS        0x00
#define USB_REQ_CLEAR_FEATURE     0x01
#define USB_REQ_SET_FEATURE       0x03
#define USB_REQ_SET_ADDRESS       0x05
#define USB_REQ_GET_DESCRIPTOR    0x06
#define USB_REQ_SET_DESCRIPTOR    0x07
#define USB_REQ_GET_CONFIGURATION 0x08
#define USB_REQ_SET_CONFIGURATION 0x09
#define USB_REQ_GET_INTERFACE     0x0A
#define USB_REQ_SET_INTERFACE     0x0B

#define USB_DT_DEVICE             0x01
#define USB_DT_CONFIG             0x02
#define USB_DT_STRING             0x03
#define USB_DT_DEVICE_QUALIFIER   0x06      /* §usb-hs — USB 2.0 §9.6.2 */
#define USB_DT_OTHER_SPEED_CONFIG 0x07

#define USB_DEVICE_SELF_POWERED   0
#define USB_DEVICE_REMOTE_WAKEUP  1
#define USB_ENDPOINT_HALT         0

#define USB_CTRL_BUF              4096

typedef struct usb_func usb_func_t;
struct usb_func {
    usb_device_t  dev;                      /* MUST be first */
    const char   *name;

    /* Descriptors, as sent (USB 1.1 §9.6).  cfg = the whole configuration
     * (configuration + interfaces + class + endpoints), wTotalLength bytes. */
    const UINT8  *dev_desc;
    const UINT8  *cfg_desc;
    /* §usb-hs — a high-speed capable device: its configuration at high speed (the same
     * layout, wTotalLength equal) and its 10-byte device qualifier.  NULL = full speed only. */
    const UINT8  *cfg_desc_hs;
    const UINT8  *qualifier;
    const char *const *strings;             /* [0] unused (language IDs) · ASCII → UTF-16LE */
    UINT8         nstrings;

    /* Class / vendor requests and anything standard the core does not take.
     * Return the IN data length (≥ 0, written to `data`) or −1 to STALL. */
    int  (*handle_control)(usb_func_t *f, int request, int value, int index,
                           int length, UINT8 *data);
    /* Endpoints 1..15 — set p->status / p->actual. */
    void (*handle_data)(usb_func_t *f, usb_packet_t *p);
    /* USB reset (port reset / global reset): the device's own state. */
    void (*on_reset)(usb_func_t *f);
    /* SET_CONFIGURATION took effect (value 0 = unconfigured). */
    void (*on_config)(usb_func_t *f, UINT8 value);

    /* — state — */
    UINT8   configuration;                  /* bConfigurationValue in use, 0 = Address state */
    UINT8   remote_wakeup;
    UINT16  halt_in, halt_out;              /* endpoint halt, bit n = endpoint n */
    UINT8   setup_buf[8];
    UINT8   setup_state;
    UINT16  setup_len, setup_index;
    UINT8   data_buf[USB_CTRL_BUF];
};

void usb_func_init(usb_func_t *f, UINT8 speed);

/* Snapshot of the core state (address · configuration · halts · the EP0
 * machine with its data buffer — §usb-snap U6).  The device appends its own.
 * `v1` = a payload from before U6 (USB_FUNC_SNAP_BYTES_V1: no EP0 machine). */
#define USB_FUNC_SNAP_BYTES_V1  24
#define USB_FUNC_SNAP_BYTES     (USB_FUNC_SNAP_BYTES_V1 + USB_CTRL_BUF)
void usb_func_snap_save(const usb_func_t *f, UINT8 *out);
void usb_func_snap_load(usb_func_t *f, const UINT8 *in, BOOLEAN v1);

#endif /* GUEST_USB_USB_CORE_H */
