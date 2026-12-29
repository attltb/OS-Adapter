#ifndef GUEST_DISK_POOL_H
#define GUEST_DISK_POOL_H

#include <efi.h>
#include "tools/host_disk.h"

/*
 * guest/disk/disk_pool.c — the write history of a hard disk image in the shared pool
 * (DESIGN-INSTALL-LAYOUT.md §스냅샷 가드 · §잠금).
 *
 * Beside each writable image, `<image>.osaw` (text) records:
 *   disk_id   a random id given when the sidecar is first made (a copy starts a new one)
 *   gen       write generation — +1 the first time a run writes the disk, and +1 when the
 *             image was changed outside the app since the last clean close (size / mtime)
 *   w = …     who wrote which generations (machine id + name, or `external`), newest last
 *   open_by   the machine that has it open now ("" = closed cleanly)
 *
 * A snapshot stores each hard disk slot's (disk_id, gen).  Restoring it is refused when a
 * generation after the saved one was written by another machine or outside the app — the
 * guest RAM in the snapshot (FAT, caches) would no longer match the disk.  The machine's
 * own later writes are not checked (that is what restoring a snapshot means).
 */

/* This machine (MACHINE.INI id · name) — set before the disks bind. */
void        disk_pool_set_identity(const char *id, const char *name);
const char *disk_pool_machine_id(void);

/* The slots: one per topology hard disk · then one per USB port (§usb-live — those are bound by port, not by index). */
#define DISK_POOL_SLOTS     (TOPO_MAX_HDD + 8)
#define DISK_POOL_USB(port) ((UINTN)(TOPO_MAX_HDD + (port)))

/* A writable hard disk image bound to topology slot `topo_idx` (disk.c bind_hdd_image). */
void    disk_pool_attach(UINTN topo_idx, const char *path, host_disk_t *hd);
/* Clean close of every attached image: drains the disk queue, records size / mtime,
 * clears open_by.  reexec · power off · exit. */
void    disk_pool_close_all(void);

void    disk_pool_close_slot(UINTN idx);      /* §usb-live — the same for one slot (its writes are drained by the caller) */

/* The slot's (disk_id, gen) for a snapshot.  FALSE = not a tracked image (0, 0). */
BOOLEAN disk_pool_slot_gen(UINTN topo_idx, UINT32 *disk_id, UINT32 *gen);
/* May a snapshot that saved (disk_id, gen) for this slot be restored?  TRUE = refused,
 * `why` says which disk and who wrote it when. */
BOOLEAN disk_pool_check(UINTN topo_idx, UINT32 disk_id, UINT32 gen, char *why, UINTN cap);

/* Who has the image at `path` open, from its sidecar ("" = unknown / nobody). */
void    disk_pool_holder(const char *path, char *out, UINTN cap);

#endif
