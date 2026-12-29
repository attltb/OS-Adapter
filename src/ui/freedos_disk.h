#ifndef UI_FREEDOS_DISK_H
#define UI_FREEDOS_DISK_H

#include <efi.h>

/*
 * freedos_disk.h — New Machine's FreeDOS C: (manager_create.c).
 *
 * The bundle (boot/FREEDOS/FDOS14.OSAD — tools/stage-freedos.sh) is a 512 MB disk the FreeDOS installer ran on.  Its
 * files go onto a C: made for the disk's whole size: FAT16 up to 2 GB (what DOS of any version reads), FAT32 above.
 * A FAT volume cannot simply be made longer — its table sits before the data and the cluster size follows the size.
 */

/* The least a FreeDOS machine's disk may be, in bytes (0 = osad is not a bundle). */
UINT64  freedos_disk_min(const char *osad);

/* Make fd — an empty (all zero) image of `bytes` — the FreeDOS disk.  boot32 = the FAT32 boot sector's file
 * (BOOT32.BIN); blaster = the line that replaces FDAUTO.BAT's `set BLASTER=`.  FALSE with *err set. */
BOOLEAN freedos_disk_make(int fd, UINT64 bytes, const char *osad, const char *boot32, const char *blaster, const char **err);

#endif /* UI_FREEDOS_DISK_H */
