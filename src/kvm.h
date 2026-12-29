#ifndef KVM_H
#define KVM_H

#include "vm.h"

/*
 * kvm.h — Linux/KVM backend setup entry points (non-vm_ops).
 *
 * The vm_ops vtable (vmrun, get_exit_reason, …) is reached through vcpu->ops
 * like any backend; these are the one-time setup calls the Linux VMM entry
 * (src/vmm_main.c, DESIGN §5.3) makes to stand the VM up — global /dev/kvm
 * init, guest RAM registration, vCPU creation, and the §3 slot-model controls.
 *
 * Linux-hosted (src/kvm.c is excluded from the freestanding build); declared
 * here so the entry point and the dev-box harnesses share one source of truth.
 */
int  kvm_backend_global_init(void);
int  kvm_backend_set_ram(UINT64 size, void *hva);
int  kvm_backend_create_vcpu(vcpu_t *v, UINT16 cs_sel, UINT64 cs_base, UINT64 ip);
const vm_ops_t *kvm_backend_ops(void);

/* One CPUID leaf, in the generic shape KVM's KVM_SET_CPUID2 wants (function,
 * index, flags, eax..edx).  Deliberately NOT guest/cpuid's cpuid_entry_t: this
 * facility programs whatever table it is handed and knows nothing of the guest's
 * period-correct CPUID content — the guest side (cpuid_program_kvm) owns that. */
typedef struct { UINT32 function, index, flags, eax, ebx, ecx, edx; } kvm_cpuid_spec_t;
/* Program the vCPU's in-kernel CPUID (and quiesce KVM's APIC-base CPUID quirk)
 * from a caller-supplied table, verbatim.  Call once after create_vcpu, before
 * first run. */
void kvm_backend_set_cpuid(vcpu_t *v, const kvm_cpuid_spec_t *table, UINT32 count);

/* Does this HOST need CPUID.1.EDX.VME hidden from the guest?  True on AMD
 * family-0x17 (the V86+VME interrupt-redirection erratum), false elsewhere and
 * whenever KVM_FORCE_VME is set.  A host-capability question only — the answer is
 * applied by guest/cpuid, at the one point BOTH engines resolve through, so the
 * hypervisor and JIT legs can never present different CPUs (see the long
 * comment at the definition in kvm.c).  Cached; prints its notice once. */
int kvm_host_needs_vme_mask(void);

/* Memory-slot management (DESIGN §3). */
void    kvm_backend_flush_slots(void);
/* §vd-status-ram — gpa 의 4 KB 를 hva 의 읽기 전용 RAM 으로 (hva NULL = 끔).  다음 KVM_RUN 직전에 적용 · 어느 스레드에서나. */
void    kvm_backend_ro_page(UINT64 gpa, void *hva);
/* §bns-coalesce — a device MMIO range whose writes the HV may queue without an exit (§hv-coalesce ring;
 * drained in order before the next exit is handled).  No-op where the backend has no such ring. */
void    kvm_backend_coalesce_zone(UINT64 gpa, UINT32 size, BOOLEAN on);
BOOLEAN kvm_backend_ioeventfd(UINT64 gpa, UINT32 val, int fd, BOOLEAN on);   /* §bell-ioev */
/* §whpx-ramfifo (DESIGN-WINDOWS-PORT) — TRUE where the backend has no coalesced writes but a guest partition: the
 * Voodoo3 CMDFIFO stays RAM and its stores are found at sync points.  KVM: FALSE (the coalesced ring replays them). */
BOOLEAN kvm_backend_ram_cmdfifo(void);
void    kvm_backend_enable_dirty_log(BOOLEAN on);
BOOLEAN kvm_backend_page_is_dirty(UINT64 gpa);
void    kvm_backend_reset_perms(void *hva);

#endif /* KVM_H */
