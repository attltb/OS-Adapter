#ifndef DRIVER_EARLY_DEL_H
#define DRIVER_EARLY_DEL_H

#include <efi.h>

/*
 * Boot-phase DEL latch — pre-VM Setup entry trigger.
 *
 * A sticky flag set when DEL is pressed during boot (UI_MODE_BOOT) and read
 * once during boot, before the guest is launched (vmm_main.c): if set, the VMM
 * opens pre-VM Setup instead of starting the guest.  input_router latches it
 * from the host (Linux evdev) key path via early_del_set().
 */

/* Latch DEL-pressed.  input_router calls this on a DEL key event during
 * UI_MODE_BOOT. */
void early_del_set(void);

/* Has DEL been observed during boot? */
BOOLEAN early_del_was_pressed(void);

/* Clear the flag (after Setup entry consumed the request). */
void early_del_clear(void);

#endif /* DRIVER_EARLY_DEL_H */
