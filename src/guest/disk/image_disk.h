#ifndef IMAGE_DISK_H
#define IMAGE_DISK_H

/*
 * Image-backed disk — a disk emulation backend whose sectors come from a
 * regular file inside an fs_volume_t (FAT/ext4/NTFS).  Used today for
 * floppy images selected via the Setup file picker; HDD/CD image variants
 * could plug in later through the same abstraction (CDs use cd_backend.c
 * because they need 2048-byte sectors and an is_media_present hook).
 *
 * Concurrency: single-threaded.  fs_volume reads are synchronous, so a
 * large image read will stall the host loop — guests do floppy I/O in
 * 512-byte sectors so this is fine for FDDs.
 *
 * Lifecycle: pool-allocated.  image_disk_reset_all() releases every open
 * file/volume handle — call it from disk_reload() before rebuilding the
 * emu_disks[] table so FatFs/lwext4/NTFS handle pools don't leak.
 *
 * Implements the disk_backend_t contract — see backend.h.  Cast to
 * disk_backend_t* via image_disk_as_backend() for the unified dispatch
 * path in disk.c.
 */

#include <efi.h>
#include "guest/disk/backend.h"
#include "fs/volume.h"

typedef struct image_disk image_disk_t;

struct image_disk {
    disk_backend_t base;        /* first field — castable to disk_backend_t */
};

/* Create an image-backed disk on top of `path` in `vol`.  Sector size is
 * the guest-visible logical sector size (512 for floppy / HDD; CD images
 * use cd_backend_create_image instead).
 *
 * Takes ownership of `vol` and the open file handle.  On any failure
 * (file open / size below one sector / pool exhausted) returns NULL and
 * closes `vol` for the caller. */
image_disk_t *image_disk_create(fs_volume_t *vol, const char *path,
                                UINT16 sector_size);

/* Release one image-backed disk: closes its fs_file/fs_volume and
 * frees the pool slot for reuse.  Used by media eject.  Idempotent
 * on NULL. */
void image_disk_destroy(image_disk_t *im);

/* Drop every image_disk allocation and close all owned handles.  Mirrors
 * cd_backend_reset_all(). */
void image_disk_reset_all(void);

/* Get the unified-dispatch backend handle.  `&im->base` works too; this
 * helper exists for symmetry with virtual_as_backend / host_disk_as_backend
 * (where the embedding is less visible at the call site). */
static inline disk_backend_t *image_disk_as_backend(image_disk_t *im)
{
    return im ? &im->base : NULL;
}

#endif /* IMAGE_DISK_H */
