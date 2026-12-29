/*
 * ivshmem.h — §v4 IVSHMEM: QEMU's inter-VM shared memory PCI device (ivshmem-plain / ivshmem-doorbell · 1af4:1110 rev 1).
 * docs/device/DESIGN-PARAVIRT-DEVICES.md §1.4 · §7 V4.  Host side: host/shmem.h.
 */
#ifndef GUEST_IVSHMEM_H
#define GUEST_IVSHMEM_H

#include <efi.h>

void   ivshmem_init(void);         /* machine.c — a PCI board with [ports] ivshmem on */
void   ivshmem_fit_window(void);   /* machine.c — §bar32, after every PCI function is fitted */
UINT64 ivshmem_window_left(void);  /* the Setup's size list — bytes the IVSHMEM BAR may take on this board */

/* §ivsh-share — an internal consumer's own IVSHMEM (guest/glidept): its memory, subsystem ID and VM region; BAR0
 * Doorbell writes call bell(ctx, value) on the writing vCPU's thread.  NULL = not fitted (no PCI board · no slot). */
typedef struct ivshmem_s ivshmem_t;
ivshmem_t *ivshmem_create(const char *tag, UINT16 subsys, UINT32 vm_region, void *mem, UINT64 size,
                          void (*bell)(void *ctx, UINT32 val), void *ctx);
/* §bell-ioev — on the HV engine a Doorbell write of `val` signals eventfd `fd` in the kernel and the guest runs on; bell()
 * still gets it where the kernel does not (JIT · an old kernel). */
void       ivshmem_bell_eventfd(ivshmem_t *d, UINT32 val, int fd);
BOOLEAN    ivshmem_present(const ivshmem_t *d);   /* still on the bus after ivshmem_fit_window */

#endif
