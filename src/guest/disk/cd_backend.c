#include "host/disk_optical.h"
#include <stdio.h>
#include "guest/disk/cd_backend.h"
#include "tools/host_disk.h"
#include "tools/serial.h"
#include "config/ini.h"

/* ================================================================== */
/* Static backend pool (no dynamic allocation)                         */
/* ================================================================== */

#define MAX_CD_BACKENDS  4
/* Per-backend file table — single-bin CUE / MDS / CCD / image use [0].
 * Multi-file CUE populates one entry per FILE directive (each track in
 * its own .bin, .wav, etc.).  99 max matches the CD track count limit;
 * memory cost is ~3 KB per backend slot at 32 B/entry. */
#define MAX_BACKEND_FILES  99

typedef struct {
    fs_file_t  *handle;
    UINT32      size_sectors;       /* file size / raw_sector_size */
    INT32       image_start_lba;    /* disc image LBA at this file's byte 0;
                                     * negative for the first file when it
                                     * embeds the 150-sector lead-in pregap. */
    UINT32      file_base;          /* frame index inside the file where
                                     * image_start_lba lands.  0 except for
                                     * MDS, whose tracks are segments of one
                                     * .mdf at the offsets the .mds records
                                     * (the .mdf may omit pregaps — §mds-ofs). */
    UINT16      frame_stride;       /* bytes per frame in the file when it stores more than the
                                     * frame (.mdf with subchannel: 2448); 0 = raw_sector_size */
    UINT16      raw_sector_size;    /* 2048 (MODE1/2048 stripped layout)
                                     * or 2352 (MODE1/2352, MODE2/2352,
                                     * AUDIO raw).  Different files in a
                                     * mixed-mode CUE can hold tracks of
                                     * different raw sizes — typically
                                     * data track in .iso (2048) + audio
                                     * tracks in .bin/.wav (2352). */
    UINT16      data_off;           /* byte offset of the 2048-B user data
                                     * inside one raw frame.  ★raw_sector_size
                                     * cannot derive this: MODE1/2352 and
                                     * MODE2/2352 are both 2352 raw, but Mode 2
                                     * inserts an 8-byte subheader after the
                                     * 12-sync + 4-header prefix, so its user
                                     * data starts at 24, not 16.  Reading a
                                     * Mode 2 disc at 16 shifts every sector by
                                     * 8 bytes — the ISO9660 descriptors miss
                                     * their `CD001` signature and the guest
                                     * mounts an empty CD. */
} backend_file_t;

static struct {
    cd_backend_t base;
    host_disk_t *hd;            /* ISO/Optical backend — NULL otherwise */
    fs_volume_t *vol;           /* Image / CUE backend — owns the volume */
    backend_file_t files[MAX_BACKEND_FILES];
    UINT8        file_count;    /* 1 for image/mds/ccd/single-bin cue,
                                 * 1..N for multi-file cue */
    BOOLEAN      in_use;
    /* §cd-subq — where the disc's own subchannel lives (read_sub).  SUB_FILE: a
     * .sub sidecar, 96 bytes per frame of files[0] (frame k of the .img = record
     * k of the .sub).  SUB_INLINE: the 96 bytes after each 2352-byte frame of a
     * 2448-stride file (.mdf).  sub_linear: stored channel by channel (P 12 B,
     * Q 12 B, … W 12 B — CloneCD) instead of the drive's raw interleaved form. */
    UINT8        sub_src;
    BOOLEAN      sub_linear;
    fs_file_t   *sub_f;
    UINT32       sub_frames;
} backends[MAX_CD_BACKENDS];

#define SUB_NONE    0
#define SUB_FILE    1
#define SUB_INLINE  2

/* Locate the file containing the given image LBA.  Returns index into
 * backends[idx].files[], or MAX_BACKEND_FILES if the LBA is outside
 * every file's range (caller treats as EFI_END_OF_MEDIA).  Caller is
 * expected to have file_count >= 1.  Hot path — searches in track
 * order, typically 1-2 iterations. */
static UINT8 file_for_lba(UINTN idx, UINT64 lba)
{
    UINT8 fc = backends[idx].file_count;
    for (UINT8 i = 0; i < fc; i++) {
        INT64 fs = backends[idx].files[i].image_start_lba;
        INT64 fe = fs + (INT64)backends[idx].files[i].size_sectors;
        if ((INT64)lba >= fs && (INT64)lba < fe) return i;
    }
    return MAX_BACKEND_FILES;
}

/* Close every file handle of a slot.  MDS segments share one handle, so a
 * handle already closed by an earlier segment is skipped. */
static void backend_close_files(UINTN idx)
{
    for (UINT8 fi = 0; fi < backends[idx].file_count; fi++) {
        fs_file_t *h = backends[idx].files[fi].handle;
        if (!h) continue;
        for (UINT8 k = fi; k < backends[idx].file_count; k++)
            if (backends[idx].files[k].handle == h) backends[idx].files[k].handle = NULL;
        fs_file_close(h);
    }
    if (backends[idx].sub_f) { fs_file_close(backends[idx].sub_f); backends[idx].sub_f = NULL; }
    backends[idx].sub_src = SUB_NONE;
}

/* For ISO/Optical/Empty: linear bump alloc at end of array.  Image
 * variants reuse holes left by cd_backend_destroy(). */
static UINTN backend_count;

/* Synthesize a single-track table: track 1 covers the entire disc as a
 * data track, no audio.  Used by every backend variant except CUE,
 * which builds its own track list from the cue sheet. */
static void cd_backend_set_single_data_track(cd_backend_t *be)
{
    be->track_count = 1;
    be->tracks[0].number     = 1;
    be->tracks[0].adr_ctrl   = 0x14;       /* ADR=1 (Q-mode current pos),
                                            * CTRL=4 (data track) */
    be->tracks[0].start_lba  = 0;
    be->tracks[0].length_lba = be->sector_count;
    be->tracks[0].pregap_lba = 0;
}

/* Which track owns `lba`, and is it audio?  See cd_backend.h for why this
 * is a medium property and who needs it (ATAPI PLAY AUDIO).
 *
 * The track table is start-ordered and gapless by construction (cue parse and
 * the single-track synthesizer both build it that way), so a linear scan of
 * [start, start+length) is exact — no "nearest preceding track" guess that
 * would silently call the lead-out audio. */
int cd_track_at(cd_backend_t *cd, UINT32 lba, UINT8 *q_index)
{
    if (q_index) *q_index = 1;
    if (!cd) return -1;
    for (UINT8 i = 0; i < cd->track_count; i++) {
        const cd_track_t *t = &cd->tracks[i];
        /* §cd-pregap — the next track's INDEX 00 wins over this track's tail. */
        if (i + 1 < cd->track_count) {
            const cd_track_t *n = &cd->tracks[i + 1];
            if (n->pregap_lba && lba < n->start_lba && lba >= n->start_lba - n->pregap_lba &&
                lba >= t->start_lba) {
                if (q_index) *q_index = 0;
                return i + 1;
            }
        }
        if (lba >= t->start_lba && lba < t->start_lba + t->length_lba)
            return i;
    }
    return -1;      /* past the last track, or no table at all */
}

BOOLEAN cd_lba_is_audio_track(cd_backend_t *cd, UINT32 lba)
{
    int i = cd_track_at(cd, lba, NULL);
    if (i < 0) return FALSE;    /* past the last track, or no table at all */
    return (cd->tracks[i].adr_ctrl & 0x04) == 0;   /* CTRL bit 2 set = data */
}

/* Find an in_use=FALSE slot.  Searches the full pool so destroyed
 * entries are reusable; falls back to bump-allocating a fresh slot
 * past backend_count.  Returns MAX_CD_BACKENDS on full. */
static void cdra_invalidate(void);      /* §cd-readahead (아래 정의) */

static UINTN alloc_backend_slot(void)
{
    /* 슬롯이 재사용되면 읽기 캐시가 «다른 미디어» 의 프레임을 들고 있게 된다. */
    cdra_invalidate();
    UINTN idx;
    for (UINTN i = 0; i < backend_count; i++) {
        if (!backends[i].in_use) { idx = i; goto fill; }
    }
    if (backend_count >= MAX_CD_BACKENDS) return MAX_CD_BACKENDS;
    idx = backend_count++;
fill:
    /* Zero the entire pool entry so every fn pointer / metadata field
     * starts at NULL/0 — constructors only set the ones they support
     * and defaults stay clean (e.g. read_raw stays NULL on backends
     * that don't expose raw frames). */
    for (UINTN k = 0; k < sizeof(backends[0]); k++)
        ((UINT8 *)&backends[idx])[k] = 0;
    backends[idx].in_use = TRUE;
    return idx;
}

/* ================================================================== */
/* ISO image backend (USB stick containing an ISO 9660 image)          */
/*                                                                     */
/* The host_disk uses 512-byte sectors.  CD sectors are 2048 bytes,    */
/* so one CD sector = 4 host sectors.                                  */
/* ================================================================== */

static EFI_STATUS iso_read_sectors(cd_backend_t *self, UINT64 lba,
                                   UINTN count, VOID *buf)
{
    /* Recover our container from the base pointer */
    UINTN idx = ((UINTN)self - (UINTN)&backends[0]) / sizeof(backends[0]);
    host_disk_t *hd = backends[idx].hd;

    /* Translate: 1 CD sector (2048) = 4 host sectors (512) */
    UINT64 host_lba   = lba * 4;
    UINTN  host_count = count * 4;

    return host_disk_read(hd, host_lba, host_count, buf);
}

static BOOLEAN iso_is_media_present(cd_backend_t *self)
{
    (void)self;
    return TRUE;  /* ISO on USB is always present */
}

cd_backend_t *cd_backend_create_iso(host_disk_t *hd)
{
    if (!hd) return NULL;
    UINTN idx = alloc_backend_slot();
    if (idx >= MAX_CD_BACKENDS) return NULL;
    backends[idx].hd = hd;

    cd_backend_t *be = &backends[idx].base;
    be->read_sectors     = iso_read_sectors;
    be->is_media_present = iso_is_media_present;
    be->sector_count     = (UINT32)(hd->total_sectors / 4);  /* 512→2048 */
    be->kind_name        = "iso";
    cd_backend_set_single_data_track(be);

    serial_print("  [CD-BE] ISO backend: ");
    serial_print(hd->model);
    serial_print(" (");
    serial_print_dec((INT64)((hd->total_sectors * 512) / (1024 * 1024)));
    serial_print(" MB)\n");

    return be;
}

/* ================================================================== */
/* Optical drive backend (real CD/DVD via AHCI, ATA, or USB reader)    */
/* ================================================================== */

static EFI_STATUS optical_read_sectors(cd_backend_t *self, UINT64 lba,
                                       UINTN count, VOID *buf)
{
    (void)self;
    return host_optical_read(lba, count, buf);
}

static EFI_STATUS optical_read_raw(cd_backend_t *self, UINT64 lba, UINTN count, VOID *buf)
{
    (void)self;
    return host_optical_read_raw(lba, count, buf);
}

static BOOLEAN optical_is_media_present(cd_backend_t *self)
{
    return self->sector_count != 0 || self->blank;
}

cd_backend_t *cd_backend_create_optical(void)
{
    UINTN idx = alloc_backend_slot();
    if (idx >= MAX_CD_BACKENDS) return NULL;
    cd_backend_t *be = &backends[idx].base;
    be->read_sectors     = optical_read_sectors;
    be->is_media_present = optical_is_media_present;
    be->kind_name        = "optical";
    cd_backend_optical_adopt(be);
    return be;
}

void cd_backend_optical_adopt(cd_backend_t *be)
{
    static host_optical_disc_t d;
    host_optical_apply(&d);
    be->blank              = d.blank;
    be->sector_count       = d.sectors;
    be->real               = TRUE;
    be->read_raw           = d.raw ? optical_read_raw : NULL;
    be->sessions           = d.sessions;
    be->last_session_track = d.last_session_track;
    snprintf(be->label, sizeof be->label, "%s", d.label);
    be->track_count = d.sectors ? d.ntracks : 0;
    for (UINT8 i = 0; i < be->track_count; i++)
        be->tracks[i] = (cd_track_t){ .number = d.track[i].number, .adr_ctrl = d.track[i].adr_ctrl,
                                      .start_lba = d.track[i].start, .length_lba = d.track[i].length };
    if (d.sectors && !d.ntracks) cd_backend_set_single_data_track(be);
    cdra_invalidate();
}

/* ================================================================== */
/* Image-file backend (ISO file inside a host fs_volume)               */
/*                                                                     */
/* The image is read 2048 bytes at a time via fs_file_read.  Tail bytes */
/* past the file end are zero-filled — guests sometimes read one sector */
/* past the volume capacity during ISO mount and we mirror what real    */
/* drives return (silent zeros, not an error).                          */
/* ================================================================== */

static EFI_STATUS image_read_sectors(cd_backend_t *self, UINT64 lba,
                                     UINTN count, VOID *buf)
{
    UINTN idx = ((UINTN)self - (UINTN)&backends[0]) / sizeof(backends[0]);
    if (backends[idx].file_count == 0) return EFI_NO_MEDIA;
    fs_file_t *f = backends[idx].files[0].handle;
    if (!f) return EFI_NO_MEDIA;

    UINT64 offset = lba * CD_SECTOR_SIZE;
    UINTN  total  = count * CD_SECTOR_SIZE;
    UINTN  got    = 0;
    EFI_STATUS s = fs_file_read(f, offset, buf, total, &got);
    if (EFI_ERROR(s)) return s;

    /* Zero-pad short read at file tail. */
    for (UINTN i = got; i < total; i++)
        ((UINT8 *)buf)[i] = 0;

    return EFI_SUCCESS;
}

static BOOLEAN image_is_media_present(cd_backend_t *self)
{
    UINTN idx = ((UINTN)self - (UINTN)&backends[0]) / sizeof(backends[0]);
    return backends[idx].file_count > 0 && backends[idx].files[0].handle != NULL;
}

cd_backend_t *cd_backend_create_image(fs_volume_t *vol, const char *path)
{
    if (!vol || !path) return NULL;

    UINTN idx = alloc_backend_slot();
    if (idx >= MAX_CD_BACKENDS) {
        fs_volume_close(vol);
        return NULL;
    }

    fs_file_t *f = NULL;
    if (EFI_ERROR(fs_file_open(vol, path, &f)) || !f) {
        backends[idx].in_use = FALSE;
        fs_volume_close(vol);
        return NULL;
    }

    UINT64 fsz = 0;
    if (EFI_ERROR(fs_file_size(f, &fsz)) || fsz < CD_SECTOR_SIZE) {
        backends[idx].in_use = FALSE;
        fs_file_close(f);
        fs_volume_close(vol);
        return NULL;
    }

    backends[idx].vol  = vol;
    backends[idx].files[0].handle           = f;
    backends[idx].files[0].size_sectors     = (UINT32)(fsz / CD_SECTOR_SIZE);
    backends[idx].files[0].image_start_lba  = 0;
    backends[idx].files[0].raw_sector_size  = CD_SECTOR_SIZE;
    backends[idx].files[0].data_off          = 0;
    backends[idx].file_count                = 1;

    cd_backend_t *be = &backends[idx].base;
    be->read_sectors     = image_read_sectors;
    be->is_media_present = image_is_media_present;
    be->sector_count     = (UINT32)(fsz / CD_SECTOR_SIZE);
    be->kind_name        = "image";
    cd_backend_set_single_data_track(be);

    serial_print("  [CD-BE] Image backend: ");
    serial_print(path);
    serial_print(" (");
    serial_print_dec((INT64)((fsz) / (1024 * 1024)));
    serial_print(" MB)\n");

    return be;
}

/* ================================================================== */
/* CUE/BIN backend                                                     */
/*                                                                     */
/* Targets the 1990s game-CD layout: one or more .bin files with their */
/* tracks (data + audio CDDA) laid out sequentially as 2352-byte raw   */
/* frames, plus a .cue text sheet listing track positions.  Pure-data  */
/* CDs that use MODE1/2048 (no sync/header prefix in the bin) are also */
/* handled.  Multi-file CUE supported — each FILE entry holds its own  */
/* track(s); per-file image_start_lba is computed end-to-end so the    */
/* runtime LBA → file dispatch is constant-time.  Mixed-mode (some     */
/* tracks 2048, some 2352) still rejects — uncommon and would need a   */
/* per-track raw_sector_size + per-track read path.                    */
/* ================================================================== */

/* §cd-readahead — 원시 프레임 묶음 캐시.
 *
 * ATAPI 는 백엔드를 **섹터당 한 번** 부른다(ata.c: `read_sectors(cd, lba, 1, …)`,
 * 버퍼가 한 섹터짜리다).  HDD 쪽은 BATCH_SECTORS 64 로 이미 배치화하면서 주석에
 * "per-sector calling was the dominant CHKDSK / file-op cost" 라고 적어 두었는데
 * CD 만 그대로였다 — 300 MB 를 읽으면 fs_file_read(=pread) 15만 왕복이다.
 *
 * ★고치는 자리가 여기인 이유: ATAPI 버퍼를 키우는 쪽이 자연스러워 보이지만
 *   `atapi_buf` 는 **스냅샷 페이로드에 통째로 들어가고**(ata.c ata_snap_v2_t) 그
 *   크기가 86Box 와 맞물린 교환 포맷으로 못박혀 있다(_Static_assert 5880 bytes).
 *   키우면 크로스로드가 깨진다.  그래서 배치는 백엔드 안에 둔다.
 *
 * 캐시는 «원시 프레임» 을 들고 있다(2048 로 뽑아 두지 않는다) — 그래야 데이터
 * 읽기(user data 만)와 raw 읽기(2352 통째)가 같은 창을 공유한다.  한 줄이면
 * 충분하다: CD 접근은 압도적으로 순차다. */
#define CDRA_FRAMES  32u
static UINT8  cdra_buf[CDRA_FRAMES * 2352];
static UINTN  cdra_idx  = MAX_CD_BACKENDS;   /* 어느 백엔드 (== 없음이면 비었다) */
static UINT8  cdra_file = 0xFF;              /* 그 백엔드의 몇 번째 FILE */
static UINT64 cdra_lba  = 0;                 /* 창의 첫 image LBA */
static UINTN  cdra_n    = 0;                 /* 창의 프레임 수 (0 = 비었다) */

static void cdra_invalidate(void)
{
    cdra_idx = MAX_CD_BACKENDS; cdra_n = 0; cdra_file = 0xFF;
}

/* 창에서 image LBA `lba` 의 프레임 시작을 돌려준다 (없으면 NULL). */
static const UINT8 *cdra_frame(UINTN idx, UINT8 fi, UINT64 lba)
{
    if (cdra_idx != idx || cdra_file != fi || cdra_n == 0) return NULL;
    if (lba < cdra_lba || lba >= cdra_lba + cdra_n)        return NULL;
    return cdra_buf + (UINTN)(lba - cdra_lba) * 2352;
}

/* `lba` 를 담는 창을 채운다.  rss==2352 인 파일에서만 쓴다(2048 스트립 레이아웃은
 * 연속 pread 라 캐시가 이득이 없다). */
static BOOLEAN cdra_fill(UINTN idx, UINT8 fi, UINT64 lba)
{
    const backend_file_t *bf = &backends[idx].files[fi];
    INT64 rel = (INT64)lba - bf->image_start_lba;
    if (rel < 0) return FALSE;
    UINTN want = CDRA_FRAMES;
    if ((UINT64)rel + want > bf->size_sectors) want = (UINTN)(bf->size_sectors - rel);
    if (want == 0) return FALSE;

    UINTN got = 0;
    cdra_invalidate();                    /* 실패해도 낡은 창이 남지 않게 먼저 */
    UINTN whole;
    if (bf->frame_stride) {
        /* Frames with subchannel between them: the window holds the frames alone. */
        whole = 0;
        for (UINTN k = 0; k < want; k++) {
            UINTN g = 0;
            if (EFI_ERROR(fs_file_read(bf->handle,
                                       ((UINT64)bf->file_base + (UINT64)rel + k) * bf->frame_stride,
                                       cdra_buf + k * 2352, 2352, &g)) || g != 2352)
                break;
            whole++;
        }
    } else {
        if (EFI_ERROR(fs_file_read(bf->handle, ((UINT64)bf->file_base + (UINT64)rel) * 2352,
                                   cdra_buf, want * 2352, &got)))
            return FALSE;
        whole = got / 2352;               /* 꼬리 조각은 버린다 */
    }
    if (whole == 0) return FALSE;
    cdra_idx = idx; cdra_file = fi; cdra_lba = lba; cdra_n = whole;
    return TRUE;
}

/* §cd-edc — a raw frame's data must pass its EDC, or a drive reports the sector
 * as an unrecovered read error (MMC 03/11/00) instead of handing it over.
 * A raw image keeps such sectors exactly as they were read — and copy
 * protection puts them there on purpose: SafeDisc 1 (대항해시대Ⅳ PK, 1.45.011)
 * has 574 data sectors whose EDC is wrong, and it rejects a drive that READS
 * them (both we and 86Box did: «CD가 들어 있지 않습니다» = «Cannot locate the
 * CD-ROM»).  Checked: Mode 1 (EDC over bytes 0-2063 at 2064) and Mode 2 Form 1
 * (bytes 16-2071 at 2072).  Not modelled: ECC actually repairing a damaged
 * frame — a frame whose EDC fails is taken as one ECC could not fix. */
static UINT32 edc_tab[256];

BOOLEAN cd_frame_edc_ok(const UINT8 *fr)
{
    static const UINT8 sync[12] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    for (int k = 0; k < 12; k++) if (fr[k] != sync[k]) return TRUE;   /* not a data frame */
    UINTN from, len, at;
    if (fr[15] == 1)                      { from = 0;  len = 2064; at = 2064; }
    else if (fr[15] == 2 && !(fr[18] & 0x20)) { from = 16; len = 2056; at = 2072; }
    else return TRUE;                     /* mode 0 / Mode 2 Form 2: no EDC to hold to */
    if (!edc_tab[1]) {
        for (UINT32 i = 0; i < 256; i++) {
            UINT32 e = i;
            for (int b = 0; b < 8; b++) e = (e >> 1) ^ ((e & 1) ? 0xD8018001u : 0);
            edc_tab[i] = e;
        }
    }
    UINT32 e = 0;
    for (UINTN k = from; k < from + len; k++) e = edc_tab[(e ^ fr[k]) & 0xFF] ^ (e >> 8);
    UINT32 want = (UINT32)fr[at] | ((UINT32)fr[at + 1] << 8) | ((UINT32)fr[at + 2] << 16) | ((UINT32)fr[at + 3] << 24);
    return e == want;
}

/* Read 2048 B/sector data, regardless of raw frame size.  The prefix to
 * skip is per-file (`data_off`, decided by the track mode at open time):
 * 0 for pure 2048 frames, 16 for MODE1/2352, 24 for MODE2/2352. */
static EFI_STATUS cue_read_sectors(cd_backend_t *self, UINT64 lba,
                                   UINTN count, VOID *buf)
{
    UINTN idx = ((UINTN)self - (UINTN)&backends[0]) / sizeof(backends[0]);
    if (backends[idx].file_count == 0) return EFI_NO_MEDIA;

    UINT8 *out = (UINT8 *)buf;
    for (UINTN i = 0; i < count; i++) {
        UINT8 fi = file_for_lba(idx, lba + i);
        if (fi == MAX_BACKEND_FILES) {
            /* A pregap the image does not store (§mds-ofs) reads as zeros,
             * as 86Box does; past the disc end is end of media. */
            if (lba + i >= self->sector_count) return EFI_END_OF_MEDIA;
            for (UINTN k = 0; k < CD_SECTOR_SIZE; k++) out[i * CD_SECTOR_SIZE + k] = 0;
            continue;
        }
        UINT16 rss = backends[idx].files[fi].raw_sector_size;
        if (rss == 0) return EFI_NO_MEDIA;
        fs_file_t *f = backends[idx].files[fi].handle;
        INT64 file_rel_lba = (INT64)(lba + i) - backends[idx].files[fi].image_start_lba
                           + backends[idx].files[fi].file_base;
        UINT64 frame_off = (UINT64)file_rel_lba *
            (backends[idx].files[fi].frame_stride ? backends[idx].files[fi].frame_stride : rss);
        UINTN data_off = backends[idx].files[fi].data_off;

        if (rss == 2352) {              /* §cd-readahead */
            const UINT8 *fr = cdra_frame(idx, fi, lba + i);
            if (!fr && cdra_fill(idx, fi, lba + i))
                fr = cdra_frame(idx, fi, lba + i);
            if (fr) {
                if (!cd_frame_edc_ok(fr)) return EFI_CRC_ERROR;   /* §cd-edc */
                for (UINTN k = 0; k < CD_SECTOR_SIZE; k++)
                    out[i * CD_SECTOR_SIZE + k] = fr[data_off + k];
                continue;
            }
            /* 채우기 실패 — 직접 읽기로 떨어진다(에러 경로는 그대로).  EDC 를 보려고 프레임째. */
            static UINT8 frame[2352];
            UINTN gotf = 0;
            EFI_STATUS sf = fs_file_read(f, frame_off, frame, 2352, &gotf);
            if (EFI_ERROR(sf)) return sf;
            if (gotf == 2352 && !cd_frame_edc_ok(frame)) return EFI_CRC_ERROR;
            for (UINTN k = 0; k < CD_SECTOR_SIZE; k++)
                out[i * CD_SECTOR_SIZE + k] = (data_off + k < gotf) ? frame[data_off + k] : 0;
            continue;
        }

        UINTN got = 0;
        EFI_STATUS s = fs_file_read(f, frame_off + data_off,
                                    out + i * CD_SECTOR_SIZE,
                                    CD_SECTOR_SIZE, &got);
        if (EFI_ERROR(s)) return s;
        for (UINTN k = got; k < CD_SECTOR_SIZE; k++)
            out[i * CD_SECTOR_SIZE + k] = 0;
    }
    return EFI_SUCCESS;
}

static BOOLEAN cue_is_media_present(cd_backend_t *self)
{
    UINTN idx = ((UINTN)self - (UINTN)&backends[0]) / sizeof(backends[0]);
    return backends[idx].file_count > 0 && backends[idx].files[0].handle != NULL;
}

/* Raw 2352-byte frame read — required by ATAPI audio reads and the
 * CDDA mixer.  Only meaningful when the bin file actually stores raw
 * frames (raw_sector_size == 2352).  MODE1/2048 cue sheets have no
 * audio data on disc, so this returns EFI_UNSUPPORTED there. */
static EFI_STATUS cue_read_raw(cd_backend_t *self, UINT64 lba,
                               UINTN count, VOID *buf)
{
    UINTN idx = ((UINTN)self - (UINTN)&backends[0]) / sizeof(backends[0]);
    if (backends[idx].file_count == 0) return EFI_NO_MEDIA;

    UINT8 *out = (UINT8 *)buf;
    for (UINTN i = 0; i < count; i++) {
        UINT8 fi = file_for_lba(idx, lba + i);
        if (fi == MAX_BACKEND_FILES) {
            if (lba + i >= self->sector_count) return EFI_END_OF_MEDIA;
            for (UINTN k = 0; k < 2352; k++) out[i * 2352 + k] = 0;   /* §mds-ofs pregap */
            continue;
        }
        UINT16 rss = backends[idx].files[fi].raw_sector_size;
        /* Only files that store raw 2352-byte frames can serve raw reads;
         * MODE1/2048 files have no sync+header to return. */
        if (rss != 2352) return EFI_UNSUPPORTED;
        fs_file_t *f = backends[idx].files[fi].handle;
        INT64 file_rel_lba = (INT64)(lba + i) - backends[idx].files[fi].image_start_lba
                           + backends[idx].files[fi].file_base;
        UINT64 frame_off = (UINT64)file_rel_lba *
            (backends[idx].files[fi].frame_stride ? backends[idx].files[fi].frame_stride : 2352);

        {   /* §cd-readahead — 데이터 읽기와 같은 창을 공유한다(CDDA 도 순차다). */
            const UINT8 *fr = cdra_frame(idx, fi, lba + i);
            if (!fr && cdra_fill(idx, fi, lba + i))
                fr = cdra_frame(idx, fi, lba + i);
            if (fr) {
                for (UINTN k = 0; k < 2352; k++) out[i * 2352 + k] = fr[k];
                continue;
            }
        }

        UINTN got = 0;
        EFI_STATUS s = fs_file_read(f, frame_off, out + i * 2352,
                                    2352, &got);
        if (EFI_ERROR(s)) return s;
        for (UINTN k = got; k < 2352; k++) out[i * 2352 + k] = 0;
    }
    return EFI_SUCCESS;
}

/* ================================================================== */
/* §cd-subq — subchannel                                               */
/*                                                                     */
/* A frame's 96 subcode symbols each carry one bit of the eight        */
/* channels P..W.  A drive hands them over as READ CD sub-channel 001b */
/* in that raw interleaved form (symbol k = byte k, bit 7 = P … bit 0  */
/* = W); Q — position and track data, the channel that copy           */
/* protections tamper with — is bit 6 of 96 symbols = 12 bytes.        */
/* ================================================================== */

void cd_sub_extract_q(const UINT8 *raw96, UINT8 *q12)
{
    for (UINTN i = 0; i < 12; i++) {
        UINT8 b = 0;
        for (UINTN j = 0; j < 8; j++) b = (UINT8)((b << 1) | ((raw96[i * 8 + j] >> 6) & 1));
        q12[i] = b;
    }
}

static UINT16 subq_crc(const UINT8 *q)
{
    UINT16 c = 0;
    for (UINTN i = 0; i < 10; i++) {
        c ^= (UINT16)((UINT16)q[i] << 8);
        for (int b = 0; b < 8; b++) c = (UINT16)((c & 0x8000) ? (c << 1) ^ 0x1021 : (c << 1));
    }
    return (UINT16)~c;
}

BOOLEAN cd_subq_crc_ok(const UINT8 *q12)
{
    UINT16 c = subq_crc(q12);
    return q12[10] == (UINT8)(c >> 8) && q12[11] == (UINT8)c;
}

/* Channel-by-channel (P 12 B, Q 12 B, … W 12 B) → raw interleaved. */
static void sub_linear_to_raw(const UINT8 *lin, UINT8 *raw)
{
    for (UINTN k = 0; k < 96; k++) raw[k] = 0;
    for (UINTN c = 0; c < 8; c++)
        for (UINTN b = 0; b < 12; b++) {
            UINT8 v = lin[c * 12 + b];
            for (UINTN j = 0; j < 8; j++)
                if (v & (0x80u >> j)) raw[b * 8 + j] |= (UINT8)(0x80u >> c);
        }
}

static UINT8 to_bcd(UINT32 v) { return (UINT8)(((v / 10) % 10) << 4 | (v % 10)); }

/* Q as a drive writes it for `lba` (mode 1 · index 0 in a known pregap, else 1), raw form. */
static void sub_synth(cd_backend_t *cd, UINT32 lba, UINT8 *raw)
{
    UINT8 q[12] = { 0 };
    UINT8  adr_ctrl = 0x14, tno = 0xAA, qi = 1;   /* past the last track: lead-out */
    UINT32 start = cd->sector_count;
    int ti = cd_track_at(cd, lba, &qi);
    if (ti >= 0) {
        adr_ctrl = cd->tracks[ti].adr_ctrl; tno = cd->tracks[ti].number; start = cd->tracks[ti].start_lba;
    } else if (cd->track_count)               /* lead-out keeps the last track's CTRL */
        adr_ctrl = cd->tracks[cd->track_count - 1].adr_ctrl;
    /* §cd-pregap — in INDEX 00 the relative time counts DOWN to the track start:
     * start - lba (dh.4pk.sub: all 150 pregap frames · jojo.sub likewise). */
    UINT32 rel = lba >= start ? lba - start : start - lba, abs = lba + 150;
    q[0] = (UINT8)(((adr_ctrl & 0x0F) << 4) | 0x01);   /* CTRL | ADR 1 (TOC keeps ADR high) */
    q[1] = tno == 0xAA ? 0xAA : to_bcd(tno);
    q[2] = ti >= 0 ? qi : 0x01;
    q[3] = to_bcd(rel / 75 / 60); q[4] = to_bcd(rel / 75 % 60); q[5] = to_bcd(rel % 75);
    q[7] = to_bcd(abs / 75 / 60); q[8] = to_bcd(abs / 75 % 60); q[9] = to_bcd(abs % 75);
    UINT16 c = subq_crc(q);
    q[10] = (UINT8)(c >> 8); q[11] = (UINT8)c;
    for (UINTN i = 0; i < 12; i++)
        for (UINTN j = 0; j < 8; j++)
            raw[i * 8 + j] = (UINT8)(((q[i] >> (7 - j)) & 1) << 6);
}

/* The 96 stored bytes of `lba`, as stored (not yet converted). */
static BOOLEAN sub_read_stored(UINTN idx, UINT64 lba, UINT8 *out96)
{
    UINTN got = 0;
    if (backends[idx].sub_src == SUB_FILE) {
        INT64 k = (INT64)lba - backends[idx].files[0].image_start_lba + backends[idx].files[0].file_base;
        if (k < 0 || (UINT64)k >= backends[idx].sub_frames) return FALSE;
        return !EFI_ERROR(fs_file_read(backends[idx].sub_f, (UINT64)k * 96, out96, 96, &got)) && got == 96;
    }
    if (backends[idx].sub_src == SUB_INLINE) {
        UINT8 fi = file_for_lba(idx, lba);
        if (fi == MAX_BACKEND_FILES) return FALSE;     /* an unstored pregap */
        const backend_file_t *bf = &backends[idx].files[fi];
        if (!bf->frame_stride) return FALSE;
        UINT64 k = (UINT64)((INT64)lba - bf->image_start_lba) + bf->file_base;
        return !EFI_ERROR(fs_file_read(bf->handle, k * bf->frame_stride + 2352, out96, 96, &got)) && got == 96;
    }
    return FALSE;
}

static EFI_STATUS sub_read(cd_backend_t *self, UINT64 lba, UINT8 *out96)
{
    UINTN idx = ((UINTN)self - (UINTN)&backends[0]) / sizeof(backends[0]);
    UINT8 st[96];
    if (!sub_read_stored(idx, lba, st)) return EFI_NOT_FOUND;
    if (backends[idx].sub_linear) sub_linear_to_raw(st, out96);
    else for (UINTN k = 0; k < 96; k++) out96[k] = st[k];
    return EFI_SUCCESS;
}

BOOLEAN cd_backend_read_sub(cd_backend_t *cd, UINT32 lba, UINT8 *out96)
{
    if (cd->read_sub && !EFI_ERROR(cd->read_sub(cd, lba, out96))) return TRUE;
    sub_synth(cd, lba, out96);
    return FALSE;
}

/* §cd-pregap — a sheet that leaves out INDEX 00 (dh.4pk.CCD: no «INDEX 0» for
 * track 2, while its .sub has 150 frames of track 2 index 0) still has the pregap
 * on the disc's Q, which is where a drive learns it.  Walk back from each track
 * start while good Q says «this track, index 0»; bad-CRC frames are passed over.
 * A sheet's own INDEX 00 is kept. */
static void sub_learn_pregaps(UINTN idx)
{
    cd_backend_t *be = &backends[idx].base;
    for (UINT8 i = 1; i < be->track_count; i++) {
        cd_track_t *t = &be->tracks[i];
        if (t->pregap_lba) continue;
        UINT32 floor_ = be->tracks[i - 1].start_lba, first = t->start_lba;
        UINT8 bcd_tno = to_bcd(t->number);
        for (UINT32 l = t->start_lba; l > floor_ && t->start_lba - l < 1000; l--) {
            UINT8 st[96], raw[96], q[12];
            if (!sub_read_stored(idx, l - 1, st)) break;
            if (backends[idx].sub_linear) sub_linear_to_raw(st, raw);
            else for (UINTN k = 0; k < 96; k++) raw[k] = st[k];
            cd_sub_extract_q(raw, q);
            if (!cd_subq_crc_ok(q)) continue;
            if ((q[0] & 0x0F) != 1 || q[1] != bcd_tno || q[2] != 0) break;
            first = l - 1;
        }
        if (first < t->start_lba) {
            t->pregap_lba = t->start_lba - first;
            serial_printf("  [CD-BE] track %d: pregap %d frames from the subchannel\n",
                          (INT64)t->number, (INT64)t->pregap_lba);
        }
    }
}

/* Which layout is the stored subchannel in?  Neither is self-describing — CloneCD
 * writes it channel by channel, other dumpers (and Alcohol's 2448-byte .mdf) keep
 * the drive's raw interleave — so read sample frames both ways and keep the one
 * whose Q passes its CRC.  ★A protected disc carries bad-CRC Q on purpose, but on
 * a handful of frames; the samples spread over the disc.  Neither way winning
 * (an empty or foreign file) = the sidecar is not used. */
static BOOLEAN sub_probe(UINTN idx, const char *what)
{
    UINT32 frames = backends[idx].base.sector_count;      /* image LBAs — set before probing */
    UINT32 ok_raw = 0, ok_lin = 0, tried = 0;
    for (UINT32 s = 0; s < 32; s++) {
        UINT64 lba = (UINT64)frames * s / 32 + 16;
        if (lba >= frames) continue;
        UINT8 st[96], raw[96], q[12];
        if (!sub_read_stored(idx, lba, st)) continue;
        tried++;
        cd_sub_extract_q(st, q);             if (cd_subq_crc_ok(q)) ok_raw++;
        sub_linear_to_raw(st, raw); cd_sub_extract_q(raw, q); if (cd_subq_crc_ok(q)) ok_lin++;
    }
    BOOLEAN use = tried && (ok_raw > tried / 2 || ok_lin > tried / 2);
    backends[idx].sub_linear = ok_lin > ok_raw;
    serial_printf("  [CD-BE] subchannel %s: %d/%d Q CRC ok raw, %d/%d linear → %a\n", what,
                  (INT64)ok_raw, (INT64)tried, (INT64)ok_lin, (INT64)tried,
                  (UINT64)(UINTN)(!use ? "not used" : backends[idx].sub_linear ? "linear (CloneCD)" : "raw interleaved"));
    if (!use) backends[idx].sub_src = SUB_NONE;
    else    { backends[idx].base.read_sub = sub_read; sub_learn_pregaps(idx); }
    return use;
}

static EFI_STATUS sidecar_open(fs_volume_t *vol, char *path, fs_file_t **out);

/* Open "<path minus its 3-letter extension>.sub" as the subchannel of files[0]. */
static void sub_attach_sidecar(UINTN idx, fs_volume_t *vol, const char *path)
{
    char sp[FS_NAME_MAX];
    UINTN n = 0;
    while (path[n] && n + 1 < sizeof sp) { sp[n] = path[n]; n++; }
    sp[n] = 0;
    if (n < 4 || sp[n - 4] != '.') return;
    sp[n - 3] = 's'; sp[n - 2] = 'u'; sp[n - 1] = 'b';
    fs_file_t *f = NULL;
    if (EFI_ERROR(sidecar_open(vol, sp, &f)) || !f) return;
    UINT64 sz = 0;
    fs_file_size(f, &sz);
    backends[idx].sub_f      = f;
    backends[idx].sub_frames = (UINT32)(sz / 96);
    backends[idx].sub_src    = SUB_FILE;
    if (backends[idx].sub_frames != backends[idx].files[0].size_sectors)
        serial_printf("  [CD-BE] %s: %d records for %d frames (the rest get TOC-built Q)\n", sp,
                      (INT64)backends[idx].sub_frames, (INT64)backends[idx].files[0].size_sectors);
    if (!sub_probe(idx, sp)) {
        fs_file_close(f);
        backends[idx].sub_f = NULL;
    }
}

/* Tiny CUE sheet parser.  Recognizes:
 *   FILE "name.bin" BINARY   (or no quotes)
 *   TRACK NN MODE1/2048 | MODE1/2352 | AUDIO
 *   INDEX 01 mm:ss:ff
 *   INDEX 00 mm:ss:ff   (pre-gap — INDEX 01 is the data start; §cd-pregap
 *                        keeps its length for the track's Q index 0)
 *   PREGAP / POSTGAP    (ignored)
 *
 * Caller passes the cue text buffer; we mutate it (NUL-terminate
 * tokens) but the buffer is owned by the caller and freed after this
 * returns.  Output goes into `tracks`/`bin_name`/`raw_size_out`. */

static BOOLEAN ascii_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return FALSE;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static int parse_msf_to_lba(const char *s)
{
    int m = 0, sec = 0, f = 0;
    int i = 0;
    while (s[i] >= '0' && s[i] <= '9') { m = m * 10 + (s[i] - '0'); i++; }
    if (s[i] != ':') return -1;
    i++;
    while (s[i] >= '0' && s[i] <= '9') { sec = sec * 10 + (s[i] - '0'); i++; }
    if (s[i] != ':') return -1;
    i++;
    while (s[i] >= '0' && s[i] <= '9') { f = f * 10 + (s[i] - '0'); i++; }
    return (m * 60 + sec) * 75 + f;
}

/* Per-track parser scratch — kept separate from cd_track_t (which holds
 * the final absolute image_lba) because the parser only knows file-
 * relative coordinates until file sizes are looked up. */
typedef struct {
    UINT8   number;
    UINT8   adr_ctrl;
    UINT8   file_idx;
    UINT16  raw_size;               /* this track's raw frame size (2048 or
                                     * 2352).  All tracks in the same file
                                     * must agree (= per-file raw_size). */
    UINT32  index01_file_lba;       /* INDEX 01 position in frames, file-
                                     * relative.  Track's absolute image LBA
                                     * is files[file_idx].image_start +
                                     * index01_file_lba (computed by caller). */
    UINT32  index00_file_lba;       /* §cd-pregap — INDEX 00, same coordinates */
    BOOLEAN has_index00;            /* INDEX 00 seen in the FILE INDEX 01 is in */
    UINT8   index00_file_idx;
} cue_parsed_track_t;

#define MAX_CUE_FILES 99

/* Returns count of tracks parsed; -1 on error.  file_names[] gets one
 * substring pointer per FILE directive (point into the mutable cue text
 * buffer); file_raw_sizes[] gets each file's raw frame size (2048 or
 * 2352); file_count_out = number of FILE entries.  Tracks within one
 * file must share raw size — mixed-mode CUE handles per-file variation
 * (data in .iso/2048, audio in .bin/2352). */
static int parse_cue(char *text, UINTN text_len,
                     cue_parsed_track_t *tracks, UINT8 max_tracks,
                     const char **file_names, UINT16 *file_raw_sizes,
                     UINT16 *file_data_offs,
                     UINT8 max_files, UINT8 *file_count_out)
{
    *file_count_out = 0;
    int track_idx = -1;
    UINT8 cur_file_idx = 0xFF;     /* set by first FILE directive */

    UINTN p = 0;
    while (p < text_len) {
        /* Trim leading whitespace. */
        while (p < text_len && (text[p] == ' ' || text[p] == '\t' ||
                                text[p] == '\r' || text[p] == '\n')) p++;
        if (p >= text_len) break;
        UINTN line_start = p;
        while (p < text_len && text[p] != '\r' && text[p] != '\n') p++;
        if (p < text_len) text[p++] = 0;     /* terminate line */

        char *line = &text[line_start];
        /* line tokens: split by whitespace */
        UINTN q = 0;
        while (line[q] == ' ' || line[q] == '\t') q++;
        char *kw = &line[q];
        while (line[q] && line[q] != ' ' && line[q] != '\t') q++;
        if (line[q]) line[q++] = 0;
        char *rest = &line[q];

        if (ascii_eq_ci(kw, "FILE")) {
            /* FILE "name" BINARY  or  FILE name BINARY.  Multi-file: each
             * FILE pushes a new entry; subsequent TRACK lines bind to the
             * latest pushed file. */
            while (*rest == ' ' || *rest == '\t') rest++;
            char *name_start;
            if (*rest == '"') {
                rest++;
                name_start = rest;
                while (*rest && *rest != '"') rest++;
                if (*rest == '"') *rest = 0;
            } else {
                name_start = rest;
                while (*rest && *rest != ' ' && *rest != '\t') rest++;
                if (*rest) *rest = 0;
            }
            if (*file_count_out >= max_files) return -1;
            file_names[*file_count_out] = name_start;
            file_raw_sizes[*file_count_out] = 0;   /* set by first TRACK in file */
            file_data_offs[*file_count_out] = 0;
            cur_file_idx = (*file_count_out)++;
        } else if (ascii_eq_ci(kw, "TRACK")) {
            /* TRACK NN MODE1/2048 | MODE1/2352 | MODE2/2352 | AUDIO */
            if (cur_file_idx == 0xFF) return -1;  /* TRACK before any FILE */
            while (*rest == ' ' || *rest == '\t') rest++;
            int num = 0;
            while (*rest >= '0' && *rest <= '9') { num = num * 10 + (*rest - '0'); rest++; }
            while (*rest == ' ' || *rest == '\t') rest++;
            char *mode = rest;
            while (*rest && *rest != ' ' && *rest != '\t') rest++;
            if (*rest) *rest = 0;

            UINT16 sz = 0, doff = 0;
            UINT8  ctrl;
            if (ascii_eq_ci(mode, "MODE1/2048")) { sz = 2048; ctrl = 0x14; doff =  0; }
            else if (ascii_eq_ci(mode, "MODE1/2352")) { sz = 2352; ctrl = 0x14; doff = 16; }
            else if (ascii_eq_ci(mode, "MODE2/2352")) { sz = 2352; ctrl = 0x14; doff = 24; }
            else if (ascii_eq_ci(mode, "AUDIO"))      { sz = 2352; ctrl = 0x10; doff =  0; }
            else return -1;

            /* Per-file raw size: first track in this file sets it; later
             * tracks in the same file must agree.  Mixed-mode (e.g. data
             * track + audio tracks in separate FILEs) varies per file. */
            if (file_raw_sizes[cur_file_idx] == 0) {
                file_raw_sizes[cur_file_idx] = sz;
                /* data_off follows the file's FIRST track.  In the common
                 * single-bin game CD that track is the data one and the
                 * rest are AUDIO — audio is served by cue_read_raw (whole
                 * 2352 frames), so only the data track's offset matters.
                 * A file whose first track is AUDIO gets 0, which is what
                 * an audio-only FILE wants. */
                file_data_offs[cur_file_idx] = doff;
            }
            else if (file_raw_sizes[cur_file_idx] != sz)
                return -1;     /* mixed raw size within one file: unsupported */

            track_idx++;
            if (track_idx >= max_tracks) return -1;
            tracks[track_idx].number           = (UINT8)num;
            tracks[track_idx].adr_ctrl         = ctrl;
            tracks[track_idx].file_idx         = cur_file_idx;
            tracks[track_idx].raw_size         = sz;
            tracks[track_idx].index01_file_lba = 0;
            tracks[track_idx].has_index00      = FALSE;
        } else if (ascii_eq_ci(kw, "INDEX")) {
            /* INDEX NN mm:ss:ff — only NN==01 sets the track start.
             * Per CDRWin spec the MSF is FILE-relative (frame offset from
             * the start of the current FILE).  For a typical single-bin
             * CUE the first FILE corresponds to disc lead-in, so INDEX 01
             * 00:02:00 means file offset 150 sectors = image LBA 0.  For
             * multi-file CUE each subsequent FILE starts immediately after
             * its predecessor's last sector (no per-file lead-in).
             * Caller turns file_idx + index01_file_lba into absolute image
             * LBA once it knows each file's image_start_lba. */
            while (*rest == ' ' || *rest == '\t') rest++;
            int idx_num = 0;
            while (*rest >= '0' && *rest <= '9') { idx_num = idx_num * 10 + (*rest - '0'); rest++; }
            while (*rest == ' ' || *rest == '\t') rest++;
            int frame = parse_msf_to_lba(rest);
            if (frame < 0) return -1;
            if (idx_num == 1 && track_idx >= 0)
                tracks[track_idx].index01_file_lba = (UINT32)frame;
            if (idx_num == 0 && track_idx >= 0) {     /* §cd-pregap */
                tracks[track_idx].index00_file_lba = (UINT32)frame;
                tracks[track_idx].index00_file_idx = cur_file_idx;
                tracks[track_idx].has_index00      = TRUE;
            }
        }
        /* Other keywords (PREGAP, POSTGAP, REM, CATALOG, ...) ignored. */
    }

    if (track_idx < 0 || *file_count_out == 0) return -1;
    return track_idx + 1;
}

/* Is there an ISO9660 volume descriptor at file-sector `fsec`?  Every
 * descriptor starts with <type byte> then the "CD001" standard id, so the
 * signature alone tells us the sector boundary is right. */
static BOOLEAN cue_pvd_at(fs_file_t *f, UINT32 fsec, UINT16 rss, UINT16 doff)
{
    UINT8 buf[8];
    UINTN got = 0;
    if (EFI_ERROR(fs_file_read(f, (UINT64)fsec * rss + doff, buf, sizeof buf, &got)) ||
        got < 6)
        return FALSE;
    return buf[1] == 'C' && buf[2] == 'D' &&
           buf[3] == '0' && buf[4] == '0' && buf[5] == '1';
}

/* Build "<dir>/<bin>" from `cue_path` and a relative bin name.  Output
 * goes into `out` (caller-provided, FS_NAME_MAX). */
static void cue_resolve_bin_path(const char *cue_path, const char *bin_name,
                                 char *out, UINTN out_sz)
{
    UINTN last_slash = 0;
    for (UINTN i = 0; cue_path[i]; i++)
        if (cue_path[i] == '/') last_slash = i;
    UINTN k = 0;
    while (k <= last_slash && k + 1 < out_sz) {
        out[k] = cue_path[k]; k++;
    }
    UINTN m = 0;
    while (bin_name[m] && k + 1 < out_sz) {
        out[k++] = bin_name[m++];
    }
    out[k] = 0;
}

cd_backend_t *cd_backend_create_cue(fs_volume_t *vol, const char *cue_path)
{
    if (!vol || !cue_path) return NULL;

    /* Read the cue sheet (bounded — typical cues are <2 KB). */
    fs_file_t *cue_f = NULL;
    if (EFI_ERROR(fs_file_open(vol, cue_path, &cue_f)) || !cue_f) {
        fs_volume_close(vol);
        return NULL;
    }
    UINT64 cue_sz = 0;
    fs_file_size(cue_f, &cue_sz);
    if (cue_sz == 0 || cue_sz > 16 * 1024) {
        fs_file_close(cue_f);
        fs_volume_close(vol);
        return NULL;
    }

    static char cue_text[16 * 1024 + 1];
    UINTN got = 0;
    if (EFI_ERROR(fs_file_read(cue_f, 0, cue_text, (UINTN)cue_sz, &got)) ||
        got == 0) {
        fs_file_close(cue_f);
        fs_volume_close(vol);
        return NULL;
    }
    cue_text[got] = 0;
    fs_file_close(cue_f);

    cue_parsed_track_t parsed[CD_BACKEND_MAX_TRACKS];
    const char *file_names[MAX_CUE_FILES];
    UINT16 file_raw_sizes[MAX_CUE_FILES];
    UINT16 file_data_offs[MAX_CUE_FILES];
    for (UINTN i = 0; i < CD_BACKEND_MAX_TRACKS; i++) {
        parsed[i].number = 0;
        parsed[i].adr_ctrl = 0;
        parsed[i].file_idx = 0;
        parsed[i].raw_size = 0;
        parsed[i].index01_file_lba = 0;
        parsed[i].index00_file_lba = 0;
        parsed[i].has_index00 = FALSE;
    }
    UINT8 file_count = 0;
    int n = parse_cue(cue_text, got, parsed, CD_BACKEND_MAX_TRACKS,
                      file_names, file_raw_sizes, file_data_offs,
                      MAX_CUE_FILES, &file_count);
    if (n <= 0 || file_count == 0) {
        serial_printf("  [CD-BE] cue parse failed: %s\n", cue_path);
        fs_volume_close(vol);
        return NULL;
    }
    if (file_count > MAX_BACKEND_FILES) {
        serial_printf("  [CD-BE] cue file_count %d exceeds slot capacity %d\n",
                      (INT64)file_count, (INT64)MAX_BACKEND_FILES);
        fs_volume_close(vol);
        return NULL;
    }

    /* Allocate backend slot now so per-file open can stash handles
     * incrementally — close-on-failure walks the same files[] array. */
    UINTN idx = alloc_backend_slot();
    if (idx >= MAX_CD_BACKENDS) {
        fs_volume_close(vol);
        return NULL;
    }

    /* Open every FILE listed in the cue, sibling to the .cue path.
     * On any failure, close anything already opened and bail.  Each
     * file's raw_sector_size came out of parse_cue so size_sectors uses
     * the right divisor for mixed-mode (data .iso at 2048 + audio at
     * 2352 each give the correct logical sector count). */
    for (UINT8 fi = 0; fi < file_count; fi++) {
        char file_path[FS_NAME_MAX];
        cue_resolve_bin_path(cue_path, file_names[fi], file_path, sizeof(file_path));
        fs_file_t *f = NULL;
        if (EFI_ERROR(fs_file_open(vol, file_path, &f)) || !f) {
            serial_printf("  [CD-BE] cue file open failed: %s\n", file_path);
            for (UINT8 k = 0; k < fi; k++) {
                fs_file_close(backends[idx].files[k].handle);
                backends[idx].files[k].handle = NULL;
            }
            backends[idx].in_use = FALSE;
            fs_volume_close(vol);
            return NULL;
        }
        UINT64 fsz = 0;
        fs_file_size(f, &fsz);
        backends[idx].files[fi].handle           = f;
        backends[idx].files[fi].raw_sector_size  = file_raw_sizes[fi];
        backends[idx].files[fi].data_off         = file_data_offs[fi];
        backends[idx].files[fi].size_sectors     = (UINT32)(fsz / file_raw_sizes[fi]);
        backends[idx].files[fi].image_start_lba  = 0;  /* filled below */
    }

    /* Anchor file[0].image_start_lba so the first track lands at image
     * LBA 0 (MMC READ TOC LBA convention).  Subsequent files chain
     * end-to-end. */
    /* ★첫 FILE 의 앵커 — 관례가 둘이고 CUE 텍스트만으로는 안 갈린다.
     *   ① CDRWin: INDEX 01 의 MSF 가 FILE 상대다 → 파일이 150섹터 lead-in
     *      pregap 을 «담고» 있고 그 뒤가 LBA 0.  (= 기존 가정)
     *   ② Alcohol/DAEMON 계열이 .mds 에서 뽑아 준 CUE: MSF 가 **디스크 절대
     *      주소**(LBA + 150)다 → 파일 오프셋 0 이 이미 LBA 0.
     *   둘 다 트랙 1 이 `INDEX 01 00:02:00` 으로 똑같이 보인다.
     *
     *   ★추측하지 말고 읽어서 가른다.  ISO9660 은 PVD 를 LBA 16 에 두고
     *   그 자리에 `CD001` 이 있다 — 두 후보 중 시그니처가 나오는 쪽이 정답.
     *   데이터 트랙이 첫 트랙일 때만 성립한다(오디오는 판정할 게 없다).
     *   실측: KMW95(공명전 Win95 판)가 ②였다.  ①로 읽으면 150섹터가
     *   어긋나 게스트에 «빈 CD» 로 보인다 — MODE2 의 8바이트 subheader
     *   밀림과 겹쳐 두 결함이 같은 증상을 냈다. */
    INT32 anchor = -(INT32)parsed[0].index01_file_lba;
    if (parsed[0].index01_file_lba != 0 && (parsed[0].adr_ctrl & 0x04)) {
        fs_file_t *f0 = backends[idx].files[0].handle;
        UINT16 rss0 = backends[idx].files[0].raw_sector_size;
        UINT16 do0  = backends[idx].files[0].data_off;
        BOOLEAN rel = cue_pvd_at(f0, parsed[0].index01_file_lba + 16, rss0, do0);
        BOOLEAN abso = cue_pvd_at(f0, 16, rss0, do0);
        if (!rel && abso) {
            anchor = 0;
            serial_printf("  [CD-BE] cue: INDEX01 %d 프레임은 절대 MSF — "
                          "앵커 0 (파일에 pregap 없음)\n",
                          (INT64)parsed[0].index01_file_lba);
        } else if (!rel && !abso) {
            serial_printf("  [CD-BE] cue: LBA 16 에 CD001 이 없다 (앵커 %d 유지, "
                          "data_off %d) — 데이터 트랙이 ISO9660 이 아니거나 "
                          "프레임 오프셋이 틀렸다\n",
                          (INT64)anchor, (INT64)do0);
        }
    }
    backends[idx].files[0].image_start_lba = anchor;
    for (UINT8 fi = 1; fi < file_count; fi++) {
        backends[idx].files[fi].image_start_lba =
            backends[idx].files[fi - 1].image_start_lba +
            (INT32)backends[idx].files[fi - 1].size_sectors;
    }
    backends[idx].file_count = file_count;
    backends[idx].vol        = vol;

    /* Derive cd_track_t entries with absolute image LBAs. */
    cd_track_t out_tracks[CD_BACKEND_MAX_TRACKS];
    for (int i = 0; i < n; i++) {
        UINT8 fi = parsed[i].file_idx;
        INT32 abs_lba = backends[idx].files[fi].image_start_lba +
                        (INT32)parsed[i].index01_file_lba;
        if (abs_lba < 0) abs_lba = 0;            /* clamp (pregap region) */
        out_tracks[i].number    = parsed[i].number;
        out_tracks[i].adr_ctrl  = parsed[i].adr_ctrl;
        out_tracks[i].start_lba = (UINT32)abs_lba;
        out_tracks[i].length_lba = 0;
        /* §cd-pregap — INDEX 00 in the same FILE as INDEX 01 (a gap a sheet puts
         * at the end of the previous FILE is not followed).  Never past LBA 0. */
        out_tracks[i].pregap_lba = 0;
        if (parsed[i].has_index00 && parsed[i].index00_file_idx == fi &&
            parsed[i].index00_file_lba < parsed[i].index01_file_lba) {
            UINT32 g = parsed[i].index01_file_lba - parsed[i].index00_file_lba;
            out_tracks[i].pregap_lba = g < (UINT32)abs_lba ? g : (UINT32)abs_lba;
        }
    }
    /* Last file's end LBA = sector_count for length-from-neighbor calc. */
    INT32 last_end = backends[idx].files[file_count - 1].image_start_lba +
                     (INT32)backends[idx].files[file_count - 1].size_sectors;
    UINT32 total_frames = (last_end > 0) ? (UINT32)last_end : 0;
    for (int i = 0; i < n; i++) {
        UINT32 next_start = (i + 1 < n) ? out_tracks[i + 1].start_lba
                                         : total_frames;
        if (next_start <= out_tracks[i].start_lba) next_start = out_tracks[i].start_lba;
        out_tracks[i].length_lba = next_start - out_tracks[i].start_lba;
    }

    cd_backend_t *be = &backends[idx].base;
    be->read_sectors     = cue_read_sectors;
    be->read_raw         = cue_read_raw;
    be->is_media_present = cue_is_media_present;
    be->sector_count     = total_frames;
    be->kind_name        = "cue";
    be->track_count      = (UINT8)n;
    for (int i = 0; i < n; i++) be->tracks[i] = out_tracks[i];

    /* §cd-subq — a .sub beside the image (CloneCD-style .img/.cue/.sub sets), else
     * beside the cue.  One image file only: the .sub's records follow its frames. */
    if (file_count == 1 && backends[idx].files[0].raw_sector_size == 2352) {
        char img_path[FS_NAME_MAX];
        cue_resolve_bin_path(cue_path, file_names[0], img_path, sizeof(img_path));
        sub_attach_sidecar(idx, vol, img_path);
        if (backends[idx].sub_src == SUB_NONE) sub_attach_sidecar(idx, vol, cue_path);
    }

    /* Total raw bytes across all files + flag mixed-mode in the log. */
    UINT64 total_bytes = 0;
    UINT16 first_raw = backends[idx].files[0].raw_sector_size;
    BOOLEAN mixed = FALSE;
    for (UINT8 fi = 0; fi < file_count; fi++) {
        UINT16 fr = backends[idx].files[fi].raw_sector_size;
        total_bytes += (UINT64)backends[idx].files[fi].size_sectors * fr;
        if (fr != first_raw) mixed = TRUE;
    }
    serial_printf("  [CD-BE] CUE backend: %s (%d tracks, %d files, %d MB, %s)\n",
                  cue_path, (INT64)n, (INT64)file_count,
                  (INT64)(total_bytes / (1024 * 1024)),
                  mixed ? "mixed-mode" : (first_raw == 2048 ? "MODE1/2048" : "raw/2352"));
    return be;
}

/* ================================================================== */
/* MDS/MDF backend (Alcohol 120% Media Descriptor Sidecar)             */
/*                                                                     */
/* Two-file format: .mds (binary metadata, ~2 KB) + .mdf (raw 2352-    */
/* byte frames, identical content shape to a .bin).  Layout reverse-   */
/* engineered against v1.2; canonical reference is tools/mds2cue.py +  */
/* libmirage's mirage-mds plugin.  We read just enough of the sidecar  */
/* to recover the track table (mode + adr_ctrl + image LBA per track), */
/* skipping the 3 lead-in TOC entries (point fields 0xA0/0xA1/0xA2).   */
/* Frame I/O reuses cue_read_sectors / cue_read_raw — the MDF stores   */
/* frames identically to a bin.                                        */
/* ================================================================== */

static UINT32 mds_read_u32_le(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) |
           ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

/* Track block layout offsets (relative to block start, each 80 bytes):
 *    0x00   mode (0xEC=Mode 2 raw, 0xA9=audio raw, 0x00=lead-in TOC entry)
 *    0x02   adr_ctrl (0x14=data, 0x10=audio)
 *    0x04   point/track_number (0xA0/0xA1/0xA2 = lead-in pseudo-track)
 *    0x0C   u32 offset of the track's extra block {u32 pregap, u32 length}
 *    0x10   u16 bytes per sector in the MDF
 *    0x24   u32 image LBA of INDEX 01 (MMC: 0 = start of user-data area)
 *    0x28   u64 MDF byte offset of INDEX 01
 *
 * §mds-ofs — the MDF byte offset is NOT LBA × 2352.  An MDF may leave out
 * pregaps: KMW95 (공명전 Win95) stores no frames for the 150-sector pregap
 * between the data track and track 2, so every audio track sits 150 frames
 * earlier in the file than its LBA.  Reading LBA × 2352 played each song 2 s
 * late (2026-10-27).  86Box (cdrom_image.c) reads INDEX 01 from start_offs and
 * serves the pregap as zeros; we do the same — one file segment per track.
 *
 * The 3 lead-in entries (point=A0/A1/A2) carry first-track / last-track /
 * lead-out MSF in the point-field — irrelevant to our cd_track_t table. */
static int parse_mds(const UINT8 *data, UINTN data_len,
                     cd_track_t *tracks, UINT8 max_tracks,
                     UINT64 *mdf_off_out, UINT32 *trk_len_out,
                     UINT16 *raw_size_out, UINT16 *data_off_out, UINT16 *stride_out)
{
    *raw_size_out = 0;
    /* Mode 1 raw is the fallback when the disc carries no data track at
     * all (audio-only) — nothing reads through data_off there. */
    *data_off_out = 16;
    if (data_len < 0x70) return -1;
    static const UINT8 sig[16] = "MEDIA DESCRIPTOR";
    for (int i = 0; i < 16; i++) if (data[i] != sig[i]) return -1;

    UINT16 medium = (UINT16)data[0x12] | ((UINT16)data[0x13] << 8);
    if (medium != 0x00 && medium != 0x01 && medium != 0x02) {
        /* 0x00 CD-ROM, 0x01 CD-R, 0x02 CD-RW — DVD/BD media (>=0x10)
         * not supported by this round (different track geometry). */
        return -1;
    }

    /* The session block is where the header says: 0x58 on most, 0x60 on an Alcohol 120% 2.x dump. */
    UINT32 sess = mds_read_u32_le(data + 0x50);
    if (sess > data_len || data_len - sess < 0x18) return -1;
    UINT8 num_blocks = data[sess + 0x0A];
    UINT32 tracks_off = mds_read_u32_le(data + sess + 0x14);
    if (tracks_off >= data_len ||
        tracks_off + (UINTN)num_blocks * 0x50 > data_len) return -1;

    int n = 0;
    for (UINT8 i = 0; i < num_blocks; i++) {
        const UINT8 *blk = data + tracks_off + (UINTN)i * 0x50;
        UINT8 mode      = blk[0];
        UINT8 adr_ctrl  = blk[2];
        UINT8 tno       = blk[4];

        /* Lead-in TOC entries — first/last track + lead-out MSF carriers,
         * skip.  Real track numbers are 0x01..0x63 (1..99). */
        if (tno == 0xA0 || tno == 0xA1 || tno == 0xA2) continue;
        if (tno == 0 || tno > 99) continue;
        if (n >= max_tracks) return -1;

        /* Only Mode 2 raw (0xEC) and audio raw (0xA9) shipped on game CDs;
         * Mode 1 raw (0xAA in some sources) is rare.  Anything else: bail —
         * we'd produce wrong adr_ctrl. */
        if (mode != 0xEC && mode != 0xA9 && mode != 0xAA) return -1;

        /* First data track decides the user-data offset inside a frame:
         * Mode 2 (0xEC) carries an 8-byte subheader that Mode 1 (0xAA)
         * does not.  n == 0 test keeps it to the first one. */
        if (n == 0 && mode == 0xEC) *data_off_out = 24;
        else if (n == 0 && mode == 0xAA) *data_off_out = 16;

        /* What the file stores per frame: 2352, or 2448 with the 96 bytes of subchannel. */
        UINT16 sec = (UINT16)(blk[0x10] | ((UINT16)blk[0x11] << 8));
        if (sec != 2352 && sec != 2448) return -1;
        if (n != 0 && sec != *stride_out) return -1;
        *stride_out = sec;

        UINT32 start_lba = mds_read_u32_le(blk + 0x24);
        UINT32 ex_off    = mds_read_u32_le(blk + 0x0C);

        /* 0 = no extra block; the caller then takes the neighbor diff. */
        trk_len_out[n] = 0;
        if (ex_off != 0 && (UINTN)ex_off + 8 <= data_len)
            trk_len_out[n] = mds_read_u32_le(data + ex_off + 4);
        mdf_off_out[n] = (UINT64)mds_read_u32_le(blk + 0x28) |
                         ((UINT64)mds_read_u32_le(blk + 0x2C) << 32);

        tracks[n].number     = tno;
        tracks[n].adr_ctrl   = adr_ctrl;
        tracks[n].start_lba  = start_lba;
        tracks[n].length_lba = 0;     /* filled by caller from neighbor diffs */
        tracks[n].pregap_lba = 0;     /* §cd-pregap — the extra block's first word */
        if (ex_off != 0 && (UINTN)ex_off + 8 <= data_len) {
            UINT32 g = mds_read_u32_le(data + ex_off);
            tracks[n].pregap_lba = g < start_lba ? g : start_lba;
        }
        n++;
    }

    if (n == 0) return -1;
    *raw_size_out = 2352;
    return n;
}

/* Open a sidecar's data file: `path` already carries the new extension in the
 * metadata file's case (dh.4pk.CCD → dh.4pk.IMG).  The two files' cases need not
 * agree, though — the CloneCD set that ships as «dh.4pk.CCD» + «dh.4pk.img»
 * failed «Live insert» on a case-sensitive volume (ext4) — so on a miss the
 * extension is tried all lower-case, then all upper-case.  On success `path`
 * holds the name that opened. */
static EFI_STATUS sidecar_open(fs_volume_t *vol, char *path, fs_file_t **out)
{
    UINTN n = 0;
    while (path[n]) n++;
    if (!EFI_ERROR(fs_file_open(vol, path, out)) && *out) return EFI_SUCCESS;
    if (n < 4 || path[n - 4] != '.') return EFI_NOT_FOUND;
    for (int pass = 0; pass < 2; pass++) {
        for (UINTN k = n - 3; k < n; k++) {
            char ch = path[k];
            if (pass == 0 && ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
            if (pass == 1 && ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
            path[k] = ch;
        }
        if (!EFI_ERROR(fs_file_open(vol, path, out)) && *out) return EFI_SUCCESS;
    }
    return EFI_NOT_FOUND;
}

/* Replace the .mds suffix on `mds_path` with .mdf (preserving case of the
 * last char to handle MDS/Mds/mds variants).  Writes to `out`. */
static void mds_resolve_mdf_path(const char *mds_path, char *out, UINTN out_sz)
{
    UINTN n = 0;
    while (mds_path[n] && n + 1 < out_sz) { out[n] = mds_path[n]; n++; }
    out[n] = 0;
    if (n < 3) return;
    /* Last 3 chars are the extension — flip 's' / 'S' to 'f' / 'F'. */
    out[n - 1] = (out[n - 1] >= 'a' && out[n - 1] <= 'z') ? 'f' : 'F';
}

cd_backend_t *cd_backend_create_mds(fs_volume_t *vol, const char *mds_path)
{
    if (!vol || !mds_path) return NULL;

    fs_file_t *mds_f = NULL;
    if (EFI_ERROR(fs_file_open(vol, mds_path, &mds_f)) || !mds_f) {
        fs_volume_close(vol);
        return NULL;
    }
    UINT64 mds_sz = 0;
    fs_file_size(mds_f, &mds_sz);
    if (mds_sz < 0x70 || mds_sz > 64 * 1024) {
        fs_file_close(mds_f);
        fs_volume_close(vol);
        return NULL;
    }

    static UINT8 mds_buf[64 * 1024];
    UINTN got = 0;
    if (EFI_ERROR(fs_file_read(mds_f, 0, mds_buf, (UINTN)mds_sz, &got)) ||
        got == 0) {
        fs_file_close(mds_f);
        fs_volume_close(vol);
        return NULL;
    }
    fs_file_close(mds_f);

    cd_track_t parsed[CD_BACKEND_MAX_TRACKS];
    for (UINTN i = 0; i < CD_BACKEND_MAX_TRACKS; i++) {
        parsed[i].number = 0; parsed[i].adr_ctrl = 0;
        parsed[i].start_lba = 0; parsed[i].length_lba = 0; parsed[i].pregap_lba = 0;
    }
    UINT64 mdf_off[CD_BACKEND_MAX_TRACKS];
    UINT32 trk_len[CD_BACKEND_MAX_TRACKS];
    UINT16 raw_size = 0, data_off = 16, stride = 0;
    int n = parse_mds(mds_buf, got, parsed, CD_BACKEND_MAX_TRACKS,
                      mdf_off, trk_len, &raw_size, &data_off, &stride);
    if (n <= 0 || raw_size == 0) {
        serial_printf("  [CD-BE] mds parse failed: %s\n", mds_path);
        fs_volume_close(vol);
        return NULL;
    }

    char mdf_path[FS_NAME_MAX];
    mds_resolve_mdf_path(mds_path, mdf_path, sizeof(mdf_path));

    fs_file_t *mdf_f = NULL;
    if (EFI_ERROR(sidecar_open(vol, mdf_path, &mdf_f))) {
        serial_printf("  [CD-BE] mds mdf file open failed: %s\n", mdf_path);
        fs_volume_close(vol);
        return NULL;
    }
    UINT64 mdf_sz = 0;
    fs_file_size(mdf_f, &mdf_sz);
    UINT32 total_frames = (UINT32)(mdf_sz / stride);

    /* §mds-ofs — one file segment per track, at the MDF offset the .mds
     * records.  A segment's length is the extra block's track length (the
     * neighbor diff when absent), clipped to what the MDF holds.  The disc
     * ends where the last segment ends — not at the MDF size, which is short
     * by every pregap the image left out. */
    UINT32 seg_base[CD_BACKEND_MAX_TRACKS], seg_len[CD_BACKEND_MAX_TRACKS];
    UINT32 disc_end = 0;
    for (int i = 0; i < n; i++) {
        UINT32 len = trk_len[i];
        if (len == 0)
            len = (i + 1 < n && parsed[i + 1].start_lba > parsed[i].start_lba)
                ? parsed[i + 1].start_lba - parsed[i].start_lba
                : total_frames - parsed[i].start_lba;
        UINT64 base = mdf_off[i] / stride;
        if (mdf_off[i] % stride)
            serial_printf("  [CD-BE] mds track %d: MDF offset %d not frame-aligned\n",
                          (INT64)parsed[i].number, (INT64)mdf_off[i]);
        if (base >= total_frames) len = 0;
        else if (base + len > total_frames) len = total_frames - (UINT32)base;
        seg_base[i] = (UINT32)base;
        seg_len[i]  = len;
        if (parsed[i].start_lba + len > disc_end) disc_end = parsed[i].start_lba + len;
    }

    for (int i = 0; i < n; i++) {
        UINT32 next_start = (i + 1 < n) ? parsed[i + 1].start_lba
                                         : disc_end;
        if (next_start <= parsed[i].start_lba) next_start = parsed[i].start_lba;
        parsed[i].length_lba = next_start - parsed[i].start_lba;
    }

    UINTN idx = alloc_backend_slot();
    if (idx >= MAX_CD_BACKENDS) {
        fs_file_close(mdf_f);
        fs_volume_close(vol);
        return NULL;
    }
    backends[idx].vol = vol;
    for (int i = 0; i < n; i++) {
        backend_file_t *bf = &backends[idx].files[i];
        bf->handle          = mdf_f;          /* shared — backend_close_files */
        bf->size_sectors    = seg_len[i];
        bf->image_start_lba = (INT32)parsed[i].start_lba;
        bf->file_base       = seg_base[i];
        bf->raw_sector_size = raw_size;
        bf->frame_stride    = stride != raw_size ? stride : 0;
        bf->data_off        = data_off;
        /* One line where the LBA→MDF shift changes (an unstored pregap). */
        INT64 shift = (INT64)parsed[i].start_lba - seg_base[i];
        INT64 prev  = i ? (INT64)parsed[i - 1].start_lba - seg_base[i - 1] : 0;
        if (shift != prev)
            serial_printf("  [CD-BE] mds track %d: LBA %d ← MDF frame %d (pregap %d not stored)\n",
                          (INT64)parsed[i].number, (INT64)parsed[i].start_lba,
                          (INT64)seg_base[i], shift - prev);
    }
    backends[idx].file_count = (UINT8)n;

    cd_backend_t *be = &backends[idx].base;
    be->read_sectors     = cue_read_sectors;
    be->read_raw         = cue_read_raw;
    be->is_media_present = cue_is_media_present;
    be->sector_count     = disc_end;
    be->kind_name        = "mds";
    be->track_count      = (UINT8)n;
    for (int i = 0; i < n; i++) be->tracks[i] = parsed[i];

    if (stride == 2448) {                  /* §cd-subq — subchannel rides in every frame */
        backends[idx].sub_src = SUB_INLINE;
        sub_probe(idx, mdf_path);
    }

    serial_printf("  [CD-BE] MDS backend: %s (%d tracks, %d MB raw=%d)\n",
                  mds_path, (INT64)n,
                  (INT64)(mdf_sz / (1024 * 1024)), (INT64)raw_size);
    return be;
}

/* ================================================================== */
/* CCD/IMG/SUB backend (CloneCD sidecar)                                */
/*                                                                     */
/* Three-file format: .ccd (INI-style metadata) + .img (raw 2352-byte  */
/* frames, identical to a .bin / .mdf) + .sub (96-byte subchannel per  */
/* sector, optional — ignored here).  The .ccd lists per-entry TOC     */
/* points; entries with point=0xA0/0xA1/0xA2 are lead-in markers (skip)*/
/* and 0xAA is lead-out (skip).  Real tracks have point=0x01..0x63 and */
/* PLBA = absolute LBA (lead-in inclusive); subtract 150 to land on    */
/* the image-LBA convention READ(10)/READ_TOC LBA-mode use.            */
/* ================================================================== */

#define CCD_MAX_ENTRIES 110     /* 3 lead-in + 99 tracks + 1 lead-out + slack */

typedef struct {
    INT32 point;       /* -1 = unset; 0x01..0x63 = real track; 0xA0/A1/A2/AA skip */
    INT32 adr;
    INT32 control;
    INT32 plba;        /* absolute LBA (lead-in inclusive); -1 = unset */
} ccd_entry_t;

typedef struct {
    ccd_entry_t entries[CCD_MAX_ENTRIES];
    INT32       max_seen_idx;
    INT32       data_mode;     /* MODE= of the lowest-numbered [TRACK n] that is a data track (1/2); 0 = none */
    INT32       data_mode_trk;
    INT32       index0[100];   /* §cd-pregap — [TRACK n] INDEX 0= (an LBA, like PLBA); -1 = none */
} ccd_parse_state_t;

/* Parse decimal `123`, signed `-150`, or hex `0xa0` / `0xA0` into *out.
 * Returns 0 on success, -1 on malformed. */
static int ccd_parse_int(const char *v, INT32 *out)
{
    if (!v || !*v) return -1;
    INT32 val = 0;
    BOOLEAN neg = FALSE;
    if (*v == '-') { neg = TRUE; v++; if (!*v) return -1; }
    if (*v == '0' && (v[1] == 'x' || v[1] == 'X')) {
        v += 2;
        if (!*v) return -1;
        while (*v) {
            char c = *v++;
            INT32 d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return -1;
            val = val * 16 + d;
        }
    } else {
        while (*v) {
            char c = *v++;
            if (c < '0' || c > '9') return -1;
            val = val * 10 + (c - '0');
        }
    }
    *out = neg ? -val : val;
    return 0;
}

/* Match the literal "Entry " prefix (case-insensitive) and parse the
 * decimal index after.  Returns -1 if not an Entry section. */
static INT32 ccd_section_entry_idx(const char *section)
{
    const char *s = section;
    static const char want[] = "entry";
    for (int i = 0; i < 5; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != want[i]) return -1;
    }
    const char *p = s + 5;
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return -1;
    INT32 idx = 0;
    while (*p >= '0' && *p <= '9') { idx = idx * 10 + (*p - '0'); p++; }
    if (*p != 0) return -1;
    return idx;
}

/* "TRACK n" (case-insensitive) → n, else -1 */
static INT32 ccd_section_track_no(const char *section)
{
    static const char want[] = "track";
    for (int i = 0; i < 5; i++) {
        char c = section[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != want[i]) return -1;
    }
    const char *p = section + 5;
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return -1;
    INT32 n = 0;
    while (*p >= '0' && *p <= '9') { n = n * 10 + (*p - '0'); p++; }
    return *p ? -1 : n;
}

static EFI_STATUS ccd_kv_cb(const char *section, const char *key,
                            const char *value, void *vctx)
{
    ccd_parse_state_t *st = vctx;
    {   /* §ccd-mode — [TRACK n] MODE=0 audio / 1 / 2: where a data sector's 2048 B start */
        INT32 trk = ccd_section_track_no(section), m;
        if (trk > 0 && ini_streq_ci(key, "MODE") && ccd_parse_int(value, &m) == 0 && (m == 1 || m == 2)
            && (!st->data_mode || trk < st->data_mode_trk)) {
            st->data_mode = m; st->data_mode_trk = trk;
        }
        if (trk > 0 && trk < 100 && ini_streq_ci(key, "INDEX 0") && ccd_parse_int(value, &m) == 0)
            st->index0[trk] = m;
    }
    INT32 idx = ccd_section_entry_idx(section);
    if (idx < 0 || idx >= CCD_MAX_ENTRIES) return EFI_SUCCESS;
    if (idx > st->max_seen_idx) st->max_seen_idx = idx;

    INT32 v;
    if (ccd_parse_int(value, &v) != 0) return EFI_SUCCESS;
    if (ini_streq_ci(key, "Point"))        st->entries[idx].point   = v;
    else if (ini_streq_ci(key, "ADR"))     st->entries[idx].adr     = v;
    else if (ini_streq_ci(key, "Control")) st->entries[idx].control = v;
    else if (ini_streq_ci(key, "PLBA"))    st->entries[idx].plba    = v;
    return EFI_SUCCESS;
}

static int parse_ccd(char *text, UINTN text_len,
                     cd_track_t *tracks, UINT8 max_tracks,
                     UINT16 *raw_size_out, INT32 *data_mode_out)
{
    *raw_size_out = 0;
    *data_mode_out = 0;
    ccd_parse_state_t st;
    st.data_mode = 0; st.data_mode_trk = 0;
    for (INT32 i = 0; i < 100; i++) st.index0[i] = -1;
    for (INT32 i = 0; i < CCD_MAX_ENTRIES; i++) {
        st.entries[i].point   = -1;
        st.entries[i].adr     = -1;
        st.entries[i].control = -1;
        st.entries[i].plba    = -1;
    }
    st.max_seen_idx = -1;

    if (EFI_ERROR(ini_parse(text, text_len, ccd_kv_cb, &st))) return -1;

    int n = 0;
    for (INT32 i = 0; i <= st.max_seen_idx; i++) {
        INT32 point = st.entries[i].point;
        if (point < 0) continue;
        /* Lead-in TOC markers (A0/A1/A2) + lead-out (AA) — skip. */
        if (point == 0xA0 || point == 0xA1 || point == 0xA2 || point == 0xAA) continue;
        if (point < 1 || point > 99) continue;
        /* PLBA is already the LBA — the P-MSF minus 150 (dh.4pk.CCD, CloneCD 3:
         * track 1 «PMin=0 PSec=2 PFrame=0 PLBA=0», track 2 «25:27:50 = 114425»
         * = its [TRACK 2] INDEX 1).  This used to be read as an MSF frame count:
         * 150 was subtracted again (every track 2 s early) and «< 150» dropped
         * track 1 — the data track — so the disc read as audio only. */
        if (st.entries[i].plba < 0) continue;
        if (st.entries[i].adr < 0 || st.entries[i].control < 0) continue;
        if (n >= max_tracks) return -1;
        tracks[n].number     = (UINT8)point;
        tracks[n].adr_ctrl   = (UINT8)(((st.entries[i].adr & 0x0F) << 4) |
                                        (st.entries[i].control & 0x0F));
        tracks[n].start_lba  = (UINT32)st.entries[i].plba;
        tracks[n].length_lba = 0;
        tracks[n].pregap_lba = 0;
        {   INT32 i0 = st.index0[point];          /* §cd-pregap */
            if (i0 >= 0 && i0 < st.entries[i].plba) tracks[n].pregap_lba = (UINT32)(st.entries[i].plba - i0); }
        n++;
    }

    if (n == 0) return -1;
    *raw_size_out = 2352;
    *data_mode_out = st.data_mode;
    return n;
}

/* Replace the .ccd suffix on `ccd_path` with .img (preserving case per
 * char to handle CCD/Ccd/ccd variants). */
static void ccd_resolve_img_path(const char *ccd_path, char *out, UINTN out_sz)
{
    UINTN n = 0;
    while (ccd_path[n] && n + 1 < out_sz) { out[n] = ccd_path[n]; n++; }
    out[n] = 0;
    if (n < 4 || out[n - 4] != '.') return;
    out[n - 3] = (out[n - 3] >= 'a' && out[n - 3] <= 'z') ? 'i' : 'I';
    out[n - 2] = (out[n - 2] >= 'a' && out[n - 2] <= 'z') ? 'm' : 'M';
    out[n - 1] = (out[n - 1] >= 'a' && out[n - 1] <= 'z') ? 'g' : 'G';
}

cd_backend_t *cd_backend_create_ccd(fs_volume_t *vol, const char *ccd_path)
{
    if (!vol || !ccd_path) return NULL;

    fs_file_t *ccd_f = NULL;
    if (EFI_ERROR(fs_file_open(vol, ccd_path, &ccd_f)) || !ccd_f) {
        fs_volume_close(vol);
        return NULL;
    }
    UINT64 ccd_sz = 0;
    fs_file_size(ccd_f, &ccd_sz);
    if (ccd_sz == 0 || ccd_sz > 64 * 1024) {
        fs_file_close(ccd_f);
        fs_volume_close(vol);
        return NULL;
    }
    static char ccd_text[64 * 1024 + 1];
    UINTN got = 0;
    if (EFI_ERROR(fs_file_read(ccd_f, 0, ccd_text, (UINTN)ccd_sz, &got)) ||
        got == 0) {
        fs_file_close(ccd_f);
        fs_volume_close(vol);
        return NULL;
    }
    ccd_text[got] = 0;
    fs_file_close(ccd_f);

    cd_track_t parsed[CD_BACKEND_MAX_TRACKS];
    for (UINTN i = 0; i < CD_BACKEND_MAX_TRACKS; i++) {
        parsed[i].number = 0; parsed[i].adr_ctrl = 0;
        parsed[i].start_lba = 0; parsed[i].length_lba = 0; parsed[i].pregap_lba = 0;
    }
    UINT16 raw_size = 0;
    INT32 data_mode = 0;
    int n = parse_ccd(ccd_text, got, parsed, CD_BACKEND_MAX_TRACKS, &raw_size, &data_mode);
    if (n <= 0 || raw_size == 0) {
        serial_printf("  [CD-BE] ccd parse failed: %s\n", ccd_path);
        fs_volume_close(vol);
        return NULL;
    }

    char img_path[FS_NAME_MAX];
    ccd_resolve_img_path(ccd_path, img_path, sizeof(img_path));

    fs_file_t *img_f = NULL;
    if (EFI_ERROR(sidecar_open(vol, img_path, &img_f))) {
        serial_printf("  [CD-BE] ccd img file open failed: %s\n", img_path);
        fs_volume_close(vol);
        return NULL;
    }
    UINT64 img_sz = 0;
    fs_file_size(img_f, &img_sz);
    UINT32 total_frames = (UINT32)(img_sz / raw_size);

    for (int i = 0; i < n; i++) {
        UINT32 next_start = (i + 1 < n) ? parsed[i + 1].start_lba
                                         : total_frames;
        if (next_start <= parsed[i].start_lba) next_start = parsed[i].start_lba;
        parsed[i].length_lba = next_start - parsed[i].start_lba;
    }

    UINTN idx = alloc_backend_slot();
    if (idx >= MAX_CD_BACKENDS) {
        fs_file_close(img_f);
        fs_volume_close(vol);
        return NULL;
    }
    backends[idx].vol             = vol;
    backends[idx].files[0].handle           = img_f;
    backends[idx].files[0].size_sectors     = total_frames;
    backends[idx].files[0].image_start_lba  = 0;
    backends[idx].files[0].raw_sector_size  = raw_size;
    /* §ccd-mode — the data track's [TRACK n] MODE= decides where a sector's 2048 B
     * start in its 2352 B frame: Mode 1 = 16 (sync 12 + header 4), Mode 2 (XA
     * Form 1) = 24 (+ subheader 8).  This was a fixed 16, so a Mode 2 .ccd read
     * 8 bytes off and the guest found no ISO 9660 volume — Windows showed an empty
     * drive (삼국지 조조전, jojo.ccd · MODE=2, 2026-10-31).  No MODE (or audio
     * only) keeps 16.  One file, one offset: a disc mixing Mode 1 and Mode 2 data
     * tracks would need it per track. */
    backends[idx].files[0].data_off          = (data_mode == 2) ? 24 : 16;
    backends[idx].file_count                = 1;

    cd_backend_t *be = &backends[idx].base;
    be->read_sectors     = cue_read_sectors;
    be->read_raw         = cue_read_raw;
    be->is_media_present = cue_is_media_present;
    be->sector_count     = total_frames;
    be->kind_name        = "ccd";
    be->track_count      = (UINT8)n;
    for (int i = 0; i < n; i++) be->tracks[i] = parsed[i];
    sub_attach_sidecar(idx, vol, ccd_path);   /* §cd-subq — the set's .sub */

    serial_printf("  [CD-BE] CCD backend: %s (%d tracks, %d MB raw=%d, data mode %d → offset %d)\n",
                  ccd_path, (INT64)n,
                  (INT64)(img_sz / (1024 * 1024)), (INT64)raw_size,
                  (INT64)data_mode, (INT64)backends[idx].files[0].data_off);
    return be;
}

/* Case-insensitive 3-char extension match: returns TRUE iff `path` ends
 * with ".XYZ" / ".xyz" for the given lowercase trigraph. */
static BOOLEAN path_has_ext3(const char *path, UINTN n,
                             char e0, char e1, char e2)
{
    if (n < 4 || path[n - 4] != '.') return FALSE;
    char c0 = path[n - 3], c1 = path[n - 2], c2 = path[n - 1];
    if (c0 >= 'A' && c0 <= 'Z') c0 = (char)(c0 + 32);
    if (c1 >= 'A' && c1 <= 'Z') c1 = (char)(c1 + 32);
    if (c2 >= 'A' && c2 <= 'Z') c2 = (char)(c2 + 32);
    return c0 == e0 && c1 == e1 && c2 == e2;
}

cd_backend_t *cd_backend_create_for_file(fs_volume_t *vol, const char *path)
{
    if (!path) {
        if (vol) fs_volume_close(vol);
        return NULL;
    }
    UINTN n = 0;
    while (path[n]) n++;
    if (path_has_ext3(path, n, 'c', 'u', 'e')) {
        return cd_backend_create_cue(vol, path);
    }
    if (path_has_ext3(path, n, 'm', 'd', 's')) {
        return cd_backend_create_mds(vol, path);
    }
    if (path_has_ext3(path, n, 'c', 'c', 'd')) {
        return cd_backend_create_ccd(vol, path);
    }
    return cd_backend_create_image(vol, path);
}

/* ================================================================== */
/* Empty-tray backend (topology-declared CD with no media loaded)      */
/* ================================================================== */

static EFI_STATUS empty_read_sectors(cd_backend_t *self, UINT64 lba,
                                     UINTN count, VOID *buf)
{
    (void)self; (void)lba; (void)count; (void)buf;
    return EFI_NO_MEDIA;
}

static BOOLEAN empty_is_media_present(cd_backend_t *self)
{
    (void)self;
    return FALSE;
}

cd_backend_t *cd_backend_create_empty(void)
{
    UINTN idx = alloc_backend_slot();
    if (idx >= MAX_CD_BACKENDS) return NULL;

    cd_backend_t *be = &backends[idx].base;
    be->read_sectors     = empty_read_sectors;
    be->is_media_present = empty_is_media_present;
    be->sector_count     = 0;
    be->track_count      = 0;   /* no media → no tracks reported */
    be->kind_name        = "empty";

    return be;
}

void cd_backend_destroy(cd_backend_t *be)
{
    if (!be) return;
    UINTN idx = ((UINTN)be - (UINTN)&backends[0]) / sizeof(backends[0]);
    if (idx >= MAX_CD_BACKENDS || !backends[idx].in_use) return;
    backend_close_files(idx);
    backends[idx].file_count = 0;
    if (backends[idx].vol)  { fs_volume_close(backends[idx].vol); backends[idx].vol  = NULL; }
    backends[idx].hd     = NULL;
    cdra_invalidate();
    backends[idx].in_use = FALSE;
}

void cd_backend_reset_all(void)
{
    /* Image backends own fs_file/fs_volume handles — release them so
     * the FatFs/lwext4/NTFS handle pools don't leak.  Other backend
     * variants only borrow a host_disk_t pointer. */
    for (UINTN i = 0; i < backend_count; i++) {
        backend_close_files(i);
        backends[i].file_count = 0;
        if (backends[i].vol)  { fs_volume_close(backends[i].vol); backends[i].vol  = NULL; }
        backends[i].hd     = NULL;
        backends[i].in_use = FALSE;
    }
    backend_count = 0;
}
