#ifndef FS_VOLUME_REF_H
#define FS_VOLUME_REF_H

#include <efi.h>

/*
 * Volume reference — locates a file on any attached volume by
 * partition identity rather than by UEFI device path.  Used for
 * CD/floppy image paths in /TOPOLOGY.INI so that the reference
 * survives reboot, disk reordering, and USB re-plugging.
 *
 * Text form:
 *
 *   meta:<path>
 *       The OS Adapter metadata FAT partition (the one holding
 *       /TOPOLOGY.INI itself).  Used for images that ship with the
 *       install or were placed there by the user.
 *
 *   gpt:<partition-guid>:<path>
 *       A GPT partition identified by its per-partition GUID
 *       (stable across reformats that preserve the GPT entry).
 *       Filesystem-agnostic: FAT today, NTFS/ext4/exFAT via future
 *       readers.
 *
 *   mbr:<disk-sig8>/<part-idx>:<path>
 *       A partition on an MBR-partitioned disk identified by the
 *       disk signature at offset 0x1B8 (8 hex digits) and the
 *       partition slot index (1..4).
 *
 *   mbr:<volume-serial8>/0:<path>
 *       §whole-vol — a disk formatted as one volume, without a partition
 *       table (2026-12-27): the volume's own serial (FAT · exFAT · NTFS;
 *       ext: the first 8 digits of its UUID).
 *
 * <path> is a forward-slash absolute path from the volume root.
 *
 * Resolution:
 *   This header only exposes the text parser.  To open the referenced
 *   volume, callers use fs_volume_open_by_ref (in fs/volume.h), which
 *   walks the enumerated volume list and dispatches to the appropriate
 *   FS backend (FAT/ext4/NTFS/META).  Read-only access is provided
 *   through the standard fs_file_* API.
 */

typedef enum {
    VOLUME_REF_META,
    VOLUME_REF_GPT,
    VOLUME_REF_MBR,
    VOLUME_REF_POOL,        /* pool:<path> — the shared disk pool folder (meta_pool_dir) */
} volume_ref_type_t;

typedef struct {
    volume_ref_type_t type;

    /* Path within the volume (forward-slash absolute, NUL-terminated).
     * Valid for the lifetime of the source buffer passed to _parse(). */
    const char *path;

    /* Identity.  Only the subset selected by `type` is populated. */
    UINT8  gpt_partition_guid[16];  /* On-disk mixed-endian bytes */
    UINT32 mbr_disk_signature;      /* Little-endian value at MBR 0x1B8 · the volume serial when the index is 0 */
    UINT8  mbr_partition_index;     /* 1..4 · 0 = the whole disk is the volume */
} volume_ref_t;

/* Parse a volume reference string.  The buffer is modified in place to
 * NUL-terminate internal fields; out->path points into the buffer.
 * On error, *out is left in an unspecified state. */
EFI_STATUS volume_ref_parse(char *s, volume_ref_t *out);

#endif /* FS_VOLUME_REF_H */
