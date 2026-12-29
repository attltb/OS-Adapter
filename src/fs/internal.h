/*
 * Internal layouts shared between fs/volume.c (the dispatcher) and the
 * per-backend implementations (fs_fat.c, fs_ext.c, fs_ntfs.c).
 *
 * Not exposed in fs/volume.h — public API only sees opaque handles.
 */

#ifndef FS_INTERNAL_H
#define FS_INTERNAL_H

#include <efi.h>
#include "volume.h"
#include "tools/host_disk.h"

/* Forward decl — fs_meta backend stores meta_file_t / meta_dir_t handles
 * internally but the dispatcher header doesn't need the full types. */
typedef struct meta_file meta_file_t;
typedef struct meta_dir  meta_dir_t;

/* Per-volume state.  Tagged by `type`; the union picks the active
 * backend.  Memory comes from a static pool in fs/volume.c. */
struct fs_volume {
    fs_type_t       type;
    BOOLEAN         in_use;
    /* Originating partition — kept here so backends and the picker UI
     * can refer back without re-scanning.  Pulls double duty as the
     * stable identifier (host_disk_idx + partition_idx). */
    host_disk_t    *hd;
    UINT8           host_disk_idx;
    UINT8           partition_idx;
    UINT64          lba_offset;
    UINT64          size_bytes;
    char            label[FS_LABEL_MAX];
    BOOLEAN         writable;   /* opened for write-back (image medium) vs the
                                 * picker's read-only browse default */
    char            devpath[64];  /* §box-picker: a host partition by its /dev node (no host_disk —
                                   * the box runs as the user and opens no disk); "" otherwise */
    const char     *folder;     /* §folder-vol: a library disk's source folder standing in for its image —
                                 * fs/posix.c browses it as the mount (fs/volume.c scan_folder_volumes) */
    BOOLEAN         overlay;    /* write-back was asked for on a media_discard disk: the
                                 * volume stays read-only and image_disk takes the
                                 * writes into a per-run overlay (fs_volume_wants_overlay) */

    union {
        /* FAT/ext/NTFS all run through the kernel-mount backend (fs/posix.c),
         * which keeps its per-handle state in a static pool indexed by `slot`
         * — so every non-META type uses this same shape. */
        struct { UINT8 slot; } ext;
        struct { UINT8 slot; } ntfs;
        /* META — no per-volume state; fs_meta backend forwards every
         * call to the singleton meta_* API.  Field present to keep the
         * union non-empty under FS_TYPE_META. */
        struct { UINT8 dummy; } meta;
    } u;
};

struct fs_dir {
    BOOLEAN     in_use;
    fs_volume_t *v;
    union {
        struct { UINT8 slot; } ext;
        struct { UINT8 slot; } ntfs;
        /* META — fs_meta forwards to the singleton meta_opendir, which hands
         * back an opaque directory handle (single-slot pool in meta.c). */
        struct { meta_dir_t *handle; } meta;
    } u;
};

struct fs_file {
    BOOLEAN     in_use;
    fs_volume_t *v;
    union {
        struct { UINT8 slot; } ext;
        struct { UINT8 slot; } ntfs;
        struct { meta_file_t *handle; } meta;
    } u;
};

/* ================================================================== */
/* Backend interfaces — one set per fs_type_t                          */
/* ================================================================== */

/* FAT — fs_fat.c.  probe() returns FS_TYPE_FAT on match (and fills
 * label_out / size_bytes_out), FS_TYPE_UNKNOWN otherwise. */
fs_type_t  fs_fat_probe (host_disk_t *hd, UINT64 lba_offset,
                         char *label_out, UINT64 *size_bytes_out);
EFI_STATUS fs_fat_open  (fs_volume_t *v);
void       fs_fat_close (fs_volume_t *v);

EFI_STATUS fs_fat_dir_open (fs_dir_t *d, const char *path);
EFI_STATUS fs_fat_dir_read (fs_dir_t *d, fs_dirent_t *out);
void       fs_fat_dir_close(fs_dir_t *d);

EFI_STATUS fs_fat_file_open (fs_file_t *f, const char *path);
EFI_STATUS fs_fat_file_size (fs_file_t *f, UINT64 *out);
EFI_STATUS fs_fat_file_read (fs_file_t *f, UINT64 offset, void *buf,
                             UINTN len, UINTN *bytes_read);
EFI_STATUS fs_fat_file_write(fs_file_t *f, UINT64 offset, const void *buf,
                             UINTN len, UINTN *bytes_written);
void       fs_fat_file_close(fs_file_t *f);

/* ext — pivot: kernel-mounted, ops served by fs/posix.c. */
fs_type_t  fs_ext_probe (host_disk_t *hd, UINT64 lba_offset,
                         char *label_out, UINT64 *size_bytes_out);
EFI_STATUS fs_ext_open  (fs_volume_t *v);
void       fs_ext_close (fs_volume_t *v);

EFI_STATUS fs_ext_dir_open (fs_dir_t *d, const char *path);
EFI_STATUS fs_ext_dir_read (fs_dir_t *d, fs_dirent_t *out);
void       fs_ext_dir_close(fs_dir_t *d);

EFI_STATUS fs_ext_file_open (fs_file_t *f, const char *path);
EFI_STATUS fs_ext_file_size (fs_file_t *f, UINT64 *out);
EFI_STATUS fs_ext_file_read (fs_file_t *f, UINT64 offset, void *buf,
                             UINTN len, UINTN *bytes_read);
EFI_STATUS fs_ext_file_write(fs_file_t *f, UINT64 offset, const void *buf,
                             UINTN len, UINTN *bytes_written);
void       fs_ext_file_close(fs_file_t *f);

/* ntfs — pivot: kernel-mounted (ntfs3), ops served by fs/posix.c. */
fs_type_t  fs_ntfs_probe(host_disk_t *hd, UINT64 lba_offset,
                         char *label_out, UINT64 *size_bytes_out);
EFI_STATUS fs_ntfs_open  (fs_volume_t *v);
void       fs_ntfs_close (fs_volume_t *v);

EFI_STATUS fs_ntfs_dir_open (fs_dir_t *d, const char *path);
EFI_STATUS fs_ntfs_dir_read (fs_dir_t *d, fs_dirent_t *out);
void       fs_ntfs_dir_close(fs_dir_t *d);

EFI_STATUS fs_ntfs_file_open (fs_file_t *f, const char *path);
EFI_STATUS fs_ntfs_file_size (fs_file_t *f, UINT64 *out);
EFI_STATUS fs_ntfs_file_read (fs_file_t *f, UINT64 offset, void *buf,
                              UINTN len, UINTN *bytes_read);
EFI_STATUS fs_ntfs_file_write(fs_file_t *f, UINT64 offset, const void *buf,
                              UINTN len, UINTN *bytes_written);
void       fs_ntfs_file_close(fs_file_t *f);

/* META — fs/meta_volume.c.  Wraps the singleton meta_* API so refs that point
 * at the booted instance's metadata partition can be resolved through
 * the unified fs_volume interface.  No probe — the caller (scan_gpt_disk)
 * recognizes META by GPT type GUID and adds it directly.  Dir iteration
 * is unsupported (picker hides META; only file open/read are exercised). */
EFI_STATUS fs_meta_open  (fs_volume_t *v);
void       fs_meta_close (fs_volume_t *v);

EFI_STATUS fs_meta_dir_open (fs_dir_t *d, const char *path);
EFI_STATUS fs_meta_dir_read (fs_dir_t *d, fs_dirent_t *out);
void       fs_meta_dir_close(fs_dir_t *d);

EFI_STATUS fs_meta_file_open (fs_file_t *f, const char *path);
EFI_STATUS fs_meta_file_size (fs_file_t *f, UINT64 *out);
EFI_STATUS fs_meta_file_read (fs_file_t *f, UINT64 offset, void *buf,
                              UINTN len, UINTN *bytes_read);
void       fs_meta_file_close(fs_file_t *f);

#endif /* FS_INTERNAL_H */
