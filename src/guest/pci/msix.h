/*
 * msix.h — PCI MSI-X for our PCI functions (PCI 3.0 §6.8.2): the capability, the table/PBA window in a memory BAR,
 * masking and delivery to the local APIC bus.  One instance per function.
 *
 * Users: the virtio transport (virtio_pci.c) and IVSHMEM (§v4 — guest/ivshmem/ivshmem.c).  Both own their PCI
 * function and forward their config-write / config-loaded callbacks here (msix_cfg_write · msix_cfg_loaded).
 * The table and PBA share one 4 KB BAR: table at +0, PBA at +800h (QEMU's exclusive-BAR layout).
 */
#ifndef GUEST_PCI_MSIX_H
#define GUEST_PCI_MSIX_H

#include "guest/pci/pci_emu.h"
#include <pthread.h>

#define MSIX_VEC_MAX   64u           /* the PBA is one quadword here */
#define MSIX_BAR_SIZE  0x1000u
#define MSIX_PBA_OFF   0x800u

typedef struct {
    pci_device_t *pci;
    const char   *name;              /* log lines */
    UINT8         cap;               /* config offset of the capability · 0 = none (no local APIC) */
    UINT8         bar;               /* BAR index holding table + PBA */
    UINT16        nvec;
    UINT32        tab[MSIX_VEC_MAX][4];   /* address lo · address hi · data · vector control */
    UINT64        pba;
    int           mmio;              /* window handle · −1 = off */
    UINT32        base;
    pthread_mutex_t *lk;             /* §virtio-lock — the owner's device lock: the table window takes it (the owner's
                                      *   msix_notify · msix_cfg_* calls come with it held) · NULL = none (set after msix_init) */
} msix_t;

/* Lay the capability at config offset `at` (linked after `prev`, 0 = head of the list) and size `bar` as a 4 KB
 * 32-bit memory BAR.  Needs a local APIC to take the messages — without one nothing is written and m->cap stays 0
 * (returns FALSE: the function then has INTx only).  Entries start masked. */
BOOLEAN msix_init(msix_t *m, pci_device_t *pci, const char *name, UINT8 at, UINT8 prev, UINT8 bar, UINT16 nvec);

BOOLEAN msix_enabled(const msix_t *m);          /* capability present and MSI-X Enable set */
/* Send vector v: masked (function or entry) → its PBA bit, delivered on unmask.  FALSE if MSI-X is off. */
BOOLEAN msix_notify(msix_t *m, UINT16 v);

/* The owner's PCI config callbacks call these: BAR / COMMAND moves the window; Enable / Function Mask flushes. */
void msix_cfg_write(msix_t *m, UINT8 reg);
void msix_cfg_loaded(msix_t *m);

#endif
