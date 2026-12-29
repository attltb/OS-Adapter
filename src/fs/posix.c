/*
 * fs/posix.c — kernel-mount FS backend for the Setup file picker
 * (DESIGN-LINUX-KVM-PIVOT §5.1 fs_volume FS-read TRANSFORM).
 *
 * fs/volume.c (the picker policy/enumeration/ref encoding) is KEEP: it scans
 * host_disk partition tables (now ALL kernel disks, via host/disk_enum.c),
 * applies the same exclusions, and dispatches FS ops by fs_type_t to the per-type
 * backend declared in fs/internal.h.  On bare metal that backend is our own
 * fs_fat/fs_ext/fs_ntfs readers; on the Linux/KVM pivot the KERNEL mounts those
 * filesystems, so this file provides the fs_fat/ext/ntfs ops as ONE uniform POSIX
 * backend over the kernel mount — find the partition's mountpoint, then opendir/
 * readdir/open/pread.  The probe just asks "is this partition kernel-mounted, and
 * as what fstype?" (a partition the kernel didn't mount isn't browsable).  The
 * GPT GUID ref stays in fs/volume.c, so refs are bare-metal-compatible.
 *
 * Per-handle state lives in small static pools indexed through the (otherwise
 * unused on the pivot) u.ext.slot field of each handle — so no fs/internal.h edit
 * and no FatFs/POSIX `DIR` clash (the POSIX syscalls are isolated in
 * fs/posix_host.c).  fs_meta (the booted instance's metadata FAT) stays our own
 * reader (meta_* over host_blockdev); only fat/ext/ntfs move to the kernel.
 *
 * Linux-hosted: excluded from the freestanding EFI build.
 */
#include "fs/internal.h"
#include "posix_host.h"
#include "tools/host_disk.h"

#include <stdio.h>
#include <string.h>
#include <limits.h>

#define PXP_MAX_VOL  16
#define PXP_MAX_DIR  16
#define PXP_MAX_FILE 128   /* = volume.c MAX_OPEN_FILES — a per-track multi-bin CD keeps all its files open */

static char    vol_mp    [PXP_MAX_VOL][PATH_MAX];
static BOOLEAN vol_used  [PXP_MAX_VOL];
static BOOLEAN vol_od    [PXP_MAX_VOL];   /* this handle mounted the vol on demand */
static void   *dir_h     [PXP_MAX_DIR];
static char    dir_parent[PXP_MAX_DIR][PATH_MAX];
static BOOLEAN dir_used  [PXP_MAX_DIR];
static BOOLEAN dir_hide__[PXP_MAX_DIR];   /* §folder-vol root: the «__*» materials are not on the disk */
static int     file_fd   [PXP_MAX_FILE];
static BOOLEAN file_used [PXP_MAX_FILE];

static int alloc_slot(BOOLEAN *used, int n)
{
    for (int i = 0; i < n; i++) if (!used[i]) { used[i] = TRUE; return i; }
    return -1;
}

static fs_type_t fstype_to_fs(const char *fst)
{
    if (!strncmp(fst, "vfat", 4) || !strcmp(fst, "msdos") || !strcmp(fst, "exfat"))
        return FS_TYPE_FAT;
    if (!strncmp(fst, "ext", 3))                    return FS_TYPE_EXT;
    if (!strncmp(fst, "ntfs", 4) || !strcmp(fst, "ntfs3")) return FS_TYPE_NTFS;
    return FS_TYPE_UNKNOWN;
}

/* Probe = "what filesystem + label does this partition carry?".  fs/volume.c
 * calls the per-type probes in turn; each returns its own type only on a match.
 * Identification is via libblkid on the raw partition region, so it works
 * whether or not the partition is kernel-mounted and on whatever FS a bare-metal
 * external disk carries (NTFS/exFAT/ext/FAT/…) — the same source Thunar/Windows
 * read.  (Browsing still requires a mount; see posix_open.) */
static fs_type_t posix_probe(host_disk_t *hd, UINT64 lba, char *label, UINT64 *size)
{
    if (label) label[0] = 0;
    if (size)  *size = 0;
    const char *dp = host_disk_blockdev_path(hd);
    if (!dp) return FS_TYPE_UNKNOWN;

    char lbl[FS_LABEL_MAX], type[32];
    if (pxh_probe_id(dp, (unsigned long long)lba, lbl, sizeof lbl, type, sizeof type) != 0)
        return FS_TYPE_UNKNOWN;
    if (label) {
        UINTN i = 0;
        for (; lbl[i] && i + 1 < FS_LABEL_MAX; i++) label[i] = lbl[i];
        label[i] = 0;
    }
    return fstype_to_fs(type);
}

fs_type_t fs_fat_probe (host_disk_t *hd, UINT64 lba, char *l, UINT64 *s)
{ return posix_probe(hd, lba, l, s) == FS_TYPE_FAT  ? FS_TYPE_FAT  : FS_TYPE_UNKNOWN; }
fs_type_t fs_ext_probe (host_disk_t *hd, UINT64 lba, char *l, UINT64 *s)
{ return posix_probe(hd, lba, l, s) == FS_TYPE_EXT  ? FS_TYPE_EXT  : FS_TYPE_UNKNOWN; }
fs_type_t fs_ntfs_probe(host_disk_t *hd, UINT64 lba, char *l, UINT64 *s)
{ return posix_probe(hd, lba, l, s) == FS_TYPE_NTFS ? FS_TYPE_NTFS : FS_TYPE_UNKNOWN; }

/* -------------------------------- volume -------------------------------- */
/* §box-picker — a host partition the box reaches by its /dev node (fs/volume.c scan_udev_volumes): its mount,
 * or udisks mounts it as the user (the file manager's way — an internal disk may ask for the password). */
/* Mounts the box made itself (devpath · open count): undone when the last user closes — a Windows
 * partition, say, is not left mounted because a Picker looked inside it.  Mounts it found are left alone. */
#define BOX_OWN_MAX 16
static struct { char dev[64]; int refs; } box_own[BOX_OWN_MAX];

static int box_mount_of(const char *dev, char *out, size_t cap, int *owned)
{
    *owned = 0;
    for (int i = 0; i < BOX_OWN_MAX; i++)
        if (box_own[i].refs > 0 && !strcmp(box_own[i].dev, dev) && pxh_mount_of(dev, out, cap) == 0)
            { box_own[i].refs++; *owned = 1; return 0; }
    if (pxh_mount_of(dev, out, cap) == 0) return 0;
    char cmd[300];
    snprintf(cmd, sizeof cmd, "LC_ALL=C udisksctl mount -b '%s' 2>&1", dev);
    FILE *f = popen(cmd, "r");
    char l[600] = "";
    if (f) { if (!fgets(l, sizeof l, f)) l[0] = 0; pclose(f); }
    l[strcspn(l, "\n")] = 0;
    fprintf(stderr, "[box-picker] udisksctl mount %s: %s\n", dev, l);
    if (pxh_mount_of(dev, out, cap) != 0) return -1;
    for (int i = 0; i < BOX_OWN_MAX; i++)
        if (box_own[i].refs <= 0) { snprintf(box_own[i].dev, sizeof box_own[i].dev, "%s", dev); box_own[i].refs = 1; *owned = 1; break; }
    return 0;
}

static void box_release(const char *dev)
{
    for (int i = 0; i < BOX_OWN_MAX; i++) {
        if (box_own[i].refs <= 0 || strcmp(box_own[i].dev, dev)) continue;
        if (--box_own[i].refs > 0) return;
        char cmd[300];
        snprintf(cmd, sizeof cmd, "LC_ALL=C udisksctl unmount -b '%s' 2>&1", dev);
        FILE *f = popen(cmd, "r");
        char l[600] = "";
        if (f) { if (!fgets(l, sizeof l, f)) l[0] = 0; pclose(f); }
        l[strcspn(l, "\n")] = 0;
        fprintf(stderr, "[box-picker] udisksctl unmount %s: %s\n", dev, l);
        return;
    }
}
static BOOLEAN vol_boxown[PXP_MAX_VOL];

/* The machine goes (reset's re-exec · power off): what the box mounted goes with it. */
void fs_box_release_all(void)
{
    for (int i = 0; i < BOX_OWN_MAX; i++)
        if (box_own[i].refs > 0) { box_own[i].refs = 1; box_release(box_own[i].dev); }
}

static EFI_STATUS posix_open(fs_volume_t *v)
{
    if (v->folder) {                                   /* §folder-vol: the folder is the mount */
        int slot = alloc_slot(vol_used, PXP_MAX_VOL);
        if (slot < 0) return EFI_OUT_OF_RESOURCES;
        snprintf(vol_mp[slot], sizeof vol_mp[slot], "%s", v->folder);
        vol_od[slot] = FALSE;
        vol_boxown[slot] = FALSE;
        v->u.ext.slot = (UINT8)slot;
        return EFI_SUCCESS;
    }
    if (v->devpath[0]) {
        int slot = alloc_slot(vol_used, PXP_MAX_VOL);
        if (slot < 0) return EFI_OUT_OF_RESOURCES;
        int owned = 0;
        if (box_mount_of(v->devpath, vol_mp[slot], sizeof vol_mp[slot], &owned) != 0) { vol_used[slot] = FALSE; return EFI_NOT_FOUND; }
        vol_od[slot] = FALSE;
        vol_boxown[slot] = owned != 0;                 /* ours: unmounted again on the last close */
        v->u.ext.slot = (UINT8)slot;
        return EFI_SUCCESS;
    }
    const char *dp = host_disk_blockdev_path(v->hd);
    if (!dp) return EFI_DEVICE_ERROR;
    char mp[PATH_MAX];
    /* Always route through the on-demand mount manager.  It shares or adopts an
     * existing mount (kernel/desktop auto-mount, or a mount a prior ref already
     * made — e.g. the picker browsing this same partition RO), ref-counts it,
     * and — the load-bearing part here — upgrades an RO mount to RW when THIS
     * volume needs write-back.  Going straight to a "found it in /proc/mounts"
     * fast path instead would reuse the browse's RO mount as-is, and the guest
     * image's O_RDWR open would then fail with EROFS ("Live insert failed"). */
    if (pxh_partition_acquire(dp, (unsigned long long)v->lba_offset, mp, sizeof mp,
                              v->writable ? 1 : 0) != 0)
        return EFI_NOT_FOUND;
    int slot = alloc_slot(vol_used, PXP_MAX_VOL);
    if (slot < 0) {
        pxh_partition_release(dp, (unsigned long long)v->lba_offset);
        return EFI_OUT_OF_RESOURCES;
    }
    snprintf(vol_mp[slot], sizeof vol_mp[slot], "%s", mp);
    vol_od[slot] = TRUE;   /* ref-counted through pxh_partition_release on close */
    v->u.ext.slot = (UINT8)slot;
    return EFI_SUCCESS;
}
static void posix_close(fs_volume_t *v)
{
    int s = v->u.ext.slot;
    vol_used[s] = FALSE;
    if (vol_boxown[s]) { vol_boxown[s] = FALSE; box_release(v->devpath); }
    if (vol_od[s]) {
        const char *dp = host_disk_blockdev_path(v->hd);
        if (dp) pxh_partition_release(dp, (unsigned long long)v->lba_offset);
        vol_od[s] = FALSE;
    }
}

/* The kernel mountpoint behind an open posix-backed volume (fs_ref_host_path). */
const char *fs_posix_mountpoint(fs_volume_t *v) { return vol_mp[v->u.ext.slot]; }

/* Build the host path = mountpoint + volume-relative path ("/" = root). */
static void host_path(char *out, size_t cap, const char *mp, const char *path)
{
    if (!path || !path[0] || (path[0] == '/' && !path[1])) snprintf(out, cap, "%s", mp);
    else snprintf(out, cap, "%s%s%s", mp, path[0] == '/' ? "" : "/", path);
}

/* --------------------------------- dir ---------------------------------- */
static EFI_STATUS posix_dir_open(fs_dir_t *d, const char *path)
{
    char host[PATH_MAX];
    host_path(host, sizeof host, vol_mp[d->v->u.ext.slot], path);
    void *h = pxh_opendir(host);
    if (!h) return EFI_NOT_FOUND;
    int slot = alloc_slot(dir_used, PXP_MAX_DIR);
    if (slot < 0) { pxh_closedir(h); return EFI_OUT_OF_RESOURCES; }
    dir_h[slot] = h;
    snprintf(dir_parent[slot], sizeof dir_parent[slot], "%s", host);
    dir_hide__[slot] = d->v->folder && (!path || !path[0] || (path[0] == '/' && !path[1]));
    d->u.ext.slot = (UINT8)slot;
    return EFI_SUCCESS;
}
static EFI_STATUS posix_dir_read(fs_dir_t *d, fs_dirent_t *out)
{
    int s = d->u.ext.slot;
    char name[FS_NAME_MAX]; int is_dir = 0; unsigned long long sz = 0;
    do {
        if (!pxh_readdir(dir_h[s], dir_parent[s], name, sizeof name, &is_dir, &sz))
            return EFI_NOT_FOUND;
    } while (dir_hide__[s] && name[0] == '_' && name[1] == '_');
    snprintf(out->name, sizeof out->name, "%s", name);
    out->is_dir     = is_dir ? TRUE : FALSE;
    out->size_bytes = is_dir ? 0 : sz;
    return EFI_SUCCESS;
}
static void posix_dir_close(fs_dir_t *d)
{
    int s = d->u.ext.slot;
    pxh_closedir(dir_h[s]); dir_h[s] = 0; dir_used[s] = FALSE;
}

/* --------------------------------- file --------------------------------- */
static EFI_STATUS posix_file_open(fs_file_t *f, const char *path)
{
    char host[PATH_MAX];
    host_path(host, sizeof host, vol_mp[f->v->u.ext.slot], path);
    int fd = pxh_open(host, f->v->writable ? 1 : 0);
    if (fd < 0) return EFI_NOT_FOUND;
    int slot = alloc_slot(file_used, PXP_MAX_FILE);
    if (slot < 0) { pxh_close(fd); return EFI_OUT_OF_RESOURCES; }
    file_fd[slot] = fd;
    f->u.ext.slot = (UINT8)slot;
    return EFI_SUCCESS;
}
static EFI_STATUS posix_file_size(fs_file_t *f, UINT64 *out)
{
    long long s = pxh_size(file_fd[f->u.ext.slot]);
    if (s < 0) return EFI_DEVICE_ERROR;
    *out = (UINT64)s;
    return EFI_SUCCESS;
}
static EFI_STATUS posix_file_read(fs_file_t *f, UINT64 off, void *buf, UINTN len, UINTN *br)
{
    long r = pxh_pread(file_fd[f->u.ext.slot], buf, (unsigned long)len, (unsigned long long)off);
    if (r < 0) return EFI_DEVICE_ERROR;
    if (br) *br = (UINTN)r;
    if (r == 0 && len > 0) return EFI_NOT_FOUND;   /* offset past EOF (fs/volume.h spec) */
    return EFI_SUCCESS;
}
static EFI_STATUS posix_file_write(fs_file_t *f, UINT64 off, const void *buf, UINTN len, UINTN *bw)
{
    long r = pxh_pwrite(file_fd[f->u.ext.slot], buf, (unsigned long)len, (unsigned long long)off);
    if (r < 0) return EFI_DEVICE_ERROR;
    if (bw) *bw = (UINTN)r;
    if ((UINTN)r < len) return EFI_VOLUME_FULL;   /* short write — no space left */
    return EFI_SUCCESS;
}
static void posix_file_close(fs_file_t *f)
{
    int s = f->u.ext.slot;
    pxh_close(file_fd[s]); file_fd[s] = -1; file_used[s] = FALSE;
}

/* The three fs_type_t backends are identical on the pivot (the kernel reads any
 * FS), so fat/ext/ntfs all alias the POSIX ops. */
EFI_STATUS fs_fat_open (fs_volume_t *v) { return posix_open(v); }
void       fs_fat_close(fs_volume_t *v) { posix_close(v); }
EFI_STATUS fs_fat_dir_open (fs_dir_t *d, const char *p) { return posix_dir_open(d, p); }
EFI_STATUS fs_fat_dir_read (fs_dir_t *d, fs_dirent_t *o) { return posix_dir_read(d, o); }
void       fs_fat_dir_close(fs_dir_t *d) { posix_dir_close(d); }
EFI_STATUS fs_fat_file_open (fs_file_t *f, const char *p) { return posix_file_open(f, p); }
EFI_STATUS fs_fat_file_size (fs_file_t *f, UINT64 *o) { return posix_file_size(f, o); }
EFI_STATUS fs_fat_file_read (fs_file_t *f, UINT64 off, void *b, UINTN l, UINTN *br) { return posix_file_read(f, off, b, l, br); }
EFI_STATUS fs_fat_file_write(fs_file_t *f, UINT64 off, const void *b, UINTN l, UINTN *bw) { return posix_file_write(f, off, b, l, bw); }
void       fs_fat_file_close(fs_file_t *f) { posix_file_close(f); }

EFI_STATUS fs_ext_open (fs_volume_t *v) { return posix_open(v); }
void       fs_ext_close(fs_volume_t *v) { posix_close(v); }
EFI_STATUS fs_ext_dir_open (fs_dir_t *d, const char *p) { return posix_dir_open(d, p); }
EFI_STATUS fs_ext_dir_read (fs_dir_t *d, fs_dirent_t *o) { return posix_dir_read(d, o); }
void       fs_ext_dir_close(fs_dir_t *d) { posix_dir_close(d); }
EFI_STATUS fs_ext_file_open (fs_file_t *f, const char *p) { return posix_file_open(f, p); }
EFI_STATUS fs_ext_file_size (fs_file_t *f, UINT64 *o) { return posix_file_size(f, o); }
EFI_STATUS fs_ext_file_read (fs_file_t *f, UINT64 off, void *b, UINTN l, UINTN *br) { return posix_file_read(f, off, b, l, br); }
EFI_STATUS fs_ext_file_write(fs_file_t *f, UINT64 off, const void *b, UINTN l, UINTN *bw) { return posix_file_write(f, off, b, l, bw); }
void       fs_ext_file_close(fs_file_t *f) { posix_file_close(f); }

EFI_STATUS fs_ntfs_open (fs_volume_t *v) { return posix_open(v); }
void       fs_ntfs_close(fs_volume_t *v) { posix_close(v); }
EFI_STATUS fs_ntfs_dir_open (fs_dir_t *d, const char *p) { return posix_dir_open(d, p); }
EFI_STATUS fs_ntfs_dir_read (fs_dir_t *d, fs_dirent_t *o) { return posix_dir_read(d, o); }
void       fs_ntfs_dir_close(fs_dir_t *d) { posix_dir_close(d); }
EFI_STATUS fs_ntfs_file_open (fs_file_t *f, const char *p) { return posix_file_open(f, p); }
EFI_STATUS fs_ntfs_file_size (fs_file_t *f, UINT64 *o) { return posix_file_size(f, o); }
EFI_STATUS fs_ntfs_file_read (fs_file_t *f, UINT64 off, void *b, UINTN l, UINTN *br) { return posix_file_read(f, off, b, l, br); }
EFI_STATUS fs_ntfs_file_write(fs_file_t *f, UINT64 off, const void *b, UINTN l, UINTN *bw) { return posix_file_write(f, off, b, l, bw); }
void       fs_ntfs_file_close(fs_file_t *f) { posix_file_close(f); }
