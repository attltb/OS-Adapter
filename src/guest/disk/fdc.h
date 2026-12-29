#ifndef DEV_FDC_H
#define DEV_FDC_H

#include <efi.h>
#include "guest/fdc_spec.h"

/* ================================================================== */
/* Virtual Floppy Disk Controller (8272A / 82077AA)                   */
/*                                                                     */
/* Ports 0x3F0-0x3F7 (primary FDC).                                   */
/* Supports up to 4 drives (0-3), selected via DOR and command bytes. */
/* Drives are linked to emu_disk_t entries via fdc_dev_attach().       */
/* ================================================================== */

/* Forward declaration — full definition in disk_internal.h */
typedef struct emu_disk emu_disk_t;

void fdc_dev_init(void);
void fdc_dev_ioport_init(void);

/* Attach an emulated disk to an FDC drive position (0-3). */
void fdc_dev_attach(UINT8 drive_num, emu_disk_t *disk);

/* Detach every drive — clears each fdc.drive[i].disk pointer to NULL.
 * Used by disk_reload() before a fresh topology rebuild. */
void fdc_dev_detach_all(void);

#endif /* DEV_FDC_H */
