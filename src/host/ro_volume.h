#ifndef HOST_RO_VOLUME_H
#define HOST_RO_VOLUME_H
#include <efi.h>
/* host/ro_volume.c — §ro-run: running a machine whose host volume could only be mounted read-only. */

/* `path` = a hard disk image.  On a read-only file system: TRUE, and `out` = the name of the overlay (in RAM) that takes
 * the guest's writes (host_blockdev_set_next_cow).  FALSE = writable, or there is no place for an overlay. */
BOOLEAN ro_volume_overlay(const char *path, char *out, UINTN cap);

/* Before the guest starts: the volume is read-only (OSA_HOST_RO) — restart the PC, run without saving, or go back.
 * Asked once per power-on.  Returns only when the machine is to run. */
void ro_volume_ask(void);
#endif
