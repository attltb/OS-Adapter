#ifndef HOST_DISK_H
#define HOST_DISK_H

#include <efi.h>

/*
 * Host disk layer — unified interface to all physical storage.
 *
 * This is a host-side abstraction over the individual drivers
 * (ATA, AHCI, NVMe, USB MSC).  It provides:
 *   - A flat list of all detected physical disks
 *   - Uniform sector I/O regardless of backend
 *   - Backend type identification
 *   - Host disk marking (our boot disk — found by its `OS Adapter_Meta`
 *     GPT partition; never handed to the guest)
 *
 * Consumers:
 *   - host_init() calls host_disk_detect_all() during host initialization
 *   - Guest disk emulation reads this list to decide how to map host
 *     storage to guest controllers (FDC, ATA, etc.)
 *   - A guest disk is a whole entry of this list — a passthrough disk or an
 *     image file (docs/platform/DESIGN-GUEST-DISK.md); no offset translation
 *
 * This layer does NOT know about guest concepts (BIOS drive numbers,
 * CHS geometry, FDC vs ATA).  Those decisions belong to the guest
 * disk emulation layer.
 */

/* ================================================================== */
/* Backend types                                                       */
/* ================================================================== */

typedef enum {
    HOST_DISK_ATA,
    HOST_DISK_AHCI,
    HOST_DISK_NVME,
    HOST_DISK_USB,
    /* Linux/KVM pivot (DESIGN-LINUX-KVM-PIVOT §5.1): the host backend is a
     * Linux kernel block device, not one of our self-built storage drivers
     * (those are §5.1 REMOVE).  `backend` points at a blockdev_t (an fd +
     * cached size) owned by src/host/disk_blockdev.c, which the kernel's own
     * driver stack populates — the same path the appliance takes for /dev/sda,
     * exercised in the dev-box via a loop-back of the experiment image. */
    HOST_DISK_BLOCKDEV,
} host_disk_type_t;

/* ================================================================== */
/* Host disk entry                                                     */
/* ================================================================== */

#define HOST_DISK_MAX  16

typedef struct host_disk_t_tag {
    BOOLEAN             present;
    host_disk_type_t    type;
    UINT64              total_sectors;  /* In 512-byte units */
    UINT32              block_size;     /* Native block size (may be > 512) */
    char                model[41];

    BOOLEAN             is_gpt;         /* Disk has a valid GPT header */
    BOOLEAN             is_host_disk;   /* Our boot disk (ESP + META + Data) — never handed to the guest */
    /* Start LBA of the `OS Adapter_Meta` partition on this disk, 0 if none.  Only
     * the meta-mount fallback (fs/meta.c) and the picker's META entry use it. */
    UINT64              meta_lba;
    /* An image file opened for a topology `image =` slot (DESIGN-GUEST-DISK.md) —
     * a guest disk, not a host disk: never a passthrough candidate, never browsed
     * by the picker (the guest is writing it). */
    BOOLEAN             is_guest_image;
    /* Removable-USB media eligible for content-based auto-mount routing
     * (floppy/CD/HDD).  On bare metal this was the USB-MSC transport; on the
     * Linux/KVM pivot every disk is a kernel block device, so the USB intent
     * is conveyed explicitly — the dev-box's KVM_HOST_DISKS ":usb" tag, or a
     * virtio serial marker for new-qemu (see host/disk_enum.c).  The
     * type==HOST_DISK_USB transport check is dead on the pivot; this flag
     * replaces it as the auto-mount gate. */
    BOOLEAN             is_usb;
    /* §usb-auto — what guest/usb/usb_auto.c goes by.  usb_id = «vid:pid:serial:lun:sectors», "" when the
     * device has no serial number.
     * plugged_live = came while we were running.  auto_kept / auto_full / auto_new / auto_removed / auto_held = usb_auto.c's own notes. */
    BOOLEAN             plugged_live, exfat, auto_kept, auto_full, auto_new, auto_removed, auto_held;
    char                usb_dev[64];       /* "vvvv:pppp[:serial]" — the device it is on, as host/usbdev.h names it */
    char                usb_id[96];
    char                vendor[9];
    /* A picker-only library disk whose inserted images must not be written back
     * (docs/platform/DESIGN-MEDIA-LIBRARY.md §붙이는 규칙): the dev-box's KVM_HOST_DISKS
     * ":discard" tag, or the virtio serial OSADAPTER_DISCARD for new-qemu.  Its volumes
     * open read-only, and image_disk takes guest writes into a per-run overlay. */
    BOOLEAN             media_discard;
    /* The descriptor could only be opened read-only (a read-only image file · `losetup -r` · a readonly
     * QEMU drive) and no copy-on-write overlay takes the writes: every guest write would fail.  The
     * storage devices refuse write commands up front on such a disk (disk_is_writable) instead of
     * reporting a write done that the worker then drops (§disk-async). */
    BOOLEAN             read_only;

    /* MBR signature at offset 0x1B8 of LBA 0.  For MBR-partitioned
     * disks this identifies the disk across reboots.  For GPT disks
     * the protective MBR typically zeros this field.  Used by
     * /TOPOLOGY.INI `identity_mbr = ...`. */
    UINT32              mbr_disk_signature;

    /* Volume serial of the first FAT partition on an MBR disk (BPB
     * 0x27 for FAT12/16, 0x43 for FAT32).  Zero on GPT disks or when
     * no FAT partition is found / VBR read fails.  Used together with
     * mbr_disk_signature to disambiguate ties when /TOPOLOGY.INI
     * specifies `identity_volser = ...`. */
    UINT32              mbr_volser;

    /* GPT disk-GUID (LBA1 header disk_guid, on-disk mixed-endian form).  Set
     * when is_gpt; zero otherwise.  Identifies a whole GPT disk for foreign
     * data-disk passthrough (TOPOLOGY.INI `identity_gpt_disk = ...`). */
    UINT8               gpt_disk_guid[16];

    /* Content classification — populated by disk_detect_all for USB
     * sticks (other types stay FALSE).  Used by automount routing and by
     * the Setup IDE-slot menu enumerator to suppress non-HDD media from
     * the HDD passthrough list. */
    BOOLEAN             looks_floppy;
    BOOLEAN             looks_cd;
    /* CMOS floppy drive type (fdd_type_t) the media format matches when
     * looks_floppy is TRUE; 0 otherwise.  Used by automount to route the
     * stick only to FDD slots whose form factor accepts this density. */
    UINT8               floppy_cmos_type;

    /* Backend pointer (opaque to consumers, used by I/O dispatch) */
    void               *backend;
} host_disk_t;

/* ================================================================== */
/* API                                                                 */
/* ================================================================== */

/* Disk list access */
host_disk_t *host_disk_get(UINTN index);
UINTN        host_disk_count(void);

/* Bare-metal host-disk-ID forensics (host_disk.c) — why no host disk was marked.
 * boot_guid_null=1 → boot disk GUID never captured; else compare boot_guid_head
 * against each disk_guid_head to see if the matching disk's GUID differs. */
extern UINT64 g_dbg_boot_guid_null;
extern UINT64 g_dbg_boot_guid_head;
extern UINT64 g_dbg_disk_guid_head[HOST_DISK_MAX];

/* Sector I/O (512-byte sectors, handles block size translation) */
EFI_STATUS host_disk_read(host_disk_t *disk, UINT64 lba,
                           UINTN count, void *buffer);
EFI_STATUS host_disk_write(host_disk_t *disk, UINT64 lba,
                            UINTN count, const void *buffer);

/* §msc-async — the same for a disk with a thread of its own (guest/usb/usb_msc.c): waits for no other disk and makes none
 * wait, so a slow stick does not hold up the guest's hard disk.  Only host_disk_remove waits for the one under way. */
EFI_STATUS host_disk_read_own(host_disk_t *disk, UINT64 lba, UINTN count, void *buffer);
EFI_STATUS host_disk_write_own(host_disk_t *disk, UINT64 lba, UINTN count, const void *buffer);
EFI_STATUS host_disk_flush_own(host_disk_t *disk);

/* Print summary of detected host disks to serial */
void host_disk_print_summary(void);

/* ================================================================== */
/* Linux/KVM kernel-block-device backend (src/host/disk_blockdev.c)    */
/* ================================================================== */

/* Open `path` (a Linux block device, e.g. /dev/loopN in the dev-box or
 * /dev/sda on the appliance) and populate `disk` as a HOST_DISK_BLOCKDEV
 * entry: total_sectors from the device size, block_size 512, backend = an
 * fd holder.  Returns EFI_SUCCESS or an error (open/size failure).
 * Linux-only — defined in host/disk_blockdev.c, excluded from the EFI build. */
EFI_STATUS host_disk_attach_blockdev(host_disk_t *disk, const char *path);

/* Register a kernel block device into the host_disk table (the Linux
 * enumeration entry that replaces the driver-scan in host_disk_detect_all):
 * add a HOST_DISK_BLOCKDEV entry, read its identity (MBR signature / GPT disk
 * GUID / META partition), and — if it carries our META partition — mark it the
 * host/boot disk.  Returns the entry or NULL. */
host_disk_t *host_disk_register_blockdev(const char *path);

/* Open an image FILE as a guest disk (topology `image =`, DESIGN-GUEST-DISK.md):
 * like host_disk_register_blockdev, but the entry is flagged is_guest_image and
 * is never taken for our boot disk.  Returns the entry or NULL. */
host_disk_t *host_disk_register_guest_image(const char *path);

/* §usb-live — a disk that comes / goes while we run.  hot_add = register_blockdev, completed by `fill` before the entry
 * can be seen.  remove = present FALSE + the descriptor closed (after the request in progress); the entry itself is
 * taken again only when the table is full and no guest slot points at it. */
host_disk_t *host_disk_hot_add(const char *path, void (*fill)(host_disk_t *d, const char *path));
void         host_disk_remove(host_disk_t *d);
/* What host/disk_hotplug.c's hot_add fills in (disk_enum.c: model · USB) and disk.c's content class. */
void host_disk_enum_fill(host_disk_t *d, const char *path);
void host_disk_enum_model(host_disk_t *d, const char *path);
/* host/disk_hotplug.c — watch this computer's disks from now on (Linux; nothing on Windows). */
void host_disk_hotplug_start(void);
/* The UI thread, once a tick: the volume list follows what came and went. */
void host_disk_hotplug_ui_tick(void);

/* Set the baked boot-disk identity: the GPT disk-GUID (16 raw on-disk bytes) of
 * the disk we were installed on, from the kernel cmdline (os_adapter_boot_guid=).
 * Call BEFORE registering block devices so the scan marks the exact matching
 * disk as host/boot.  NULL clears it (fallback: the disk carrying META). */
void host_disk_set_boot_guid(const UINT8 *guid16);

/* The backing /dev node (or image path) of a HOST_DISK_BLOCKDEV, else NULL.
 * Used by the fs_posix picker backend to map a partition to its kernel mount. */
const char *host_disk_blockdev_path(host_disk_t *disk);

/* Is the HOST using this disk right now — any partition of it mounted (by
 * anyone: us, the desktop, the kernel), held by device-mapper / LVM / RAID, or
 * active as swap?  Then the guest must not get it raw (passthrough), or two
 * kernels write the same sectors.  `why` (may be NULL) gets a short reason.
 * FALSE for anything that is not a kernel block device. */
BOOLEAN host_disk_host_in_use(host_disk_t *disk, char *why, UINTN why_cap);

/* Has this process a file open on a volume of the disk (an image in a drive, a capture)? */
BOOLEAN host_disk_files_open(host_disk_t *disk);

/* Sector I/O for HOST_DISK_BLOCKDEV (pread/pwrite).  host_disk_read/write
 * dispatch here for that type.  The freestanding EFI build links a weak stub
 * (host_disk.c) that returns EFI_NOT_READY — it never creates such a disk. */
EFI_STATUS host_blockdev_read (host_disk_t *disk, UINT64 lba, UINTN count, void *buffer);
EFI_STATUS host_blockdev_write(host_disk_t *disk, UINT64 lba, UINTN count, const void *buffer);
void       host_blockdev_write_soon(host_disk_t *disk, UINT64 lba, UINTN count);   /* §wb-edge — a write is queued */

/* Push buffered writes to durable media (fdatasync on the block device).
 * Callers that need crash-ordering across writes — the GPT reflection —
 * flush between steps that must not be reordered by the page cache.  No-op
 * success for backends without a flush hook. */
EFI_STATUS host_disk_flush(host_disk_t *disk);
EFI_STATUS host_blockdev_flush(host_disk_t *disk);
/* §usb-live — the same without waiting, on a thread of its own: a stick about to be pulled must not have its last writes
 * still in the page cache, and the guest must not stand still for them. */
void       host_blockdev_flush_start(void);                /* makes the worker — before the guest runs */
BOOLEAN    host_blockdev_flush_async(host_disk_t *disk);   /* FALSE = one is still running: ask again */
void       host_blockdev_close(host_disk_t *disk);     /* host_disk_remove's: descriptors closed, path kept */
/* §pool-gen — fn(ctx) once, before the first write of this run reaches the disk. */
void host_blockdev_on_first_write(host_disk_t *disk, void (*fn)(void *ctx), void *ctx);
/* §lib-cow (host/disk_blockdev.c) — the NEXT host_disk_attach_blockdev opens its
 * device read-only with a copy-on-write overlay at <ovl>.data / <ovl>.map. */
void host_blockdev_set_next_cow(const char *ovl);
/* §run-cow — the path a disk is known by (an image opened through its base + overlay: the run image's own path). */
void host_blockdev_set_path(host_disk_t *disk, const char *path);

#endif /* HOST_DISK_H */
