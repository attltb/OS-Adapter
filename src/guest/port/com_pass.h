#ifndef GUEST_PORT_COM_PASS_H
#define GUEST_PORT_COM_PASS_H

#include <efi.h>
#include "host/com_host.h"
#include "host/usbdev.h"

/* COM<port+1> wired to a serial port of this computer (docs/device/DESIGN-SERIAL-LPT.md §9). */
BOOLEAN com_pass_plug(int port, const char *id);     /* "" = no host port chosen: nothing plugged */
void    com_pass_unplug(int port);

/* §com-auto — id "auto": the first USB serial adapter nobody else has (never a port of the board, never a CDC-ACM device:
 * those are used for other things).  On the machine itself only; under another OS the adapters are that OS's.
 *   has_auto   a guest port is set to it, so adapters go there and not to a USB port (§usb-place)
 *   auto_free  … and one of those has none
 *   of         the guest port (0 …) that has the device plugged in at `path`, -1 = none; *named = Setup names it
 *   ui_tick    UI thread: what the workers have to say */
#define COM_PASS_AUTO "auto"
BOOLEAN com_pass_has_auto(void);
BOOLEAN com_pass_auto_free(void);
int     com_pass_paths(char (*path)[USBDEV_ID_LEN]);       /* where the adapters they have are plugged in (COM_PORT_MAX) */
int     com_pass_of(const char *path, BOOLEAN *named);
void    com_pass_ui_tick(void);

/* `id` among the ports of `l`: the same id, else the one adapter of that vid:pid:iface where a
 * serial number is missing on one side (Windows hides some that Linux shows).  -1 = not there. */
int     com_pass_find(const char *id, const hcom_info_t *l, int n);
/* A readable name for `id` (its label if it is there now). */
void    com_pass_label(const char *id, char *out, size_t cap);

#endif
