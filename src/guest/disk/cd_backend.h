#ifndef CD_BACKEND_H
#define CD_BACKEND_H

/*
 * CD-ROM backend abstraction.
 *
 * All CD backends (ISO images on USB, real optical drives, USB CD readers)
 * present the same interface: 2048-byte sector reads, media presence check,
 * and total sector count.
 *
 * The ATAPI emulation layer (ata.c) calls through this interface without
 * knowing the underlying data source.
 */

#include <efi.h>
#include "guest/ata_spec.h"    /* CD_SECTOR_SIZE */
#include "tools/host_disk.h"
#include "fs/volume.h"

typedef struct cd_backend cd_backend_t;

/* CD track descriptor — produced by the backend, consumed by the ATAPI
 * READ TOC handler.  Single-track ISOs synthesize one entry; multi-
 * track CUE/CCD images emit one per declared track. */
typedef struct {
    UINT8   number;          /* 1..99 */
    UINT8   adr_ctrl;        /* TOC ADR(hi) | CTRL(lo) — 0x14 = data,
                              * 0x10 = audio (no preemphasis, copy permit). */
    UINT32  start_lba;       /* Disc-relative 2048 B LBA of the track start */
    UINT32  length_lba;      /* Track length in 2048 B sectors */
    UINT32  pregap_lba;      /* §cd-pregap — frames of INDEX 00 right before start_lba.
                              * They belong to THIS track (its Q says this track,
                              * index 0, its CTRL) although the previous entry's
                              * [start, start+length) still covers them.  0 = none
                              * known (ISO · a sheet without INDEX 00). */
} cd_track_t;

#define CD_BACKEND_MAX_TRACKS 99

struct cd_backend {
    /* Read `count` sectors (2048 bytes each) starting at `lba` into `buf`.
     * Returns EFI_SUCCESS on success.  Caller-side LBA is disc-relative;
     * backends that aggregate multiple files (e.g. cue/bin) translate
     * internally. */
    EFI_STATUS (*read_sectors)(cd_backend_t *self, UINT64 lba,
                               UINTN count, VOID *buf);
    /* ↑ EFI_CRC_ERROR = a sector in the range is stored raw (2352) and its EDC
     * does not match — what a drive reports as an unrecovered read error
     * (§cd-edc).  The sectors before it are in `buf`; the caller learns which
     * one failed by reading one at a time. */

    /* Read raw 2352-byte CD frames — used by ATAPI READ_CD (0xBE) for
     * audio sector requests (transfer_req 0xF8) and by the CDDA mixer
     * when streaming a playing audio track.  Returns EFI_UNSUPPORTED
     * on backends that don't store raw frames (ISO/optical/image and
     * MODE1/2048-only cue sheets).  May be NULL — same meaning. */
    EFI_STATUS (*read_raw)(cd_backend_t *self, UINT64 lba,
                           UINTN count, VOID *buf);

    /* §cd-subq — the 96 subchannel bytes (P..W) of the frame at `lba`, in the
     * drive's RAW form (MMC READ CD sub-channel 001b): byte k carries bit 7 = P,
     * bit 6 = Q, … bit 0 = W of the k-th of the frame's 96 subcode symbols.
     * Only backends that hold the disc's own subchannel set it (CloneCD .sub ·
     * a .sub next to a cue's image · .mdf with 2448-byte frames).  NULL = none;
     * callers go through cd_backend_read_sub, which then builds Q from the TOC. */
    EFI_STATUS (*read_sub)(cd_backend_t *self, UINT64 lba, UINT8 *out96);

    /* Check whether media is currently present/ready. */
    BOOLEAN (*is_media_present)(cd_backend_t *self);

    UINT32  sector_count;   /* Total number of 2048-byte sectors */

    /* Track table — at least one entry (the data track for a plain ISO)
     * up to CD_BACKEND_MAX_TRACKS for a real multi-session CD.  Lead-out
     * is not in this array; READ TOC synthesizes it from sector_count. */
    cd_track_t  tracks[CD_BACKEND_MAX_TRACKS];
    UINT8       track_count;

    /* §cd-live — sessions (0 = 1) and the number of the last one's first track (0 = the disc's first). */
    UINT8       sessions, last_session_track;
    /* This computer's own drive: a read can take seconds — it goes to a worker of its own (disk.c §cd-lane). */
    BOOLEAN     real;
    BOOLEAN     blank;          /* «real» only: nothing to read, but it can be written (sector_count = 0) */
    char        label[40];      /* what the disc calls itself («real» only) */

    /* For debug logging and selftest kind-targeted cases only — don't
     * switch on this in production code paths, defeating the abstraction.
     * Constructor-set; mirrors disk_backend_t::kind_name. */
    const char *kind_name;
};

/* Is `lba` inside a track the TOC calls audio?  The answer is a property of
 * the medium, so it lives here and not in the CDDA mixer or the ATAPI layer.
 *
 * ★A drive refuses PLAY AUDIO aimed at a data track — it does NOT play the
 *   bytes as PCM.  We used to, because the only gates on the play path were
 *   "the backend can read raw frames" and "end > start", both of which a data
 *   track passes; a guest that mis-issued PLAY got a burst of noise instead of
 *   a CHECK CONDITION.  86Box gates the same command on
 *   `get_track_type(pos) == CD_TRACK_AUDIO` (cdrom.c cdrom_audio_play), and
 *   MMC-3 §6.1.24 says so too.
 *
 * CTRL bit 2 of the TOC entry is the flag: set = data, clear = audio.  An LBA
 * past the last track (or on a backend with no track table) is not audio. */
BOOLEAN cd_lba_is_audio_track(cd_backend_t *cd, UINT32 lba);

/* §cd-pregap — which track `lba` is in, as the disc's Q would say: the entry
 * index into cd->tracks (-1 past the last track / no table) and the Q index
 * (0 inside a track's pregap, else 1).  A pregap counts for the track it
 * leads into, so the INDEX 00 frames of an audio track are audio even when
 * they follow a data track. */
int     cd_track_at(cd_backend_t *cd, UINT32 lba, UINT8 *q_index);

/* §cd-subq — the subchannel of the frame at `lba` (raw P-W form, see read_sub).
 * From the image when it carries one; otherwise Q is built from the TOC as a
 * drive would write it (mode 1: track · index 1 · relative and absolute MSF ·
 * CRC), and P and R-W are zero — 86Box's image path does the same.  Index 0
 * shows only in pregaps the sheet declared (cd_track_t.pregap_lba).
 * Returns TRUE if the bytes came from the image. */
BOOLEAN cd_backend_read_sub(cd_backend_t *cd, UINT32 lba, UINT8 *out96);

/* The 12 Q bytes of a raw P-W block (bit 6 of each byte, MSB first). */
void    cd_sub_extract_q(const UINT8 *raw96, UINT8 *q12);

/* Red Book Q CRC: CRC-16/CCITT over q[0..9], inverted, big-endian in q[10..11]. */
BOOLEAN cd_subq_crc_ok(const UINT8 *q12);

/* ================================================================== */
/* Backend constructors                                                */
/* ================================================================== */

/* Create a backend backed by a host_disk_t containing an ISO 9660 image
 * (e.g. an ISO burned to a USB stick).  The host_disk uses 512-byte sectors;
 * the backend translates to 2048-byte CD sectors internally.
 *
 * Returns NULL if allocation fails. */
cd_backend_t *cd_backend_create_iso(host_disk_t *hd);

/* The machine's own CD/DVD drive (host/disk_optical.c).  One disc at a time; adopt re-reads what
 * is in the drive — guest stopped, reads drained. */
cd_backend_t *cd_backend_create_optical(void);
void          cd_backend_optical_adopt(cd_backend_t *be);

/* Create a backend backed by a regular file inside an fs_volume — used
 * for ISO image files selected by the user via the Setup file picker.
 * The backend takes ownership of `vol` and the open file handle and
 * releases both on cd_backend_reset_all().
 *
 * Returns NULL if the file can't be opened or the backend pool is full;
 * on failure the caller's `vol` is closed for it. */
cd_backend_t *cd_backend_create_image(fs_volume_t *vol, const char *path);

/* Create a backend from a .cue sheet describing a single .bin file
 * (the common 1990s game-CD layout: one .bin with all tracks
 * sequentially, .cue describing the track table).  Multi-bin cue
 * sheets, MODE1/2352 raw data tracks, and CCD/IMG sheets are not
 * handled in this round and fall back to NULL.
 *
 * Returns NULL on parse error, missing .bin, or pool exhaustion;
 * on failure the caller's `vol` is closed. */
cd_backend_t *cd_backend_create_cue(fs_volume_t *vol, const char *cue_path);

/* Create a backend from a .mds (Alcohol 120% Media Descriptor Sidecar)
 * + companion .mdf raw-frame file.  Same multi-track shape as cue/bin
 * but with the track table in a binary sidecar instead of a text sheet
 * — preserves track positions for sidecar-distributed game CDs (KOEI,
 * Falcom-era Japanese PC titles often ship in this form). */
cd_backend_t *cd_backend_create_mds(fs_volume_t *vol, const char *mds_path);

/* Create a backend from a .ccd (CloneCD INI-style sidecar) + companion
 * .img raw-frame file.  The optional .sub (96 bytes of subchannel per
 * frame) is served through read_sub when present (§cd-subq).  CCD lists per-TOC-entry
 * Point/ADR/Control/PLBA; tracks are entries with point in 0x01..0x63. */
cd_backend_t *cd_backend_create_ccd(fs_volume_t *vol, const char *ccd_path);

/* Convenience dispatcher — picks _create_cue / _create_mds based on the
 * path suffix, falls through to _create_image otherwise.  Single entry
 * point for the picker / topology image loaders so they don't have to
 * extension-sniff themselves. */
cd_backend_t *cd_backend_create_for_file(fs_volume_t *vol, const char *path);

/* §cd-edc — FALSE when a raw 2352-byte frame is a Mode 1 / Mode 2 Form 1 data
 * frame whose EDC does not match (a sector a drive cannot read).  Audio frames
 * and frames without a sync pattern are TRUE. */
BOOLEAN cd_frame_edc_ok(const UINT8 *fr);

/* Create an empty-tray backend.  `is_media_present` returns FALSE and
 * `read_sectors` returns EFI_NO_MEDIA.  Used to materialize a CD drive
 * slot declared by /TOPOLOGY.INI when no physical CD or USB ISO is
 * present — the ATAPI layer still responds to IDENTIFY PACKET so the
 * guest sees a drive, but READ/TEST_UNIT_READY return NOT_READY.
 *
 * Returns NULL if the backend pool is full. */
cd_backend_t *cd_backend_create_empty(void);

/* Release one backend: closes its fs_file/fs_volume (image variant
 * only) and frees the slot for reuse.  Used by media eject.  Idempotent
 * on NULL or on a slot already released. */
void cd_backend_destroy(cd_backend_t *be);

/* Drop every cd_backend allocation, returning the static pool to its
 * initial empty state.  Used by disk_reload() before a fresh topology
 * rebuild — the new emu_disks[] entries will create fresh backends.
 * No external pointer to existing backends survives a reset (ATA holds
 * pointers via emu_disk_t but ata_dev_detach_all() runs first). */
void cd_backend_reset_all(void);

#endif /* CD_BACKEND_H */
