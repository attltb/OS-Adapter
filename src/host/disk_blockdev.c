/*
 * host/disk_blockdev.c — Linux kernel-block-device disk backend
 * (DESIGN-LINUX-KVM-PIVOT §5.1).
 *
 * The host-side disk abstraction (tools/host_disk.c) keeps its read/write
 * contract and disk identity logic; only the *backend* changes on the Linux
 * target.  Our self-built ATA/AHCI/NVMe/USB-MSC drivers (§5.1 REMOVE) are
 * replaced by reads against a Linux kernel block device: the kernel's own
 * driver stack enumerates and serves the hardware, and we open the resulting
 * /dev node and pread/pwrite 512-byte sectors.  This is exactly the appliance
 * path for a real /dev/sda.  A plain FILE opens the same way: the dev-box's
 * run images, library disks, and every guest disk image (topology `image =`,
 * docs/platform/DESIGN-GUEST-DISK.md).
 *
 * The app never parses an image file as a file — it always reads a kernel block
 * device.  An image only enters the picture as something *we attach to the
 * kernel* (loop), never as a format host_disk knows about.  (The Setup-UI
 * "mount image as guest disk" feature is a separate, guest-facing thing.)
 *
 * Hosted/glibc only (<fcntl.h>/<unistd.h>/ioctl BLKGETSIZE64) — NOT part of the
 * freestanding EFI build (Makefile filters it out, like host/kvm_mem.c).  The
 * EFI build links weak host_blockdev_read/write stubs in host_disk.c instead.
 */
#include "tools/host_disk.h"
#include "tools/serial.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <linux/fs.h>          /* BLKGETSIZE64 */
#endif
#include <stdio.h>


#define HD_SECTOR 512u

/* host_disk_t.backend points here for a HOST_DISK_BLOCKDEV entry. */
typedef struct {
    int    fd;
    UINT64 total_sectors;
    char   path[256];      /* the /dev node (or image path) — for the fs_posix
                            * picker backend's partition→kernel-mount lookup. */
    /* §lib-cow — copy-on-write over a read-only base (dev harness only; see
     * host_blockdev_set_next_cow).  cow_fd < 0 = plain device. */
    int    cow_fd;         /* <ovl>.data — sparse, base-sized, written sectors only */
    int    map_fd;         /* <ovl>.map  — 1 bit per sector, set = sector is in .data */
    UINT8 *map;            /* the map, in memory */
    /* §pool-gen — called once, on the first write of this run (disk_pool.c bumps the
     * image's write generation).  Any thread; the flag makes it once. */
    void (*first_write)(void *ctx);
    void  *first_write_ctx;
    int    first_write_done;
} blockdev_t;

void host_blockdev_on_first_write(host_disk_t *disk, void (*fn)(void *ctx), void *ctx)
{
    if (!disk || disk->type != HOST_DISK_BLOCKDEV || !disk->backend) return;
    blockdev_t *bd = disk->backend;
    bd->first_write_ctx = ctx;
    bd->first_write     = fn;
}

/* §lib-cow — a library disk the dev harness attaches to a guest slot
 * (tools/run-lib-disks.sh, KVM_HOST_DISKS tag `:cow=<ovl>`).  It used to be a
 * per-run FULL COPY of the built image (5.8 GB for winkit, re-copied on every
 * `make new` and kept once per ini) so that one run's guest writes could not
 * leak into the next or into another ini.  The overlay keeps that contract
 * without the copy: the base image is opened read-only and never written, a
 * sector the guest writes goes to <ovl>.data at the same offset (a sparse file,
 * so it costs only what was written) and its bit is set in <ovl>.map; a read
 * takes each sector from the overlay if its bit is set, else from the base.
 * Resetting the disk = deleting the two files (run-lib-disks.sh does it at open;
 * KEEP leaves them).  The bitmap is the truth, not the sparse file's holes: a
 * 512-byte write allocates a whole filesystem block, whose other sectors would
 * otherwise read back as zeroes over the base.
 * Order on write: data first, then the bit — a crash in between loses that one
 * write, never exposes a half-written sector as the guest's. */
static char g_next_cow[512];
/* §box — a passthrough disk the box runner had opened as root (pkexec osa-install open-disk): this process may
 * not open the /dev node itself; the descriptor came with it across the re-exec.  Used (dup) instead of open. */
static int g_next_fd = -1;
void host_blockdev_set_next_fd(int fd) { g_next_fd = fd; }

void host_blockdev_set_next_cow(const char *ovl)
{
    size_t i = 0;
    if (ovl)
        for (; ovl[i] && i < sizeof g_next_cow - 1; i++) g_next_cow[i] = ovl[i];
    g_next_cow[i] = 0;
}

static BOOLEAN map_get(const blockdev_t *bd, UINT64 s) { return (bd->map[s >> 3] >> (s & 7)) & 1; }

/* Open (or create) the overlay pair for a base of `sectors`.  A pair whose sizes
 * do not match this base (none yet, or left by an image of another size) starts
 * empty. */
static BOOLEAN cow_open(blockdev_t *bd, const char *ovl, UINT64 sectors)
{
    char p[600];
    UINT64 bytes = sectors * HD_SECTOR, mbytes = (sectors + 7) / 8;
    snprintf(p, sizeof p, "%s.data", ovl);
    int dfd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    snprintf(p, sizeof p, "%s.map", ovl);
    int mfd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    UINT8 *map = calloc(1, mbytes ? mbytes : 1);
    struct stat ds, ms;
    if (dfd < 0 || mfd < 0 || !map || fstat(dfd, &ds) || fstat(mfd, &ms))
        goto fail;
    if ((UINT64)ds.st_size != bytes || (UINT64)ms.st_size != mbytes) {
        if (ftruncate(dfd, 0) || ftruncate(dfd, (off_t)bytes) ||
            ftruncate(mfd, 0) || ftruncate(mfd, (off_t)mbytes))
            goto fail;
    } else {
        UINT64 got = 0;
        while (got < mbytes) {
            ssize_t n = pread(mfd, map + got, mbytes - got, (off_t)got);
            if (n <= 0) goto fail;
            got += (UINT64)n;
        }
    }
    UINT64 used = 0;
    for (UINT64 i = 0; i < mbytes; i++) used += (UINT64)__builtin_popcount(map[i]);
    fprintf(stderr, "[host-disk] cow overlay %s: %llu of %llu sectors already written\n",
            ovl, (unsigned long long)used, (unsigned long long)sectors);
    bd->cow_fd = dfd; bd->map_fd = mfd; bd->map = map;
    return TRUE;
fail:
    fprintf(stderr, "[host-disk] cow overlay %s: cannot open (%s)\n", ovl, strerror(errno));
    if (dfd >= 0) close(dfd);
    if (mfd >= 0) close(mfd);
    free(map);
    return FALSE;
}

static EFI_STATUS fd_xfer(int fd, BOOLEAN wr, UINT8 *buf, UINTN len, off_t off)
{
    if (fd < 0) return EFI_DEVICE_ERROR;           /* §win-pick: an entry known by its identity only */
    while (len > 0) {
        ssize_t n = wr ? pwrite(fd, buf, len, off) : pread(fd, buf, len, off);
        if (n < 0) { if (errno == EINTR) continue; return EFI_DEVICE_ERROR; }
        if (n == 0) return EFI_DEVICE_ERROR;
        buf += n; off += n; len -= (UINTN)n;
    }
    return EFI_SUCCESS;
}

/* §run-cow — the path the disk is known by (disk.c: a run image opened through its base + overlay is known by the run
 * image's own path — disk_reload finds it again by that, and must not open the overlay a second time). */
void host_blockdev_set_path(host_disk_t *disk, const char *path)
{
    if (!disk || disk->type != HOST_DISK_BLOCKDEV || !disk->backend || !path) return;
    blockdev_t *bd = disk->backend;
    snprintf(bd->path, sizeof bd->path, "%s", path);
}

/* Return the backing device path of a HOST_DISK_BLOCKDEV (NULL otherwise).  Used
 * by the fs_posix picker backend to map a partition to its kernel mount. */
const char *host_disk_blockdev_path(host_disk_t *disk)
{
    if (!disk || disk->type != HOST_DISK_BLOCKDEV || !disk->backend) return 0;
    return ((blockdev_t *)disk->backend)->path;
}

/* ---- host use of a disk (DESIGN-GUEST-DISK.md: never host and guest at once) ----
 *
 * By device NUMBER, not by name: a partition can be mounted as /dev/sdb1, as a
 * /dev/disk/by-uuid link, or through our own on-demand mounts under another
 * path — the major:minor in /proc/self/mountinfo is the same for all of them. */
#ifdef _WIN32
/* Windows (박스 러너): only image files so far — a file is never «in use by the host» in this sense.
 * Passthrough (\\.\PhysicalDriveN + volume lock) brings its own check (DESIGN-WINDOWS-PORT §호스트 백엔드). */
BOOLEAN host_disk_host_in_use(host_disk_t *disk, char *why, UINTN why_cap)
{
    (void)disk; (void)why; (void)why_cap;
    return FALSE;
}
BOOLEAN host_disk_files_open(host_disk_t *disk) { (void)disk; return FALSE; }
#else
#include <dirent.h>
#include <sys/sysmacros.h>

static void why_set(char *why, UINTN cap, const char *a, const char *b)
{
    if (!why || !cap) return;
    snprintf(why, cap, "%s%s", a, b ? b : "");
}

/* §usb-auto — by the file system each descriptor lives on; the disk's own descriptor (a node in /dev) does not count. */
BOOLEAN host_disk_files_open(host_disk_t *disk)
{
    const char *path = host_disk_blockdev_path(disk);
    if (!path || strncmp(path, "/dev/", 5)) return FALSE;
    char mid[64], end[64];
    snprintf(mid, sizeof mid, "/block/%.50s/", path + 5);
    snprintf(end, sizeof end, "/block/%.50s", path + 5);
    DIR *d = opendir("/proc/self/fd");
    if (!d) return FALSE;
    BOOLEAN open_here = FALSE;
    dev_t seen = 0;
    struct dirent *e;
    while (!open_here && (e = readdir(d))) {
        struct stat st;
        if (e->d_name[0] == '.' || fstat(atoi(e->d_name), &st) != 0 || st.st_dev == seen || !major(st.st_dev)) continue;
        seen = st.st_dev;
        char sys[64], real[PATH_MAX];
        snprintf(sys, sizeof sys, "/sys/dev/block/%u:%u", major(st.st_dev), minor(st.st_dev));
        if (!realpath(sys, real)) continue;
        size_t n = strlen(real), m = strlen(end);
        open_here = strstr(real, mid) != NULL || (n >= m && !strcmp(real + n - m, end));
    }
    closedir(d);
    return open_here;
}

BOOLEAN host_disk_host_in_use(host_disk_t *disk, char *why, UINTN why_cap)
{
    const char *path = host_disk_blockdev_path(disk);
    struct stat st;
    if (!path || stat(path, &st) != 0 || !S_ISBLK(st.st_mode)) return FALSE;

    /* The disk and its partitions: /sys/dev/block/M:m (the disk) — every child
     * directory with a `partition` file is one of its partitions. */
    unsigned devs[64][2]; int ndev = 0;
    devs[ndev][0] = major(st.st_rdev); devs[ndev][1] = minor(st.st_rdev); ndev++;
    char sys[96];
    snprintf(sys, sizeof sys, "/sys/dev/block/%u:%u", major(st.st_rdev), minor(st.st_rdev));
    char hold[160]; DIR *hd;
    snprintf(hold, sizeof hold, "%s/holders", sys);
    if ((hd = opendir(hold))) {
        struct dirent *e; BOOLEAN any = FALSE;
        while ((e = readdir(hd))) if (e->d_name[0] != '.') any = TRUE;
        closedir(hd);
        if (any) { why_set(why, why_cap, "held by device-mapper / LVM / RAID", NULL); return TRUE; }
    }
    DIR *dd = opendir(sys);
    if (dd) {
        struct dirent *e;
        while ((e = readdir(dd)) && ndev < 64) {
            if (e->d_name[0] == '.') continue;
            char f[512]; unsigned ma, mi; FILE *fp;
            snprintf(f, sizeof f, "%s/%s/partition", sys, e->d_name);
            if (access(f, F_OK) != 0) continue;
            snprintf(f, sizeof f, "%s/%s/dev", sys, e->d_name);
            if (!(fp = fopen(f, "r"))) continue;
            if (fscanf(fp, "%u:%u", &ma, &mi) == 2) { devs[ndev][0] = ma; devs[ndev][1] = mi; ndev++; }
            fclose(fp);
            snprintf(f, sizeof f, "%s/%s/holders", sys, e->d_name);
            if ((hd = opendir(f))) {
                struct dirent *h; BOOLEAN any = FALSE;
                while ((h = readdir(hd))) if (h->d_name[0] != '.') any = TRUE;
                closedir(hd);
                if (any) { closedir(dd); why_set(why, why_cap, "held by device-mapper / LVM / RAID", NULL); return TRUE; }
            }
        }
        closedir(dd);
    }

    /* mountinfo: field 3 = major:minor of the mounted device, field 5 = mount point */
    FILE *mi = fopen("/proc/self/mountinfo", "r");
    if (mi) {
        char line[1024];
        while (fgets(line, sizeof line, mi)) {
            unsigned ma, mn; char mp[512];
            if (sscanf(line, "%*s %*s %u:%u %*s %511s", &ma, &mn, mp) != 3) continue;
            /* §own-mount (2026-11-18 user) — OUR mounts are not «the host using it»:
             * tools/dev-run-vmm.sh's browse mounts (/tmp/osa-hostdisk) and the VMM's
             * on-demand ones (/tmp/osa-mnt, dropped when the disk goes raw to the guest).
             * They exist so the Picker can look inside; a passed-through disk's volumes
             * are greyed there and fs_volume_open_by_ref refuses them, so nothing on the
             * host reads or writes through such a mount while the guest has the disk.
             * A mount by anyone else (desktop auto-mount, the user) still refuses. */
            if (!strncmp(mp, "/tmp/osa-hostdisk/", 18) || !strncmp(mp, "/tmp/osa-mnt/", 13)) continue;
            for (int k = 0; k < ndev; k++)
                if (devs[k][0] == ma && devs[k][1] == mn) {
                    fclose(mi);
                    why_set(why, why_cap, "mounted on the host at ", mp);
                    return TRUE;
                }
        }
        fclose(mi);
    }

    /* swap: /proc/swaps lists device paths */
    FILE *sw = fopen("/proc/swaps", "r");
    if (sw) {
        char line[512];
        while (fgets(line, sizeof line, sw)) {
            char dev[256]; struct stat ss;
            if (sscanf(line, "%255s", dev) != 1 || stat(dev, &ss) != 0 || !S_ISBLK(ss.st_mode)) continue;
            for (int k = 0; k < ndev; k++)
                if (devs[k][0] == major(ss.st_rdev) && devs[k][1] == minor(ss.st_rdev)) {
                    fclose(sw);
                    why_set(why, why_cap, "used as swap", NULL);
                    return TRUE;
                }
        }
        fclose(sw);
    }
    return FALSE;
}
#endif

/* §usb-live — called with the disk out of everybody's reach (host_disk_remove · an entry never published). */
void host_blockdev_close(host_disk_t *disk)
{
    if (!disk || disk->type != HOST_DISK_BLOCKDEV || !disk->backend) return;
    blockdev_t *bd = disk->backend;
    int f = bd->fd, c = bd->cow_fd, m = bd->map_fd;
    bd->fd = bd->cow_fd = bd->map_fd = -1;
    bd->first_write = NULL;
    if (f >= 0) close(f);
    if (c >= 0) close(c);
    if (m >= 0) close(m);
    free(bd->map);
    bd->map = NULL;
}

/* One worker, one flush at a time: a slow stick must not pile them up.  Made at start-up — the vCPU asks from inside the
 * ring-0 VM (JIT), where a thread cannot be created (clone3 is not a system call it can pass on). */
static pthread_mutex_t g_flush_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_flush_cv  = PTHREAD_COND_INITIALIZER;
static int g_flush_up, g_flushing, g_flush_fd = -1;

static void *flush_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_flush_mtx);
        while (g_flush_fd < 0) pthread_cond_wait(&g_flush_cv, &g_flush_mtx);
        int fd = g_flush_fd;
        g_flush_fd = -1;
        pthread_mutex_unlock(&g_flush_mtx);
        while (fdatasync(fd) != 0 && errno == EINTR) { }
        close(fd);
        __atomic_store_n(&g_flushing, 0, __ATOMIC_RELEASE);
    }
    return NULL;
}

void host_blockdev_flush_start(void)
{
    pthread_t t;
    if (g_flush_up || pthread_create(&t, NULL, flush_thread, NULL)) return;
    pthread_detach(t);
    g_flush_up = 1;
}

BOOLEAN host_blockdev_flush_async(host_disk_t *disk)
{
    if (!disk || !disk->present || disk->type != HOST_DISK_BLOCKDEV || !disk->backend) return TRUE;
    blockdev_t *bd = disk->backend;
    if (bd->fd < 0 || bd->cow_fd >= 0) return TRUE;
    if (!g_flush_up) { (void)host_disk_flush(disk); return TRUE; }
    if (__atomic_exchange_n(&g_flushing, 1, __ATOMIC_ACQUIRE)) return FALSE;
    int fd = dup(bd->fd);
    if (fd < 0) { __atomic_store_n(&g_flushing, 0, __ATOMIC_RELEASE); return FALSE; }
    pthread_mutex_lock(&g_flush_mtx);
    g_flush_fd = fd;
    pthread_cond_signal(&g_flush_cv);
    pthread_mutex_unlock(&g_flush_mtx);
    return TRUE;
}

/* Query the size in bytes of an open fd: BLKGETSIZE64 for a block device,
 * st_size for a regular file (loop-back not yet applied / plain image). */
static UINT64 fd_size_bytes(int fd)
{
#ifndef _WIN32
    UINT64 bytes = 0;
    if (ioctl(fd, BLKGETSIZE64, &bytes) == 0 && bytes != 0)
        return bytes;
#else
    UINT64 bytes = osa_win_disk_bytes(fd);                   /* §win-box: a «\\.\PhysicalDriveN» handle */
    if (bytes) return bytes;
#endif
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0)
        return (UINT64)st.st_size;
    return 0;
}

EFI_STATUS host_disk_attach_blockdev(host_disk_t *disk, const char *path)
{
    if (!disk || !path)
        return EFI_INVALID_PARAMETER;

    /* Read-only fallback: a picker-only library disk is attached as a read-only loop
     * (dev-run-vmm.sh `losetup -r`) or a readonly QEMU drive — O_RDWR fails there with
     * EROFS / EACCES, and the disk must still register (writes then fail, as they should). */
    BOOLEAN cow = g_next_cow[0] != 0;
#ifdef _WIN32
    int fd = g_next_fd >= 0 ? _dup(g_next_fd)                /* (the compat fcntl is a no-op) */
#else
    int fd = g_next_fd >= 0 ? fcntl(g_next_fd, F_DUPFD_CLOEXEC, 0)
#endif
           : cow ? -1 : open(path, O_RDWR | O_CLOEXEC);
    BOOLEAN ro = FALSE;
    if (g_next_fd < 0 && (cow || (fd < 0 && (errno == EROFS || errno == EACCES || errno == EPERM)))) {
        fd = open(path, O_RDONLY | O_CLOEXEC);   /* §lib-cow: the base is never written */
        ro = !cow;
    }
    if (fd < 0)
        return EFI_DEVICE_ERROR;
#ifndef _WIN32
    if (g_next_fd >= 0 && !cow) {                /* a handed-in descriptor: its own access mode */
        int fl = fcntl(fd, F_GETFL);
        ro = fl >= 0 && (fl & O_ACCMODE) == O_RDONLY;
    }
#endif

    UINT64 bytes = fd_size_bytes(fd);
    if (bytes < HD_SECTOR) {
        close(fd);
        return EFI_DEVICE_ERROR;
    }

    blockdev_t *bd = calloc(1, sizeof *bd);
    if (!bd) {
        close(fd);
        return EFI_OUT_OF_RESOURCES;
    }
    bd->fd            = fd;
    bd->total_sectors = bytes / HD_SECTOR;
    bd->cow_fd = bd->map_fd = -1;
    if (cow) {
        BOOLEAN ok = cow_open(bd, g_next_cow, bd->total_sectors);
        g_next_cow[0] = 0;
        if (!ok) { close(fd); free(bd); return EFI_DEVICE_ERROR; }
    }
    for (int i = 0; i < (int)sizeof bd->path - 1 && path[i]; i++)
        bd->path[i] = path[i];

    memset(disk, 0, sizeof *disk);
    disk->present       = TRUE;
    disk->type          = HOST_DISK_BLOCKDEV;
    disk->total_sectors = bd->total_sectors;
    disk->block_size    = HD_SECTOR;
    disk->backend       = bd;
    disk->read_only     = ro;
    if (ro) serial_printf("[disk] %a: read-only — the guest's writes to it are refused (ATA ABRT · I/O error)\n", path);
    /* model = the name Setup and the Picker show.  An image file: its file name.
     * A /dev node: "Disk" until disk_enum's populate_metadata finds the drive's
     * own name — never the node path, which the kernel assigns and renumbers and
     * which tells the user nothing (2026-11-18 user). */
    {
        const char *b = path;
        if (strncmp(path, "/dev/", 5) == 0 || strncmp(path, "\\\\.\\", 4) == 0) b = "Disk";
        else for (const char *q = path; *q; q++) if (*q == '/' && q[1]) b = q + 1;
        for (int i = 0; i < 40 && b[i]; i++) disk->model[i] = b[i];
    }

    return EFI_SUCCESS;
}

/* §win-pick — a disk known only by what Windows says about it without opening it for reading (that needs the
 * administrator): no descriptor — every read / write fails.  host_disk_register_info fills its identity. */
EFI_STATUS host_blockdev_attach_info(host_disk_t *disk, const char *path, UINT64 bytes)
{
    blockdev_t *bd = calloc(1, sizeof *bd);
    if (!bd) return EFI_OUT_OF_RESOURCES;
    bd->fd = bd->cow_fd = bd->map_fd = -1;
    bd->total_sectors = bytes / HD_SECTOR;
    for (int i = 0; i < (int)sizeof bd->path - 1 && path[i]; i++) bd->path[i] = path[i];
    memset(disk, 0, sizeof *disk);
    disk->present       = TRUE;
    disk->type          = HOST_DISK_BLOCKDEV;
    disk->total_sectors = bd->total_sectors;
    disk->block_size    = HD_SECTOR;
    disk->backend       = bd;
    return EFI_SUCCESS;
}

/* pread/pwrite the whole [lba, lba+count) span; a short transfer is an error
 * (one guest request — its device bounds `count`). */
EFI_STATUS host_blockdev_read(host_disk_t *disk, UINT64 lba, UINTN count, void *buffer)
{
    if (!disk || disk->type != HOST_DISK_BLOCKDEV || !disk->backend)
        return EFI_INVALID_PARAMETER;
    blockdev_t *bd = disk->backend;
    if (lba + count > bd->total_sectors)
        return EFI_INVALID_PARAMETER;

    if (bd->cow_fd >= 0) {          /* §lib-cow: runs of same-source sectors */
        UINT8 *dst = buffer;
        for (UINT64 s = lba, end = lba + count; s < end; ) {
            BOOLEAN in = map_get(bd, s);
            UINT64 e = s + 1;
            while (e < end && map_get(bd, e) == in) e++;
            EFI_STATUS st = fd_xfer(in ? bd->cow_fd : bd->fd, FALSE, dst,
                                    (UINTN)((e - s) * HD_SECTOR), (off_t)(s * HD_SECTOR));
            if (EFI_ERROR(st)) return st;
            dst += (e - s) * HD_SECTOR;
            s = e;
        }
        return EFI_SUCCESS;
    }
    return fd_xfer(bd->fd, FALSE, buffer, count * HD_SECTOR, (off_t)(lba * HD_SECTOR));
}

/* §wb-edge (12-16) — a guest partition that starts at sector 63 (DOS … XP) puts every 4 KB guest write across two host
 * pages.  A partly written page that is not in the host's page cache has to be READ first, inside the pwrite; behind a
 * burst of host writeback that one read took up to ~100 ms, and the single I/O worker took them one after another
 * (BENCH-COMPARISON «튀는 복사의 원인»).  So when the write is queued, ask the kernel to start reading its two edge pages:
 * the reads of every queued write run at once, and by its turn the page is usually there.  A hint only — nothing waits. */
void host_blockdev_write_soon(host_disk_t *disk, UINT64 lba, UINTN count)
{
#ifndef _WIN32                                     /* Windows has no such hint on a file handle */
    if (!disk || disk->type != HOST_DISK_BLOCKDEV || !disk->backend || !count) return;
    blockdev_t *bd = disk->backend;
    if (lba + count > bd->total_sectors) return;
    const int   fd  = bd->cow_fd >= 0 ? bd->cow_fd : bd->fd;
    const off_t pg  = 4096, at = (off_t)(lba * HD_SECTOR), end = at + (off_t)(count * HD_SECTOR);
    const off_t p0  = at & ~(pg - 1), p1 = end & ~(pg - 1);
    if (fd < 0) return;
    if (at != p0)                            (void)posix_fadvise(fd, p0, pg, POSIX_FADV_WILLNEED);
    if (end != p1 && (p1 != p0 || at == p0)) (void)posix_fadvise(fd, p1, pg, POSIX_FADV_WILLNEED);
#else
    (void)disk; (void)lba; (void)count;
#endif
}

EFI_STATUS host_blockdev_write(host_disk_t *disk, UINT64 lba, UINTN count, const void *buffer)
{
    if (!disk || disk->type != HOST_DISK_BLOCKDEV || !disk->backend)
        return EFI_INVALID_PARAMETER;
    blockdev_t *bd = disk->backend;
    if (lba + count > bd->total_sectors)
        return EFI_INVALID_PARAMETER;
    if (bd->first_write && !__atomic_exchange_n(&bd->first_write_done, 1, __ATOMIC_ACQ_REL))
        bd->first_write(bd->first_write_ctx);

    if (bd->cow_fd >= 0) {          /* §lib-cow: data first, then the bits */
        EFI_STATUS st = fd_xfer(bd->cow_fd, TRUE, (UINT8 *)buffer, count * HD_SECTOR,
                                (off_t)(lba * HD_SECTOR));
        if (EFI_ERROR(st)) return st;
        for (UINT64 s = lba; s < lba + count; s++)
            bd->map[s >> 3] |= (UINT8)(1u << (s & 7));
        UINT64 b0 = lba >> 3, b1 = (lba + count - 1) >> 3;
        return fd_xfer(bd->map_fd, TRUE, bd->map + b0, (UINTN)(b1 - b0 + 1), (off_t)b0);
    }
    return fd_xfer(bd->fd, TRUE, (UINT8 *)buffer, count * HD_SECTOR, (off_t)(lba * HD_SECTOR));
}

/* Flush the page cache for this device down to durable media (fdatasync
 * issues REQ_PREFLUSH to the block device).  The pwrite path above is
 * buffered, so the GPT reflection calls this between its backup and primary
 * updates to keep the kernel from writing the two copies back out of order. */
EFI_STATUS host_blockdev_flush(host_disk_t *disk)
{
    if (!disk || disk->type != HOST_DISK_BLOCKDEV || !disk->backend)
        return EFI_INVALID_PARAMETER;
    blockdev_t *bd = disk->backend;
    int fds[3] = { bd->cow_fd >= 0 ? bd->cow_fd : bd->fd, bd->map_fd, -1 };
    for (int i = 0; i < 2 && fds[i] >= 0; i++)
        while (fdatasync(fds[i]) != 0) {
            if (errno == EINTR) continue;
            return EFI_DEVICE_ERROR;
        }
    return EFI_SUCCESS;
}
