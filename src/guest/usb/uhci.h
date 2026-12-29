/*
 * UHCI host controller — the controller itself, independent of the chip that
 * carries it (PIIX3 00:01.2 today; ICH2 1F.2 / 1F.4 — DESIGN-P4-CLASS §3 U1).
 *
 * The PCI function (IDs, config space, LEGSUP, show/hide) belongs to the chip
 * wrapper (guest/pci/piix3_usb.c); this module owns the 32-byte I/O register
 * file (BAR4) and everything behind it: reset, the frame counter, and — from
 * U2 on — the schedule.  A wrapper creates one uhci_t per function.
 */
#ifndef GUEST_USB_UHCI_H
#define GUEST_USB_UHCI_H

#include <efi.h>
#include "guest/pci/pci_emu.h"
#include "guest/usb/usb.h"

#define UHCI_MAX_INSTANCES  4      /* ICH2 has two controllers · the USB 2.0 card two more (§7A E1) */
#define UHCI_REG_BYTES      32     /* BAR4 size */
#define UHCI_PORTS          2

typedef struct uhci {
    pci_device_t *pci;                 /* the function — BAR4 base, Command.IO */
    UINT8         irq_pin;             /* PCI_INTA..D (wrapper's wiring) — U2 */
    const char   *name;                /* log prefix: "PIIX3-USB", "ICH2-USB1" … */

    UINT8         r[UHCI_REG_BYTES];   /* register file — see uhci.c */
    UINT16        fr_base;             /* §uhci-frnum — FRNUM at fr_t0 (running) */
    UINT64        fr_t0;               /*   guest_now() when counting (re)started */

    /* §uhci-sched (U2) — the schedule engine */
    UINT16        fr_next;             /* next frame (FRNUM value) the engine walks */
    UINT8         status2;             /* hidden USBINT cause: bit0 IOC · bit1 SPD (QEMU) */
    UINT8         pending_int;         /* causes raised this tick, latched after it */
    UINT32        frame_bytes;         /* bytes moved in the frame being walked */
    int           timer;               /* frame timer handle, -1 = stopped */
    BOOLEAN       irq_level;           /* what we last drove on the pin */
    /* The wrapper's gate on the pin (PIIX LEGSUP.USBPIRQDEN) — NULL = always. */
    BOOLEAN     (*irq_routed)(struct uhci *u);

    usb_device_t *port_dev[UHCI_PORTS];   /* what is plugged into each root port (U3) */
} uhci_t;

/* Create an instance on `pci` and claim its BAR4 (32 I/O bytes) — the wrapper
 * has set up the BAR's config bytes and writable masks.  NULL when out of slots. */
uhci_t *uhci_create(pci_device_t *pci, UINT8 bar_num, UINT8 irq_pin, const char *name);

/* Power-on / HCRESET / GRESET state. */
void    uhci_reset(uhci_t *u);

/* Plug / unplug a device on root port n (0 / 1): connect-status change, the
 * low-speed bit, resume signalling — what the hub hardware does on the wire. */
void    uhci_attach(uhci_t *u, int n, usb_device_t *d);
void    uhci_detach(uhci_t *u, int n);
BOOLEAN uhci_port_connected(uhci_t *u, int n);     /* PORTSC.CCS */

/* Re-drive the interrupt pin — the wrapper calls it when its gate changes. */
void    uhci_irq_refresh(uhci_t *u);

/* Snapshot payload = the register file as it reads now + the engine's hidden
 * state + the phase within the current frame (UHCI_SNAP_BYTES — §usb-snap U6).
 * A load also takes UHCI_SNAP_BYTES_V2 (U2–U5: no phase) and UHCI_REG_BYTES
 * (U0/U1).  The wrapper owns the module (name / magic — one per function). */
#define UHCI_SNAP_BYTES_V2  (UHCI_REG_BYTES + 4)
#define UHCI_SNAP_BYTES     (UHCI_REG_BYTES + 8)
UINT32     uhci_snap_size(void);
void       uhci_snap_save(uhci_t *u, void *buf);
EFI_STATUS uhci_snap_load(uhci_t *u, const void *buf, UINT32 size);

#endif /* GUEST_USB_UHCI_H */
