#ifndef DEV_ATA_H
#define DEV_ATA_H

#include <efi.h>
#include "guest/ata_spec.h"

/* ================================================================== */
/* Virtual ATA Controller (2 channels × 2 drives)                     */
/*                                                                     */
/* Primary:   0x1F0-0x1F7 (cmd), 0x3F6 (ctrl)                        */
/* Secondary: 0x170-0x177 (cmd), 0x376 (ctrl)                        */
/*                                                                     */
/* Each channel supports Master (DEV=0) and Slave (DEV=1).            */
/* Drives are linked to emu_disk_t entries via ata_dev_attach().       */
/* ================================================================== */

/* Forward declaration — full definition in disk_internal.h */
typedef struct emu_disk emu_disk_t;

void ata_dev_init(void);
void ata_dev_ioport_init(void);

/* Attach an emulated disk to a specific ATA position.
 * channel: 0=primary, 1=secondary
 * drive:   0=master,  1=slave */
void ata_dev_attach(UINT8 channel, UINT8 drive, emu_disk_t *disk);

/* Query whether a position is occupied */
BOOLEAN ata_dev_occupied(UINT8 channel, UINT8 drive);

/* IDENTIFY word 64 (advanced PIO modes): 3+4 on both — the hard disk (ATA-4 on a
 * PIIX3) and the ATAPI drive (86Box's default drive · §atapi-modes 12-07; it was
 * 3 only, without IORDY). */
#define ATA_HDD_PIO_W64  0x0003
#define ATAPI_PIO_W64    0x0003

/* What a BIOS's POST drive summary would report for a position.  FALSE = empty. */
typedef struct {
    BOOLEAN is_cd;
    UINT8   pio_mode;                     /* best PIO mode IDENTIFY offers */
    UINT16  cylinders, heads, spt;        /* IDENTIFY default CHS (HDD only) */
    UINT64  total_sectors;                /* the whole disk (HDD only) — 6.00PG prints this size */
} ata_drive_summary_t;
BOOLEAN ata_drive_summary(UINT8 channel, UINT8 drive, ata_drive_summary_t *s);
/* §media-pull — call before a live eject/swap destroys the drive's CD backend:
 * drops staged reads of the old disc and fails a read still in flight. */
void ata_cd_media_pulled(UINT8 channel, UINT8 drive);

/* Detach every drive from every channel.  Clears the per-drive
 * d->disk pointer to NULL on all positions, leaving controller
 * register state untouched.  Used by disk_reload() before a fresh
 * topology rebuild — emu_disk_t entries the channels currently
 * reference may be invalidated by disk_detect_all() which compacts
 * the emu_disks[] array. */
void ata_dev_detach_all(void);

/* ================================================================== */
/* DMA interface — used by piix3_ide.c (BMDMA)                        */
/* ================================================================== */

/* DMA request descriptor — filled by ATA on READ_DMA/WRITE_DMA,
 * consumed by BMDMA when the guest writes the start bit. */
typedef struct {
    emu_disk_t *disk;
    UINT64      lba;
    UINT16      sector_count;
    BOOLEAN     is_write;    /* TRUE = WRITE_DMA (guest memory → disk) */
} ata_dma_request_t;

/* Get pending DMA request for a channel.  Returns FALSE if none pending. */
BOOLEAN ata_dma_get_request(UINT8 channel, ata_dma_request_t *req);

/* Signal DMA completion.  Updates ATA status register and clears
 * DMA pending state.  Called from AP after transfer finishes. */
void ata_dma_complete(UINT8 channel, BOOLEAN success);
/* §atapi-dma — a DMA PACKET's data-in stream (ata.c) for the bus master (piix3_ide.c). */
BOOLEAN ata_atapi_dma_pending(UINT8 channel);
UINT32  ata_atapi_dma_read(UINT8 channel, UINT8 *buf, UINT32 max);   /* bytes moved; the last one raises INTRQ */
UINT32  ata_atapi_dma_out_len(UINT8 channel, UINT32 table);          /* data-out: bytes wanted · 0 = data-in */
void    ata_atapi_dma_write(UINT8 channel, const UINT8 *buf, UINT32 n);
BOOLEAN ata_atapi_dma_error(UINT8 channel);
BOOLEAN ata_atapi_dma_armed(UINT8 channel);   /* issued, data not ready yet (BSY) */

/* Diagnostic snapshot: {ATAPI packets, ATAPI reads, IRQ raises ch0/ch1,
 * nIEN-suppressed IRQs ch0/ch1, last ATAPI opcode, 0} (racy read). */
void ata_debug_snap(UINT32 out[8]);

/* First attached ATAPI drive's CD backend, or NULL.
 *
 * For §cdda-snap: restoring "a track was playing" needs a backend, and the
 * backend is a property of the ATTACHED MEDIA, not of the snapshot (a host
 * pointer would be meaningless in another process anyway).  Single result is
 * enough — cdda is single-stream by design, and every period title used CD-DA
 * as one BGM channel. */
struct cd_backend;
struct cd_backend *ata_first_cd_backend(void);

#endif /* DEV_ATA_H */
