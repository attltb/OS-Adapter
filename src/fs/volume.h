/*
 * Generic file system volume API.
 *
 * Abstraction over the host's accessible file systems (FAT today; ext4
 * and NTFS in later stages).  Used by the Setup file picker to browse
 * for image files (Floppy / CD-ROM media) without coupling the picker
 * UI to any specific FS implementation.
 *
 * Volume scope (matches docs/host/DESIGN-HYPERVISOR-UI.md §파일 선택기):
 *   - Every host disk's data partitions (GPT or MBR) where the FS type
 *     is recognized.
 *   - The ESP itself (a FAT partition on the boot disk).
 *   - USB sticks formatted as FAT (or, later, ext4 / NTFS).
 *
 * Excluded:
 *   - Another install's OS Adapter metadata partition (ours is enrolled).
 *   - Our Data partition (the guest disk images) and the guest image disks
 *     themselves (docs/platform/DESIGN-GUEST-DISK.md).
 *
 * Encoding: paths are NUL-terminated bytes.  ASCII / 8.3 today.
 * Path separator is '/' on the API; backends translate as needed.
 *
 * Concurrency: single-threaded.  Open volumes/dirs/files are independent
 * but each backend may impose its own simultaneous-open limits (FAT:
 * one mount per pdrv slot, max FF_VOLUMES-1 concurrent).
 */

#ifndef FS_VOLUME_H
#define FS_VOLUME_H

#include <efi.h>

typedef enum {
    FS_TYPE_UNKNOWN = 0,
    FS_TYPE_FAT,           /* FAT12 / FAT16 / FAT32 (FatFs) */
    FS_TYPE_NTFS,          /* Stage 3 — probe-only stub today */
    FS_TYPE_EXT,           /* ext2 / ext3 / ext4 — stage 2 stub today */
    FS_TYPE_META,          /* OS Adapter metadata FAT — wraps existing meta_* */
} fs_type_t;

#define FS_LABEL_MAX     32
#define FS_NAME_MAX     256

typedef struct {
    fs_type_t  type;
    UINT64     size_bytes;          /* partition size in bytes */
    char       label[FS_LABEL_MAX]; /* volume label, may be empty */
    /* Stable identifier for UI ordering — survives across boots only as
     * long as the host disk topology is unchanged.  Caller treats as
     * opaque other than display ordering. */
    UINT8      host_disk_idx;       /* index into host_disk_get() list */
    UINT8      partition_idx;       /* 0-based within that disk */
    /* TRUE = volume is enumerated for ref resolution but should not be
     * shown in the picker dropdown.  Today only the booted instance's
     * META partition sets this — automatic image loaders (FreeDOS bundle
     * etc.) need to resolve refs that point at META, but the user must
     * not be invited to browse it. */
    BOOLEAN    hidden;
    /* TRUE = shown in the picker but dimmed and not selectable — the disk is
     * currently handed to the guest as a raw whole-disk passthrough, so
     * mounting its FS would coexist with the guest writing the same sectors. */
    BOOLEAN    disabled;
    /* Display hints filled by the backend probe — bus type and disk
     * model are useful for the volume dropdown ("USB - KINGSTON"). */
    char       disk_model[40];
    char       bus[6];              /* §box-picker: «USB » · «NVMe» · «Disk» — no host_disk behind the volume */
} fs_volume_info_t;

typedef struct {
    char    name[FS_NAME_MAX];
    UINT64  size_bytes;             /* 0 for directories */
    BOOLEAN is_dir;
} fs_dirent_t;

/* Opaque handles — backends know their own layouts. */
typedef struct fs_volume  fs_volume_t;
typedef struct fs_dir     fs_dir_t;
typedef struct fs_file    fs_file_t;

/* ================================================================== */
/* Lifecycle / enumeration                                             */
/* ================================================================== */

/* Scan all host disks, parse partition tables, probe FS type per
 * partition, and build the volume list.  Idempotent — call once at
 * boot after host_disk_detect_all().  Subsequent calls re-scan from
 * scratch (no caching).  Excluded partitions (OS Adapter metadata /
 * instance data) never enter the list. */
EFI_STATUS fs_volume_init(void);

/* Hot-plug: scan a single host_disk's partition table and add any
 * recognized FAT/ext4/NTFS volumes to the enumeration.  Used by the
 * USB hot-plug cascade so a stick plugged in mid-session shows up in
 * the picker without a reboot.  Already-enumerated host disks are
 * left alone. */
struct host_disk_t_tag;
EFI_STATUS fs_volume_attach_disk(struct host_disk_t_tag *hd);

/* Symmetric inverse of fs_volume_attach_disk — releases every enum
 * slot bound to `hd`.  Mounted handles outlive the detach (the picker
 * may still be reading from them); they fail naturally on the next
 * read once the host_disk goes away.  Slots become reusable for the
 * next attach. */
void fs_volume_detach_disk(struct host_disk_t_tag *hd);

UINTN      fs_volume_count(void);
EFI_STATUS fs_volume_get_info(UINTN idx, fs_volume_info_t *out);

/* Visible subset — same enumeration with `hidden` entries skipped.  The
 * Setup picker iterates this view so the user never sees META.  The
 * returned `*out_real_idx` is the index into the full list (use it with
 * fs_volume_open / fs_volume_get_info / fs_volume_format_ref). */
UINTN      fs_volume_visible_count(void);
EFI_STATUS fs_volume_get_visible(UINTN visible_idx, UINTN *out_real_idx,
                                 fs_volume_info_t *out);

/* Open a volume by enumeration index.  Returned handle is owned by the
 * caller and must be closed.  Backends with simultaneous-mount limits
 * may return EFI_OUT_OF_RESOURCES if too many volumes are already open. */
EFI_STATUS fs_volume_open (UINTN idx, fs_volume_t **out);
void       fs_volume_close(fs_volume_t *v);

/* ================================================================== */
/* Directory iteration                                                 */
/* ================================================================== */

/* path is absolute from volume root, with '/' separators.  "/" lists
 * the root.  Returns EFI_NOT_FOUND if the directory does not exist. */
EFI_STATUS fs_dir_open (fs_volume_t *v, const char *path, fs_dir_t **out);

/* Read the next entry.  Returns EFI_NOT_FOUND when the directory ends.
 * "." and ".." are filtered out by backends; caller sees only real
 * entries.  *out is overwritten on each call. */
EFI_STATUS fs_dir_read (fs_dir_t *d, fs_dirent_t *out);

void       fs_dir_close(fs_dir_t *d);

/* ================================================================== */
/* File read                                                           */
/* ================================================================== */

EFI_STATUS fs_file_open (fs_volume_t *v, const char *path, fs_file_t **out);
EFI_STATUS fs_file_size (fs_file_t *f, UINT64 *out);

/* Read up to `len` bytes from `offset`.  *bytes_read may be < len at
 * end of file (and return EFI_SUCCESS); EFI_NOT_FOUND if offset is
 * past the file end. */
EFI_STATUS fs_file_read (fs_file_t *f, UINT64 offset, void *buf,
                         UINTN len, UINTN *bytes_read);

/* Write `len` bytes at `offset`.  Only valid on a volume opened writable (see
 * fs_volume_open_by_ref's `writable`); returns EFI_WRITE_PROTECTED otherwise.
 * *bytes_written may be < len on a short write, which returns EFI_VOLUME_FULL. */
EFI_STATUS fs_file_write(fs_file_t *f, UINT64 offset, const void *buf,
                         UINTN len, UINTN *bytes_written);

void       fs_file_close(fs_file_t *f);

/* Was this volume opened for write-back?  image_disk uses it to publish the
 * medium's write-protect state to the guest. */
BOOLEAN    fs_volume_is_writable(fs_volume_t *v);
/* TRUE when write-back was asked for on a picker-only library disk (host_disk_t
 * .media_discard): the volume is read-only and the caller (image_disk) must take the
 * guest's writes into a per-run overlay instead of the image on the disk. */
BOOLEAN    fs_volume_wants_overlay(fs_volume_t *v);
const char *fs_volume_label(fs_volume_t *v);

/* ================================================================== */
/* Volume reference encode / open                                      */
/* ================================================================== */

/* Build a volume-ref text describing volume `idx` plus `path` (a path
 * inside that volume's filesystem) into `out`.  Used by the Setup
 * picker to persist a user choice in topology.fdd/cd[].image.
 *
 * Output forms (matches fs/volume_ref.h syntax):
 *   meta:<path>                       — volume is the booted instance's META
 *   gpt:<part-guid>:<path>            — GPT partition
 *   mbr:<disk-sig8>/<part-idx>:<path> — MBR partition
 *
 * Returns EFI_BUFFER_TOO_SMALL if `out_sz` cannot hold the string. */
EFI_STATUS fs_volume_format_ref(UINTN idx, const char *path,
                                char *out, UINTN out_sz);

/* Open the volume that `ref_text` resolves to and decompose into
 * (volume_handle, path).  `ref_text` is a buffer that volume_ref_parse
 * may modify in place; callers typically pass a copy of
 * topology.fdd[i].image.
 *
 * On success, *out_vol must be closed by the caller.  *out_path points
 * into `ref_text` (alongside parser scratch memory) and is valid only
 * for as long as `ref_text` lives.
 *
 * Returns EFI_NOT_FOUND if no enumerated volume matches the ref.  Use
 * this rather than re-implementing matching in callers.
 *
 * `writable` opens the volume (and its on-demand kernel mount) read/write so a
 * guest image medium can be written back; pass FALSE for read-only media (CD)
 * and pure probes.  The picker's browse path uses fs_volume_open (always RO)
 * instead, so a mere browse never mounts an external disk writable. */
/* A volume reference as a host filesystem path (kept mounted for the run) —
 * for POSIX-style loaders such as the ROM files.  volume.c. */
EFI_STATUS fs_ref_host_path(const char *ref, char *out, UINTN cap);
/* Where an open volume is in the host filesystem (its mount · the machine folder for
 * META) — what fs_ref_host_path joins the path to, without opening another handle. */
const char *fs_volume_host_root(fs_volume_t *v);
/* Same, with the volume mounted read/write when `writable` (a hard disk image on
 * another volume — DESIGN-INSTALL-LAYOUT.md §참조 꼴).  `pool:/…` = the disk pool. */
EFI_STATUS fs_ref_host_path_rw(const char *ref, char *out, UINTN cap, BOOLEAN writable);

EFI_STATUS fs_volume_open_by_ref(char *ref_text,
                                 fs_volume_t **out_vol,
                                 const char **out_path,
                                 BOOLEAN writable);

/* Same matching as _open_by_ref but no mount — returns only the real
 * enum index and the in-buffer path pointer.  Used by the Setup picker
 * to seed its initial volume + path from a persisted ref without
 * paying for a transient mount.  Idempotent: caller can immediately
 * call fs_volume_open(real_idx) afterwards. */
EFI_STATUS fs_volume_resolve_ref(char *ref_text,
                                 UINTN *out_real_idx,
                                 const char **out_path);

#endif /* FS_VOLUME_H */
