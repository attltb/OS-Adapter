/*
 * What is plugged into the guest's USB ports, and changing it while the guest runs — §usb-live
 * (docs/device/DESIGN-P4-CLASS.md §3 U8).  See usb_ports.c.
 */
#ifndef GUEST_USB_USB_PORTS_H
#define GUEST_USB_USB_PORTS_H

#include <efi.h>
#include "config/setup_cfg.h"

#include "guest/usb/uhci.h"
#include "guest/usb/ehci.h"

/* A controller of this machine carries Setup's port `port` (0 … 7) on its own port `n`.  Machine init. */
void usb_ports_add_uhci(int port, uhci_t *u, int n);
void usb_ports_add_ehci(int port, ehci_t *e, int n);

/* The disks are known (vmm_attach_storage_guest): plug in what the settings say, before the guest runs, and follow the
 * settings and this computer's disks from now on. */
void usb_ports_start(void);

/* Something a port depends on changed (Setup · a disk came or went).  Any thread; the vCPU does the work. */
void usb_ports_kick(void);
void usb_ports_again(void);                 /* only the (auto) ports: another running machine changed something (§multi-usb) */
int  usb_ports_up(void);                    /* usb_ports_start has run: 1 = no USB port · 2 = there are some · 0 = not yet */

/* §usb-auto — is this disk on a «Host USB Device / (auto)» port · is port p such a port and free (1), taken (0), not one (-1) ·
 * has the machine any USB port · «USB Port 1», as Setup calls it. */
struct host_disk_t_tag;
BOOLEAN usb_ports_auto_has(const struct host_disk_t_tag *hd);
int     usb_ports_auto_state(int p);
BOOLEAN usb_ports_any(void);
void    usb_port_label(int port, char *out, UINTN cap);

/* A snapshot has just been applied (vCPU): unplug whatever is not the thing the saved guest was talking to. */
void usb_ports_after_load(void);

/* The settings the input routing goes by: the live USB ports on the controllers this machine was started with, and the
 * PS/2 picks it was started with (those wait for a reset).  Before usb_ports_start: the settings as they are.
 * *gen changes whenever the answer may have. */
const setup_cfg_t *usb_ports_input_cfg(UINT32 *gen);

#endif /* GUEST_USB_USB_PORTS_H */
