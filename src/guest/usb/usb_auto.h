/*
 * Which of this computer's USB devices go to a guest port set to «Host USB Device / (auto)» — §usb-auto
 * (docs/device/DESIGN-P4-CLASS.md §3 U8).  See usb_auto.c.
 */
#ifndef GUEST_USB_USB_AUTO_H
#define GUEST_USB_USB_AUTO_H

#include <efi.h>
#include "config/setup_cfg.h"
#include "host/usbdev.h"
#include "tools/host_disk.h"

/* What an (auto) port has: a disk, or another device by its id (host/usbdev.h) — never both. */
typedef struct { host_disk_t *hd; char dev[USBDEV_ID_LEN]; } usb_auto_at_t;

/* The machine starts: read what it remembers (/USBDISKS.INI).  at = the ports' table, SETUP_USB_PORTS of them. */
void usb_auto_start(const usb_auto_at_t *at);

/* vCPU.  at[p] = what the (auto) port p has.  drop clears the ones that must leave (the port is no longer (auto),
 * the disk is gone, taken back or named in Setup now); assign gives the disks that should be the guest's a free port.
 * `quiet` = the machine is starting: no message for what goes in by itself. */
/* Every disk that is here and new to this machine: remembered as shown or hidden (usb_auto.c). */
void usb_auto_meet(void);
void usb_auto_drop(usb_auto_at_t at[SETUP_USB_PORTS], const BOOLEAN is_auto[SETUP_USB_PORTS]);
void usb_auto_assign(usb_auto_at_t at[SETUP_USB_PORTS], const BOOLEAN is_auto[SETUP_USB_PORTS], BOOLEAN quiet);
/* The disk could not be bound after all: it stays with this computer until it is plugged in again. */
void usb_auto_name(const host_disk_t *hd, char *out, size_t cap);      /* «SanDisk Ultra 32 GB» */
void usb_auto_keep(host_disk_t *hd);

/* UI thread, once a tick: the devices that came and went; what changed goes to the machine's folder. */
void usb_auto_ui_tick(void);

/* The Ctrl+Alt+Pause menu's list (UI thread, guest stopped): the disks, then the other devices — no keyboard, no mouse. */
#define USB_AUTO_ROWS (HOST_DISK_MAX + 32)
typedef struct {
    char    id[120];            /* what it is remembered by */
    char    name[48];           /* «SanDisk Ultra 32 GB» */
    char    where[24];          /* in the guest: «USB Port 1» · «CD 1» ; "" = with this computer */
    BOOLEAN in_guest, fixed;    /* fixed = put there by Setup or as a floppy / CD, not ours to move */
} usb_auto_row_t;
int         usb_auto_list(usb_auto_row_t *rows, int max);
const char *usb_auto_toggle(const usb_auto_row_t *r);      /* give it / take it back; the message for the user */

/* §usb-list — «USB Device Defaults» (ui/ui_usbdisks.c): every USB device this machine has a default for, here or away. */
typedef struct {
    char    id[120], name[48], where[24];
    BOOLEAN here;               /* plugged in */
    BOOLEAN in_guest, named;    /* named = Setup ▶ Devices names it */
    BOOLEAN shown;
} usb_auto_dev_t;
/* UI thread.  The array is good until the next call.  meet = the guest is running (paused): what was plugged in since is
 * in the list too — before the machine starts it is not decided yet. */
int         usb_auto_records(const usb_auto_dev_t **out, BOOLEAN meet);
const char *usb_auto_set_default(const usb_auto_dev_t *d, BOOLEAN shown);      /* the message for the user or NULL */
void        usb_auto_remove(const usb_auto_dev_t *d);  /* = never seen, from the next time it is plugged in; what the guest has now stays */
/* §com-auto — may a COM port set to (auto) have the serial adapter plugged in at `path`: not hidden, not a USB port's.  Any thread. */
BOOLEAN     usb_auto_com_may(const char *path);
/* §multi-usb — this machine is in the back and has just got `name`: told on the screen of the one in front.  FALSE = we are that one. */
BOOLEAN     usb_auto_said_in_front(const char *name);
BOOLEAN     usb_auto_hidden(const host_disk_t *hd);    /* the user hid it, or a USB port names it: not auto-mounted as a floppy / CD either */

#endif /* GUEST_USB_USB_AUTO_H */
