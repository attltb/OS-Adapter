#include "guest/disk/image_disk.h"
#include "tools/serial.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* ================================================================== */
/* Static pool (no dynamic allocation)                                 */
/* ================================================================== */

#define MAX_IMAGE_DISKS 8

/* ★§media-overlay (docs/platform/DESIGN-MEDIA-LIBRARY.md §붙이는 규칙 Ⓓ) — an image inserted
 * from a picker-only library disk (fs_volume_wants_overlay) is never written: the original
 * stays read-only, the medium still LOOKS writable to the guest, and the first write copies
 * that one file to $OSA_MEDIA_OVERLAY_DIR/<LABEL>__<path, '/' -> '%'>.  From then on every
 * read and write of the medium goes to the overlay.  The directory is per run
 * (build/run/<ini>.lib/overlay — reset at `make new`, kept by KEEP=1) and outlives a guest
 * reset (= VMM re-exec), so an installer that writes a floppy and reboots reads its own
 * write back: re-inserting the same image reopens the same overlay.  No directory (a
 * harness that did not set one) → the medium write-protects, with one warning — the
 * original is unchanged either way. */
static struct {
    image_disk_t base;
    fs_volume_t *vol;
    fs_file_t   *file;
    BOOLEAN      in_use;
    BOOLEAN      ovl;            /* §media-overlay — writes go to the overlay, never the file */
    int          ovl_fd;         /* -1 until the first write (or an overlay left by this run) */
    UINT64       size;
    char         ovl_path[512];
} pool[MAX_IMAGE_DISKS];

/* overlay path for (volume label, path inside it); FALSE when no overlay dir is set */
static BOOLEAN ovl_path_of(const char *label, const char *path, char *out, UINTN cap)
{
    const char *dir = getenv("OSA_MEDIA_OVERLAY_DIR");
    if (!dir || !*dir) return FALSE;
    int n = snprintf(out, cap, "%s/%s__", dir, (label && *label) ? label : "VOL");
    for (const char *p = path; *p == '/'; p++) path = p + 1;   /* drop leading '/' */
    for (; *path && n + 1 < (int)cap; path++)
        out[n++] = (*path == '/') ? '%' : *path;
    out[n] = 0;
    return n + 1 < (int)cap;
}

/* First write: copy the original into the overlay, then use it.  Static chunk buffer — this
 * runs on the device path (FDC write), where the host loop must not allocate. */
static BOOLEAN ovl_materialize(UINTN idx)
{
    static UINT8 chunk[64 * 1024];
    if (!pool[idx].ovl_path[0]) {
        serial_print("  [IMG] overlay: no OSA_MEDIA_OVERLAY_DIR — the medium is write-protected "
                     "(the library disk is never written)\n");
        pool[idx].ovl = FALSE;            /* say it once; plain write-protect from here on */
        pool[idx].base.base.is_writable = FALSE;
        return FALSE;
    }
    int fd = open(pool[idx].ovl_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        serial_printf("  [IMG] overlay: cannot create %a (errno %d) — write refused\n",
                      pool[idx].ovl_path, (INT64)errno);
        return FALSE;
    }
    for (UINT64 off = 0; off < pool[idx].size; ) {
        UINTN want = (UINTN)((pool[idx].size - off) < sizeof chunk ? (pool[idx].size - off) : sizeof chunk);
        UINTN got = 0;
        if (EFI_ERROR(fs_file_read(pool[idx].file, off, chunk, want, &got)) || got == 0 ||
            pwrite(fd, chunk, got, (off_t)off) != (ssize_t)got) {
            serial_printf("  [IMG] overlay: copy into %a failed at %ld — write refused\n",
                          pool[idx].ovl_path, (INT64)off);
            close(fd); unlink(pool[idx].ovl_path);
            return FALSE;
        }
        off += got;
    }
    pool[idx].ovl_fd = fd;
    serial_printf("  [IMG] overlay: first write -> %a (the library image stays as it is)\n",
                  pool[idx].ovl_path);
    return TRUE;
}

static UINTN slot_of_backend(disk_backend_t *be)
{
    /* be points at &pool[idx].base.base — recover idx via container math. */
    return ((UINTN)be - (UINTN)&pool[0].base.base) / sizeof(pool[0]);
}

/* ================================================================== */
/* Backend ops                                                          */
/* ================================================================== */

static EFI_STATUS img_read_sectors(disk_backend_t *be, UINT64 lba,
                                   UINTN count, void *buf)
{
    UINTN idx = slot_of_backend(be);
    if (idx >= MAX_IMAGE_DISKS || !pool[idx].file) return EFI_NO_MEDIA;

    UINT64 off   = lba * be->block_size;
    UINTN  total = count * be->block_size;
    UINTN  got   = 0;

    if (pool[idx].ovl_fd >= 0) {                       /* §media-overlay */
        ssize_t r = pread(pool[idx].ovl_fd, buf, total, (off_t)off);
        if (r < 0) return EFI_DEVICE_ERROR;
        got = (UINTN)r;
    } else {
        EFI_STATUS s = fs_file_read(pool[idx].file, off, buf, total, &got);
        if (EFI_ERROR(s)) return s;
    }

    /* Zero-pad short read at file tail.  Real floppy/HDD media return
     * undefined data past the medium edge but guests treat zeros as
     * benign here — they only read past the end on geometry probes. */
    for (UINTN i = got; i < total; i++)
        ((UINT8 *)buf)[i] = 0;

    return EFI_SUCCESS;
}

static EFI_STATUS img_write_sectors(disk_backend_t *be, UINT64 lba,
                                    UINTN count, const void *buf)
{
    UINTN idx = slot_of_backend(be);
    if (idx >= MAX_IMAGE_DISKS || !pool[idx].file) return EFI_NO_MEDIA;

    /* A read-only medium (CD, or an image opened without write intent) signals
     * write-protect — the same edge a real floppy gives through its notch, which
     * DOS / Windows handle natively.  Writable images (the guest's own floppy /
     * HDD media) go back to the host file: on the KVM pivot the kernel mounts the
     * containing FS read/write, so a pwrite into the image is as reliable as any
     * host file write — the old EFI-app blanket write-block (self-parsed ext4/
     * NTFS, unsafe to mutate) no longer applies. */
    if (!be->is_writable) return EFI_WRITE_PROTECTED;

    UINT64 off   = lba * be->block_size;
    UINTN  total = count * be->block_size;
    UINTN  put   = 0;

    if (pool[idx].ovl) {                               /* §media-overlay — never the file */
        if (pool[idx].ovl_fd < 0 && !ovl_materialize(idx))
            return EFI_WRITE_PROTECTED;
        ssize_t w = pwrite(pool[idx].ovl_fd, buf, total, (off_t)off);
        if (w < 0) return EFI_DEVICE_ERROR;
        return ((UINTN)w == total) ? EFI_SUCCESS : EFI_VOLUME_FULL;
    }

    EFI_STATUS s = fs_file_write(pool[idx].file, off, buf, total, &put);
    if (EFI_ERROR(s)) return s;
    return (put == total) ? EFI_SUCCESS : EFI_VOLUME_FULL;
}

/* ================================================================== */
/* Public API                                                           */
/* ================================================================== */

image_disk_t *image_disk_create(fs_volume_t *vol, const char *path,
                                UINT16 sector_size)
{
    if (!vol || !path || sector_size == 0) {
        if (vol) fs_volume_close(vol);
        return NULL;
    }

    /* Find a free pool slot — destroyed entries are reusable. */
    UINTN idx = MAX_IMAGE_DISKS;
    for (UINTN i = 0; i < MAX_IMAGE_DISKS; i++) {
        if (!pool[i].in_use) { idx = i; break; }
    }
    if (idx == MAX_IMAGE_DISKS) {
        fs_volume_close(vol);
        return NULL;
    }

    fs_file_t *f = NULL;
    if (EFI_ERROR(fs_file_open(vol, path, &f)) || !f) {
        fs_volume_close(vol);
        return NULL;
    }

    UINT64 fsz = 0;
    if (EFI_ERROR(fs_file_size(f, &fsz)) || fsz < sector_size) {
        fs_file_close(f);
        fs_volume_close(vol);
        return NULL;
    }

    pool[idx].in_use = TRUE;
    pool[idx].vol    = vol;
    pool[idx].file   = f;
    pool[idx].size   = fsz;
    pool[idx].ovl    = fs_volume_wants_overlay(vol);
    pool[idx].ovl_fd = -1;
    pool[idx].ovl_path[0] = 0;
    if (pool[idx].ovl) {
        if (!ovl_path_of(fs_volume_label(vol), path, pool[idx].ovl_path, sizeof pool[idx].ovl_path))
            pool[idx].ovl_path[0] = 0;
        else {
            /* this run already wrote it (the guest reset = a VMM re-exec): read that back */
            int fd = open(pool[idx].ovl_path, O_RDWR | O_CLOEXEC);
            if (fd >= 0) pool[idx].ovl_fd = fd;
        }
    }

    image_disk_t *im = &pool[idx].base;
    im->base.read_sectors  = img_read_sectors;
    im->base.write_sectors = img_write_sectors;
    im->base.total_sectors = fsz / sector_size;
    im->base.block_size    = sector_size;
    /* writable image → RW medium; an overlay medium is writable too (the writes land in it) */
    im->base.is_writable   = fs_volume_is_writable(vol) || pool[idx].ovl;
    im->base.kind_name     = "image";

    serial_print("  [IMG] backend: ");
    serial_print(path);
    serial_print(" (");
    serial_print_dec((INT64)(fsz / 1024));
    serial_print(" KB)");
    if (pool[idx].ovl)
        serial_printf("%a\n", pool[idx].ovl_fd >= 0 ? " — overlay (this run's writes)"
                                                    : " — writes go to an overlay");
    else
        serial_print("\n");

    return im;
}

void image_disk_destroy(image_disk_t *im)
{
    if (!im) return;
    UINTN idx = slot_of_backend(&im->base);
    if (idx >= MAX_IMAGE_DISKS || !pool[idx].in_use) return;
    if (pool[idx].ovl_fd >= 0) { close(pool[idx].ovl_fd); pool[idx].ovl_fd = -1; }
    if (pool[idx].file) { fs_file_close(pool[idx].file);  pool[idx].file = NULL; }
    if (pool[idx].vol)  { fs_volume_close(pool[idx].vol); pool[idx].vol  = NULL; }
    pool[idx].in_use = FALSE;
}

void image_disk_reset_all(void)
{
    for (UINTN i = 0; i < MAX_IMAGE_DISKS; i++) {
        if (pool[i].ovl_fd > 0) { close(pool[i].ovl_fd); }
        pool[i].ovl_fd = -1;
        if (pool[i].file) { fs_file_close(pool[i].file);  pool[i].file = NULL; }
        if (pool[i].vol)  { fs_volume_close(pool[i].vol); pool[i].vol  = NULL; }
        pool[i].in_use = FALSE;
    }
}
