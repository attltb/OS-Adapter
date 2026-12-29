#ifndef HOST_DISK_BACKEND_H
#define HOST_DISK_BACKEND_H

/*
 * Thin adapter that wraps a host_disk_t * as a disk_backend_t.  Used
 * when a guest disk slot is bound directly to a host block device
 * (USB MSC auto-mount, AHCI/NVMe/ATA passthrough) — the slot's
 * disk_backend_t* points at the wrapper, which forwards read_sectors /
 * write_sectors to host_disk_read / host_disk_write.
 *
 * Pool-allocated, never freed during a session (host_disk_t outlives
 * the slot it's bound to anyway).  Lookup is O(N) over the pool;
 * cheap because we only have a handful of host disks at once.
 */

#include <efi.h>
#include "guest/disk/backend.h"

struct host_disk_t_tag;
typedef struct host_disk_t_tag host_disk_t;

/* Return a disk_backend_t* wrapping `hd`.  Allocates on first call
 * for a given host_disk_t and caches the wrapper for subsequent
 * lookups.  Returns NULL only on pool exhaustion. */
disk_backend_t *host_disk_as_backend(host_disk_t *hd);

/* Drop all cached wrappers — mirrors image_disk_reset_all().  Called
 * from disk_reload() before the host_disk[] table gets rebuilt. */
void host_disk_backend_reset_all(void);

#endif /* HOST_DISK_BACKEND_H */
