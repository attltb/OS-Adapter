#ifndef GUEST_DISK_TOPOLOGY_H
#define GUEST_DISK_TOPOLOGY_H

#include <efi.h>

/*
 * Guest disk topology — the persistent configuration that decides
 * which drives exist, where they sit on IDE/FDC, and what media (if
 * any) is currently loaded.
 *
 * Stored as a text INI file at /TOPOLOGY.INI on the metadata FAT
 * partition.  See DEVICE-TARGET.md (or the project memory note on
 * disk topology) for the design rationale.
 *
 * Slot lifecycle:
 *   topology_load() at boot → fills topology_t with defaults, then
 *   overrides from /TOPOLOGY.INI if present.  Later device init
 *   (FDC, ATA) consults topology_get() to shape hardware.
 *
 * Settings-UI edits call topology_save(), which require a reboot to
 * take topology effect (device count, IDE positions, slot types).
 * Media-only changes (image load/unload, USB insert) are applied
 * live — topology structure is not touched for those until the
 * user explicitly persists a change.
 */

/* Hardware limits. */
#define TOPO_MAX_FDD   2     /* PC/AT BIOS INT 13h addresses at most 2 FDDs */
#define TOPO_MAX_CD    4     /* One per IDE slot, max */
#define TOPO_MAX_HDD   8

#define TOPO_PATH_MAX  256   /* Volume-ref string length, NUL-terminated */

/* CMOS byte 0x10 nibble values for floppy type. */
typedef enum {
    FDD_TYPE_NONE   = 0,
    FDD_TYPE_360K   = 1,   /* 360 KB  5.25" */
    FDD_TYPE_1_2M   = 2,   /* 1.2 MB  5.25" */
    FDD_TYPE_720K   = 3,   /* 720 KB  3.5"  */
    FDD_TYPE_1_44M  = 4,   /* 1.44 MB 3.5"  */
    FDD_TYPE_2_88M  = 5,   /* 2.88 MB 3.5"  */
} fdd_type_t;

typedef enum {
    IDE_PRIMARY_MASTER   = 0,
    IDE_PRIMARY_SLAVE    = 1,
    IDE_SECONDARY_MASTER = 2,
    IDE_SECONDARY_SLAVE  = 3,
    /* §usb-msc (DESIGN-P4-CLASS U5) — an HDD slot whose «position» is a root
     * port of the guest's USB controller instead of an IDE channel: the disk
     * becomes a USB mass-storage device there (guest/usb/usb_msc.c), never an
     * ATA drive.  HDD slots only. */
    TOPO_POS_USB_PORT1   = 4,
    TOPO_POS_USB_PORT2   = 5,
    TOPO_POS_USB_PORT3   = 6,     /* P3b — ICH2 USB #2's two ports */
    TOPO_POS_USB_PORT4   = 7,
    TOPO_POS_USB_PORT5   = 8,     /* §7A E1 — the USB 2.0 card's ports 1-4 */
    TOPO_POS_USB_PORT6   = 9,
    TOPO_POS_USB_PORT7   = 10,
    TOPO_POS_USB_PORT8   = 11,
    TOPO_POS_VIRTIO_BLK1 = 12,    /* §virtio-blk (DESIGN-PARAVIRT-DEVICES V1) — a virtio-blk PCI device per position */
    TOPO_POS_VIRTIO_BLK2 = 13,
    TOPO_POS_VIRTIO_BLK3 = 14,
    TOPO_POS_VIRTIO_BLK4 = 15,
    TOPO_POS_VSCSI1      = 16,    /* §virtio-scsi (V1e) — target 0–3 of the one virtio-scsi controller · HDD or CD */
    TOPO_POS_VSCSI2      = 17,
    TOPO_POS_VSCSI3      = 18,
    TOPO_POS_VSCSI4      = 19,
} ide_position_t;
#define TOPO_POS_IS_USB(p)   ((p) >= TOPO_POS_USB_PORT1 && (p) <= TOPO_POS_USB_PORT8)
#define TOPO_POS_USB_INDEX(p) ((int)(p) - TOPO_POS_USB_PORT1)   /* root port 0 … 7 */
#define TOPO_POS_IS_VIRTIO(p)    ((p) >= TOPO_POS_VIRTIO_BLK1 && (p) <= TOPO_POS_VIRTIO_BLK4)
#define TOPO_POS_VIRTIO_INDEX(p) ((int)(p) - TOPO_POS_VIRTIO_BLK1)   /* 0 … 3 */
#define TOPO_POS_IS_VSCSI(p)     ((p) >= TOPO_POS_VSCSI1 && (p) <= TOPO_POS_VSCSI4)
#define TOPO_POS_VSCSI_INDEX(p)  ((int)(p) - TOPO_POS_VSCSI1)        /* target 0 … 3 */

/* How an HDD slot names its disk (docs/platform/DESIGN-GUEST-DISK.md): a guest
 * disk is a whole host disk (passthrough) or a whole image file — nothing else.
 *
 * ★The numbers are snapshot-visible: topology_hash() folds id_type into the
 *   disk-topology hash a snapshot is checked against.  IMAGE takes 4, the
 *   number the old «region of our boot disk» reference (`disk = <id>`,
 *   HDD_IDENTITY_DISKMAP) had, so a snapshot taken on an old C: still matches
 *   the same disk handed over as an image file — it is the same bytes, size and
 *   CHS.  1 (an «OS Adapter instance» reference) is retired; do not reuse it. */
typedef enum {
    HDD_IDENTITY_NONE     = 0,   /* no disk named — Setup shows / saves it as no device (§hdd-needs-disk) */
    HDD_IDENTITY_MBR      = 2,   /* whole MBR disk passthrough — mbr_disk_signature + mbr_volser */
    HDD_IDENTITY_GPT_DISK = 3,   /* whole GPT disk passthrough, matched by GPT disk-GUID (gpt_disk_guid) */
    HDD_IDENTITY_IMAGE    = 4,   /* whole image file — `image`: a pool name ($OSA_POOL) or mbr:/gpt: ref */
} hdd_identity_type_t;

typedef struct {
    fdd_type_t  type;                        /* FDD_TYPE_NONE = slot absent */

    /* Non-empty ⇒ this slot is held for the image; USB auto-mount of a
     * raw floppy stick does not fill it.  Format: <volume-ref>:<path>. */
    char        image[TOPO_PATH_MAX];

    /* UI-only: last successfully loaded image path, retained when the
     * current `image` resolves to "unavailable".  Parser keeps it
     * verbatim. */
    char        last[TOPO_PATH_MAX];
} fdd_slot_t;

/* What a CD drive is — each drive its own (2026-12-29 user; before, one [storage] cd_model for the whole machine).  In order
 * of what it can take: a DVD-ROM drive reads CDs, a writer reads both.  UNSET lives only while a file is being read: an older
 * TOPOLOGY.INI has no type, and the drive is what cd_model said. */
typedef enum { CD_TYPE_UNSET = 0, CD_TYPE_CD, CD_TYPE_DVD, CD_TYPE_WRITER } cd_type_t;

typedef struct {
    BOOLEAN         present;
    ide_position_t  ide;
    cd_type_t       type;
    BOOLEAN         none;       /* Media = (none) (`media = none`): nothing goes in by itself.  With no image, FALSE = (auto):
                                 * the disc of this computer's own drive (§cd-live), a USB stick with a CD on it. */
    char            image[TOPO_PATH_MAX];
    char            last [TOPO_PATH_MAX];
} cd_slot_t;

typedef struct {
    BOOLEAN              present;
    ide_position_t       ide;
    hdd_identity_type_t  id_type;
    UINT8                gpt_disk_guid[16];    /* on-disk mixed-endian form */
    UINT32               mbr_disk_signature;   /* value at MBR offset 0x1B8 */
    UINT32               mbr_volser;           /* first-FAT-partition volser */
    /* HDD_IDENTITY_IMAGE: the image file, a pool name ($OSA_POOL) or a volume ref (DESIGN-INSTALL-LAYOUT.md). */
    char                 image[TOPO_PATH_MAX];
} hdd_slot_t;

typedef struct {
    fdd_slot_t  fdd[TOPO_MAX_FDD];
    cd_slot_t   cd [TOPO_MAX_CD];
    hdd_slot_t  hdd[TOPO_MAX_HDD];
} topology_t;

/* ---- API ---- */

/* Fill `t` with hardware defaults (A=1.44M / B=none, 1 CD at secondary
 * master, no hard disk).  Does not read any file. */
void topology_set_defaults(topology_t *t);

/* Load /TOPOLOGY.INI into `t`.  If the file is missing, returns
 * EFI_SUCCESS with defaults applied.  Malformed INI returns
 * EFI_INVALID_PARAMETER and `t` contents are unspecified. */
EFI_STATUS topology_load(topology_t *t);

/* Write `t` to /TOPOLOGY.INI as text.  Used by settings UI and
 * by first-boot initialization. */
EFI_STATUS topology_save(const topology_t *t);

/* Write `t` to /TOPOLOGY.INI WITHOUT touching the live singleton (DESIGN-SETUP-LAYOUT.md §5). */
EFI_STATUS topology_write_disk(const topology_t *t);

const char *cd_type_label(cd_type_t t);       /* «CD-ROM» · «DVD-ROM» · «CD/DVD Writer» */

/* Copy FDD/CD media (image + last) from src into dst where both name the same drive. */
void topology_copy_media(topology_t *dst, const topology_t *src);
/* §usb-live — the disks on the USB ports, the other live part: dst's go, src's come (at the same index when it is free,
 * so a boot-priority entry keeps meaning the same disk). */
void topology_copy_usb(topology_t *dst, const topology_t *src);

/* Singleton accessor — the topology loaded by topology_init().
 * Returns NULL if topology_init() was not called. */
const topology_t *topology_get(void);

/* Whole-struct sync into singleton — Setup 의 live 편집 모델 (RTC 컨벤션)
 * 의 topology 측 mutator.  disk 쓰기는 안 함 — Save & Exit 의
 * topology_save 가 담당.  picker 의 미디어 insert/eject + Setup 의 FDD
 * form-factor / IDE 슬롯 종류 등 모든 편집이 이 함수를 통과해 라이브
 * 적용된다. */
EFI_STATUS topology_set_live(const topology_t *src);

/* Convenience: load into the singleton.  Call once at boot, after
 * meta_mount(). */
EFI_STATUS topology_init(void);

/* Factory snapshot — install-time copy at /TOPOLOGY.DEFAULTS.INI.
 * Lazy-loaded; NULL if missing or unparseable, in which case caller
 * falls back to topology_set_defaults(). */
const topology_t *topology_factory_get(void);

/* Hardware-identity hash of the current topology — combines FDD slot
 * types, CD presence + IDE position, HDD presence + IDE position +
 * identity fields (GUID / MBR signature / volser).  Used by the
 * snapshot engine as a load-time guard so a snapshot can't be applied
 * after the user reshuffled IDE slots or replaced an HDD.  Image
 * path fields are excluded — media swap is not a topology change. */
UINT32 topology_hash(void);
UINT32 topology_hash_with_usb(void);      /* §usb-live — as snapshots before 2026-12-26 have it (USB-port disks counted) */

#endif /* GUEST_DISK_TOPOLOGY_H */
