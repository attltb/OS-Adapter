#ifndef DISK_H
#define DISK_H

/*
 * Public disk emulation API — safe for guest/bios/ to include.
 *
 * This header exposes NO driver types (ata_drive_t, usb_msc_drive_t, etc.)
 * and NO internal structures.  The BIOS accesses disks by drive number only.
 *
 * Eventually the BIOS will talk to disks exclusively through I/O ports
 * (ATA/FDC).  The functions below are temporary compatibility wrappers
 * until that transition is complete.
 */

#include <efi.h>
#include "guest/disk/topology.h"
#include "tools/host_disk.h"   /* host_disk_t (disk_host_is_passthrough) */

/* ================================================================== */
/* Public API for guest/bios/                                           */
/* ================================================================== */

/* Forward declaration for disk emulation internal type */
typedef struct emu_disk emu_disk_t;

/* Look up a drive by BIOS drive number (DL).
 * Returns NULL if no drive with that ID exists. */
emu_disk_t *disk_get_bios_drive(UINT8 bios_id);

/* Count HDD drives (bios_id 0x80-0xDF). Used by POST for BDA. */
UINT8 disk_bios_hdd_count(void);

/* Count floppy drives (bios_id < 0x80). */
UINT8 disk_bios_floppy_count(void);

/* Count CD-ROM drives (bios_id >= 0xE0). */
UINT8 disk_bios_cd_count(void);

/* Check if a drive is a CD-ROM */
BOOLEAN disk_drive_is_cdrom(const emu_disk_t *d);

/* A write to this drive can land (media bound · backend writable) — disk.c */
BOOLEAN disk_is_writable(emu_disk_t *disk);

/* --- Drive geometry accessors (for guest/bios/ use) --- */
UINT16 disk_drive_cylinders(const emu_disk_t *d);
UINT16 disk_drive_heads(const emu_disk_t *d);
UINT16 disk_drive_spt(const emu_disk_t *d);
UINT64 disk_drive_total_sectors(const emu_disk_t *d);
UINT16 disk_drive_block_size(const emu_disk_t *d);
UINT8  disk_drive_bios_id(const emu_disk_t *d);

/* For Setup UI — describe what's currently loaded at an IDE position
 * (PM=0 / PS=1 / SM=2 / SS=3) regardless of slot kind (HDD vs CD).
 * Looks up emu_disk by cross-referencing the live topology singleton.
 * Output forms (one of):
 *   "<host model> (auto)"   — host disk auto-mounted into this slot
 *   "<basename of image>"   — configured image-backed media
 *   "(no media)"            — slot exists but empty
 *   ""                      — no slot at this IDE position
 */
void disk_describe_at_ide(UINT8 ide_pos, char *out, UINT32 out_sz);

/* Same but for FDD by floppy index (0 = A:, 1 = B:). */
void disk_describe_at_fdd(UINT8 fdd_idx, char *out, UINT32 out_sz);

/* Setup-UI variant: like disk_describe_at_fdd, but additionally hides
 * live media whose density is rejected by `pending_drive_type`.  Setup
 * editing follows a post-reboot preview model — this keeps the Media
 * row consistent with the pending FDD form-factor selection so the
 * user does not see a composite like "1.44 MB media in a 5.25" drive". */
void disk_describe_pending_fdd_media(UINT8 fdd_idx,
                                     fdd_type_t pending_drive_type,
                                     char *out, UINT32 out_sz);

/* Any FDD slot in `t` whose drive type accepts media of the given CMOS
 * density?  (5.25" drive accepts 360K + 1.2M; 3.5" HD accepts 720K +
 * 1.44M; 3.5" ED also accepts 2.88M.)  Caller passes the topology of
 * interest — Setup UI passes the pending (WIP) topology so suppression
 * tracks user edits before commit; automount uses the live one. */
BOOLEAN disk_any_fdd_accepts_media(const topology_t *t,
                                   UINT8 media_cmos_type);

/* If a host disk is currently bound at this IDE position (auto-mount or
 * passthrough), return its model + bus-type suffix.  Output forms:
 *   "<host model> (USB)"   — host_disk_type_t HOST_DISK_USB
 *   "<host model> (ATA)"   — HOST_DISK_ATA
 *   "<host model> (AHCI)"  — HOST_DISK_AHCI
 *   "<host model> (NVMe)"  — HOST_DISK_NVME
 *   ""                     — slot empty / no host disk bound (not a passthrough)
 * For Setup IDE slot ROW labels — distinct from Media row (which uses
 * "(auto)" suffix to emphasize the mount mechanism).  Here we emphasize
 * the bus type since the IDE slot label tells the user "this slot is
 * passthrough-bound to a host <BUS> device".
 */
void disk_describe_passthrough_at_ide(UINT8 ide_pos, char *out, UINT32 out_sz);

/* TRUE if the host disk is exposed to the guest as a whole-disk raw passthrough
 * (the picker disables such disks — the guest owns their sectors). */
BOOLEAN disk_host_is_passthrough(const host_disk_t *hd);

/* TRUE when `hd` is the disk this passthrough slot names (signature / volume serial · GPT GUID). */
BOOLEAN disk_slot_names(const host_disk_t *hd, const hdd_slot_t *s);

/* Does the guest hold this host disk raw RIGHT NOW — bound to a slot at boot
 * (passthrough as a hard disk, or USB auto-mount as CD / floppy)?  *kind = 'H' hard
 * disk · 'C' CD-ROM · 'F' floppy, *ide = its IDE position (0xFF for a floppy). */
BOOLEAN disk_host_guest_bound(const host_disk_t *hd, UINT8 *kind, UINT8 *ide);

/* ================================================================== */
/* Initialization (called from main.c / vm.c)                          */
/* ================================================================== */

/* Detect all disks: probe ATA/AHCI/NVMe/USB, build internal table.
 * Call once during machine bring-up. */
void disk_detect_all(void);

/* Print summary of detected disks to serial console. */
void disk_print_summary(void);

/* After disk_detect_all + ATA/FDC controllers are initialized, attach
 * each emu_disk to its controller position from the topology slot.
 * Also republishes CMOS floppy types (byte 0x10) and HDD geometry
 * bytes for SeaBIOS POST.  Idempotent — safe to call again on reset. */
void disk_attach_to_controllers(void);

/* ================================================================== */
/* Live media insert / eject                                            */
/* ================================================================== */

/* Form-factor compatibility — does a drive of `drive_type` accept media
 * of `media_density`?  Mirrors real PC behavior (1.2M HD reads 360K too,
 * etc).  Used by the Setup picker to decide between live insert / pending
 * insert / outright rejection. */
BOOLEAN disk_drive_accepts_media(fdd_type_t drive_type, UINT8 media_density);

/* Open the image referenced by `ref_text` long enough to read its size,
 * close, and return the matching floppy density (or FDD_TYPE_NONE if
 * the size doesn't match a standard format).  Mutates `ref_text` (parser
 * scratch) so callers should pass a working copy. */
EFI_STATUS disk_image_classify_floppy(char *ref_text, fdd_type_t *out_density);

/* Map an image file size to the CMOS floppy density code (FDD_TYPE_*).
 * Returns FDD_TYPE_NONE if the size matches no standard floppy format.
 *
 * Standard sizes recognized (exact match):
 *    360 KB  →  FDD_TYPE_360K
 *    720 KB  →  FDD_TYPE_720K
 *   1200 KB  →  FDD_TYPE_1_2M
 *   1440 KB  →  FDD_TYPE_1_44M
 *   2880 KB  →  FDD_TYPE_2_88M
 * Used by the Setup picker to decide whether the drive form-factor
 * accepts the image. */
/* Classify a raw floppy image.  `boot512` = the image's first sector when the
 * caller can read it (NULL → exact-size match only); passing it lets an image
 * carrying a trailing metadata tag be recognized by its own BPB. */
fdd_type_t disk_image_floppy_type(UINT64 size_bytes, const UINT8 *boot512);

/* Mount an image file as live media on the floppy slot.  `ref_text` is
 * a volume-ref that fs_volume_open_by_ref will resolve; the buffer is
 * mutated in place by the parser and must remain live (the resolver
 * keeps a path pointer into it for the call duration only).
 *
 * Caller-side preconditions:
 *   - slot must be already declared by live topology
 *   - drive type must accept the image's density (use
 *     disk_image_floppy_type to verify)
 *
 * Side effects on success: image_disk allocated and bound, FDC
 * dir_changed line latched (existing fdc_dev_attach behavior). */
EFI_STATUS disk_media_insert_floppy_live(UINT8 slot, char *ref_text);

/* Drop the image (if any) currently bound to the slot.  Idempotent. */
void disk_media_eject_floppy_live(UINT8 slot);

/* CD analogues — same contract, but no density compatibility check
 * (any image is fed through cd_backend_create_image, ATAPI handles it). */
EFI_STATUS disk_media_insert_cd_live(UINT8 slot, char *ref_text);
/* A volume appeared: the images the boot could not open because their disk was not there yet (a USB stick is found
 * after the machine starts) go in now.  UI thread. */
void       disk_media_retry_missing(void);
/* Is CD slot `slot` a drive the running machine has, at topology position `pos`?  (The live topology follows Setup's
 * edits at once; the drives are the ones bound at power-on — a drive added in Setup exists after Save & Reset.) */
BOOLEAN    disk_cd_live_at(UINT8 slot, UINT8 pos);
void       disk_media_eject_cd_live(UINT8 slot);
/* §cd-live — this computer's own drive: does the machine have a CD drive for it, and what is in this one by itself (a name). */
BOOLEAN    disk_has_cd_slot(void);
/* §cd-tray — the guest moves the tray of the CD drive that has backend `cd`: this computer's drive follows, if that is
 * where its disc comes from (or would).  FALSE = no such drive. */
struct cd_backend;
BOOLEAN    disk_cd_tray(const struct cd_backend *cd, BOOLEAN open);
BOOLEAN    disk_cd_auto_name(UINT8 slot, char *out, UINT32 cap);

/* Begin watching the machine's own CD/DVD drive, if it was bound — after disk detection. */
void       disk_optical_start(void);

/* Detach every controller binding, drop the emu_disks[] array, re-read
 * /TOPOLOGY.INI, rebuild emu_disks, and re-attach.  Currently dormant —
 * was called from the in-app HARD reset path before chipset RESET#
 * became a full VMM re-exec (host_reset_warm/cold), which re-runs
 * disk_detect_all from guest_machine_init instead.  Kept around for future
 * Suspend-to-RAM resume paths or if an in-app re-detect ever comes back.
 * Owns the entire disk-side reload: callers do not invoke topology_init
 * / disk_detect_all separately. */
void disk_reload(void);

/* The shared disk pool — where a bare `image =` name lives (meta_pool_dir · NULL = none). */
const char *disk_pool_dir(void);
/* `image =` is a volume reference (mbr:… · gpt:…), not a pool name. */
BOOLEAN disk_image_is_ref(const char *image);
/* `image =` → host path (pool name · volume ref · absolute).  writable: a ref's volume
 * is mounted read/write.  FALSE = cannot resolve. */
BOOLEAN disk_image_host_path(const char *image, char *out, UINTN cap, BOOLEAN writable);
/* Another process (machine) holds the image's lock (§pool-lock).  Ours = FALSE. */
BOOLEAN disk_image_busy_elsewhere(const char *path);
BOOLEAN disk_image_busy(const char *path);              /* … or by this program itself */
/* The first image this boot left out because another machine held it ("" = none). */
const char *disk_lock_refused(void);
/* The machine its .osaw says holds that image ("" = not known). */
const char *disk_lock_holder(void);

#endif /* DISK_H */
