#ifndef GUEST_DISK_MMC_H
#define GUEST_DISK_MMC_H
/*
 * mmc.h — MMC (SCSI multimedia) response builders that depend only on the medium (the CD backend) and the CDB, shared by
 * the two transports that carry MMC commands: ATAPI (ata.c) and the virtio-scsi CD target (virtio_scsi.c · §virtio-scsi).
 * Moved out of ata.c unchanged (12-02) — one implementation, so the two drives answer alike.
 *
 * Each builder fills `buf` and returns the byte count to send (already clamped to the CDB's allocation length), or 0 with
 * `*err` set (sense key + ASC) — the caller turns that into its own CHECK CONDITION.
 */
#include <efi.h>
#include "guest/disk/cd_backend.h"

typedef struct { UINT8 key, asc; } mmc_err_t;

#define MMC_BUF_MIN  2352u        /* the size every builder may write (ATAPI's buffer) */

#define DVD_MIN_SECTORS 524287u                     /* a disc this big is a DVD — 86Box cdrom_image.c: ~1 GB */
BOOLEAN mmc_drive_is_dvd(const cd_backend_t *cd);   /* the drive this medium (or empty tray) is in reads DVDs */
BOOLEAN mmc_media_is_dvd(cd_backend_t *cd);         /* …and the disc in it is DVD-sized */

/* READ TOC (43h) formats 0 (TOC) and 1 (session info). */
UINT32 mmc_read_toc(cd_backend_t *cd, const UINT8 *cdb, UINT8 *buf, mmc_err_t *err);
/* GET CONFIGURATION (46h). */
UINT32 mmc_get_configuration(cd_backend_t *cd, const UINT8 *cdb, UINT8 *buf, mmc_err_t *err);
/* READ DISC INFORMATION (51h) — 34 bytes into buf (medium present: the caller checks · it clamps to the allocation). */
void   mmc_read_disc_info(cd_backend_t *cd, UINT8 *buf);
/* READ DVD STRUCTURE (ADh). */
UINT32 mmc_read_dvd_structure(cd_backend_t *cd, const UINT8 *cdb, UINT8 *buf, mmc_err_t *err);

#endif
