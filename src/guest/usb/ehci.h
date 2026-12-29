/*
 * EHCI host controller (USB 2.0) — the controller itself, independent of the
 * chip that carries it (DESIGN-P4-CLASS §7A · E2).  Today one chip carries it:
 * the VIA VT6212 USB 2.0 PCI card (guest/pci/usb2_card.c — E1), whose function
 * 2 is this controller and whose functions 0-1 are its two UHCI companions.
 *
 * Reference: Intel EHCI Specification rev 1.0 (2002-03-12, docs/ref/datasheets/
 * Intel-EHCI-Spec-r1.0-2002-03) for the registers, the port routing (§4.2) and
 * the schedule (§4.8-4.10); VIA VT6212 data sheet r1.06 for the card's
 * capability values.  QEMU hw/usb/hcd-ehci.c as the independent axis (MIT) —
 * 86Box has no EHCI, and Bochs' usb_ehci.cc is «partly ported from Qemu» (the
 * same lineage, not a second axis).
 *
 * The chip wrapper owns the PCI function (IDs, config space, the BAR's place);
 * this module owns the 256-byte register window behind the BAR and everything
 * behind it: the root ports and their routing to the companions, the frame
 * index, and the periodic / asynchronous schedules.
 */
#ifndef GUEST_USB_EHCI_H
#define GUEST_USB_EHCI_H

#include <efi.h>
#include "guest/pci/pci_emu.h"
#include "guest/usb/usb.h"
#include "guest/usb/uhci.h"

#define EHCI_PORTS       4         /* VT6212: N_PORTS = 4 (HCSPARAMS 00002204h) */
#define EHCI_MMIO_BYTES  0x100     /* BAR0 — capability (10h) + operational registers */

typedef struct ehci {
    pci_device_t *pci;
    UINT8         irq_pin;
    const char   *name;
    int           mmio;            /* mmio_register handle, -1 = BAR not decoded */
    UINT32        mmio_base;

    /* Capability values the chip reports (wrapper-set before ehci_reset). */
    UINT32        hcsparams, hccparams;

    /* Operational registers (offsets from CAPLENGTH = 10h). */
    UINT32        usbcmd, usbsts, usbintr, ctrldsseg, periodic_base, async_addr, configflag;
    UINT32        portsc[EHCI_PORTS];

    /* §ehci-frindex — FRINDEX counts 125 µs microframes on the G clock while running
     * (the same lazy shape as UHCI's FRNUM): fi_base at fi_t0. */
    UINT32        fi_base;
    UINT64        fi_t0;
    UINT32        fi_next;          /* next frame (FRINDEX >> 3, 10 bits used) the periodic walk takes */
    int           timer;            /* 1 ms schedule tick, -1 = stopped */
    BOOLEAN       irq_level;
    UINT32        pending_sts;      /* USBINT / USBERRINT raised by a walk, latched at its end */

    /* What is plugged into each root port, and the companion that serves the port
     * when it is not ours (PORTSC.PortOwner = 1): cc[n], its root port cc_port[n]. */
    usb_device_t *port_dev[EHCI_PORTS];
    uhci_t       *cc[EHCI_PORTS];
    UINT8         cc_port[EHCI_PORTS];
} ehci_t;

/* Create the controller on `pci` (the wrapper has set the config header — BAR0 is a
 * 256-byte memory BAR).  The window follows BAR0 / Command.MEM: the wrapper calls
 * ehci_bar_changed from its config-write hook. */
ehci_t *ehci_create(pci_device_t *pci, UINT8 irq_pin, const char *name,
                    UINT32 hcsparams, UINT32 hccparams);
void    ehci_bar_changed(ehci_t *e);

/* Root port n is served by companion `u`'s root port `up` while the companion owns it. */
void    ehci_set_companion(ehci_t *e, int n, uhci_t *u, int up);

void    ehci_reset(ehci_t *e);
void    ehci_attach(ehci_t *e, int n, usb_device_t *d);
void    ehci_detach(ehci_t *e, int n);
BOOLEAN ehci_port_connected(ehci_t *e, int n);     /* on whichever side serves the port */

/* Snapshot payload — the registers, the hidden engine state and the frame phase. */
#define EHCI_SNAP_BYTES  (4 * (7 + EHCI_PORTS) + 16)
UINT32     ehci_snap_size(void);
void       ehci_snap_save(ehci_t *e, void *buf);
EFI_STATUS ehci_snap_load(ehci_t *e, const void *buf, UINT32 size);

#endif /* GUEST_USB_EHCI_H */
