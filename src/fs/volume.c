/*
 * fs/volume.c — host file system enumeration + dispatch.
 *
 * Walks the host_disk list, parses partition tables (GPT/MBR), probes
 * each non-excluded partition for a recognized FS, and exposes the
 * matches via the fs/volume.h API.  Per-FS operations dispatch to a
 * backend (fs_fat / fs_ext / fs_ntfs).
 *
 * Excluded:
 *   - The ESP (boot loader, never guest media).
 *   - Another install's META (only our own boot disk's META is enrolled).
 *   - Our Data partition (`OS Adapter_Data` — the guest disk images live
 *     there, and the guest is writing them; DESIGN-GUEST-DISK.md).
 *   - Guest image disks (host_disk_t.is_guest_image) — the guest's own disk.
 */

#include <sys/statvfs.h>
#include <efi.h>
#include <efilib.h>

#include "volume.h"
#include "internal.h"
#include "volume_ref.h"
#include "driver/disk/gpt.h"
#include "tools/host_disk.h"
#include "vmm.h"          /* vmm_selftest_wanted — SELFTEST=fs */
#include <sys/stat.h>
#include <stdio.h>        /* snprintf — fs_ref_host_path */
#include <string.h>     /* SELFTEST=fs — file-backed volumes are not mountable */

#include "tools/serial.h"
#include "tools/tsc.h"        /* host_boot_stamp — 이 단계가 POST 에서 2 s 를 썼다 */
#include "guest/disk/disk.h"   /* disk_host_is_passthrough — picker interlock */
#include "meta.h"              /* folder META enrolled as a volume */
#include <unistd.h>
#include <stdlib.h>
#include <limits.h>
#include <dirent.h>

/* ================================================================== */
/* Volume / handle pools                                                */
/* ================================================================== */

#define MAX_VOLUMES_ENUM    32   /* enumerated entries */
#define MAX_OPEN_VOLUMES     8   /* simultaneous mounts (FF_VOLUMES-1) */
#define MAX_OPEN_DIRS        4
/* A mixed-mode CD image is commonly one .bin PER TRACK (Redump's multi-track PC discs; a data
 * track + 13 audio tracks = 14 files), and the CD backend keeps every FILE of its cue open for the
 * life of the disc (MAX_BACKEND_FILES = 99) — at 8, such a disc failed to open at its 9th track
 * («[CD-BE] cue file open failed»).  A handle here is a few bytes; the real resource is a host fd. */
#define MAX_OPEN_FILES     128

static fs_volume_info_t enum_info[MAX_VOLUMES_ENUM];
/* Backing partition info — needed by fs_volume_open to bind/mount.
 * Identity fields (gpt_partition_guid / mbr_disk_signature) feed the
 * encode/open_by_ref helpers; gpt_guid_valid distinguishes GPT-sourced
 * entries from MBR/META ones (where the GUID slot is unused). */
static struct {
    host_disk_t *hd;
    UINT64       lba_offset;
    UINT64       size_bytes;
    fs_type_t    type;
    UINT8        host_disk_idx;
    UINT8        partition_idx;
    char         label[FS_LABEL_MAX];
    BOOLEAN      gpt_guid_valid;
    UINT8        gpt_partition_guid[16];
    UINT32       mbr_disk_signature;
    BOOLEAN      from_mbr;
    BOOLEAN      whole;     /* §whole-vol: no partition table · mbr_disk_signature = the volume's serial (volume_ref.h) */
    BOOLEAN      is_meta;
    BOOLEAN      is_pool;   /* the shared disk pool folder (also FS_TYPE_META · no host disk) */
    char         devpath[64];   /* §box-picker: a host partition by its /dev node (no host disk) */
    const char  *folder;    /* §folder-vol: a library disk's source folder standing in for its image (no host disk) */
} enum_partitions[MAX_VOLUMES_ENUM];
static UINTN enum_count;

static fs_volume_t volume_pool[MAX_OPEN_VOLUMES];
static fs_dir_t    dir_pool   [MAX_OPEN_DIRS];
static fs_file_t   file_pool  [MAX_OPEN_FILES];

static fs_volume_t *alloc_volume(void)
{
    for (UINTN i = 0; i < MAX_OPEN_VOLUMES; i++)
        if (!volume_pool[i].in_use) {
            for (UINTN k = 0; k < sizeof(fs_volume_t); k++)
                ((UINT8 *)&volume_pool[i])[k] = 0;
            volume_pool[i].in_use = TRUE;
            return &volume_pool[i];
        }
    return NULL;
}
static void free_volume(fs_volume_t *v) { if (v) v->in_use = FALSE; }

static fs_dir_t *alloc_dir(void)
{
    for (UINTN i = 0; i < MAX_OPEN_DIRS; i++)
        if (!dir_pool[i].in_use) {
            for (UINTN k = 0; k < sizeof(fs_dir_t); k++)
                ((UINT8 *)&dir_pool[i])[k] = 0;
            dir_pool[i].in_use = TRUE;
            return &dir_pool[i];
        }
    return NULL;
}
static void free_dir(fs_dir_t *d) { if (d) d->in_use = FALSE; }

static fs_file_t *alloc_file(void)
{
    for (UINTN i = 0; i < MAX_OPEN_FILES; i++)
        if (!file_pool[i].in_use) {
            for (UINTN k = 0; k < sizeof(fs_file_t); k++)
                ((UINT8 *)&file_pool[i])[k] = 0;
            file_pool[i].in_use = TRUE;
            return &file_pool[i];
        }
    return NULL;
}
static void free_file(fs_file_t *f) { if (f) f->in_use = FALSE; }

/* ================================================================== */
/* Helpers                                                              */
/* ================================================================== */

static BOOLEAN guid_eq(const UINT8 *a, const UINT8 *b)
{
    for (int i = 0; i < 16; i++) if (a[i] != b[i]) return FALSE;
    return TRUE;
}

/* ================================================================== */
/* Probe dispatch                                                       */
/* ================================================================== */

static fs_type_t probe_partition(host_disk_t *hd, UINT64 lba_offset,
                                 char *label_out, UINT64 *size_out)
{
    fs_type_t t;
    if ((t = fs_fat_probe (hd, lba_offset, label_out, size_out)) != FS_TYPE_UNKNOWN)
        return t;
    if ((t = fs_ntfs_probe(hd, lba_offset, label_out, size_out)) != FS_TYPE_UNKNOWN)
        return t;
    if ((t = fs_ext_probe (hd, lba_offset, label_out, size_out)) != FS_TYPE_UNKNOWN)
        return t;
    return FS_TYPE_UNKNOWN;
}

static const char *fs_type_name(fs_type_t t)
{
    switch (t) {
    case FS_TYPE_FAT:  return "FAT";
    case FS_TYPE_NTFS: return "NTFS";
    case FS_TYPE_EXT:  return "ext";
    case FS_TYPE_META: return "META";
    default:           return "unknown";
    }
}

/* ================================================================== */
/* Partition table parsing                                              */
/* ================================================================== */

static UINT8 sector_buf[512] __attribute__((aligned(512)));

/* Find a free enum slot.  An entry is free if its backing host_disk
 * pointer is NULL — either never used or released by detach.  Hot-plug
 * cycles reuse holes so the table doesn't grow without bound. */
static UINTN alloc_enum_slot(void)
{
    for (UINTN i = 0; i < enum_count; i++) {
        if (!enum_partitions[i].hd && !enum_partitions[i].is_meta && !enum_partitions[i].is_pool &&
            !enum_partitions[i].devpath[0] && !enum_partitions[i].folder) {
            /* Zero out the reused slot before fill_enum_slot stamps it. */
            for (UINTN k = 0; k < sizeof(enum_partitions[0]); k++)
                ((UINT8 *)&enum_partitions[i])[k] = 0;
            for (UINTN k = 0; k < sizeof(enum_info[0]); k++)
                ((UINT8 *)&enum_info[i])[k] = 0;
            return i;
        }
    }
    if (enum_count >= MAX_VOLUMES_ENUM) return MAX_VOLUMES_ENUM;
    return enum_count++;
}

/* Common tail — fills enum slot n once identity + type are known. */
static void fill_enum_slot(UINTN n, host_disk_t *hd, UINT8 hd_idx,
                           UINT8 part_idx, UINT64 starting_lba,
                           UINT64 size_bytes, fs_type_t t,
                           const char *label, BOOLEAN hidden)
{
    enum_partitions[n].hd            = hd;
    enum_partitions[n].lba_offset    = starting_lba;
    enum_partitions[n].size_bytes    = size_bytes;
    enum_partitions[n].type          = t;
    enum_partitions[n].host_disk_idx = hd_idx;
    enum_partitions[n].partition_idx = part_idx;
    if (label) {
        for (UINTN k = 0; k < FS_LABEL_MAX; k++)
            enum_partitions[n].label[k] = label[k];
    }

    enum_info[n].type            = t;
    enum_info[n].size_bytes      = size_bytes;
    enum_info[n].host_disk_idx   = hd_idx;
    enum_info[n].partition_idx   = part_idx;
    enum_info[n].hidden          = hidden;
    /* `disabled` (raw-passthrough interlock) is computed dynamically at
     * fs_volume_get_info/get_visible time, not cached here — the enum is built
     * once at boot but a disk can be assigned to a guest slot mid-session. */
    if (label) {
        for (UINTN k = 0; k < FS_LABEL_MAX; k++)
            enum_info[n].label[k] = label[k];
    }
    UINTN dm = 0;
    while (hd && dm + 1 < sizeof(enum_info[n].disk_model) && hd->model[dm]) {
        enum_info[n].disk_model[dm] = hd->model[dm];
        dm++;
    }
    enum_info[n].disk_model[dm] = 0;
}

/* Generic GPT/MBR partition: probe FS, skip if unknown.  Returns the
 * enum slot index (so callers can stamp identity fields), or
 * MAX_VOLUMES_ENUM on rejection. */
static UINTN add_volume(host_disk_t *hd, UINT8 hd_idx, UINT8 part_idx,
                        UINT64 starting_lba, UINT64 ending_lba)
{
    UINT64 size_bytes = (ending_lba >= starting_lba)
                       ? (ending_lba - starting_lba + 1) * 512ULL
                       : 0;

    char label[FS_LABEL_MAX] = { 0 };
    UINT64 probed_size = size_bytes;
    /* probe_partition (libblkid) fills both the type and the real volume label. */
    fs_type_t t = probe_partition(hd, starting_lba, label, &probed_size);
    if (t == FS_TYPE_UNKNOWN) return MAX_VOLUMES_ENUM;

    UINTN n = alloc_enum_slot();
    if (n >= MAX_VOLUMES_ENUM) return MAX_VOLUMES_ENUM;
    fill_enum_slot(n, hd, hd_idx, part_idx, starting_lba, size_bytes, t,
                   label, FALSE);
    return n;
}

/* The booted instance's META partition: skips probe (we know it's FAT but mount
 * via the fs_meta backend instead).  Shown in the picker (hidden=FALSE) — META is
 * now a public partition and the bundled FreeDOS loads from it, so the user should
 * see and manage it (DESIGN-META-KERNEL-FS.md). */
static void add_volume_meta(host_disk_t *hd, UINT8 hd_idx, UINT8 part_idx,
                            UINT64 starting_lba, UINT64 ending_lba,
                            const UINT8 part_guid[16])
{
    UINT64 size_bytes = (ending_lba >= starting_lba)
                       ? (ending_lba - starting_lba + 1) * 512ULL
                       : 0;

    /* Show META's real FAT label (e.g. "OS Adapter") like any other volume, not
     * a hardcoded role tag — distinct labels (META vs the guest's FreeDOS) are
     * the user-facing identity, same as Thunar shows.  probe_partition fills the
     * label via libblkid; we keep FS_TYPE_META for the fs_meta backend dispatch. */
    char label[FS_LABEL_MAX] = { 0 };
    UINT64 meta_sz = 0;
    (void)probe_partition(hd, starting_lba, label, &meta_sz);

    UINTN n = alloc_enum_slot();
    if (n >= MAX_VOLUMES_ENUM) return;
    fill_enum_slot(n, hd, hd_idx, part_idx, starting_lba, size_bytes,
                   FS_TYPE_META, label, FALSE);
    enum_partitions[n].is_meta        = TRUE;
    enum_partitions[n].gpt_guid_valid = TRUE;
    for (int i = 0; i < 16; i++)
        enum_partitions[n].gpt_partition_guid[i] = part_guid[i];
}

static void scan_gpt_disk(host_disk_t *hd, UINT8 hd_idx)
{
    /* Read GPT header at LBA 1. */
    if (EFI_ERROR(host_disk_read(hd, 1, 1, sector_buf))) return;
    gpt_header_t hdr;
    for (UINTN i = 0; i < sizeof(hdr); i++)
        ((UINT8 *)&hdr)[i] = sector_buf[i];
    if (hdr.signature != GPT_SIGNATURE) return;
    if (hdr.partition_entry_size < 128 || hdr.partition_entry_size > 512) return;

    UINT32 count = hdr.num_partition_entries;
    if (count > 128) count = 128;     /* safety */
    UINT32 per_sector = 512 / hdr.partition_entry_size;
    if (per_sector == 0) return;

    UINT64 lba = hdr.partition_entry_lba;
    UINT32 read = 0;
    UINT8  pidx = 0;

    static const UINT8 zero_guid     [16] = { 0 };
    /* EFI System Partition type C12A7328-F81F-11D2-BA4B-00A0C93EC93B (on-disk
     * mixed-endian form).  An ESP holds the boot loader, never guest media, so
     * keep it out of the picker even though libblkid identifies it as FAT. */
    static const UINT8 esp_type_guid [16] = {
        0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
        0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
    };

    while (read < count) {
        if (EFI_ERROR(host_disk_read(hd, lba, 1, sector_buf))) break;
        for (UINT32 j = 0; j < per_sector && read < count; j++, read++) {
            const gpt_entry_t *e =
                (const gpt_entry_t *)(sector_buf + j * hdr.partition_entry_size);
            if (guid_eq(e->type_guid, zero_guid)) continue;
            if (guid_eq(e->type_guid, esp_type_guid)) { pidx++; continue; }
            /* OS Adapter metadata partition (matched by GPT name, since the type
             * is generic FAT): only OUR boot disk's META is enrolled (so refs
             * can resolve `meta:/...` and the picker can browse it).  Another
             * install's META stays out. */
            if (gpt_entry_name_eq(e, OS_ADAPTER_META_GPT_NAME)) {
                /* …and none at all when the machine folder is a folder (enrolled below): an old
                 * install's META on the same disk would take its row and its `meta:` refs. */
                if (hd->is_host_disk && e->starting_lba == hd->meta_lba && !meta_is_mounted()) {
                    add_volume_meta(hd, hd_idx, pidx,
                                    e->starting_lba, e->ending_lba,
                                    e->unique_guid);
                }
                pidx++;
                continue;
            }
            if (gpt_entry_name_eq(e, OS_ADAPTER_DATA_GPT_NAME)) { pidx++; continue; }
            UINTN n = add_volume(hd, hd_idx, pidx,
                                 e->starting_lba, e->ending_lba);
            if (n < MAX_VOLUMES_ENUM) {
                enum_partitions[n].gpt_guid_valid = TRUE;
                for (int i = 0; i < 16; i++)
                    enum_partitions[n].gpt_partition_guid[i] =
                        e->unique_guid[i];
            }
            pidx++;
        }
        lba++;
    }
}

static void mark_mbr_identity(UINTN n, host_disk_t *hd)
{
    if (n >= MAX_VOLUMES_ENUM) return;
    enum_partitions[n].from_mbr           = TRUE;
    enum_partitions[n].mbr_disk_signature = hd->mbr_disk_signature;
}

static void scan_mbr_disk(host_disk_t *hd, UINT8 hd_idx)
{
    /* Read MBR at LBA 0. */
    if (EFI_ERROR(host_disk_read(hd, 0, 1, sector_buf))) return;

    /* If LBA 0 itself looks like a known FS (FAT BPB, NTFS BPB) it is
     * a "naked" filesystem on the whole disk — common for raw mkfs
     * output (mkfs.fat without partitioning, mkntfs --quick).  These
     * carry the 0x55AA signature too, so the MBR-partition path below
     * would otherwise misparse the boot-code bytes at 446-509 as a
     * partition table.  Probe first, skip MBR walk on hit.  ext4
     * stores its superblock at offset 1024 so a naked-ext disk has no
     * 0x55AA and falls through to the superfloppy-without-sig branch
     * already handled at the bottom. */
    {
        char label[FS_LABEL_MAX] = { 0 };
        UINT64 size = hd->total_sectors * 512ULL;
        fs_type_t naked = probe_partition(hd, 0, label, &size);
        if (naked != FS_TYPE_UNKNOWN) {
            UINTN n = add_volume(hd, hd_idx, 0, 0, hd->total_sectors - 1);
            mark_mbr_identity(n, hd);
            if (n < MAX_VOLUMES_ENUM) {
                UINT32 id = hd->mbr_volser;
                if (naked == FS_TYPE_EXT && !EFI_ERROR(host_disk_read(hd, 2, 1, sector_buf)))      /* s_uuid */
                    id = (UINT32)sector_buf[0x68] << 24 | (UINT32)sector_buf[0x69] << 16 | (UINT32)sector_buf[0x6A] << 8 | sector_buf[0x6B];
                enum_partitions[n].whole              = TRUE;
                enum_partitions[n].mbr_disk_signature = id;
            }
            return;
        }
    }

    if (sector_buf[510] != 0x55 || sector_buf[511] != 0xAA) {
        /* No MBR signature and naked FS probe failed — could still be
         * a non-FAT/NTFS superfloppy (e.g. ext4 — superblock at LBA 2).
         * The naked probe above already covered that path; nothing
         * more to do. */
        return;
    }

    for (UINT8 i = 0; i < 4; i++) {
        const UINT8 *e = sector_buf + 446 + i * 16;
        UINT8  type = e[4];
        if (type == 0) continue;           /* empty */
        if (type == 0xEE) continue;        /* protective MBR — handled by GPT path */
        UINT32 plba  = (UINT32)e[ 8] | ((UINT32)e[ 9] <<  8) |
                       ((UINT32)e[10] << 16) | ((UINT32)e[11] << 24);
        UINT32 psize = (UINT32)e[12] | ((UINT32)e[13] <<  8) |
                       ((UINT32)e[14] << 16) | ((UINT32)e[15] << 24);
        if (plba == 0 || psize == 0) continue;
        UINTN n = add_volume(hd, hd_idx, i, plba, (UINT64)plba + psize - 1);
        mark_mbr_identity(n, hd);
    }
}

/* ================================================================== */
/* Public API                                                           */
/* ================================================================== */

/* ---- §box-picker — the box runner's volumes (DESIGN-INSTALL-LAYOUT.md §박스 실행기 · 2026-11-25 user) -------------
 * The box runs as the user on the host OS: it opens no disk of this computer (its own passthrough disks
 * aside), so the partitions come from sysfs + the udev database — what lsblk and the file manager read —
 * and a volume is reached through its mount (udisks mounts one that is not, as the file manager would).
 * Every disk is listed but the machine's passthrough disks (the guest holds those raw).  The identities are
 * the partition's own (GPT partition GUID · MBR signature + index): a ref made here is the one the
 * appliance resolves, and back. */
static int box_mode(void) { const char *r = getenv("OSA_REMOTE"); return r && atoi(r) > 0; }

static void udev_prop(const char *dbfile, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    FILE *f = fopen(dbfile, "r");
    if (!f) return;
    char l[512];
    size_t kl = strlen(key);
    while (fgets(l, sizeof l, f))
        if (!strncmp(l, "E:", 2) && !strncmp(l + 2, key, kl) && l[2 + kl] == '=') {
            l[strcspn(l, "\n")] = 0;
            snprintf(out, cap, "%s", l + 3 + kl);
            break;
        }
    fclose(f);
}

static BOOLEAN read_line(const char *path, char *out, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return FALSE;
    BOOLEAN ok = fgets(out, (int)cap, f) != NULL;
    fclose(f);
    if (ok) out[strcspn(out, "\n")] = 0;
    return ok;
}

static BOOLEAN parse_guid_text(const char *s, UINT8 g[16])
{
    /* «xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx» → the on-disk (mixed-endian) bytes, as the GPT entry holds them */
    unsigned a, b, c, d[8];
    if (sscanf(s, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &a, &b, &c,
               &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7]) != 11) return FALSE;
    g[0] = (UINT8)a; g[1] = (UINT8)(a >> 8); g[2] = (UINT8)(a >> 16); g[3] = (UINT8)(a >> 24);
    g[4] = (UINT8)b; g[5] = (UINT8)(b >> 8);
    g[6] = (UINT8)c; g[7] = (UINT8)(c >> 8);
    for (int i = 0; i < 8; i++) g[8 + i] = (UINT8)d[i];
    return TRUE;
}

/* §folder-vol (2026-11-27 user · tools/wnew.sh) — a picker-only library disk (experiments/lib/<name>.img: GPT + one
 * ext4 partition) as the FOLDER it was baked from (experiments/lib/<name>/ — the volume root, less the top-level «__*»
 * materials, tools/disks/build-disk.sh).  On Windows the image's ext4 cannot be read (no kernel mount there —
 * host/win/posix_host_win.c), but its folder sits on an NTFS volume Windows reads.  Given the image's partition GUID
 * and label, the folder is that volume to the Picker and to `gpt:<guid>:/…` refs (an ini's pre-inserted CD).
 * Read-only like the disk: a write-back open takes the overlay (image_disk · OSA_MEDIA_OVERLAY_DIR), never the folder.
 *   OSA_FOLDER_VOLUMES = <guid>|<label>|<folder>[;…]      («|» and «;»: a Windows path has «:» and «\» of its own) */
static void scan_folder_volumes(void)
{
    static char buf[4096];
    const char *env = getenv("OSA_FOLDER_VOLUMES");
    if (!env || !*env) return;
    snprintf(buf, sizeof buf, "%s", env);
    char *save = NULL;
    for (char *e = strtok_r(buf, ";", &save); e; e = strtok_r(NULL, ";", &save)) {
        char *lbl = strchr(e, '|'), *dir = lbl ? strchr(lbl + 1, '|') : NULL;
        if (!dir) { fprintf(stderr, "[folder-vol] bad entry «%s» (want <guid>|<label>|<folder>)\n", e); continue; }
        *lbl++ = 0; *dir++ = 0;
        UINT8 g[16];
        struct stat st;
        if (!parse_guid_text(e, g)) { fprintf(stderr, "[folder-vol] bad GUID «%s»\n", e); continue; }
        if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) { fprintf(stderr, "[folder-vol] %s: not a folder\n", dir); continue; }
        UINTN m = alloc_enum_slot();
        if (m >= MAX_VOLUMES_ENUM) break;
        fill_enum_slot(m, NULL, 0xFD, 0, 0, 0, FS_TYPE_EXT, lbl, FALSE);
        enum_partitions[m].folder = dir;               /* points into buf (static) */
        enum_partitions[m].gpt_guid_valid = TRUE;
        for (int k = 0; k < 16; k++) enum_partitions[m].gpt_partition_guid[k] = g[k];
        snprintf(enum_info[m].disk_model, sizeof enum_info[m].disk_model, "%s", lbl);
        snprintf(enum_info[m].bus, sizeof enum_info[m].bus, "Dir ");
        fprintf(stderr, "[folder-vol] %s = %s (gpt %s · read-only, writes -> overlay)\n", lbl, dir, e);
    }
}

#ifdef _WIN32
/* §win-picker — the box Picker on Windows: the volumes Windows has mounted (host/win/box_win.c osa_win_volumes) —
 * devpath = the root «D:\», which fs/posix.c browses as it is (Windows needs no mount of ours).  The identities
 * are the partition's own, as on Linux (a ref made here resolves on the appliance and back).  The machine's
 * passthrough disks are left out (KVM_HOST_DISKS «\\.\PhysicalDriveN:…»). */
static void scan_udev_volumes(void)
{
    static osa_win_vol_t v[32];
    const char *pt = getenv("KVM_HOST_DISKS");
    int nv = osa_win_volumes(v, 32);
    for (int i = 0; i < nv; i++) {
        const char *f = v[i].fs;
        fs_type_t t = !strcmp(f, "FAT") || !strcmp(f, "FAT32") || !strcmp(f, "exFAT") ? FS_TYPE_FAT
                    : !strcmp(f, "NTFS") ? FS_TYPE_NTFS : FS_TYPE_UNKNOWN;
        if (t == FS_TYPE_UNKNOWN) continue;
        if (pt && v[i].disk >= 0) {
            char want[40];
            snprintf(want, sizeof want, "PhysicalDrive%d:", v[i].disk);
            if (strstr(pt, want)) continue;
        }
        UINTN m = alloc_enum_slot();
        if (m >= MAX_VOLUMES_ENUM) break;
        char name[FS_LABEL_MAX];
        snprintf(name, sizeof name, "%.2s", v[i].root);                 /* «D:» when there is no label */
        fill_enum_slot(m, NULL, 0xFE, (UINT8)v[i].pidx, 0, v[i].bytes, t, v[i].label[0] ? v[i].label : name, FALSE);
        snprintf(enum_partitions[m].devpath, sizeof enum_partitions[m].devpath, "%s", v[i].root);
        snprintf(enum_info[m].disk_model, sizeof enum_info[m].disk_model, "%s", v[i].model[0] ? v[i].model : "Disk");
        snprintf(enum_info[m].bus, sizeof enum_info[m].bus, "%s", v[i].usb ? "USB " : "Disk");
        if (v[i].gpt) { for (int k = 0; k < 16; k++) enum_partitions[m].gpt_partition_guid[k] = v[i].pguid[k];
                        enum_partitions[m].gpt_guid_valid = TRUE; }
        else if (v[i].whole) { enum_partitions[m].from_mbr = enum_partitions[m].whole = TRUE; enum_partitions[m].mbr_disk_signature = v[i].serial; }
        else if (v[i].sig) { enum_partitions[m].from_mbr = TRUE; enum_partitions[m].mbr_disk_signature = v[i].sig; }
    }
}
#else
static void scan_udev_volumes(void)
{
    const char *pt = getenv("KVM_HOST_DISKS");        /* the passthrough disks: «/dev/sdb:fd=N,…» */
    DIR *dir = opendir("/sys/class/block");
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        const char *n = e->d_name;
        if (n[0] == '.' || !strncmp(n, "loop", 4) || !strncmp(n, "ram", 3) || !strncmp(n, "zram", 4) ||
            !strncmp(n, "sr", 2) || !strncmp(n, "dm-", 3) || !strncmp(n, "md", 2)) continue;
        char p[400], devno[32], parent[64] = "";
        snprintf(p, sizeof p, "/sys/class/block/%s/dev", n);
        if (!read_line(p, devno, sizeof devno)) continue;
        snprintf(p, sizeof p, "/sys/class/block/%s/partition", n);
        BOOLEAN is_part = access(p, F_OK) == 0;
        if (is_part) {                                 /* the parent disk: the directory above, by its real path */
            char lk[400], real[PATH_MAX];
            snprintf(lk, sizeof lk, "/sys/class/block/%s", n);
            if (realpath(lk, real)) {
                char *sl = strrchr(real, '/');
                if (sl) { *sl = 0; sl = strrchr(real, '/'); if (sl) snprintf(parent, sizeof parent, "%s", sl + 1); }
            }
        } else snprintf(parent, sizeof parent, "%s", n);
        if (pt && parent[0]) {                         /* the guest's disk: not the host's to browse */
            char want[80];
            snprintf(want, sizeof want, "/dev/%s:", parent);
            if (strstr(pt, want)) continue;
        }
        char db[64], fst[32], lbl[FS_LABEL_MAX], puuid[64], scheme[16], num[8];
        snprintf(db, sizeof db, "/run/udev/data/b%s", devno);
        udev_prop(db, "ID_FS_TYPE", fst, sizeof fst);
        if (!fst[0]) continue;
        fs_type_t t = !strcmp(fst, "vfat") || !strcmp(fst, "exfat") || !strcmp(fst, "msdos") ? FS_TYPE_FAT
                    : !strncmp(fst, "ext", 3) ? FS_TYPE_EXT : !strncmp(fst, "ntfs", 4) ? FS_TYPE_NTFS : FS_TYPE_UNKNOWN;
        if (t == FS_TYPE_UNKNOWN) continue;
        {   /* ID_FS_LABEL_ENC keeps the label as it is («\x20» for a space · ID_FS_LABEL has «_») */
            char enc[3 * FS_LABEL_MAX];
            udev_prop(db, "ID_FS_LABEL_ENC", enc, sizeof enc);
            size_t o = 0;
            for (const char *c = enc; *c && o + 1 < sizeof lbl; c++) {
                if (c[0] == '\\' && c[1] == 'x' && c[2] && c[3]) { char h[3] = { c[2], c[3], 0 }; lbl[o++] = (char)strtol(h, NULL, 16); c += 3; }
                else lbl[o++] = *c;
            }
            lbl[o] = 0;
        }
        udev_prop(db, "ID_PART_ENTRY_UUID", puuid, sizeof puuid);
        udev_prop(db, "ID_PART_ENTRY_SCHEME", scheme, sizeof scheme);
        udev_prop(db, "ID_PART_ENTRY_NUMBER", num, sizeof num);
        char sz[32] = "0", model[64] = "";
        snprintf(p, sizeof p, "/sys/class/block/%s/size", n);
        read_line(p, sz, sizeof sz);
        snprintf(p, sizeof p, "/sys/block/%s/device/model", parent);
        read_line(p, model, sizeof model);
        for (int k = (int)strlen(model) - 1; k >= 0 && model[k] == ' '; k--) model[k] = 0;
        UINTN m = alloc_enum_slot();
        if (m >= MAX_VOLUMES_ENUM) break;
        UINT8 pidx = num[0] ? (UINT8)(atoi(num) - 1) : 0;
        fill_enum_slot(m, NULL, 0xFE, pidx, 0, strtoull(sz, NULL, 10) * 512ULL, t, lbl[0] ? lbl : n, FALSE);
        snprintf(enum_partitions[m].devpath, sizeof enum_partitions[m].devpath, "/dev/%s", n);
        snprintf(enum_info[m].disk_model, sizeof enum_info[m].disk_model, "%s", model[0] ? model : parent);
        {   /* the bus, as the dropdown shows it: removable (USB) · NVMe · a disk */
            char rm[8] = "0", bus[32] = "";
            snprintf(p, sizeof p, "/sys/block/%s/removable", parent);
            read_line(p, rm, sizeof rm);
            char pdb[64], pdev[32];
            snprintf(p, sizeof p, "/sys/block/%s/dev", parent);
            if (read_line(p, pdev, sizeof pdev)) { snprintf(pdb, sizeof pdb, "/run/udev/data/b%s", pdev); udev_prop(pdb, "ID_BUS", bus, sizeof bus); }
            snprintf(enum_info[m].bus, sizeof enum_info[m].bus, "%s",
                     !strcmp(bus, "usb") || rm[0] == '1' ? "USB " : !strncmp(parent, "nvme", 4) ? "NVMe" : "Disk");
        }
        if (!strcmp(scheme, "gpt") && parse_guid_text(puuid, enum_partitions[m].gpt_partition_guid))
            enum_partitions[m].gpt_guid_valid = TRUE;
        else if (!strcmp(scheme, "dos") && strlen(puuid) >= 11) {    /* «1234abcd-01» */
            enum_partitions[m].from_mbr = TRUE;
            enum_partitions[m].mbr_disk_signature = (UINT32)strtoul(puuid, NULL, 16);
        } else if (!is_part) {                                       /* §whole-vol: «1234-ABCD» · NTFS 16 digits · ext «1234abcd-…» */
            char u[64];
            udev_prop(db, "ID_FS_UUID", u, sizeof u);
            const size_t ul = strlen(u);
            if (ul == 9) memmove(u + 4, u + 5, 5);
            enum_partitions[m].from_mbr = enum_partitions[m].whole = TRUE;
            enum_partitions[m].mbr_disk_signature = ul >= 9 ? (UINT32)strtoul(ul == 16 ? u + 8 : u, NULL, 16) : 0;
        }
    }
    if (dir) closedir(dir);
}
#endif

EFI_STATUS fs_volume_init(void)
{
    enum_count = 0;
    for (UINTN i = 0; i < MAX_VOLUMES_ENUM; i++) {
        for (UINTN k = 0; k < sizeof(enum_info[0]); k++)
            ((UINT8 *)&enum_info[i])[k] = 0;
        for (UINTN k = 0; k < sizeof(enum_partitions[0]); k++)
            ((UINT8 *)&enum_partitions[i])[k] = 0;
    }

    /* The shared disk pool (DESIGN-INSTALL-LAYOUT.md §머신 = 설정 · 디스크 = 공유 풀) — a
     * FOLDER, like the machine folder below, and the first row of the Picker: hard disk
     * images live there.  Served by the fs_meta backend through a META path override
     * (META_POOL_PREFIX), told apart from the machine folder by partition_idx 1. */
    if (meta_is_mounted() && meta_pool_dir()) {
        const char *pd = meta_pool_dir();
        meta_set_dir_override(META_POOL_PREFIX, pd);
        struct statvfs sv;
        UINT64 fb = statvfs(pd, &sv) ? 0 : (UINT64)sv.f_bavail * sv.f_frsize;
        UINTN m = alloc_enum_slot();
        if (m < MAX_VOLUMES_ENUM) {
            fill_enum_slot(m, NULL, 0xFF, 1, 0, fb, FS_TYPE_META, "Disk Pool", FALSE);
            enum_partitions[m].is_pool = TRUE;
        }
    }

    UINTN n = box_mode() ? 0 : host_disk_count();      /* §box-picker: the host's partitions come from udev */
    if (box_mode()) scan_udev_volumes();
    for (UINTN i = 0; i < n && i < 256; i++) {
        host_disk_t *hd = host_disk_get(i);
        if (!hd || !hd->present) continue;
        if (hd->is_guest_image) continue;    /* the guest's own disk */
        if (hd->is_gpt) scan_gpt_disk(hd, (UINT8)i);
        else            scan_mbr_disk(hd, (UINT8)i);
    }

    scan_folder_volumes();

    /* META is a FOLDER (the machine folder — DESIGN-INSTALL-LAYOUT.md), not a
     * partition of a disk we scanned: enroll the mount itself so `meta:/…`
     * refs and the picker reach it the same way.  No host disk behind it. */
    BOOLEAN have_meta = FALSE;
    for (UINTN i = 0; i < enum_count; i++) if (enum_partitions[i].is_meta) have_meta = TRUE;
    if (!have_meta && meta_is_mounted()) {
        UINTN m = alloc_enum_slot();
        if (m < MAX_VOLUMES_ENUM) {
            fill_enum_slot(m, NULL, 0xFF, 0, 0, meta_free_bytes(), FS_TYPE_META,
                           "OS Adapter", FALSE);
            enum_partitions[m].is_meta = TRUE;
        }
    }

    host_boot_stamp("  fs: partitions scanned");

    /* ★NTFS 라벨을 다시 얻으려고 볼륨을 «여는» 루프가 여기 있었다.  근거는
     * 「probe 는 BPB 만 훑으니 라벨이 없다」였는데, 그 서술이 낡았다 —
     * add_volume 의 probe_partition 은 libblkid 를 쓰고 타입과 «진짜 볼륨
     * 라벨» 을 같이 채운다 (그 함수 주석이 그렇게 말하고, 이 파일의 다른
     * 주석과 모순이었다).
     *
     * 실기에서 그 루프는 690 ms 였고 얻은 것이 없었다.  NTFS 3개 중 라벨이
     * 있는 하나는 libblkid 가 이미 채웠고, 나머지 둘은 «루프가 돈 뒤에도»
     * 여전히 비어 있었다 (열거 로그가 루프 뒤에 찍힌다).  라벨이 없는
     * 볼륨은 마운트해도 없다.
     *
     * 그래서 지연이 아니라 제거다.  지연시키면 피커를 처음 열 때 «아무것도
     * 못 얻을 마운트» 로 같은 690 ms 를 무는 것뿐이다. */

    serial_printf("[fs] enumerated %u volume(s):\n", (UINT64)enum_count);
    for (UINTN i = 0; i < enum_count; i++) {
        const fs_volume_info_t *vi = &enum_info[i];
        serial_printf("  [%u] disk%u p%u  %s  '%s'  %u MB  %s\n",
                      (UINT64)i,
                      (UINT64)vi->host_disk_idx,
                      (UINT64)vi->partition_idx,
                      fs_type_name(vi->type),
                      vi->label,
                      (UINT64)(vi->size_bytes / (1024ULL * 1024)),
                      vi->disk_model[0] ? vi->disk_model : "?");
    }

    /* Stage-1/2/3 dev verification: open every supported volume, list its root,
     * and read the first 4 bytes of one non-dir file.
     *
     * ★OFF by default now.  Its removal condition — «once the file picker UI
     * exercises the API for real» — is met: ui_picker.c drives fs_volume_open /
     * fs_dir_open / fs_dir_read and is wired into Setup (ui_setup.c).  And it was
     * not free: it MOUNTS every ext/NTFS volume the machine has and walks its
     * root.  On the dev-box that is one small guest disk and costs nothing; on
     * the appliance it is the user's real 250 GB SSD + 1 TB spindle + three NTFS
     * volumes, and it was the bulk of a 1.8 s POST step we had been reading as a
     * fixed cost of booting on hardware.  ★It is not fixed — it scales with the
     * USER's disks, i.e. it is largest exactly on the machine we care about and
     * ~0 on the machine we watch.  That asymmetry is why it hid for so long.
     *
     * Kept as SELFTEST=fs rather than deleted: exercising the FS stack against
     * real NTFS/ext volumes is still the cheapest smoke test we have for it.
     * Every volume is tried (a failure does not stop the walk) and the run ends
     * in one [fs-selftest] line — a volume is OK when it mounts, its root lists,
     * and (if it has a file) that file opens.
     * ★A volume on a plain image FILE is skipped, not failed: the FS stack reads
     * through a kernel mount, and a file has no partition node to mount (dev-box
     * fixtures; test-picker.sh attaches a loop device as root for that).  With
     * nothing mountable the verdict is SKIP — «not checked» must not read PASS. */
    const BOOLEAN fs_verify = vmm_selftest_wanted("fs");
    UINTN fs_tried = 0, fs_ok = 0, fs_skipped = 0;
    for (UINTN i = 0; fs_verify && i < enum_count; i++) {
        if (enum_info[i].type != FS_TYPE_FAT  &&
            enum_info[i].type != FS_TYPE_EXT  &&
            enum_info[i].type != FS_TYPE_NTFS) continue;
        {
            const char *dp = host_disk_blockdev_path(enum_partitions[i].hd);
            struct stat st;
            if (dp && stat(dp, &st) == 0 && S_ISREG(st.st_mode)) {
                serial_printf("[fs] skip disk%u p%u — file-backed (%a), not mountable\n",
                              (UINT64)enum_info[i].host_disk_idx,
                              (UINT64)enum_info[i].partition_idx, dp);
                fs_skipped++;
                continue;
            }
        }
        fs_tried++;
        BOOLEAN vol_ok = TRUE;
        fs_volume_t *v = NULL;
        EFI_STATUS s = fs_volume_open(i, &v);
        if (EFI_ERROR(s)) {
            serial_printf("[fs] open(%u) failed: status=0x%lx\n", (UINT64)i, (UINT64)s);
            continue;
        }
        serial_printf("[fs] mounted disk%u p%u — listing /\n",
                      (UINT64)enum_info[i].host_disk_idx,
                      (UINT64)enum_info[i].partition_idx);
        fs_dir_t *d = NULL;
        char first_file[FS_NAME_MAX] = { 0 };
        if (!EFI_ERROR(fs_dir_open(v, "/", &d))) {
            fs_dirent_t e;
            UINTN listed = 0;
            while (fs_dir_read(d, &e) == EFI_SUCCESS && listed < 16) {
                serial_printf("  %s %s  %u\n",
                              e.is_dir ? "[D]" : "   ",
                              e.name, (UINT64)e.size_bytes);
                if (!e.is_dir && first_file[0] == 0) {
                    for (UINTN k = 0; k < FS_NAME_MAX && e.name[k]; k++)
                        first_file[k] = e.name[k];
                }
                listed++;
            }
            fs_dir_close(d);
        } else {
            serial_printf("[fs] list / failed\n");
            vol_ok = FALSE;
        }
        if (first_file[0]) {
            char path[FS_NAME_MAX + 2];
            path[0] = '/';
            UINTN k = 0;
            while (first_file[k] && k + 2 < sizeof(path)) {
                path[k + 1] = first_file[k];
                k++;
            }
            path[k + 1] = 0;
            fs_file_t *f = NULL;
            if (!EFI_ERROR(fs_file_open(v, path, &f))) {
                UINT64 sz = 0;
                fs_file_size(f, &sz);
                UINT8 hdr[4] = { 0 };
                UINTN br = 0;
                fs_file_read(f, 0, hdr, sizeof(hdr), &br);
                serial_printf("[fs]  read %s: %u B, first %u bytes "
                              "%02x %02x %02x %02x\n",
                              path, (UINT64)sz, (UINT64)br,
                              (UINT64)hdr[0], (UINT64)hdr[1],
                              (UINT64)hdr[2], (UINT64)hdr[3]);
                fs_file_close(f);
            } else {
                serial_printf("[fs] open file %s failed\n", path);
                vol_ok = FALSE;
            }
        }
        fs_volume_close(v);
        if (vol_ok) fs_ok++;
    }
    if (fs_verify)
        serial_printf("[fs-selftest] %a — %u of %u FAT/ext/NTFS volumes mount, list /, "
                      "open a file (skipped %u file-backed)\n",
                      !fs_tried ? "SKIP" : (fs_ok == fs_tried) ? "PASS" : "FAIL",
                      (UINT64)fs_ok, (UINT64)fs_tried, (UINT64)fs_skipped);
    host_boot_stamp("  fs: volumes enumerated");
    return EFI_SUCCESS;
}

/* Active = slot is currently bound to a host_disk.  Detached slots
 * keep their high-water position but report hd=NULL until the next
 * attach reuses them. */
static BOOLEAN slot_active(UINTN i)
{
    /* a folder META (is_meta, no host disk) is always active */
    return i < enum_count && (enum_partitions[i].hd != NULL || enum_partitions[i].is_meta || enum_partitions[i].is_pool ||
                              enum_partitions[i].devpath[0] || enum_partitions[i].folder);
}

EFI_STATUS fs_volume_attach_disk(struct host_disk_t_tag *hd_arg)
{
    host_disk_t *hd = (host_disk_t *)hd_arg;
    if (!hd || !hd->present) return EFI_INVALID_PARAMETER;

    /* Skip if already enumerated (fs_volume_init or a prior attach
     * already covered this disk). */
    for (UINTN i = 0; i < enum_count; i++) {
        if (slot_active(i) && enum_partitions[i].hd == hd)
            return EFI_SUCCESS;
    }

    /* Find this disk's host_disk index — fs_volume_info.host_disk_idx
     * uses it for UI ordering. */
    UINT8 hd_idx = 0;
    UINTN n = host_disk_count();
    for (UINTN i = 0; i < n && i < 256; i++) {
        if (host_disk_get(i) == hd) { hd_idx = (UINT8)i; break; }
    }

    UINTN before = fs_volume_count();
    if (hd->is_gpt) scan_gpt_disk(hd, hd_idx);
    else            scan_mbr_disk(hd, hd_idx);
    UINTN after = fs_volume_count();
    serial_printf("[fs] hot-plug attach %s — %u new volume(s)\n",
                  hd->model, (UINT64)(after - before));
    return EFI_SUCCESS;
}

void fs_volume_detach_disk(struct host_disk_t_tag *hd_arg)
{
    host_disk_t *hd = (host_disk_t *)hd_arg;
    if (!hd) return;

    UINTN dropped = 0;
    for (UINTN i = 0; i < enum_count; i++) {
        if (enum_partitions[i].hd != hd) continue;
        /* Mark slot inactive — alloc_enum_slot reuses slots whose hd
         * pointer is NULL.  Mounted handles holding fs_volume_t are
         * left alone; they'll error on the next read once the
         * host_disk_read backend reports the disk is gone. */
        enum_partitions[i].hd = NULL;
        for (UINTN k = 0; k < sizeof(enum_info[0]); k++)
            ((UINT8 *)&enum_info[i])[k] = 0;
        dropped++;
    }
    if (dropped)
        serial_printf("[fs] hot-plug detach %s — dropped %u volume(s)\n",
                      hd->model, (UINT64)dropped);
}

UINTN fs_volume_count(void)
{
    UINTN n = 0;
    for (UINTN i = 0; i < enum_count; i++) if (slot_active(i)) n++;
    return n;
}

EFI_STATUS fs_volume_get_info(UINTN idx, fs_volume_info_t *out)
{
    if (idx >= enum_count || !out || !slot_active(idx))
        return EFI_INVALID_PARAMETER;
    *out = enum_info[idx];
    out->disabled = disk_host_is_passthrough(host_disk_get(out->host_disk_idx));
    return EFI_SUCCESS;
}

UINTN fs_volume_visible_count(void)
{
    UINTN n = 0;
    for (UINTN i = 0; i < enum_count; i++)
        if (slot_active(i) && !enum_info[i].hidden) n++;
    return n;
}

EFI_STATUS fs_volume_get_visible(UINTN visible_idx, UINTN *out_real_idx,
                                 fs_volume_info_t *out)
{
    UINTN seen = 0;
    for (UINTN i = 0; i < enum_count; i++) {
        if (!slot_active(i) || enum_info[i].hidden) continue;
        if (seen == visible_idx) {
            if (out_real_idx) *out_real_idx = i;
            if (out) {
                *out = enum_info[i];
                out->disabled =
                    disk_host_is_passthrough(host_disk_get(out->host_disk_idx));
            }
            return EFI_SUCCESS;
        }
        seen++;
    }
    return EFI_NOT_FOUND;
}

/* Core open.  `writable` is stamped on the volume BEFORE the per-type open so
 * the backend mount/open can honor it (fs/posix.c reads v->writable to pick the
 * kernel mount flags + O_RDWR).  The public fs_volume_open is the RO browse
 * entry; fs_volume_open_by_ref forwards its caller's intent here. */
static EFI_STATUS fs_volume_open_ex(UINTN idx, fs_volume_t **out, BOOLEAN writable)
{
    if (idx >= enum_count || !out || !slot_active(idx))
        return EFI_INVALID_PARAMETER;
    fs_volume_t *v = alloc_volume();
    if (!v) return EFI_OUT_OF_RESOURCES;

    v->type          = enum_partitions[idx].type;
    v->hd            = enum_partitions[idx].hd;
    v->host_disk_idx = enum_partitions[idx].host_disk_idx;
    v->partition_idx = enum_partitions[idx].partition_idx;
    v->lba_offset    = enum_partitions[idx].lba_offset;
    v->size_bytes    = enum_partitions[idx].size_bytes;
    /* A picker-only library disk (host_disk_t.media_discard) is never written: a write-back
     * request opens it read-only and marks the volume so image_disk overlays the writes
     * (DESIGN-MEDIA-LIBRARY.md §붙이는 규칙 Ⓒ Ⓓ).  The kernel mount then stays ro too. */
    v->overlay       = writable && ((v->hd && v->hd->media_discard) || enum_partitions[idx].folder);   /* §folder-vol too */
    v->writable      = writable && !v->overlay;
    v->folder        = enum_partitions[idx].folder;
    for (UINTN k = 0; k < FS_LABEL_MAX; k++)
        v->label[k] = enum_partitions[idx].label[k];
    for (UINTN k = 0; k < sizeof v->devpath; k++) v->devpath[k] = enum_partitions[idx].devpath[k];

    EFI_STATUS s;
    switch (v->type) {
    case FS_TYPE_FAT:  s = fs_fat_open(v);  break;
    case FS_TYPE_EXT:  s = fs_ext_open(v);  break;
    case FS_TYPE_NTFS: s = fs_ntfs_open(v); break;
    case FS_TYPE_META: s = fs_meta_open(v); break;
    default:           s = EFI_UNSUPPORTED;
    }
    if (EFI_ERROR(s)) { free_volume(v); return s; }
    *out = v;
    return EFI_SUCCESS;
}

EFI_STATUS fs_volume_open(UINTN idx, fs_volume_t **out)
{
    return fs_volume_open_ex(idx, out, FALSE);   /* picker browse — read-only */
}

BOOLEAN fs_volume_is_writable(fs_volume_t *v)
{
    return (v && v->in_use) ? v->writable : FALSE;
}

BOOLEAN fs_volume_wants_overlay(fs_volume_t *v)
{
    return (v && v->in_use) ? v->overlay : FALSE;
}

const char *fs_volume_label(fs_volume_t *v)
{
    return (v && v->in_use) ? v->label : "";
}

void fs_volume_close(fs_volume_t *v)
{
    if (!v || !v->in_use) return;
    switch (v->type) {
    case FS_TYPE_FAT:  fs_fat_close(v);  break;
    case FS_TYPE_EXT:  fs_ext_close(v);  break;
    case FS_TYPE_NTFS: fs_ntfs_close(v); break;
    case FS_TYPE_META: fs_meta_close(v); break;
    default: break;
    }
    free_volume(v);
}

/* ================================================================== */
/* Dir                                                                  */
/* ================================================================== */

EFI_STATUS fs_dir_open(fs_volume_t *v, const char *path, fs_dir_t **out)
{
    if (!v || !v->in_use || !path || !out) return EFI_INVALID_PARAMETER;
    fs_dir_t *d = alloc_dir();
    if (!d) return EFI_OUT_OF_RESOURCES;
    d->v = v;
    EFI_STATUS s;
    switch (v->type) {
    case FS_TYPE_FAT:  s = fs_fat_dir_open(d, path);  break;
    case FS_TYPE_EXT:  s = fs_ext_dir_open(d, path);  break;
    case FS_TYPE_NTFS: s = fs_ntfs_dir_open(d, path); break;
    case FS_TYPE_META: s = fs_meta_dir_open(d, path); break;
    default:           s = EFI_UNSUPPORTED;
    }
    if (EFI_ERROR(s)) { free_dir(d); return s; }
    *out = d;
    return EFI_SUCCESS;
}

EFI_STATUS fs_dir_read(fs_dir_t *d, fs_dirent_t *out)
{
    if (!d || !d->in_use || !out) return EFI_INVALID_PARAMETER;
    switch (d->v->type) {
    case FS_TYPE_FAT:  return fs_fat_dir_read(d, out);
    case FS_TYPE_EXT:  return fs_ext_dir_read(d, out);
    case FS_TYPE_NTFS: return fs_ntfs_dir_read(d, out);
    case FS_TYPE_META: return fs_meta_dir_read(d, out);
    default:           return EFI_UNSUPPORTED;
    }
}

void fs_dir_close(fs_dir_t *d)
{
    if (!d || !d->in_use) return;
    switch (d->v->type) {
    case FS_TYPE_FAT:  fs_fat_dir_close(d);  break;
    case FS_TYPE_EXT:  fs_ext_dir_close(d);  break;
    case FS_TYPE_NTFS: fs_ntfs_dir_close(d); break;
    case FS_TYPE_META: fs_meta_dir_close(d); break;
    default: break;
    }
    free_dir(d);
}

/* ================================================================== */
/* File                                                                 */
/* ================================================================== */

EFI_STATUS fs_file_open(fs_volume_t *v, const char *path, fs_file_t **out)
{
    if (!v || !v->in_use || !path || !out) return EFI_INVALID_PARAMETER;
    fs_file_t *f = alloc_file();
    if (!f) return EFI_OUT_OF_RESOURCES;
    f->v = v;
    EFI_STATUS s;
    switch (v->type) {
    case FS_TYPE_FAT:  s = fs_fat_file_open(f, path);  break;
    case FS_TYPE_EXT:  s = fs_ext_file_open(f, path);  break;
    case FS_TYPE_NTFS: s = fs_ntfs_file_open(f, path); break;
    case FS_TYPE_META: s = fs_meta_file_open(f, path); break;
    default:           s = EFI_UNSUPPORTED;
    }
    if (EFI_ERROR(s)) { free_file(f); return s; }
    *out = f;
    return EFI_SUCCESS;
}

EFI_STATUS fs_file_size(fs_file_t *f, UINT64 *out)
{
    if (!f || !f->in_use || !out) return EFI_INVALID_PARAMETER;
    switch (f->v->type) {
    case FS_TYPE_FAT:  return fs_fat_file_size(f, out);
    case FS_TYPE_EXT:  return fs_ext_file_size(f, out);
    case FS_TYPE_NTFS: return fs_ntfs_file_size(f, out);
    case FS_TYPE_META: return fs_meta_file_size(f, out);
    default:           return EFI_UNSUPPORTED;
    }
}

EFI_STATUS fs_file_read(fs_file_t *f, UINT64 offset, void *buf, UINTN len,
                        UINTN *bytes_read)
{
    if (!f || !f->in_use || !buf) return EFI_INVALID_PARAMETER;
    switch (f->v->type) {
    case FS_TYPE_FAT:  return fs_fat_file_read(f,  offset, buf, len, bytes_read);
    case FS_TYPE_EXT:  return fs_ext_file_read(f,  offset, buf, len, bytes_read);
    case FS_TYPE_NTFS: return fs_ntfs_file_read(f, offset, buf, len, bytes_read);
    case FS_TYPE_META: return fs_meta_file_read(f, offset, buf, len, bytes_read);
    default:           return EFI_UNSUPPORTED;
    }
}

EFI_STATUS fs_file_write(fs_file_t *f, UINT64 offset, const void *buf, UINTN len,
                         UINTN *bytes_written)
{
    if (!f || !f->in_use || !buf) return EFI_INVALID_PARAMETER;
    if (!f->v->writable) return EFI_WRITE_PROTECTED;
    switch (f->v->type) {
    case FS_TYPE_FAT:  return fs_fat_file_write(f,  offset, buf, len, bytes_written);
    case FS_TYPE_EXT:  return fs_ext_file_write(f,  offset, buf, len, bytes_written);
    case FS_TYPE_NTFS: return fs_ntfs_file_write(f, offset, buf, len, bytes_written);
    case FS_TYPE_META: return EFI_WRITE_PROTECTED;   /* our own metadata FAT reader — RO */
    default:           return EFI_UNSUPPORTED;
    }
}

void fs_file_close(fs_file_t *f)
{
    if (!f || !f->in_use) return;
    switch (f->v->type) {
    case FS_TYPE_FAT:  fs_fat_file_close(f);  break;
    case FS_TYPE_EXT:  fs_ext_file_close(f);  break;
    case FS_TYPE_NTFS: fs_ntfs_file_close(f); break;
    case FS_TYPE_META: fs_meta_file_close(f); break;
    default: break;
    }
    free_file(f);
}

/* ================================================================== */
/* Volume reference encode / open                                       */
/*                                                                      */
/* These live here (not in volume_ref.c) because they need to walk the  */
/* enum tables — keeping them in this module avoids exposing identity   */
/* fields (GPT GUID, MBR sig) on fs_volume_info_t.                      */
/* ================================================================== */

static UINTN strlen_local(const char *s)
{
    UINTN n = 0; while (s && s[n]) n++; return n;
}

/* Append `src` to `dst[pos]` if it fits (NUL-terminating).  Returns the
 * new position, or out_sz on overflow (caller checks against out_sz). */
static UINTN append_str(char *dst, UINTN out_sz, UINTN pos, const char *src)
{
    while (*src) {
        if (pos + 1 >= out_sz) return out_sz;
        dst[pos++] = *src++;
    }
    dst[pos] = 0;
    return pos;
}

static UINTN append_hex(char *dst, UINTN out_sz, UINTN pos, UINT32 v, int digits)
{
    static const char hexc[] = "0123456789abcdef";
    if (pos + (UINTN)digits + 1 >= out_sz) return out_sz;
    for (int i = digits - 1; i >= 0; i--)
        dst[pos++] = hexc[(v >> (i * 4)) & 0xF];
    dst[pos] = 0;
    return pos;
}

/* Render a 16-byte on-disk GPT GUID as canonical text
 *     XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX
 * Mirrors volume_ref's parse direction: first 3 fields LE, last 2 BE. */
static UINTN append_guid(char *dst, UINTN out_sz, UINTN pos,
                         const UINT8 g[16])
{
    static const int  group_len[5] = { 8, 4, 4, 4, 12 };
    static const BOOLEAN little[5] = { TRUE, TRUE, TRUE, FALSE, FALSE };
    static const char hexc[] = "0123456789abcdef";
    UINTN gi = 0;
    for (int gp = 0; gp < 5; gp++) {
        if (gp > 0) {
            if (pos + 1 >= out_sz) return out_sz;
            dst[pos++] = '-';
        }
        int nbytes = group_len[gp] / 2;
        for (int i = 0; i < nbytes; i++) {
            int idx = little[gp] ? gi + (nbytes - 1 - i) : gi + i;
            UINT8 b = g[idx];
            if (pos + 2 >= out_sz) return out_sz;
            dst[pos++] = hexc[b >> 4];
            dst[pos++] = hexc[b & 0xF];
        }
        gi += nbytes;
    }
    dst[pos] = 0;
    return pos;
}

EFI_STATUS fs_volume_format_ref(UINTN idx, const char *path,
                                char *out, UINTN out_sz)
{
    if (idx >= enum_count || !path || !out || out_sz == 0)
        return EFI_INVALID_PARAMETER;
    if (path[0] != '/') return EFI_INVALID_PARAMETER;

    UINTN pos = 0;

    if (enum_partitions[idx].is_pool) {
        pos = append_str(out, out_sz, pos, "pool:");
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_str(out, out_sz, pos, path);
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        return EFI_SUCCESS;
    }

    if (enum_partitions[idx].is_meta) {
        pos = append_str(out, out_sz, pos, "meta:");
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_str(out, out_sz, pos, path);
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        return EFI_SUCCESS;
    }

    if (enum_partitions[idx].gpt_guid_valid) {
        pos = append_str(out, out_sz, pos, "gpt:");
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_guid(out, out_sz, pos,
                          enum_partitions[idx].gpt_partition_guid);
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_str(out, out_sz, pos, ":");
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_str(out, out_sz, pos, path);
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        return EFI_SUCCESS;
    }

    if (enum_partitions[idx].from_mbr) {
        /* MBR signature 0 means we have nothing stable to anchor on —
         * tools like mkfs.fat sometimes leave it zeroed.  Refuse to
         * encode rather than emit a ref that matches every such disk. */
        if (enum_partitions[idx].mbr_disk_signature == 0)
            return EFI_UNSUPPORTED;
        pos = append_str(out, out_sz, pos, "mbr:");
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_hex(out, out_sz, pos,
                         enum_partitions[idx].mbr_disk_signature, 8);
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_str(out, out_sz, pos, "/");
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        /* Partition index in ref is 1-based per volume_ref.h syntax. */
        char digit[2] = { (char)(enum_partitions[idx].whole ? '0' : '1' + enum_partitions[idx].partition_idx), 0 };
        pos = append_str(out, out_sz, pos, digit);
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_str(out, out_sz, pos, ":");
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        pos = append_str(out, out_sz, pos, path);
        if (pos == out_sz) return EFI_BUFFER_TOO_SMALL;
        return EFI_SUCCESS;
    }

    return EFI_UNSUPPORTED;
}

/* Find the enum entry that matches `ref`.  Returns enum_count on miss. */
static UINTN find_volume_for_ref(const volume_ref_t *ref)
{
    for (UINTN i = 0; i < enum_count; i++) {
        switch (ref->type) {
        case VOLUME_REF_META:
            if (enum_partitions[i].is_meta) return i;
            break;
        case VOLUME_REF_POOL:
            if (enum_partitions[i].is_pool) return i;
            break;
        case VOLUME_REF_GPT:
            if (enum_partitions[i].gpt_guid_valid) {
                BOOLEAN eq = TRUE;
                for (int k = 0; k < 16; k++)
                    if (enum_partitions[i].gpt_partition_guid[k] !=
                        ref->gpt_partition_guid[k]) { eq = FALSE; break; }
                if (eq) return i;
            }
            break;
        case VOLUME_REF_MBR:
            if (enum_partitions[i].from_mbr &&
                enum_partitions[i].mbr_disk_signature ==
                    ref->mbr_disk_signature &&
                /* volume_ref.h indexes partitions 1..4; our enum stores
                 * 0..3 directly from the MBR table. */
                (enum_partitions[i].whole ? 0 : enum_partitions[i].partition_idx + 1) ==
                    ref->mbr_partition_index)
                return i;
            break;
        }
    }
    return enum_count;
}

EFI_STATUS fs_volume_open_by_ref(char *ref_text,
                                 fs_volume_t **out_vol,
                                 const char **out_path,
                                 BOOLEAN writable)
{
    if (!ref_text || !out_vol || !out_path) return EFI_INVALID_PARAMETER;
    *out_vol = NULL;
    *out_path = NULL;

    volume_ref_t ref;
    EFI_STATUS s = volume_ref_parse(ref_text, &ref);
    if (EFI_ERROR(s)) return s;

    UINTN n = find_volume_for_ref(&ref);
    if (n >= enum_count) return EFI_NOT_FOUND;

    /* The guest holds this disk raw (passthrough) — the host must not mount it
     * too.  Covers boot-time media and live inserts alike; the Picker already
     * greys these volumes out. */
    if (enum_partitions[n].hd && disk_host_is_passthrough(enum_partitions[n].hd)) {
        serial_printf("[volume] ★ %a: the disk is the guest's (raw passthrough) — not opened\n",
                      ref_text);
        return EFI_ACCESS_DENIED;
    }

    fs_volume_t *v = NULL;
    s = fs_volume_open_ex(n, &v, writable);
    if (EFI_ERROR(s)) return s;

    *out_vol  = v;
    *out_path = ref.path;
    /* Suppress unused-fn warnings if the helpers above don't reach all
     * branches in some build configurations. */
    (void)strlen_local;
    return EFI_SUCCESS;
}

EFI_STATUS fs_volume_resolve_ref(char *ref_text,
                                 UINTN *out_real_idx,
                                 const char **out_path)
{
    if (!ref_text || !out_real_idx || !out_path) return EFI_INVALID_PARAMETER;
    *out_real_idx = enum_count;
    *out_path = NULL;

    volume_ref_t ref;
    EFI_STATUS s = volume_ref_parse(ref_text, &ref);
    if (EFI_ERROR(s)) return s;

    UINTN n = find_volume_for_ref(&ref);
    if (n >= enum_count) return EFI_NOT_FOUND;

    *out_real_idx = n;
    *out_path     = ref.path;
    return EFI_SUCCESS;
}

/* A volume reference (a Picker result) as a host filesystem path, for loaders
 * that read files the POSIX way — the ROM files of Devices ▶ … ▶ ROM File
 * (2026-11-18: ROMs cannot ship with the app, so the user points at them).
 * The volume stays open — and its kernel mount held — for the rest of the run,
 * since the loader may read the file (or its siblings) later. */
extern const char *fs_posix_mountpoint(fs_volume_t *v);
#include "meta.h"
const char *fs_volume_host_root(fs_volume_t *v)
{
    if (!v) return NULL;
    if (v->type == FS_TYPE_META)                    /* the disk pool: partition_idx 1, no host disk (meta_volume.c) */
        return !v->hd && v->partition_idx == 1 ? meta_pool_dir() : meta_mount_path();
    return fs_posix_mountpoint(v);
}

EFI_STATUS fs_ref_host_path(const char *ref, char *out, UINTN cap)
{
    return fs_ref_host_path_rw(ref, out, cap, FALSE);
}

EFI_STATUS fs_ref_host_path_rw(const char *ref, char *out, UINTN cap, BOOLEAN writable)
{
    if (!ref || !ref[0] || !out || cap < 2) return EFI_INVALID_PARAMETER;
    if (!strncmp(ref, "pool:", 5)) {               /* the shared disk pool — a folder */
        const char *root = meta_pool_dir();
        if (!root || !root[0]) return EFI_NOT_READY;
        snprintf(out, cap, "%s%s%s", root, ref[5] == '/' ? "" : "/", ref + 5);
        return EFI_SUCCESS;
    }
    /* The machine folder needs no volume scan — it may be asked before the host
     * disks are enumerated (the system BIOS ROM is read at machine bring-up). */
    if (!strncmp(ref, "meta:", 5)) {
        const char *root = meta_mount_path();
        if (!root || !root[0]) return EFI_NOT_READY;
        snprintf(out, cap, "%s%s%s", root, ref[5] == '/' ? "" : "/", ref + 5);
        return EFI_SUCCESS;
    }
    char buf[512];
    UINTN i = 0;
    for (; ref[i] && i + 1 < sizeof buf; i++) buf[i] = ref[i];
    buf[i] = 0;
    fs_volume_t *v = NULL;
    const char *path = NULL;
    EFI_STATUS st = fs_volume_open_by_ref(buf, &v, &path, writable);
    if (EFI_ERROR(st)) return st;
    const char *root = v->type == FS_TYPE_META ? meta_mount_path() : fs_posix_mountpoint(v);
    if (!root || !root[0]) { fs_volume_close(v); return EFI_NOT_FOUND; }
    snprintf(out, cap, "%s%s%s", root, (path && path[0] == '/') ? "" : "/", path ? path : "");
    if (v->type == FS_TYPE_META) fs_volume_close(v);
    return EFI_SUCCESS;
}
