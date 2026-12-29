#ifndef DISK_SPEC_H
#define DISK_SPEC_H

/*
 * BIOS INT 13h drive parameter specification.
 *
 * This struct represents the drive parameters that the BIOS reports
 * via INT 13h AH=08h / AH=48h.  It applies to all drive types
 * (floppy, hard disk) regardless of the underlying controller
 * (FDC, ATA, etc.).
 *
 * Pure spec — no backend pointers, no framework dependencies.
 */

#include <efi.h>

typedef struct {
    UINT32  block_size;         /* Bytes per sector (typically 512) */
    UINT64  total_sectors;      /* Total addressable sectors */
    UINT16  cylinders;          /* CHS: cylinders (max 1024 for INT 13h) */
    UINT8   heads;              /* CHS: heads */
    UINT8   sectors_per_track;  /* CHS: sectors per track */
    UINT8   bios_id;            /* BIOS drive number (0x00=A:, 0x80=C:, ...) */
    BOOLEAN valid;              /* Drive present and usable */
} drive_param_t;

#endif /* DISK_SPEC_H */
