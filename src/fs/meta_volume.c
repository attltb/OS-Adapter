/*
 * fs/meta_volume.c — fs_volume backend that surfaces the booted instance's
 * OS Adapter metadata partition through the same interface as FAT/ext/
 * NTFS volumes.  Forwards every call to the singleton meta_* API
 * (which already mounted META at boot via meta_mount).
 *
 * Why a separate backend instead of just routing META through fs_fat:
 * the FatFs pdrv slot 0 is reserved for the live META mount and a
 * second mount of the same partition would conflict.  Wrapping the
 * already-open singleton avoids that.
 *
 * Why expose META at all when the picker hides it: install scenarios
 * that bundle FreeDOS write the install ISO under /freedos/...  on
 * META and seed topology.cd[i].image with `meta:/freedos/...`.  The
 * ref resolver needs a way to open that path through the unified
 * fs_volume interface.
 *
 * Directory iteration forwards to the singleton meta_opendir/readdir so
 * the picker can browse META (now a public partition, hidden=FALSE) the
 * same way it browses FAT/ext/NTFS volumes.
 */

#include "internal.h"
#include <stdio.h>
#include "meta.h"
#include "tools/serial.h"

/* The disk pool volume (partition_idx 1 · no host disk — volume.c) reaches its folder
 * through the META_POOL_PREFIX override; the machine folder's paths go as they are. */
static const char *vpath(const fs_volume_t *v, const char *path, char *buf, size_t cap)
{
    if (!v || v->hd || v->partition_idx != 1) return path;
    snprintf(buf, cap, "%s%s", META_POOL_PREFIX, (path && path[0] == '/' && path[1]) ? path : "");
    return buf;
}

EFI_STATUS fs_meta_open(fs_volume_t *v)
{
    /* META is already mounted singleton-wide; per-volume open is a no-op
     * other than asserting that the mount actually happened. */
    if (!meta_is_mounted()) return EFI_NOT_READY;
    (void)v;
    return EFI_SUCCESS;
}

void fs_meta_close(fs_volume_t *v) { (void)v; }

/* ------------------------------------------------------------------ */
/* Directory ops — forward to the singleton meta_opendir/readdir         */
/* ------------------------------------------------------------------ */

EFI_STATUS fs_meta_dir_open(fs_dir_t *d, const char *path)
{
    if (!meta_is_mounted()) return EFI_NOT_READY;

    meta_dir_t *md = NULL;
    char pb[600];
    EFI_STATUS s = meta_opendir(vpath(d->v, path, pb, sizeof pb), &md);
    if (EFI_ERROR(s)) return s;

    d->u.meta.handle = md;
    return EFI_SUCCESS;
}

EFI_STATUS fs_meta_dir_read(fs_dir_t *d, fs_dirent_t *out)
{
    if (!d->u.meta.handle) return EFI_NOT_READY;

    meta_dirent_t e;
    BOOLEAN eof = FALSE;
    EFI_STATUS s = meta_readdir(d->u.meta.handle, &e, &eof);
    if (EFI_ERROR(s)) return s;
    if (eof) return EFI_NOT_FOUND;   /* end-of-directory (fs_volume convention) */

    UINTN i = 0;
    while (e.name[i] && i + 1 < FS_NAME_MAX) { out->name[i] = e.name[i]; i++; }
    out->name[i]    = 0;
    out->is_dir     = e.is_dir;
    out->size_bytes = e.is_dir ? 0 : e.size;
    return EFI_SUCCESS;
}

void fs_meta_dir_close(fs_dir_t *d)
{
    if (d->u.meta.handle) {
        meta_closedir(d->u.meta.handle);
        d->u.meta.handle = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* File ops                                                            */
/* ------------------------------------------------------------------ */

EFI_STATUS fs_meta_file_open(fs_file_t *f, const char *path)
{
    if (!meta_is_mounted()) return EFI_NOT_READY;

    meta_file_t *mf = NULL;
    char pb[600];
    EFI_STATUS s = meta_open(vpath(f->v, path, pb, sizeof pb), META_MODE_READ, &mf);
    if (EFI_ERROR(s)) return s;

    f->u.meta.handle = mf;
    return EFI_SUCCESS;
}

EFI_STATUS fs_meta_file_size(fs_file_t *f, UINT64 *out)
{
    if (!f->u.meta.handle) return EFI_NOT_READY;
    *out = meta_size(f->u.meta.handle);
    return EFI_SUCCESS;
}

EFI_STATUS fs_meta_file_read(fs_file_t *f, UINT64 offset, void *buf,
                             UINTN len, UINTN *bytes_read)
{
    if (!f->u.meta.handle) return EFI_NOT_READY;

    EFI_STATUS s = meta_seek(f->u.meta.handle, offset);
    if (EFI_ERROR(s)) {
        if (bytes_read) *bytes_read = 0;
        return s;
    }
    UINTN got = 0;
    s = meta_read(f->u.meta.handle, buf, len, &got);
    if (bytes_read) *bytes_read = got;
    return s;
}

void fs_meta_file_close(fs_file_t *f)
{
    if (f->u.meta.handle) {
        meta_close(f->u.meta.handle);
        f->u.meta.handle = NULL;
    }
}
