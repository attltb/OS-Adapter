/*
 * The USB devices of this computer, as candidates for a guest USB port — §usb-pass (docs/device/DESIGN-P4-CLASS.md §3 U9).
 * Linux: sysfs only, nothing is opened here.  Windows: the hubs' notes; taking one needs the UsbDk driver (host/win/usbfs_win.c).
 */
#ifndef HOST_USBDEV_H
#define HOST_USBDEV_H

#include <efi.h>

#define USBDEV_ID_LEN 96
typedef struct usbdev_info {
    char    id[USBDEV_ID_LEN];      /* "vvvv:pppp[:serial] name" — the part before the first space tells devices apart */
    char    name[48];
    char    path[32];               /* where it is plugged in: "1-2.3" */
    int     bus, dev;               /* /dev/bus/usb/BBB/DDD */
    int     cfg;                    /* the configuration in force (0 = none) */
    int     mbit;                   /* 1 (low speed) · 12 · 480 · 5000 … */
    BOOLEAN storage;                /* nothing but a USB disk — Storage on the port is for those */
    BOOLEAN msc;                    /* … or a disk beside something else */
    BOOLEAN optical;                /* its disk is a CD/DVD drive (Linux) */
    BOOLEAN serial;                 /* a serial adapter chip the kernel has a driver for (Linux) */
    BOOLEAN input;                  /* a keyboard or a mouse: the guest gets those as Keyboard / Mouse, not whole (2026-12-27 user) */
    BOOLEAN iso;                    /* it streams (sound · video): isochronous endpoints */
    BOOLEAN deny;                   /* must stay with this computer: why */
    char    why[72];
    BOOLEAN noperm;                 /* not ours to open yet (Linux: no permission · Windows: no UsbDk) — usbdev_allow_start */
} usbdev_info_t;

/* Hubs are left out.  Any thread. */
int     usbdev_list(usbdev_info_t *v, int max);
BOOLEAN usbdev_same(const char *a, const char *b);      /* the same device (names apart) */
const char *usbdev_name(const char *id);                /* the name inside an id */
/* Why it cannot go on a guest port of that speed (usb2 = one of the USB 2.0 Card's) — NULL = it can. */
const char *usbdev_refuse(const usbdev_info_t *d, BOOLEAN usb2);
/* §usb-allow — on a desktop: ask for the administrator password (pkexec) and let this user open that one device, now and
 * whenever it is plugged in.  Windows: install the UsbDk driver (one time, for all devices).  poll: 0 = still asking · 1 = allowed · -1 = not (why). */
BOOLEAN usbdev_allow_start(const usbdev_info_t *d, char *why, UINTN cap);
int     usbdev_allow_poll(char *why, UINTN cap);
/* §usb-iso — a sound card (ALSA index) that belongs to a device set on one of this machine's USB ports: not for the
 * host's own sound. */
BOOLEAN usbdev_card_is_guests(int card);
/* The sound card of the device plugged in at `path` ("1-2.3"); -1 = none. */
int     usbdev_card_of(const char *path);

/* Interfaces left without a driver (a run that held them was killed, or became another machine) go back to the kernel's.
 * keep(id) = a device this run is about to take.  Not root: only the devices we may open. */
void    usbdev_recover(BOOLEAN (*keep)(const char *id));

#endif
