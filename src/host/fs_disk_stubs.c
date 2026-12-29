/*
 * src/host/fs_disk_stubs.c — link stubs for the guest disk subsystem
 * (phase-4 increment 4.7c).
 *
 * disk.c / topology.c link REAL for HDD boot, but
 * reference host-I/O-coupled fs paths out of scope for a disk-backed boot:
 *   - fs_volume / FatFs file stack (image-picker media + the metadata FAT),
 *   - image_disk / cd_backend (image- and CD-media backends),
 *   - meta/ini file readers that topology_init falls back from,
 * These are §5.4 later steps.  Here they are link-only stubs that make the
 * disk-attach path take the HDD-only default branch:
 *   - meta_read_file / ini_parse fail  -> topology_init uses topology_set_defaults
 *     (no hard disk).
 *   - image_disk / cd_backend create -> NULL (no image / CD media inserted).
 *
 * Hand-declared signatures (opaque pointers): the linker resolves by name and
 * the ABI is pointer/scalar-compatible, so no fs/disk headers are pulled.
 *
 */
#include "vm.h"

/* fs_volume / fs_file now link REAL (picker increment): fs/volume.c (policy +
 * enumeration + ref) over the fs_posix kernel-mount backend.  Only the guest-media
 * consumers below (image_disk / cd_backend) stay stubbed for now. */

/* image_disk now links REAL (guest/disk/image_disk.c — image-backed FDD/CD/HDD
 * media over fs_volume/fs_file, both REAL via the picker FS stack).  The floppy
 * media path uses it: mount_topology_images → image_disk_create → fdc_dev_attach. */

/* cd_backend now links REAL (guest/disk/cd_backend.c — ISO/CUE/CCD/MDS CD media
 * over fs_volume/fs_file + host_disk, all REAL).  Topology cd.0 image refs mount
 * via fs_volume_open_by_ref → cd_backend_create_for_file → ATAPI on the IDE. */

/* DEBUG-only backend self-tests. */
void disk_backend_selftest(void) {}
void cd_backend_selftest(void) {}

/* fdc_dev_detach_all now links REAL (guest/disk/fdc.c). */

/* ui_toast_show now links REAL from src/ui/ui_toast.c (UI-campaign increment 1). */


/* serial_log_get now links REAL from tools/serial.c (UI-campaign incr 5: the log
 * ring backs the Host Log viewer + meta_log_flush). */
