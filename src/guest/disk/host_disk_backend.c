#include "guest/disk/host_disk_backend.h"
#include "tools/host_disk.h"

/* ================================================================== */
/* Static pool — one wrapper per distinct host_disk_t.                 */
/* ================================================================== */

#define MAX_HOST_BACKENDS 16

static struct {
    disk_backend_t base;
    host_disk_t   *hd;
    BOOLEAN        in_use;
} pool[MAX_HOST_BACKENDS];

/* ================================================================== */
/* Backend ops — recover host_disk_t* via the pool slot.               */
/* ================================================================== */

static UINTN slot_of(disk_backend_t *be)
{
    return ((UINTN)be - (UINTN)&pool[0].base) / sizeof(pool[0]);
}

static EFI_STATUS hdb_read_sectors(disk_backend_t *be, UINT64 lba,
                                   UINTN count, void *buf)
{
    UINTN idx = slot_of(be);
    if (idx >= MAX_HOST_BACKENDS || !pool[idx].in_use || !pool[idx].hd)
        return EFI_NO_MEDIA;
    return host_disk_read(pool[idx].hd, lba, count, buf);
}

static EFI_STATUS hdb_write_sectors(disk_backend_t *be, UINT64 lba,
                                    UINTN count, const void *buf)
{
    UINTN idx = slot_of(be);
    if (idx >= MAX_HOST_BACKENDS || !pool[idx].in_use || !pool[idx].hd)
        return EFI_NO_MEDIA;
    return host_disk_write(pool[idx].hd, lba, count, buf);
}

static void hdb_write_soon(disk_backend_t *be, UINT64 lba, UINTN count)
{
    UINTN idx = slot_of(be);
    if (idx < MAX_HOST_BACKENDS && pool[idx].in_use && pool[idx].hd)
        host_blockdev_write_soon(pool[idx].hd, lba, count);
}

/* ================================================================== */
/* Public API                                                           */
/* ================================================================== */

disk_backend_t *host_disk_as_backend(host_disk_t *hd)
{
    if (!hd) return NULL;

    /* Reuse if a wrapper already exists for this host_disk_t. */
    for (UINTN i = 0; i < MAX_HOST_BACKENDS; i++) {
        if (pool[i].in_use && pool[i].hd == hd) {
            pool[i].base.is_writable = !hd->read_only;
            pool[i].base.total_sectors = hd->total_sectors;      /* §usb-live — the entry may hold another disk by now */
            return &pool[i].base;
        }
    }

    /* Otherwise allocate a fresh slot. */
    for (UINTN i = 0; i < MAX_HOST_BACKENDS; i++) {
        if (pool[i].in_use) continue;
        pool[i].in_use = TRUE;
        pool[i].hd     = hd;
        pool[i].base.read_sectors  = hdb_read_sectors;
        pool[i].base.write_sectors = hdb_write_sectors;
        pool[i].base.write_soon    = hdb_write_soon;
        pool[i].base.total_sectors = hd->total_sectors;
        pool[i].base.block_size    = 512;
        pool[i].base.is_writable   = !hd->read_only;
        pool[i].base.kind_name     = "host";
        return &pool[i].base;
    }
    return NULL;   /* pool exhausted */
}

void host_disk_backend_reset_all(void)
{
    for (UINTN i = 0; i < MAX_HOST_BACKENDS; i++) {
        pool[i].in_use = FALSE;
        pool[i].hd     = NULL;
    }
}
