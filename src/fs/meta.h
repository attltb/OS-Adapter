#ifndef FS_META_H
#define FS_META_H

#include <efi.h>
#include "tools/host_disk.h"

/*
 * File-based metadata access on the OS Adapter metadata partition (FAT).
 *
 * Lifecycle: call meta_mount() once, early.  The environment hands the
 * mountpoint in (META_MOUNT — DESIGN-META-KERNEL-FS.md §2); without it the
 * boot disk's META partition is looked up in /proc/mounts.  The volume stays
 * mounted for the rest of the session.  Callers (cmos, disk boot config, snapshot) use the file
 * API below instead of raw sector I/O.
 *
 * Re-entrancy: FatFs is configured single-threaded; callers must not
 * cross open handles across interrupt/exception contexts.
 */

typedef struct meta_file meta_file_t;

/* ---- Volume management ---- */

/* Take the META mount: $META_MOUNT, else (boot != NULL) the kernel mount of
 * boot's `OS Adapter_Meta` partition found via /proc/mounts.  Idempotent. */
EFI_STATUS meta_mount(host_disk_t *boot);

/* The mounted META directory (the machine folder), or NULL. */
const char *meta_mount_path(void);

/* Where the shared read-only assets live (MIDI/ — SoundFont, MT-32/SC-55/AWE ROMs):
 * $OSA_ASSETS when set (an install folder's boot/, DESIGN-INSTALL-LAYOUT.md — the
 * machine folder holds only that machine's state), else $META_MOUNT (the appliance
 * META partition carries them itself).  NULL when neither is set. */
const char *meta_asset_root(void);

/* The shared disk pool (DESIGN-INSTALL-LAYOUT.md §머신 = 설정 · 디스크 = 공유 풀): the
 * directory hard disk images live in, which `image = NAME` in TOPOLOGY.INI is relative
 * to.  $OSA_POOL (every launcher hands it over: appliance-init · the Manager's re-exec =
 * <install>/disks · the dev-box harness = its run's own directory), else — a machine
 * folder inside an install folder (…/machines/<name>) — that install's disks/.  NULL =
 * no pool (a lone machine folder with no OSA_POOL: image slots stay empty). */
const char *meta_pool_dir(void);
/* The META path prefix the pool volume's paths go through (meta_set_dir_override → the
 * pool) — ':' cannot be in a file name on any volume, so no real folder shadows it. */
#define META_POOL_PREFIX "/:POOL"

/* The machine's name: $OSA_MACHINE, else the machine folder's own name.  "" = none. */
const char *meta_machine_name(void);

/* Send paths under `prefix` ("/SNAPSHOT", "/SCREENSHOT") to host directory `dir`
 * instead of the machine folder; empty/NULL dir = back to the machine folder. */
void meta_set_dir_override(const char *prefix, const char *dir);

/* Unmount and release the diskio backend. */
EFI_STATUS meta_unmount(void);

/* Is the metadata volume currently mounted? */
BOOLEAN meta_is_mounted(void);

/* Free bytes on the metadata volume (0 if unmounted or query fails). */
UINT64 meta_free_bytes(void);

/* ---- Whole-file convenience (for small, fixed-size files) ---- */

/* Read entire file into buf (up to bufsize bytes).  *out_size set to
 * bytes actually read.  Returns EFI_NOT_FOUND if the file doesn't exist. */
EFI_STATUS meta_read_file(const char *path, void *buf, UINTN bufsize, UINTN *out_size);

/* Write/overwrite a file in one call.  Creates the file (CREATE_ALWAYS). */
EFI_STATUS meta_write_file(const char *path, const void *buf, UINTN size);

/* Dump the serial log ring to /HOSTLOG.TXT on the meta FAT (post-mortem across a
 * bare-metal freeze — read it from a host OS afterward).  See meta.c. */
EFI_STATUS meta_log_flush(void);

/* Same, to an arbitrary path.  Used to freeze the boot-time serial log to
 * /BOOTLOG.TXT at guest take-over, so the live /HOSTLOG.TXT ring (which the
 * jit post-mortem overwrites during guest execution) doesn't bury the
 * device-init section. */
EFI_STATUS meta_log_flush_to(const char *path);

/* ---- Serial log auto-flush (opt-in) ----
 *
 * The log ring is 128 KB.  With a class enabled (`log pci on`) it wraps in seconds,
 * so by the time Ctrl+Alt+L is pressed the interesting head is already gone.  When
 * armed, this drains the ring to numbered segments on the META FAT before it can
 * wrap, and nothing is lost.
 *
 * OFF by default — it writes to disk and costs a compare per ui_tick.  Arm with
 * LOG_AUTOFLUSH=1 at launch, or the console's `autoflush on`.
 *
 * Output: /HLOG000.TXT, /HLOG001.TXT, …  Read them in order (`cat HLOG*.TXT`). */
void    meta_log_autoflush_poll(void);        /* called from ui_tick; no-op when off */
void    meta_log_autoflush_set(BOOLEAN on);   /* console `autoflush` + env arming     */
BOOLEAN meta_log_autoflush_get(void);

/* ---- Filesystem ops ---- */

BOOLEAN    meta_file_exists(const char *path);
/* Host path of a volume-absolute path ("/VIDEO/VID001.MKV") — FALSE if not mounted / too long. */
BOOLEAN    meta_host_path(const char *rel, char *out, UINTN cap);
EFI_STATUS meta_unlink(const char *path);
EFI_STATUS meta_rename(const char *from, const char *to);   /* EFI_ACCESS_DENIED = `to` exists */
EFI_STATUS meta_replace(const char *from, const char *to);  /* rename over `to` (atomic) */
EFI_STATUS meta_mkdir(const char *path);   /* Idempotent (FR_EXIST → OK) */

/* ---- Streaming API (for snapshot files ~1 MB) ---- */

#define META_MODE_READ   0x1
#define META_MODE_WRITE  0x2    /* Implies CREATE_ALWAYS */

EFI_STATUS meta_open(const char *path, UINTN mode, meta_file_t **out);
/* RAM-backed file presenting the same read/write/seek/tell API over a caller
 * buffer (no metapartition).  WRITE: buf starts empty, grows to cap.  READ:
 * cap = length of valid data in buf.  For fast diff snapshots. */
EFI_STATUS meta_open_mem(void *buf, UINT64 cap, UINTN mode, meta_file_t **out);
void       meta_close(meta_file_t *f);

EFI_STATUS meta_read (meta_file_t *f, void *buf, UINTN size, UINTN *out_read);
EFI_STATUS meta_write(meta_file_t *f, const void *buf, UINTN size);
EFI_STATUS meta_seek (meta_file_t *f, UINT64 offset);
UINT64     meta_size (meta_file_t *f);
UINT64     meta_tell (meta_file_t *f);   /* current read/write pointer */

/* Preallocate contiguous space on a just-opened write-mode file.
 * Reduces fragmentation on large sequential writes (snapshots). */
EFI_STATUS meta_prealloc(meta_file_t *f, UINT64 size);

/* Truncate the file at the current write pointer.  Pairs with
 * meta_prealloc when the actual payload turns out smaller than the
 * prealloc estimate (e.g. a compressed snapshot). */
EFI_STATUS meta_truncate(meta_file_t *f);

/* ---- Directory enumeration ---- */

typedef struct meta_dir meta_dir_t;

/* One directory entry.  The machine folder is a host directory (its own long
 * names, UTF-8) — names up to META_NAME_MAX − 1 bytes.  (It used to be a FAT
 * partition with LFN disabled, hence the old 13-byte name: a longer name was
 * cut there, mid-character for UTF-8, and lost its extension.)
 * `dos_datetime` = (FILINFO.fdate << 16) | FILINFO.ftime — directly
 * comparable for sort.  Unpacked: y=1980+(d>>9), m=(d>>5)&0xF, d&0x1F;
 * h=t>>11, min=(t>>5)&0x3F, s=2*(t&0x1F). */
#define META_NAME_MAX 256
typedef struct {
    char    name[META_NAME_MAX];
    UINT64  size;
    UINT32  dos_datetime;
    BOOLEAN is_dir;
} meta_dirent_t;

/* Open a directory at `path` (e.g. "/SCREENSHOT").  Single-slot pool —
 * only one directory may be open at a time.  Pair with meta_closedir. */
EFI_STATUS meta_opendir(const char *path, meta_dir_t **out);

/* Read next entry.  On end-of-directory, *eof = TRUE and *e is undefined.
 * "." and ".." entries are skipped silently. */
EFI_STATUS meta_readdir(meta_dir_t *d, meta_dirent_t *e, BOOLEAN *eof);

void       meta_closedir(meta_dir_t *d);

#endif /* FS_META_H */
