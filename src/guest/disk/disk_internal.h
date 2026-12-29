#ifndef DISK_INTERNAL_H
#define DISK_INTERNAL_H

/*
 * Internal disk emulation layer — NOT for use by guest/bios/.
 *
 * This header exposes the full emu_disk_t structure and all internal APIs.
 * Only guest/disk/ sources, vm.c, snapshot.c, and main.c should include
 * this header.
 *
 * The BIOS layer (guest/bios/) must use the public API in disk.h,
 * which does not expose any driver types.
 */

#include "guest/disk/disk.h"
#include "guest/disk_spec.h"
#include "tools/host_disk.h"
#include "guest/disk/cd_backend.h"
#include "guest/disk/image_disk.h"

#define MAX_EMU_DISKS  8

/* Which kind of guest slot this emu_disk fills.  Mirrors topology.h's
 * three slot arrays.  The combination (kind, topo_index) uniquely
 * identifies the guest-visible slot and is set once at disk_init time. */
typedef enum {
    EMU_DISK_NONE = 0,
    EMU_DISK_FDD,
    EMU_DISK_CD,
    EMU_DISK_HDD,
} emu_disk_kind_t;

typedef struct emu_disk {
    drive_param_t    param;          /* Standard drive parameters (INT 13h) */
    emu_disk_kind_t  kind;           /* Which topology slot kind */
    UINT8            topo_index;     /* Slot index within topology.<kind>[] */
    host_disk_t     *host;           /* Backing host disk: passthrough or guest image file */
    cd_type_t        cd_type;        /* a CD drive: what it is — as the machine was put together, a change waits for the reset */
    cd_backend_t    *cd_backend;     /* Non-NULL for CD-ROM drives (ATAPI) */
    image_disk_t    *image_drive;    /* Non-NULL for FDD/HDD image-backed media */
    /* No `disk_backend_t *backend` field: dispatch picks the active
     * backend at call time inside disk_read_sectors/disk_write_sectors
     * (see disk.c).  Avoids needing every binding site to refresh a
     * cached pointer.  Self-test bypasses emu_disk entirely — it
     * builds a backend directly and calls backend->read_sectors. */
} emu_disk_t;

/* --- Table accessors (internal) --- */

emu_disk_t *disk_get(UINTN index);
UINTN        disk_count(void);
emu_disk_t *disk_find(UINT8 bios_id);
/* The type of the drive `cd` — a medium or an empty tray — is in.  Asked by the drive models (ata.c · virtio_scsi.c · mmc.c). */
cd_type_t   disk_cd_drive_type(const cd_backend_t *cd);
emu_disk_t *disk_find_slot(emu_disk_kind_t kind, UINT8 topo_idx);

/* §usb-live — the disk on USB port 0 … 7 (disk.c · called by guest/usb/usb_ports.c on the vCPU). */
emu_disk_t *disk_usb_get(int port);                          /* NULL = none bound */
BOOLEAN     disk_usb_current(int port);                      /* bound, here, and what the settings name */
BOOLEAN     disk_usb_bind(int port, char *why, UINTN cap);   /* why: for the user, may be "" */
BOOLEAN     disk_usb_bind_host(int port, struct host_disk_t_tag *hd);   /* §usb-auto — this very disk */
void        disk_usb_unbind(int port);

/* --- Sector I/O (dispatches to the host_disk or image_disk backend) --- */

/* §disk-async (disk.c) — 요청과 버퍼는 완료까지 부른 쪽이 든다.  완료는 `done` 하나로만 알린다 (작업자는 장치 상태를 안 만진다). */
typedef struct {
    emu_disk_t   *disk;
    UINT64        lba;
    UINTN         count;
    void         *buf;
    BOOLEAN       is_write;
    volatile int  done;
    EFI_STATUS    st;
    void         *cd;        /* ≠ NULL — CD 백엔드(cd_backend_t)에서 읽는다 (disk 는 안 본다) */
    BOOLEAN       cd_raw;    /* CD: 2352 바이트 원 프레임 (read_raw) */
} disk_io_req_t;
void    disk_io_start(void);   /* 시작 때 한 번 (ata_dev_init) — 링 0 안에서는 스레드를 못 만든다 */
void    disk_io_submit(disk_io_req_t *r);
void    disk_write_soon(emu_disk_t *disk, UINT64 lba, UINTN count);   /* §wb-edge — hint: this write is about to be queued */
BOOLEAN disk_io_done(const disk_io_req_t *r);
void    disk_io_wait(disk_io_req_t *r);
EFI_STATUS disk_read_past_writes(emu_disk_t *disk, UINT64 lba, UINTN count, void *buf);   /* waits only for a queued write it overlaps */
void    disk_io_drain(void);   /* 큐 + 진행 중 전부 — 동기 I/O·리셋·종료·스냅샷 앞 */

EFI_STATUS disk_read_sectors(emu_disk_t *disk, UINT64 lba,
                             UINTN count, VOID *buffer);
EFI_STATUS disk_write_sectors(emu_disk_t *disk, UINT64 lba,
                              UINTN count, const VOID *buffer);

/* --- Init / summary --- */

void disk_detect_all(void);
void disk_print_summary(void);

#endif /* DISK_INTERNAL_H */
