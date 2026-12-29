#ifndef VIRTIO_H
#define VIRTIO_H
/*
 * VirtIO — the common skeleton (docs/device/DESIGN-PARAVIRT-DEVICES.md §4 · §5 V0).
 *
 * Transport = virtio-pci, TRANSITIONAL: the legacy interface (virtio 0.9.5 · VIRTIO 1.x §4.1.4.8) on an I/O BAR (V0a) and
 * the modern one (§4.1.4 — vendor capabilities → a memory BAR: common · ISR · device · notify) on BAR4 (V0b), INTx.
 * PCI IDs 1AF4:1000–103F (transitional).  Interrupts: INTx, or MSI-X (V0c · BAR1 table · only where a local APIC exists).
 * Rings = split virtqueues (§2.7).  Everything the device touches in the guest lives in guest RAM — the only
 * exit a driver causes is the notify write (and the ISR read).
 *
 * A device module fills a virtio_dev_ops_t and calls virtio_pci_add(); the transport owns PCI config, the
 * register file, the queues, the ISR / INTx and the snapshot of all of that.
 */
#include <efi.h>
#include "guest/mmio.h"          /* mmio_read_fn / mmio_write_fn — virtio_pci_layout_t */

#define VIRTIO_PCI_VENDOR        0x1AF4
#define VIRTIO_MAX_QUEUES        8

/* Device status (§2.1) */
#define VIRTIO_S_ACKNOWLEDGE     0x01
#define VIRTIO_S_DRIVER          0x02
#define VIRTIO_S_DRIVER_OK       0x04
#define VIRTIO_S_FEATURES_OK     0x08
#define VIRTIO_S_NEEDS_RESET     0x40
#define VIRTIO_S_FAILED          0x80

/* Split-ring descriptor flags (§2.7.5) */
#define VIRTQ_DESC_F_NEXT        1
#define VIRTQ_DESC_F_WRITE       2
#define VIRTQ_DESC_F_INDIRECT    4
#define VIRTQ_AVAIL_F_NO_INTERRUPT 1

#define VIRTIO_MSI_NO_VECTOR     0xFFFF

/* Feature bits the transport owns (§6) */
#define VIRTIO_F_VERSION_1       32

/* Device type IDs (§5) */
#define VIRTIO_ID_NET            1
#define VIRTIO_ID_BLOCK          2
#define VIRTIO_ID_CONSOLE        3
#define VIRTIO_ID_RNG            4
#define VIRTIO_ID_SCSI           8
#define VIRTIO_ID_GPU            16
#define VIRTIO_ID_FS             26

typedef struct {
    UINT16  num;          /* size (legacy: fixed = the device's max · modern: the driver may lower it) */
    UINT16  enabled;      /* legacy: PFN ≠ 0 · modern: queue_enable */
    UINT32  pfn;          /* legacy QUEUE_PFN (0 = not set up) */
    UINT64  desc, avail, used;   /* guest-physical */
    UINT16  last_avail;   /* next avail-ring slot the device consumes */
    UINT16  used_idx;     /* the device's used.idx shadow */
    UINT16  msix;         /* MSI-X vector index · VIRTIO_MSI_NO_VECTOR */
} virtq_t;

typedef struct virtio_dev virtio_dev_t;

/* One descriptor of a popped chain. */
typedef struct {
    UINT64  addr;
    UINT32  len;
    BOOLEAN write;        /* device-writable */
} virtq_buf_t;

/* A split-queue chain is bounded only by the queue size (§2.7.5.3.1 — no loops, ≤ queue size) — the largest qmax here (net 256).
 * Was 64: XP's viostor (virtio-win 0.1.173) sends longer chains while booting from the disk (§virtio-chain, 12-02). */
#define VIRTQ_CHAIN_MAX  256
typedef struct {
    UINT16      head;
    UINT16      n;
    virtq_buf_t b[VIRTQ_CHAIN_MAX];
} virtq_chain_t;

typedef struct {
    const char *name;            /* log / snapshot name */
    UINT16      device_id;       /* VIRTIO_ID_* */
    UINT16      pci_class;       /* class << 8 | subclass */
    UINT64      features;        /* device-type feature bits (legacy sees bits 0–31 · the transport adds VERSION_1 on the modern side) */
    UINT16      nq;              /* queues */
    UINT16      qmax;            /* ring size offered (power of 2) */
    UINT32      cfg_size;        /* device-specific config bytes */
    UINT8     (*cfg_read)(virtio_dev_t *d, UINT32 off);
    void      (*cfg_write)(virtio_dev_t *d, UINT32 off, UINT8 val);
    void      (*notify)(virtio_dev_t *d, UINT16 q);      /* the driver kicked queue q */
    void      (*reset)(virtio_dev_t *d);                  /* status ← 0 */
    void      (*status)(virtio_dev_t *d, UINT8 old_status);   /* §v5 — after any other status write (d->status = the new one) */
} virtio_dev_ops_t;

struct virtio_dev {
    const virtio_dev_ops_t *ops;
    struct pci_device      *pci;
    void                   *priv;
    UINT16                  chain_longest;   /* §virtio-chain diagnostic — not snapshotted */
    /* transport state (snapshotted by virtio_pci.c) */
    UINT64   guest_features;
    UINT32   dfsel, gfsel;        /* modern device/driver feature select */
    UINT8    cfg_gen;             /* modern config_generation */
    BOOLEAN  modern;              /* the driver went through the modern interface (FEATURES_OK with VERSION_1) */
    UINT16   cfg_msix;            /* MSI-X vector for config changes */
    UINT8    status;
    UINT8    isr;
    UINT16   qsel;
    virtq_t  q[VIRTIO_MAX_QUEUES];
    BOOLEAN  broken;              /* a ring pointed outside RAM — NEEDS_RESET until the driver resets */
};

/* Put the device on the add-in bus (first free slot from the end).  NULL = no PCI board / no slot. */
virtio_dev_t *virtio_pci_add(const virtio_dev_ops_t *ops, void *priv);

/* §v2 — a virtio function that another device model already owns (virtio-vga = the VGA card's PCI function):
 * MODERN-ONLY (1AF4:1040+type · revision 1 · no legacy I/O BAR — BAR0 is the other model's), the modern registers on
 * `mod_bar` (16 KB) with its first `lo_size` bytes the owner's (lo_read / lo_write — the VGA MMIO), the virtio regions
 * moved up past them as QEMU's virtio-vga does (common 0x1000 · ISR 0x1800 · device 0x2000 · notify 0x3000), MSI-X on
 * `msix_bar`.  The owner's PCI write / config-loaded callbacks keep running (called first). */
typedef struct {
    UINT8         mod_bar, msix_bar;     /* BAR indices (QEMU virtio-vga: 2 · 4) */
    UINT32        lo_size;               /* 0 or 0x1000 */
    mmio_read_fn  lo_read;
    mmio_write_fn lo_write;
    void         *lo_ctx;
    /* §v3c — a shared memory region (VIRTIO 1.2 §4.1.4.7 · VIRTIO_PCI_CAP_SHARED_MEMORY_CFG): a 64-bit prefetchable BAR
     * (`shm_bar`, `shm_bar`+1) of `shm_size` bytes (a power of two), backed by host memory at `shm_hva` and mapped straight
     * into the guest (KVM region `shm_region` · the JIT's high map) while Command.Memory and the BAR say so.  0 size = none. */
    UINT8         shm_bar, shm_id;
    UINT32        shm_region;
    UINT64        shm_size;
    void         *shm_hva;
} virtio_pci_layout_t;
virtio_dev_t *virtio_pci_attach(struct pci_device *pci, const virtio_dev_ops_t *ops, void *priv,
                                const virtio_pci_layout_t *lay);

/* §virtio-lock — one mutex per device (docs/device/DESIGN-DEVICE-LOCKING.md: per-device ownership).  The transport takes it
 * around every register access (legacy port · modern MMIO · MSI-X table · PCI config write · snapshot) — so the device's
 * notify / cfg / status / reset callbacks run with it held.  A device that touches its queues from anywhere else (a BSP
 * timer · later a doorbell thread) takes it there.  Not recursive: the virtq_* calls below never take it — call them with
 * it held.  Order: virtio → { apic bus → lapic | pci_irq → ioapic | pic } (the interrupt it raises) · never the reverse. */
void    virtio_lock(virtio_dev_t *d);
void    virtio_unlock(virtio_dev_t *d);

/* Pop the next available chain of queue q.  FALSE = ring empty (or broken). */
BOOLEAN virtq_pop(virtio_dev_t *d, UINT16 q, virtq_chain_t *c);
/* Return a chain: `len` = bytes the device wrote. */
void    virtq_push(virtio_dev_t *d, UINT16 q, UINT16 head, UINT32 len);
/* After a batch of pushes: interrupt the driver unless it asked not to. */
void    virtq_notify_guest(virtio_dev_t *d, UINT16 q);
/* The device config changed (bump the generation · interrupt). */
void    virtio_config_changed(virtio_dev_t *d);
/* Guest-RAM copies for buffers (FALSE = outside RAM). */
BOOLEAN virtio_write_guest(UINT64 gpa, const void *src, UINT32 n);
BOOLEAN virtio_read_guest(UINT64 gpa, void *dst, UINT32 n);

/* Devices */
void virtio_rng_init(void);
/* §virtio-blk (V1) — one PCI device per topology position `virtio_blkN` that holds an HDD (machine init) ·
 * the disk is bound at controller attach (disk.c).  `virtio_blk_pci` = that device (NULL if none) — the boot path. */
struct emu_disk;
void virtio_blk_init(void);
void virtio_net_init(void);   /* §virtio-net (V1) — the NIC when the Devices tab says VirtIO Network */
void virtio_blk_bind(int idx, struct emu_disk *d);
struct pci_device *virtio_blk_pci(int idx);
/* §virtio-scsi (V1e) — one controller when any topology position `virtio_scsiN` holds an HDD or a CD (machine init) ·
 * target N-1 bound at controller attach (disk.c) · a CD swap raises its unit attention. */
void virtio_scsi_init(void);
void virtio_scsi_bind(int idx, struct emu_disk *d);
void virtio_scsi_media_changed(int idx);
struct pci_device *virtio_scsi_pci(void);
/* §v2 virtio-gpu (V2b) — guest/virtio/virtio_gpu.h. */
/* §v5 vhost-user (V5) — devices whose queues an outside backend serves ([ports] vhost_userN = type · _socket). */
void virtio_vhost_init(void);

#endif
