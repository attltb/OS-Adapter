#ifndef CPU_H
#define CPU_H

#include <efi.h>

/* ================================================================== */
/* Inline assembly helpers — shared between VT-x and SVM              */
/* ================================================================== */

static inline void cpuid_ex(UINT32 leaf, UINT32 subleaf,
                            UINT32 *eax, UINT32 *ebx,
                            UINT32 *ecx, UINT32 *edx)
{
    __asm__ volatile("cpuid"
        : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
        : "a"(leaf), "c"(subleaf));
}

static inline UINT64 rdmsr(UINT32 msr)
{
#ifdef KVM_DEVBOX_EFI_SHIM_H
    /* KVM-pivot userspace VMM (dev-box efi.h shim is in scope): RDMSR is
     * host-privileged (#GP in ring 3) and would read the HOST's MSRs, not the
     * guest's — return 0 so cosmetic host probes (e.g. sysconfig microcode rev)
     * degrade to a default instead of faulting.  Bare metal keeps real RDMSR. */
    (void)msr; return 0;
#else
    UINT32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((UINT64)hi << 32) | lo;
#endif
}

static inline void wrmsr(UINT32 msr, UINT64 val)
{
#ifdef KVM_DEVBOX_EFI_SHIM_H
    (void)msr; (void)val;   /* privileged in ring 3 — no-op on the dev-box */
#else
    __asm__ volatile("wrmsr"
        : : "c"(msr), "a"((UINT32)val), "d"((UINT32)(val >> 32)));
#endif
}

static inline UINT64 read_cr0(void)
{
    UINT64 v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline UINT64 read_cr3(void)
{
    UINT64 v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline UINT64 read_cr4(void)
{
    UINT64 v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(UINT64 val)
{
    __asm__ volatile("mov %0, %%cr0" : : "r"(val) : "memory");
}

static inline void write_cr4(UINT64 val)
{
    __asm__ volatile("mov %0, %%cr4" : : "r"(val) : "memory");
}

static inline UINT16 read_es(void) { UINT16 v; __asm__("mov %%es,%0":"=r"(v)); return v; }
static inline UINT16 read_cs(void) { UINT16 v; __asm__("mov %%cs,%0":"=r"(v)); return v; }
static inline UINT16 read_ss(void) { UINT16 v; __asm__("mov %%ss,%0":"=r"(v)); return v; }
static inline UINT16 read_ds(void) { UINT16 v; __asm__("mov %%ds,%0":"=r"(v)); return v; }
static inline UINT16 read_fs(void) { UINT16 v; __asm__("mov %%fs,%0":"=r"(v)); return v; }
static inline UINT16 read_gs(void) { UINT16 v; __asm__("mov %%gs,%0":"=r"(v)); return v; }
static inline UINT16 read_tr(void) { UINT16 v; __asm__("str %0":"=r"(v)); return v; }

struct desc_ptr {
    UINT16 limit;
    UINT64 base;
} __attribute__((packed));

static inline void read_gdtr(struct desc_ptr *p) { __asm__ volatile("sgdt %0":"=m"(*p)); }
static inline void read_idtr(struct desc_ptr *p) { __asm__ volatile("sidt %0":"=m"(*p)); }

/* Common MSRs */
#define MSR_IA32_FS_BASE    0xC0000100
#define MSR_IA32_GS_BASE    0xC0000101

/* CPU vendor detection */
#define CPU_VENDOR_UNKNOWN  0
#define CPU_VENDOR_INTEL    1
#define CPU_VENDOR_AMD      2

static inline int cpu_vendor(void)
{
    UINT32 eax, ebx, ecx, edx;
    cpuid_ex(0, 0, &eax, &ebx, &ecx, &edx);

    /* "AuthenticAMD" */
    if (ebx == 0x68747541 && edx == 0x69746E65 && ecx == 0x444D4163)
        return CPU_VENDOR_AMD;

    /* "GenuineIntel" */
    if (ebx == 0x756E6547 && edx == 0x49656E69 && ecx == 0x6C65746E)
        return CPU_VENDOR_INTEL;

    return CPU_VENDOR_UNKNOWN;
}

/* ================================================================== */
/* Host interrupt gate (인터프리터 §2.8)                                */
/* ================================================================== */
/* (The host-interrupt gate family — host_intr_save_mask / restore / gate_live /
 * window / hlt_idle, host_intr_use_gif — is gone.  It was the bare-metal EFI
 * app's way of opening RFLAGS.IF at instruction boundaries so host ISRs could
 * fill the PIC; the pivot has no host ISRs: host events reach the guest through
 * the poll set at the run loop's boundary, rung by the preempt signal / kick.) */

#endif /* CPU_H */
