#ifndef DISK_BACKEND_H
#define DISK_BACKEND_H

/*
 * Disk backend contract.
 *
 * The uniform read/write interface that ATA/FDC emulation calls through.
 * Each concrete backend (image_disk, host_disk_backend)
 * starts with `disk_backend_t base;` and provides function pointers in
 * `base.read_sectors` / `base.write_sectors`.
 *
 * Rationale: see docs/device/DESIGN-DISK-BACKEND.md.  Backend × device
 * verification matrix collapses from N×M to N+M once each backend's
 * contract is verified in isolation (Phase 3 backend tests) and each
 * device is verified on one canonical backend (existing L2 .COM tests).
 *
 * NB: cd_backend_t is a separate contract (ATAPI PACKET commands,
 * 2048-byte sectors, media-present hook) — not unified here.  ATA
 * HDD / FDC / image-backed FDD all go through this disk_backend_t.
 */

#include <efi.h>

typedef struct disk_backend disk_backend_t;

struct disk_backend {
    EFI_STATUS (*read_sectors) (disk_backend_t *self, UINT64 lba,
                                UINTN count, void *buf);
    EFI_STATUS (*write_sectors)(disk_backend_t *self, UINT64 lba,
                                UINTN count, const void *buf);
    /* Optional (NULL = nothing to do): a write to [lba, lba+count) is queued — start whatever host read it will need
     * (§wb-edge).  Never blocks on the disk, changes no data. */
    void       (*write_soon)   (disk_backend_t *self, UINT64 lba, UINTN count);

    UINT64     total_sectors;
    UINT16     block_size;
    BOOLEAN    is_writable;

    /* For debug logging only — don't switch on this; backend-specific
     * code paths defeat the abstraction. */
    const char *kind_name;
};

#endif /* DISK_BACKEND_H */
