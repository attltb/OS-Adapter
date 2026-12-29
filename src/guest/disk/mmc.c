/*
 * mmc.c — MMC response builders shared by ATAPI (ata.c) and the virtio-scsi CD target (§virtio-scsi) — see mmc.h.
 * Bodies moved from ata.c unchanged (12-02); 86Box notes kept where they were.
 */
#include "guest/disk/mmc.h"
#include "guest/disk/cd_pass.h"
#include "guest/ata_spec.h"
#include "guest/disk/disk_internal.h"

#define ATAPI_ASC_INV_FIELD_IN_CMD    0x24
#define ATAPI_ASC_INCOMPATIBLE_FORMAT 0x30
#define DVD_LAYER_0_SECTORS           0x00210558u  /* 86Box cdrom.h */

BOOLEAN mmc_drive_is_dvd(const cd_backend_t *cd) { return disk_cd_drive_type(cd) >= CD_TYPE_DVD; }

BOOLEAN mmc_media_is_dvd(cd_backend_t *cd)
{
    return mmc_drive_is_dvd(cd) && cd && cd->is_media_present(cd) &&
           cd->sector_count >= DVD_MIN_SECTORS;
}

/* Returns the byte count to send, 0 after an error. */
UINT32 mmc_get_configuration(cd_backend_t *cd, const UINT8 *pkt, UINT8 *buf, mmc_err_t *err)
{
    UINT16 feature = (UINT16)((pkt[2] << 8) | pkt[3]);
    UINT32 max_len = ((UINT32)pkt[7] << 8) | pkt[8];
    BOOLEAN all    = (pkt[1] & 3) < 2;
    if (feature > 3 && feature != 0x10 && feature != 0x1D && feature != 0x1E &&
        feature != 0x1F && feature != 0x103) {
        { err->key = ATAPI_SENSE_ILLEGAL_REQUEST; err->asc = ATAPI_ASC_INV_FIELD_IN_CMD; }
        return 0;
    }
    for (UINTN i = 0; i < MMC_BUF_MIN; i++) buf[i] = 0;
    UINT8 *b = buf;
    UINT32 total = 8;
    int current = 2;                     /* no medium: no current profile */
    if (cd && cd->is_media_present(cd)) {
        current = mmc_media_is_dvd(cd) ? 1 : 0;
        b[7] = current ? 0x10 : 0x08;    /* DVD-ROM · CD-ROM */
    }
    b += 8;
    if (feature == 0 || all) {
        int n = cd_drive_is_writer(cd) ? 7 : mmc_drive_is_dvd(cd) ? 2 : 1;
        static const UINT8 profiles[7] = { 0x08, 0x10, 0x09, 0x0A, 0x11, 0x13, 0x14 };      /* … CD-R · CD-RW · DVD-R · DVD-RW ×2 */
        b[2] = 0x03; b[3] = (UINT8)(n * 4);
        total += 4; b += 4;
        for (int i = 0; i < n; i++) {
            b[1] = profiles[i];
            if (current == i) b[2] |= 1;
            total += 4; b += 4;
        }
    }
    if (feature == 1 || all) {           /* Core: ATAPI */
        b[1] = 1; b[2] = (2 << 2) | 3; b[3] = 8; b[7] = 2; b[8] = 1;
        total += 12; b += 12;
    }
    if (feature == 2 || all) {           /* Morphing */
        b[1] = 2; b[2] = (1 << 2) | 3; b[3] = 4; b[4] = 2;
        total += 8; b += 8;
    }
    if (feature == 3 || all) {           /* Removable medium (86Box writes code 2 here too) */
        b[1] = 2; b[2] = 3; b[3] = 4; b[4] = 0x0D | 0x20;
        total += 8; b += 8;
    }
    if (feature == 0x10 || all) {        /* Random readable */
        b[1] = 0x10; b[2] = 3; b[3] = 8; b[6] = 8; b[9] = 0x10;
        total += 12; b += 12;
    }
    if (feature == 0x1D || all) {        /* Multi-read */
        b[1] = 0x1D; b[2] = 3;
        total += 4; b += 4;
    }
    if (feature == 0x1E || all) {        /* CD read */
        b[1] = 0x1E; b[2] = (2 << 2) | 3; b[3] = 4;
        total += 8; b += 8;
    }
    if (mmc_drive_is_dvd(cd) && (feature == 0x1F || all)) {   /* DVD read */
        b[1] = 0x1F; b[2] = 3;
        total += 4; b += 4;
    }
    if (cd_drive_is_writer(cd) && all) {   /* what it writes — none current: the disc in is an image, or there is none */
        static const UINT8 w[4][8] = { { 0, 0x21, 1 << 2, 4 }, { 0, 0x2D, 2 << 2, 4, 0x47, 0, 0x07, 0x0F },
                                       { 0, 0x2E, 0, 4, 0x6F, 0, 0x0F, 0xB8 }, { 0, 0x2F, 2 << 2, 4, 0x02 } };
        for (int i = 0; i < 4; i++, b += 8, total += 8) for (int k = 0; k < 8; k++) b[k] = w[i][k];
    }
    if (feature == 0x103 || all) {       /* CD audio analog play */
        b[0] = 1; b[1] = 3; b[2] = 3; b[4] = 7; b[6] = 1;
        total += 8;
    }
    buf[0] = (UINT8)((total - 4) >> 24); buf[1] = (UINT8)((total - 4) >> 16);
    buf[2] = (UINT8)((total - 4) >> 8);  buf[3] = (UINT8)(total - 4);
    return total < max_len ? total : max_len;
}

/* The DVD structure read into buf.  Returns the bytes to send, 0 after an error. */
UINT32 mmc_read_dvd_structure(cd_backend_t *cd, const UINT8 *pkt, UINT8 *buf, mmc_err_t *err)
{
    UINT8  layer = pkt[6], format = pkt[7];
    UINT32 alloc = ((UINT32)pkt[8] << 8) | pkt[9];
    UINT32 ret   = 0;
    if (format < 0xC0 && !mmc_media_is_dvd(cd)) {
        if (cd && cd->is_media_present(cd))
            { err->key = ATAPI_SENSE_ILLEGAL_REQUEST; err->asc = ATAPI_ASC_INCOMPATIBLE_FORMAT; }
        else
            { err->key = ATAPI_SENSE_NOT_READY; err->asc = ATAPI_ASC_MEDIUM_NOT_PRESENT; }
        return 0;
    }
    for (UINTN i = 0; i < MMC_BUF_MIN; i++) buf[i] = 0;
    switch (format) {
    case 0x00: {
        UINT32 total = cd ? cd->sector_count : 0;
        int    max_layer = total > DVD_LAYER_0_SECTORS ? 1 : 0;
        if (layer > max_layer) {
            { err->key = ATAPI_SENSE_ILLEGAL_REQUEST; err->asc = ATAPI_ASC_INV_FIELD_IN_CMD; }
            return 0;
        }
        UINT32 end = layer == 1 ? total - DVD_LAYER_0_SECTORS
                   : max_layer  ? DVD_LAYER_0_SECTORS : total;
        buf[4] = 0x01;             /* DVD-ROM, part version 1 */
        buf[5] = 0x0F;             /* 120 mm, rate unspecified */
        buf[6] = max_layer ? 0x31 : 0x01;   /* layers, OTP track path, read-only */
        buf[7] = 0x10;             /* default densities */
        buf[9] = 0x03;             /* start 0x030000 */
        buf[13] = (UINT8)(end >> 16);   buf[14] = (UINT8)(end >> 8);   buf[15] = (UINT8)end;
        buf[17] = (UINT8)(total >> 16); buf[18] = (UINT8)(total >> 8); buf[19] = (UINT8)total;
        ret = 2048 + 2;
        break;
    }
    case 0x01:                           /* no copyright, no region */
        ret = 4 + 2;
        break;
    case 0x04:                           /* manufacturing information: blank */
        ret = 2048 + 2;
        break;
    case 0xFF:
        buf[5]  = 0x40; buf[6]  = (2052 >> 8); buf[7]  = 2052 & 0xFF;
        buf[8]  = 0x01; buf[9]  = 0x40; buf[11] = 6;
        buf[12] = 0x03; buf[13] = 0x40; buf[15] = 190;
        buf[16] = 0x04; buf[17] = 0x40; buf[18] = (2050 >> 8); buf[19] = 2050 & 0xFF;
        ret = 16 + 2;
        break;
    default:
        { err->key = ATAPI_SENSE_ILLEGAL_REQUEST; err->asc = ATAPI_ASC_INV_FIELD_IN_CMD; }
        return 0;
    }
    buf[0] = (UINT8)(ret >> 8);
    buf[1] = (UINT8)ret;
    return alloc < MMC_BUF_MIN ? alloc : MMC_BUF_MIN;
}

/* READ TOC — returns the TOC length (already clamped to the allocation length), 0 after an error. */
UINT32 mmc_read_toc(cd_backend_t *cd, const UINT8 *pkt, UINT8 *buf, mmc_err_t *err)
{
    for (UINT32 i = 0; i < MMC_BUF_MIN; i++) buf[i] = 0;
    if (!cd || !cd->is_media_present(cd)) {
        { err->key = ATAPI_SENSE_NOT_READY; err->asc = ATAPI_ASC_MEDIUM_NOT_PRESENT; }
        return 0;
    }

    /* Format field: MMC puts it in CDB byte 2 (low nibble); the older
     * SFF-8020i put it in byte 9 bits 6-7.  Read byte 2 first and fall
     * back to byte 9 only when it is zero — matching 86Box
     * (scsi_cdrom.c scsi_cdrom_command: toc_format).  mcicda sends the
     * MMC form (43:00:01:… = format 1, Session Info). */
    UINT8 format = pkt[2] & 0x0F;
    if (format == 0)
        format = (pkt[9] >> 6) & 3;
    BOOLEAN msf = (pkt[1] >> 1) & 1;
    UINT16 alloc_len = ((UINT16)pkt[7] << 8) | pkt[8];

    if (format != 0 && format != 1) {
        { err->key = ATAPI_SENSE_ILLEGAL_REQUEST; err->asc = ATAPI_ASC_INV_FIELD_IN_CDB; }
        return 0;
    }

    UINT32 max_lba = cd->sector_count - 1;
    UINTN toc_len;

    if (format == 0) {
        /* Format 0: TOC — walk the backend's track table.  Single-
         * track ISOs produce one descriptor; CUE/multi-session media
         * produce as many as the backend declared, each with its own
         * adr_ctrl (data vs audio) and start LBA. */
        UINT8 nt = cd->track_count;
        if (nt == 0) {
            /* Backend declared no tracks but media present —
             * synthesize one data track covering the whole disc.
             * Keeps stale topology fixtures from stalling READ TOC. */
            nt = 1;
        }
        UINT8 first_track = cd->tracks[0].number;
        UINT8 last_track  = cd->tracks[nt - 1].number;
        if (cd->track_count == 0) {
            first_track = 1;
            last_track  = 1;
        }

        /* CDB byte 6 = Starting Track: emit only descriptors whose track
         * number is >= it (the lead-out, point 0xAA, is the last one and
         * so always qualifies).  0 = start at the first track.  MCI CDAudio
         * asks for 0xAA to read the lead-out and derive the disc length.
         * Mirrors 86Box read_toc_normal()'s `point >= start_track` gate. */
        UINT8 start_track = pkt[6];

        buf[2] = first_track;
        buf[3] = last_track;

        UINTN off = 4;
        for (UINT8 i = 0; i < nt; i++) {
            UINT8  tnum;
            UINT8  ctrl;
            UINT32 start;
            if (cd->track_count == 0) {
                tnum  = 1;
                ctrl  = 0x14;
                start = 0;
            } else {
                tnum  = cd->tracks[i].number;
                ctrl  = cd->tracks[i].adr_ctrl;
                start = cd->tracks[i].start_lba;
            }
            if (tnum < start_track)
                continue;
            buf[off + 0] = 0;
            buf[off + 1] = ctrl;
            buf[off + 2] = tnum;
            buf[off + 3] = 0;
            if (msf) {
                UINT32 abs_lba = start + 150;  /* MSF offset for 00:02:00 */
                buf[off + 4] = 0;
                buf[off + 5] = (UINT8)((abs_lba / 75) / 60);
                buf[off + 6] = (UINT8)((abs_lba / 75) % 60);
                buf[off + 7] = (UINT8)(abs_lba % 75);
            } else {
                buf[off + 4] = (UINT8)((start >> 24) & 0xFF);
                buf[off + 5] = (UINT8)((start >> 16) & 0xFF);
                buf[off + 6] = (UINT8)((start >>  8) & 0xFF);
                buf[off + 7] = (UINT8)( start        & 0xFF);
            }
            off += 8;
        }

        /* Lead-out (track 0xAA).  Its ADR/CTRL follows the LAST track's,
         * as the disc's A2 point does on real media — hardcoding 0x14
         * (data) mislabels an audio-ending disc, which 86Box reports as
         * 0x10 (read_toc_normal copies the A2 point's control). */
        buf[off + 0] = 0;
        buf[off + 1] = (cd->track_count > 0)
                                 ? cd->tracks[cd->track_count - 1].adr_ctrl
                                 : 0x14;
        buf[off + 2] = 0xAA;
        buf[off + 3] = 0;
        if (msf) {
            UINT32 lba_out = max_lba + 1 + 150;
            buf[off + 4] = 0;
            buf[off + 5] = (UINT8)((lba_out / 75) / 60);
            buf[off + 6] = (UINT8)((lba_out / 75) % 60);
            buf[off + 7] = (UINT8)(lba_out % 75);
        } else {
            UINT32 lba_out = max_lba + 1;
            buf[off + 4] = (UINT8)((lba_out >> 24) & 0xFF);
            buf[off + 5] = (UINT8)((lba_out >> 16) & 0xFF);
            buf[off + 6] = (UINT8)((lba_out >>  8) & 0xFF);
            buf[off + 7] = (UINT8)( lba_out        & 0xFF);
        }
        toc_len = off + 8;   /* header + emitted descriptors + lead-out */
    } else {
        /* Format 1: Session info */
        toc_len = 4 + 8;
        buf[2] = 1;    /* First session */
        buf[3] = 1;    /* Last session */
        buf[4] = 0;
        buf[5] = 0x14;
        buf[6] = 1;    /* First track in last session */
        buf[7] = 0;
        buf[8] = 0;
        buf[9] = 0;
        buf[10] = 0;
        buf[11] = 0;   /* LBA of first track */
        /* §cd-live — a real multi-session disc: where the last session starts is where the file system is looked for
         * (a CD-Extra has its data there, behind the music). */
        if (cd->sessions > 1)
            for (UINT8 i = 0; i < cd->track_count; i++) {
                if (cd->tracks[i].number != cd->last_session_track) continue;
                const UINT32 at = cd->tracks[i].start_lba, m = at + 150;
                buf[3] = cd->sessions;
                buf[5] = cd->tracks[i].adr_ctrl;
                buf[6] = cd->tracks[i].number;
                buf[8]  = msf ? 0 : (UINT8)(at >> 24);
                buf[9]  = msf ? (UINT8)(m / 75 / 60) : (UINT8)(at >> 16);
                buf[10] = msf ? (UINT8)(m / 75 % 60) : (UINT8)(at >> 8);
                buf[11] = msf ? (UINT8)(m % 75)      : (UINT8)at;
            }
    }

    /* TOC Data Length reports what the guest actually GETS, not what the
     * disc has: clamp to the allocation length first, then fill the field
     * from the clamped size.  Mirrors 86Box cdrom_read_toc()
     * (`len = MIN(len, max_len)` then b[0..1] = len - 2).  We reported the
     * full length regardless — a 12-byte read of a 20-track TOC answered
     * "170 bytes available" where a real drive says 10. */
    if (alloc_len != 0 && toc_len > alloc_len)
        toc_len = alloc_len;
    buf[0] = (UINT8)((toc_len - 2) >> 8);
    buf[1] = (UINT8)((toc_len - 2) & 0xFF);
    return (UINT32)toc_len;
}

/* READ DISC INFORMATION (51h) — 34 bytes, a pressed disc (medium present — the caller checks). */
void mmc_read_disc_info(cd_backend_t *cd, UINT8 *buf)
{
    UINT8 first_track = 1;
    UINT8 last_track  = 1;
    if (cd->track_count >= 1) {
        first_track = cd->tracks[0].number;
        last_track  = cd->tracks[cd->track_count - 1].number;
    }
    for (UINTN i = 0; i < 34; i++) buf[i] = 0;
    buf[0] = 0x00; buf[1] = 32;             /* data length BE16 (count from byte 2) */
    buf[2] = 0x0E;                          /* disc status=complete (10b), last session=complete (11b) */
    buf[3] = first_track;
    buf[4] = cd->sessions > 1 ? cd->sessions : 1;   /* number of sessions LSB */
    buf[5] = cd->sessions > 1 ? cd->last_session_track : first_track;                   /* first track in last session LSB */
    buf[6] = last_track;                    /* last track in last session LSB */
    buf[7] = 0x20;                          /* URU: unrestricted use (86Box cdrom_read_disc_information) */
    /* bytes 8..33 stay zero — disc type CD-DA/CD-ROM (0x00), sessions MSB, disc ID, bar code, OPC entries. */
}
