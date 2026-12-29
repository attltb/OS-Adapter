#ifndef CD_PASS_H
#define CD_PASS_H
/*
 * cd_pass.h — §cd-pass: which of the guest's packets go, as they are, to this computer's own CD/DVD drive (shared by ATAPI and
 * the virtio-scsi CD target).  Burning is that, and so is what a disc's copy protection asks: the answers only the drive has.
 *
 * Kept here whatever the drive: INQUIRY · the tray · GET EVENT STATUS · audio play · plain reads of sectors the disc's TOC
 * covers (the tested read-ahead path).
 */
#include <efi.h>
#include "guest/disk/cd_backend.h"

#define CD_PASS_BUF (1u << 20)

typedef struct { BOOLEAN out; UINT32 len; } cd_pass_shape_t;     /* data: to the drive? · bytes (blk × n for the sector ones) */

BOOLEAN cd_drive_is_writer(const cd_backend_t *cd);              /* the drive this medium (or empty tray) is in: disk.c */
/* Does this packet go to the drive?  audio: a disc of this drive is playing or paused.  reads_cd: the caller can do an
 * ordinary READ CD itself.  Fills *s. */
BOOLEAN cd_pass_wants(cd_backend_t *cd, const UINT8 *cdb, BOOLEAN audio, BOOLEAN reads_cd, cd_pass_shape_t *s);
/* Out data whose length the transport knows (a PRD table, a SCSI request): the sector size follows from it. */
void    cd_pass_fix_len(const UINT8 *cdb, cd_pass_shape_t *s, UINT32 have);
UINT8  *cd_pass_buf(void);                                       /* CD_PASS_BUF bytes; NULL while a packet is under way */
BOOLEAN cd_pass_send(const UINT8 *cdb, const cd_pass_shape_t *s);/* data-out already in the buffer */
BOOLEAN cd_pass_done(void);
/* After done: bytes that came in, or the error (key 0 = none) with its whole sense. */
UINT32  cd_pass_result(UINT8 *key, UINT8 *asc, UINT8 *ascq, const UINT8 **sense);

#endif
