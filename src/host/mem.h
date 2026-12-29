#ifndef HOST_MEM_H
#define HOST_MEM_H

#include "vm.h"

/*
 * host/mem.h — Linux guest-memory backend (DESIGN-LINUX-KVM-PIVOT §5.4).
 *
 * On bare metal, boot.c/vm.c populate the guest physical memory model
 * (guest_mem_base / guest_pages[] / guest_pages_perm[]) over UEFI-allocated
 * pages, and tools/pmm.c hands out ROM-shadow / VRAM backing.  Those are §5.1
 * REMOVE on the Linux entry; this backend is their replacement, set up over the
 * VMM's mmap'd guest RAM.  Called by src/vmm_main.c right after the KVM RAM slot
 * is established and before guest_machine_init() (the device models read
 * guest_pages[] — e.g. i440FX captures ROM backing in pam_capture_rom()).
 *
 * Hosted/glibc only — NOT part of the freestanding EFI build.
 */
void host_kvm_mem_init(void *ram, UINTN size);

#endif /* HOST_MEM_H */
