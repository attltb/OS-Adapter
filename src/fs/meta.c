/*
 * Metadata partition file API (kernel-mount + POSIX backed).
 *
 * See meta.h for semantics.  All paths are absolute from the metadata
 * volume root (e.g. "/CMOS.BIN", "/SNAPSHOT/SNAP000.BIN") and are mapped
 * onto the kernel mountpoint of the META partition, which the environment
 * (appliance-init, or the dev launcher via udisksctl) mounts before the VMM
 * runs (DESIGN-META-KERNEL-FS.md).  meta_mount() discovers that mountpoint
 * via /proc/mounts — the same path the picker (fs_posix) uses — so we never
 * mount it ourselves and never parse the FAT ourselves.  Names are 8.3 on a
 * vfat volume (case-insensitive lookup), so the uppercase paths just work.
 */

#define _GNU_SOURCE
#include <efi.h>

#include "meta.h"
#include "tools/host_disk.h"
#include "tools/serial.h"
#include "posix_host.h"        /* pxh_partition_mount (fallback discovery) */

#include <stdio.h>
#include <stdlib.h>              /* getenv */
#include <string.h>
#include <strings.h>         /* strncasecmp */
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

/* ================================================================== */
/* Global state                                                        */
/* ================================================================== */

static char    g_prefix[300];   /* kernel mountpoint of the META partition */
static BOOLEAN g_mounted;

/* Pool of file slots.  The disk pool's CD and floppy images stay open here for as long as they are in a drive
 * (fs/meta_volume.c), a multi-file CD with every one of its files: as many as fs/volume.c opens (MAX_OPEN_FILES 128),
 * and a few for a snapshot, a screenshot, a log.  It was 2 — a .ccd of the pool (.img + .sub) took both, and from then
 * on no image went in («Live insert failed», 2026-12-30). */
#define META_MAX_OPEN (128 + 8)

#define META_KIND_FAT 0    /* kernel-FS-backed (POSIX fd)                  */
#define META_KIND_MEM 1

struct meta_file {
    int     fd;            /* META_KIND_FAT: open fd                        */
    BOOLEAN used;
    BOOLEAN writable;      /* fsync on close                                */
    UINT8   kind;
    /* kind == META_KIND_MEM: a RAM buffer presented through the same file-like
     * API, so the snapshot serializer writes/reads the identical byte stream
     * without touching the (slow) metapartition.  Used for diff snapshots. */
    UINT8  *mbuf;
    UINT64  mcap;          /* buffer capacity                               */
    UINT64  mpos;          /* current read/write position                   */
    UINT64  msize;         /* logical size (write high-water / read len)    */
};

static struct meta_file g_files[META_MAX_OPEN];

static struct meta_file *alloc_file(void)
{
    for (int i = 0; i < META_MAX_OPEN; i++) {
        if (!g_files[i].used) {
            g_files[i].used = TRUE;
            g_files[i].fd   = -1;
            return &g_files[i];
        }
    }
    fprintf(stderr, "[meta] all %d file slots are in use - not opened\n", META_MAX_OPEN);
    return NULL;
}

static void free_file(struct meta_file *f)
{
    if (f) f->used = FALSE;
}

/* Directory overrides (DESIGN-INSTALL-LAYOUT.md): a path under one of these
 * prefixes ("/SNAPSHOT", "/SCREENSHOT") goes to a host directory of its own —
 * snapshots and captures can outgrow the machine folder's volume. */
#define META_OVERRIDES 4
static struct { char prefix[24]; char dir[256]; } g_override[META_OVERRIDES];

void meta_set_dir_override(const char *prefix, const char *dir)
{
    int free_i = -1;
    for (int i = 0; i < META_OVERRIDES; i++) {
        if (g_override[i].prefix[0] && strcmp(g_override[i].prefix, prefix) == 0) { free_i = i; break; }
        if (!g_override[i].prefix[0] && free_i < 0) free_i = i;
    }
    if (free_i < 0) return;
    if (!dir || !dir[0]) { g_override[free_i].prefix[0] = 0; return; }
    snprintf(g_override[free_i].prefix, sizeof g_override[free_i].prefix, "%s", prefix);
    snprintf(g_override[free_i].dir, sizeof g_override[free_i].dir, "%s", dir);
    mkdir(dir, 0755);                       /* best effort; parents are the user's */
    serial_printf("[META] %a -> %a\n", prefix, dir);
}

const char *meta_mount_path(void) { return g_mounted ? g_prefix : NULL; }

const char *meta_pool_dir(void)
{
    static char derived[512];
    const char *p = getenv("OSA_POOL");
    if (p && p[0]) return p;
    const char *m = getenv("META_MOUNT");
    if (!m || !m[0]) return NULL;
    /* <install>/machines/<name> → <install>/disks */
    char buf[512];
    snprintf(buf, sizeof buf, "%s", m);
    size_t n = strlen(buf);
    while (n > 1 && buf[n - 1] == '/') buf[--n] = 0;
    char *s = strrchr(buf, '/');
    if (!s || s == buf) return NULL;
    *s = 0;                                         /* <install>/machines */
    char *t = strrchr(buf, '/');
    if (!t || strcmp(t + 1, "machines")) return NULL;
    *t = 0;                                         /* <install> */
    if (snprintf(derived, sizeof derived, "%s/disks", buf[0] ? buf : "") >= (int)sizeof derived) return NULL;
    return derived;
}

const char *meta_machine_name(void)
{
    static char name[128];
    const char *e = getenv("OSA_MACHINE");
    if (e && e[0]) return e;
    const char *m = getenv("META_MOUNT");
    if (!m || !m[0]) return "";
    snprintf(name, sizeof name, "%s", m);
    size_t n = strlen(name);
    while (n > 1 && name[n - 1] == '/') name[--n] = 0;
    const char *b = strrchr(name, '/');
    return b ? b + 1 : name;
}

const char *meta_asset_root(void)
{
    const char *a = getenv("OSA_ASSETS");
    if (a && a[0]) return a;
    a = getenv("META_MOUNT");
    return (a && a[0]) ? a : NULL;
}

/* Map a volume-absolute path ("/CMOS.BIN") onto the mountpoint (or an override). */
static BOOLEAN meta_path(const char *rel, char *out, size_t cap)
{
    if (!rel || rel[0] != '/') return FALSE;
    for (int i = 0; i < META_OVERRIDES; i++) {
        size_t pl = strlen(g_override[i].prefix);
        if (pl && strncasecmp(rel, g_override[i].prefix, pl) == 0 &&
            (rel[pl] == '/' || rel[pl] == 0)) {
            int n = snprintf(out, cap, "%s%s", g_override[i].dir, rel + pl);
            return (n > 0 && (size_t)n < cap);
        }
    }
    int n = snprintf(out, cap, "%s%s", g_prefix, rel);
    return (n > 0 && (size_t)n < cap);
}

/* The host path a volume-absolute path maps to — for a writer that keeps its own fd on another
 * thread (the meta_file pool is not thread-safe: video capture, tools/vidcap.c). */
BOOLEAN meta_host_path(const char *rel, char *out, UINTN cap)
{
    return g_mounted && meta_path(rel, out, cap);
}

/* Read up to `cap` bytes, looping over short reads until EOF.  Returns the
 * total read, or -1 on error. */
static ssize_t read_n(int fd, void *buf, size_t cap)
{
    size_t got = 0;
    while (got < cap) {
        ssize_t r = read(fd, (char *)buf + got, cap - got);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) break;                       /* EOF */
        got += (size_t)r;
    }
    return (ssize_t)got;
}

/* Write all `len` bytes, looping over short writes.  Returns 0 on success. */
static int write_all(int fd, const void *buf, size_t len)
{
    size_t put = 0;
    while (put < len) {
        ssize_t w = write(fd, (const char *)buf + put, len - put);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        put += (size_t)w;
    }
    return 0;
}

/* FAT-on-disk packed date/time (FILINFO format) from a Unix timestamp, so the
 * gallery shows file mtimes the same way the old FatFs path did. */
static UINT32 unix_to_dos_dt(time_t t)
{
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return 0;
    int year = tmv.tm_year + 1900;
    if (year < 1980) year = 1980;
    UINT32 date = ((UINT32)((year - 1980) & 0x7f) << 9)
                | ((UINT32)((tmv.tm_mon + 1) & 0xf) << 5)
                | ((UINT32)(tmv.tm_mday & 0x1f));
    UINT32 time = ((UINT32)(tmv.tm_hour & 0x1f) << 11)
                | ((UINT32)(tmv.tm_min & 0x3f) << 5)
                | ((UINT32)((tmv.tm_sec / 2) & 0x1f));
    return (date << 16) | time;
}

/* ================================================================== */
/* Mount                                                               */
/* ================================================================== */

EFI_STATUS meta_mount(host_disk_t *boot)
{
    if (g_mounted) return EFI_SUCCESS;

    /* The environment that arranges the mount hands us the path — appliance-init
     * (PID 1 = root) mounts the boot disk's META partition and exports
     * META_MOUNT, the same model by which the picker is handed an image file's
     * path on an already-mounted host volume.  The VMM never opens a block
     * device for META; it reads it through this mountpoint (POSIX).  Preferred. */
    const char *env = getenv("META_MOUNT");
    if (env && env[0]) {
        struct stat st;
        if (stat(env, &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(g_prefix, sizeof g_prefix, "%s", env);
            g_mounted = TRUE;
            serial_printf("[META] kernel mount at %a (META_MOUNT)\n", g_prefix);
            return EFI_SUCCESS;
        }
        serial_printf("[META] META_MOUNT=%a is not a directory — degraded\n", env);
        return EFI_NOT_READY;
    }

    /* Fallback: no path handed in — discover via /proc/mounts when the backing
     * is a real /dev block device (matches the META partition's start LBA, like
     * the picker).  An image-file backing has no /dev node, so it degrades. */
    if (!boot || boot->meta_lba == 0) return EFI_NOT_READY;
    const char *disk = host_disk_blockdev_path(boot);
    if (!disk) {
        serial_print("[META] no META_MOUNT and no /dev path — degraded\n");
        return EFI_NOT_READY;
    }
    char mp[300], fst[80];
    if (pxh_partition_mount(disk, (unsigned long long)boot->meta_lba,
                            mp, sizeof mp, fst, sizeof fst) != 0) {
        serial_printf("[META] not mounted (disk=%a, no META_MOUNT) — degraded\n", disk);
        return EFI_NOT_READY;
    }
    snprintf(g_prefix, sizeof g_prefix, "%s", mp);
    g_mounted = TRUE;
    serial_printf("[META] kernel mount at %a (%a, discovered)\n", g_prefix, fst);
    return EFI_SUCCESS;
}

EFI_STATUS meta_unmount(void)
{
    if (!g_mounted) return EFI_SUCCESS;
    /* The mount belongs to the environment (init / udisksctl) — we only drop
     * our handle; never unmount it from under the system. */
    g_mounted   = FALSE;
    g_prefix[0] = 0;
    serial_print("[META] released (mount left to the system)\n");
    return EFI_SUCCESS;
}

BOOLEAN meta_is_mounted(void) { return g_mounted; }

UINT64 meta_free_bytes(void)
{
    if (!g_mounted) return 0;
    struct statvfs s;
    if (statvfs(g_prefix, &s) != 0) return 0;
    return (UINT64)s.f_bavail * (UINT64)s.f_frsize;
}

/* ================================================================== */
/* Whole-file                                                          */
/* ================================================================== */

EFI_STATUS meta_read_file(const char *path, void *buf, UINTN bufsize, UINTN *out_size)
{
    if (!g_mounted) return EFI_NOT_READY;
    char full[512];
    if (!meta_path(path, full, sizeof full)) return EFI_INVALID_PARAMETER;

    int fd = open(full, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return (errno == ENOENT) ? EFI_NOT_FOUND : EFI_DEVICE_ERROR;

    ssize_t r = read_n(fd, buf, (size_t)bufsize);
    close(fd);
    if (r < 0) return EFI_DEVICE_ERROR;
    if (out_size) *out_size = (UINTN)r;
    return EFI_SUCCESS;
}

EFI_STATUS meta_write_file(const char *path, const void *buf, UINTN size)
{
    if (!g_mounted) return EFI_NOT_READY;
    char full[512];
    if (!meta_path(path, full, sizeof full)) return EFI_INVALID_PARAMETER;

    int fd = open(full, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return EFI_DEVICE_ERROR;

    int rc = write_all(fd, buf, (size_t)size);
    if (rc == 0) rc = fsync(fd);
    if (close(fd) != 0) rc = -1;
    return (rc == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

/* Dump the in-RAM serial log ring (everything serial_printf'd this boot) to
 * /HOSTLOG.TXT on the metadata FAT, linearized oldest→newest.  Survives a
 * subsequent hard freeze — pull the disk into a host OS, mount the FAT meta
 * partition, read the file.  Used for bare-metal post-mortem where serial is
 * unreachable.  Overwrites each call so the file always holds the latest. */
EFI_STATUS meta_log_flush_to(const char *path)
{
    if (!g_mounted) return EFI_NOT_READY;
    static char lin[SERIAL_LOG_SIZE];
    const char *buf; const UINT8 *src; UINT32 head, used;
    serial_log_get(&buf, &src, &head, &used);
    UINT32 start = (head - used) & (SERIAL_LOG_SIZE - 1);
    for (UINT32 i = 0; i < used; i++)
        lin[i] = buf[(start + i) & (SERIAL_LOG_SIZE - 1)];
    return meta_write_file(path, lin, used);
}

EFI_STATUS meta_log_flush(void)
{
    return meta_log_flush_to("/HOSTLOG.TXT");
}

/* ---- Serial log auto-flush (opt-in; see meta.h) ----------------------
 *
 * The ring is 128 KB.  Enable a debug class and it wraps in seconds — measured
 * 2026-08-06: chasing a device-detection window, the head we wanted was already
 * overwritten by the time Ctrl+Alt+L reached it, twice.  When armed, drain the
 * ring to disk BEFORE it can wrap so nothing is lost.
 *
 * Segments, not one appended file — /HLOG000.TXT, /HLOG001.TXT, …  If a write
 * failed midway through an appended file there would be no way to tell how much of
 * it is valid; with segments only the bad one is suspect.  Read them in order:
 *     cat HLOG*.TXT
 *
 * Threshold is 3/4 of the ring: emptying before it fills means no wrapped-away gap.
 *
 * OFF by default.  It writes to disk from the ui_tick path, which is not something
 * a normal run should pay for.  Arm it with LOG_AUTOFLUSH=1 at launch or
 * `autoflush on` in the debug console. */
#define LOG_AUTOFLUSH_MARK  (SERIAL_LOG_SIZE - SERIAL_LOG_SIZE / 4)

static BOOLEAN g_autoflush_on;   /* armed?  see meta_log_autoflush_set */

void meta_log_autoflush_set(BOOLEAN on)
{
    if (g_autoflush_on == on) return;
    g_autoflush_on = on;
    serial_printf("[log] auto-flush %a (ring -> /HLOG###.TXT on META)\n",
                  on ? "ON" : "off");
}

BOOLEAN meta_log_autoflush_get(void) { return g_autoflush_on; }

void meta_log_autoflush_poll(void)
{
    static UINT32  seq;
    static BOOLEAN busy;      /* a log line from inside the flush must not re-enter */
    static int     env_seen;  /* LOG_AUTOFLUSH — read once, first poll */

    if (!env_seen) {
        env_seen = 1;
        const char *e = getenv("LOG_AUTOFLUSH");
        if (e && *e && *e != '0') meta_log_autoflush_set(TRUE);
    }
    if (!g_autoflush_on || !g_mounted || busy) return;

    const char *buf; const UINT8 *src; UINT32 head, used;
    serial_log_get(&buf, &src, &head, &used);
    if (used < LOG_AUTOFLUSH_MARK) return;

    busy = TRUE;

    char path[16];
    snprintf(path, sizeof path, "/HLOG%03u.TXT", (unsigned)(seq % 1000));
    EFI_STATUS st = meta_log_flush_to(path);

    /* Clear on failure too.  Leaving it full means the next tick comes back over
     * threshold and tries another ~96 KB write, every tick — and that thrash reads
     * as "the guest is slow".  A failure is not lost: it is the first line of the
     * next segment. */
    serial_log_clear();
    seq++;
    if (st == EFI_SUCCESS)
        serial_printf("[log] auto-flush -> %s (%u bytes), ring cleared\n",
                      path, (unsigned)used);
    else
        serial_printf("[log] auto-flush FAILED (%s, status %d) — %u bytes DROPPED\n",
                      path, (int)st, (unsigned)used);

    busy = FALSE;
}

/* ================================================================== */
/* Filesystem ops                                                      */
/* ================================================================== */

BOOLEAN meta_file_exists(const char *path)
{
    if (!g_mounted) return FALSE;
    char full[512];
    if (!meta_path(path, full, sizeof full)) return FALSE;
    struct stat st;
    if (stat(full, &st) == 0) return TRUE;
    /* ENOENT is a normal "absent" answer (e.g. probing snapshot slots).
     * Anything else means the underlying lookup failed, not that the file is
     * genuinely missing; surface it so an intermittent fault doesn't
     * masquerade as "absent". */
    if (errno != ENOENT)
        serial_printf("[META] stat(%a) error errno=%d\n", path, (INT64)errno);
    return FALSE;
}

EFI_STATUS meta_unlink(const char *path)
{
    if (!g_mounted) return EFI_NOT_READY;
    char full[512];
    if (!meta_path(path, full, sizeof full)) return EFI_INVALID_PARAMETER;
    if (unlink(full) == 0 || errno == ENOENT) return EFI_SUCCESS;
    return EFI_DEVICE_ERROR;
}

EFI_STATUS meta_rename(const char *from, const char *to)
{
    if (!g_mounted) return EFI_NOT_READY;
    char a[512], b[512];
    if (!meta_path(from, a, sizeof a) || !meta_path(to, b, sizeof b)) return EFI_INVALID_PARAMETER;
    /* A case-only rename (Doom → DOOM) is the same file on a FAT · NTFS volume — let it through. */
    struct stat sa, sb;
    if (stat(b, &sb) == 0 && !(stat(a, &sa) == 0 && sa.st_ino == sb.st_ino && sa.st_dev == sb.st_dev))
        return EFI_ACCESS_DENIED;
    if (rename(a, b) == 0) return EFI_SUCCESS;
    return (errno == ENOENT) ? EFI_NOT_FOUND : EFI_DEVICE_ERROR;
}

EFI_STATUS meta_replace(const char *from, const char *to)
{
    if (!g_mounted) return EFI_NOT_READY;
    char a[512], b[512];
    if (!meta_path(from, a, sizeof a) || !meta_path(to, b, sizeof b)) return EFI_INVALID_PARAMETER;
    if (rename(a, b) == 0) return EFI_SUCCESS;
    return (errno == ENOENT) ? EFI_NOT_FOUND : EFI_DEVICE_ERROR;
}

EFI_STATUS meta_mkdir(const char *path)
{
    if (!g_mounted) return EFI_NOT_READY;
    char full[512];
    if (!meta_path(path, full, sizeof full)) return EFI_INVALID_PARAMETER;
    if (mkdir(full, 0777) == 0 || errno == EEXIST) return EFI_SUCCESS;
    return EFI_DEVICE_ERROR;
}

/* ================================================================== */
/* Streaming                                                           */
/* ================================================================== */

EFI_STATUS meta_open(const char *path, UINTN mode, meta_file_t **out)
{
    if (!g_mounted) return EFI_NOT_READY;
    if (!out) return EFI_INVALID_PARAMETER;

    char full[512];
    if (!meta_path(path, full, sizeof full)) return EFI_INVALID_PARAMETER;

    /* mode 의미:
     *   READ              : 기존 파일 read-only.
     *   WRITE             : create-or-truncate — 기존 파일은 비우고 새로 쓴다.
     *   READ | WRITE      : 기존 파일 양방향 (truncate 안 함) — in-place 헤더
     *                       수정 등.  파일이 없으면 EFI_NOT_FOUND. */
    int flags;
    if ((mode & (META_MODE_READ | META_MODE_WRITE)) ==
        (META_MODE_READ | META_MODE_WRITE)) {
        flags = O_RDWR;                          /* open existing, no truncate */
    } else if (mode & META_MODE_WRITE) {
        flags = O_WRONLY | O_CREAT | O_TRUNC;
    } else if (mode & META_MODE_READ) {
        flags = O_RDONLY;
    } else {
        return EFI_INVALID_PARAMETER;
    }

    int fd = open(full, flags | O_CLOEXEC, 0644);
    if (fd < 0) return (errno == ENOENT) ? EFI_NOT_FOUND : EFI_DEVICE_ERROR;

    struct meta_file *f = alloc_file();
    if (!f) { close(fd); return EFI_OUT_OF_RESOURCES; }
    f->kind     = META_KIND_FAT;
    f->fd       = fd;
    f->writable = (mode & META_MODE_WRITE) ? TRUE : FALSE;
    *out = f;
    return EFI_SUCCESS;
}

/* RAM-backed file: same file-like API over a caller-provided buffer.  For
 * META_MODE_WRITE the buffer starts empty (msize grows with writes, capped at
 * cap); for META_MODE_READ `cap` is the length of valid data already in buf.
 * No metapartition mount required. */
EFI_STATUS meta_open_mem(void *buf, UINT64 cap, UINTN mode, meta_file_t **out)
{
    if (!buf || !out) return EFI_INVALID_PARAMETER;
    struct meta_file *f = alloc_file();
    if (!f) return EFI_OUT_OF_RESOURCES;
    f->kind  = META_KIND_MEM;
    f->mbuf  = (UINT8 *)buf;
    f->mcap  = cap;
    f->mpos  = 0;
    f->msize = (mode & META_MODE_WRITE) ? 0 : cap;
    *out = f;
    return EFI_SUCCESS;
}

void meta_close(meta_file_t *f)
{
    if (!f) return;
    if (f->kind == META_KIND_FAT && f->fd >= 0) {
        if (f->writable) fsync(f->fd);
        close(f->fd);
        f->fd = -1;
    }
    free_file(f);
}

EFI_STATUS meta_read(meta_file_t *f, void *buf, UINTN size, UINTN *out_read)
{
    if (!f) return EFI_INVALID_PARAMETER;
    if (f->kind == META_KIND_MEM) {
        UINT64 avail = (f->mpos < f->msize) ? (f->msize - f->mpos) : 0;
        UINTN  n     = (size < avail) ? size : (UINTN)avail;
        for (UINTN i = 0; i < n; i++) ((UINT8 *)buf)[i] = f->mbuf[f->mpos + i];
        f->mpos += n;
        if (out_read) *out_read = n;
        return EFI_SUCCESS;
    }
    ssize_t r = read_n(f->fd, buf, (size_t)size);
    if (r < 0) return EFI_DEVICE_ERROR;
    if (out_read) *out_read = (UINTN)r;
    return EFI_SUCCESS;
}

EFI_STATUS meta_write(meta_file_t *f, const void *buf, UINTN size)
{
    if (!f) return EFI_INVALID_PARAMETER;
    if (f->kind == META_KIND_MEM) {
        if (f->mpos + size > f->mcap) return EFI_VOLUME_FULL;
        for (UINTN i = 0; i < size; i++) f->mbuf[f->mpos + i] = ((const UINT8 *)buf)[i];
        f->mpos += size;
        if (f->mpos > f->msize) f->msize = f->mpos;
        return EFI_SUCCESS;
    }
    return (write_all(f->fd, buf, (size_t)size) == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

EFI_STATUS meta_seek(meta_file_t *f, UINT64 offset)
{
    if (!f) return EFI_INVALID_PARAMETER;
    if (f->kind == META_KIND_MEM) {
        if (offset > f->mcap) return EFI_INVALID_PARAMETER;
        f->mpos = offset;
        return EFI_SUCCESS;
    }
    return (lseek(f->fd, (off_t)offset, SEEK_SET) == (off_t)-1)
           ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

UINT64 meta_size(meta_file_t *f)
{
    if (!f) return 0;
    if (f->kind == META_KIND_MEM) return f->msize;
    struct stat st;
    return (fstat(f->fd, &st) == 0) ? (UINT64)st.st_size : 0;
}

UINT64 meta_tell(meta_file_t *f)
{
    if (!f) return 0;
    if (f->kind == META_KIND_MEM) return f->mpos;
    off_t p = lseek(f->fd, 0, SEEK_CUR);
    return (p == (off_t)-1) ? 0 : (UINT64)p;
}

EFI_STATUS meta_prealloc(meta_file_t *f, UINT64 size)
{
    if (!f) return EFI_INVALID_PARAMETER;
    if (f->kind == META_KIND_MEM)            /* advisory: just bounds-check */
        return (size <= f->mcap) ? EFI_SUCCESS : EFI_VOLUME_FULL;
    /* Reserve the blocks up front (avoids ENOSPC mid-write); fall back to a
     * plain size set if the fs lacks fallocate. */
    if (posix_fallocate(f->fd, 0, (off_t)size) == 0) return EFI_SUCCESS;
    return (ftruncate(f->fd, (off_t)size) == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

EFI_STATUS meta_truncate(meta_file_t *f)
{
    if (!f) return EFI_INVALID_PARAMETER;
    if (f->kind == META_KIND_MEM) { f->msize = f->mpos; return EFI_SUCCESS; }
    off_t cur = lseek(f->fd, 0, SEEK_CUR);
    if (cur == (off_t)-1) return EFI_DEVICE_ERROR;
    return (ftruncate(f->fd, cur) == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

/* ================================================================== */
/* Directory enumeration                                               */
/* ================================================================== */

struct meta_dir {
    DIR    *dir;
    BOOLEAN used;
    char    path[512];     /* mountpoint-absolute dir path, for per-entry stat */
};

/* Single slot — only one open dir at a time.  Snapshot UI and gallery
 * never enumerate concurrently. */
static struct meta_dir g_dir;

EFI_STATUS meta_opendir(const char *path, meta_dir_t **out)
{
    if (!g_mounted) return EFI_NOT_READY;
    if (!path || !out) return EFI_INVALID_PARAMETER;
    if (g_dir.used) return EFI_OUT_OF_RESOURCES;

    char full[512];
    if (!meta_path(path, full, sizeof full)) return EFI_INVALID_PARAMETER;

    DIR *d = opendir(full);
    if (!d) return (errno == ENOENT) ? EFI_NOT_FOUND : EFI_DEVICE_ERROR;

    g_dir.dir  = d;
    g_dir.used = TRUE;
    snprintf(g_dir.path, sizeof g_dir.path, "%s", full);
    *out = &g_dir;
    return EFI_SUCCESS;
}

EFI_STATUS meta_readdir(meta_dir_t *d, meta_dirent_t *e, BOOLEAN *eof)
{
    if (!d || !e || !eof) return EFI_INVALID_PARAMETER;
    *eof = FALSE;

    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d->dir);
        if (!de) {
            if (errno != 0) return EFI_DEVICE_ERROR;
            *eof = TRUE;
            return EFI_SUCCESS;
        }
        if (de->d_name[0] == '.' &&
            (de->d_name[1] == 0 ||
             (de->d_name[1] == '.' && de->d_name[2] == 0))) continue;

        UINTN i = 0;
        while (i + 1 < sizeof(e->name) && de->d_name[i]) {
            e->name[i] = de->d_name[i];
            i++;
        }
        e->name[i] = 0;

        char full[1024];
        snprintf(full, sizeof full, "%s/%s", d->path, de->d_name);
        struct stat st;
        if (stat(full, &st) == 0) {
            e->size         = (UINT64)st.st_size;
            e->dos_datetime = unix_to_dos_dt(st.st_mtime);
            e->is_dir       = S_ISDIR(st.st_mode) ? TRUE : FALSE;
        } else {
            e->size = 0; e->dos_datetime = 0; e->is_dir = FALSE;
        }
        return EFI_SUCCESS;
    }
}

void meta_closedir(meta_dir_t *d)
{
    if (!d) return;
    if (d->dir) closedir(d->dir);
    d->dir  = NULL;
    d->used = FALSE;
}
