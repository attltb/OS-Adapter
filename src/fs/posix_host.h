/*
 * fs/posix_host.h — POSIX host-filesystem primitives for the fs_posix picker
 * backend (DESIGN-LINUX-KVM-PIVOT §5.1 fs_volume FS-read TRANSFORM).
 *
 * The picker policy/enumeration (fs/volume.c) is KEEP and reads partition tables
 * via host_disk; only the FS READ moves to the kernel mount.  This layer isolates
 * <dirent.h> / <fcntl.h> from fs/posix.c — whose fs/internal.h pulls FatFs's `DIR`
 * type, which would collide with POSIX `DIR`.  So the interface here is purely
 * void* / int / char*.
 */
#ifndef FS_POSIX_HOST_H
#define FS_POSIX_HOST_H

#include <stddef.h>

/* Map a partition to its kernel mount.  `disk_path` is the whole-disk /dev node
 * (or image path), `lba` the partition's starting LBA in 512-byte sectors (as
 * fs_volume's GPT/MBR scan reports it).  On success (the partition is currently
 * mounted) returns 0 and fills `mp` (mountpoint) + `fstype` ("vfat"/"ext4"/
 * "ntfs3"/…); returns -1 otherwise. */
int pxh_partition_mount(const char *disk_path, unsigned long long lba,
                        char *mp, size_t mp_cap, char *fstype, size_t ft_cap);

/* Identify a partition's filesystem type + volume label via libblkid, reading
 * the raw partition region (disk_path = whole-disk node, lba = start sector).
 * Works whether or not the partition is mounted, and covers every FS libblkid
 * knows (NTFS/exFAT/ext/FAT/…) — exactly the source Thunar/udisks/Windows use.
 * Fills `label` (empty if the FS carries none) and `type` (the blkid TYPE
 * string, e.g. "ntfs"); returns 0 if a filesystem was identified, -1 otherwise. */
int pxh_probe_id(const char *disk_path, unsigned long long lba,
                 char *label, size_t label_cap, char *type, size_t type_cap);

/* On-demand mount of a partition the kernel didn't already mount (ref-counted).
 * pxh_partition_acquire mounts it (or shares an existing on-demand mount) and
 * returns 0 + its mountpoint in `mp`; pxh_partition_release drops a reference and
 * unmounts when the last one goes.  Returns -1 if the partition has no kernel
 * node (file-backed disk) or the mount fails.  `writable` selects the mount
 * flags: 0 mounts MS_RDONLY (the picker's browse default — never let a mere
 * browse expose an external disk RW); nonzero mounts read/write (a writable
 * image medium, e.g. a floppy image the guest may write back).  Sharing a mount
 * that already exists RO with a writable request remounts it read/write. */
int  pxh_partition_acquire(const char *disk_path, unsigned long long lba,
                           char *mp, size_t mp_cap, int writable);
void pxh_partition_release(const char *disk_path, unsigned long long lba);

/* Force-drop every on-demand mount on a disk (ignores refcount) — used when the
 * disk is handed to the guest raw, so a host FS view can't coexist with it. */
void pxh_disk_unmount_all(const char *disk_path);

/* Directory iteration over a host path.  pxh_opendir returns an opaque handle
 * (NULL on failure).  pxh_readdir fills one entry (skipping "."/".."), returns 1
 * for an entry or 0 at end; is_dir/size are filled (size 0 for dirs).  `parent`
 * is the full host directory path (for stat'ing each entry). */
void *pxh_opendir (const char *path);
int   pxh_readdir (void *h, const char *parent, char *name, size_t name_cap,
                   int *is_dir, unsigned long long *size);
void  pxh_closedir(void *h);

/* File I/O over a host path.  pxh_open returns an fd (<0 on failure); `writable`
 * opens O_RDWR (an image medium the guest writes back) vs O_RDONLY.  pxh_pwrite
 * returns bytes written (<0 on error). */
int       pxh_open  (const char *path, int writable);
long long pxh_size  (int fd);
long      pxh_pread (int fd, void *buf, unsigned long len, unsigned long long off);
long      pxh_pwrite(int fd, const void *buf, unsigned long len, unsigned long long off);
void      pxh_close (int fd);

#endif /* FS_POSIX_HOST_H */
int  pxh_mount_of(const char *dev, char *mp, size_t cap);   /* §box-picker */
