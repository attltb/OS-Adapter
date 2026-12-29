#ifndef GUEST_CPUID_H
#define GUEST_CPUID_H

#include "vm.h"

/*
 * cpuid_handle_exit — common VM_EXIT_CPUID handler (EFI/SVM/VMX path).
 *
 * Reads guest EAX (leaf) / ECX (subleaf), resolves the guest-visible CPUID via
 * cpuid_compute(), writes EAX/EBX/ECX/EDX back into the guest GPRs, and advances
 * RIP past the 2-byte CPUID instruction.  Backend-agnostic (vm_ops accessors).
 *
 * On the KVM pivot KVM never exits on CPUID — it answers in-kernel from the
 * table set via KVM_SET_CPUID2 (fed from cpuid_table()), so this handler is not
 * called there; the byte-for-byte HV/jit match comes from both sides using
 * the same fixed table (see cpuid.c).
 */
void cpuid_handle_exit(vcpu_t *v);

/* Guest-visible CPUID for a leaf/subleaf.  Resolves the fixed period-correct
 * CPUID table (cpuid_table) with KVM-identical lookup semantics, so the software
 * JIT (ih_cpuid), the EFI VMEXIT path (cpuid_handle_exit), and the KVM
 * pivot (KVM_SET_CPUID2 fed from the same table) all return byte-identical
 * leaves for any leaf/subleaf — the requirement for the jit-vs-HV oracle. */
/* CPU identity profile.  DEFAULT is the machine's own (Pentium II Klamath);
 * PENTIUMPRO mirrors the 86Box oracle byte for byte so a cross-axis snapshot
 * load is not resuming onto a different CPU.  Opt-in from the experiment ini
 * (`cpu_model = pentiumpro`) — D4b, the same shape as `system_bios = real`.
 *
 * ★Must be selected BEFORE cpuid_program_kvm(): the JIT resolves the
 *   table live while KVM gets a copy pushed once, so a late switch would give
 *   the same guest two different CPUs depending on which engine ran the CPUID. */
#define CPUID_PROFILE_DEFAULT     0
#define CPUID_PROFILE_PENTIUMPRO  1
/* Intel 486DX2 (docs/device/DESIGN-486-CLASS.md §5) — 86Box `i486dx2` 66:
 * CPU_i486DX, cpuid_model 0 = NO CPUID INSTRUCTION (EFLAGS.ID is not writable),
 * reset EDX 0x433, no CR4 / TSC / MSR / CX8 / CMOV.  The table is empty. */
#define CPUID_PROFILE_I486DX2     2
/* Intel Pentium 4 Northwood B0 (docs/device/DESIGN-P4-CLASS.md §5 C0 · Q6 = 2.40 GHz
 * 400 FSB, SL65R) — signature 0F24h, SSE2, 512 KB L2, brand string leaves. */
#define CPUID_PROFILE_PENTIUM4    3
void cpuid_select_profile(UINT8 profile);
/* The core clock the part's brand string names (P4: «… 4 CPU 2.40GHz»).  Call after
 * cpu_clock_select and BEFORE cpuid_program_kvm — the string is fused per bin. */
void cpuid_bind_clock(UINT32 mhz);

/* ★What the selected PART has, for instruction availability (the JIT turns an
 * absent one into a guest #UD at translate time — jit_fast's entry) and for the
 * writable EFLAGS bits.  Bits are this tree's, not CPUID's. */
#define CPUF_CPUID  (1u << 0)    /* CPUID · EFLAGS.ID writable */
#define CPUF_TSC    (1u << 1)    /* RDTSC */
#define CPUF_MSR    (1u << 2)    /* RDMSR · WRMSR */
#define CPUF_CX8    (1u << 3)    /* CMPXCHG8B */
#define CPUF_CMOV   (1u << 4)    /* CMOVcc · FCMOVcc · FCOMI/FUCOMI(P) */
#define CPUF_CR4    (1u << 5)    /* MOV to/from CR4 */
#define CPUF_SEP    (1u << 6)    /* SYSENTER · SYSEXIT */
#define CPUF_RDPMC  (1u << 7)    /* RDPMC */
#define CPUF_MMX    (1u << 8)    /* MMX — 0F 60-7F · D1-FE on mm registers · EMMS */
#define CPUF_FXSR   (1u << 9)    /* FXSAVE · FXRSTOR (0F AE /0 /1) */
#define CPUF_SSE    (1u << 10)   /* SSE — ps/ss forms · integer-on-mm additions · LDMXCSR/STMXCSR · SFENCE */
#define CPUF_SSE2   (1u << 11)   /* SSE2 — 66/F2 forms · xmm integer · MOVNTI · LFENCE/MFENCE · PADDQ/PMULUDQ/PSUBQ */
#define CPUF_CLFSH  (1u << 12)   /* CLFLUSH (0F AE /7 memory) */
#define CPUF_SSE3   (1u << 13)   /* SSE3 — Prescott: ADDSUB · HADD/HSUB · MOVDDUP/MOVSxDUP · LDDQU · FISTTP · MONITOR/MWAIT */
#define CPUF_SSSE3P (1u << 14)   /* the 0F 38 / 0F 3A maps (SSSE3 · SSE4 · AES …) — no part we model has them */
/* ★§cpu-simd (Q7, 2026-11-28 user: «실기대로»): FXSR/SSE are gated on the part too —
 *   the Pentium II Klamath and the Pentium Pro have neither; until then the JIT ran
 *   them on every part. */
#define CPUF_P6     (CPUF_CPUID | CPUF_TSC | CPUF_MSR | CPUF_CX8 | CPUF_CMOV | CPUF_CR4 | \
                     CPUF_SEP | CPUF_RDPMC | CPUF_MMX)
#define CPUF_P4     (CPUF_P6 | CPUF_FXSR | CPUF_SSE | CPUF_SSE2 | CPUF_CLFSH)
#define CPUF_ALL    0xFFFFFFFFu
UINT32 cpuid_features(void);
/* MXCSR_MASK the part reports in FXSAVE bytes 28-31 — and the bits LDMXCSR/FXRSTOR accept
 * (the rest are #GP(0)).  Bochs init.cc: 0xFFBF, | DAZ (bit 6) with SSE2 → 0xFFFF on a P4.
 * ★Not the host's: an AMD host reports 0x2FFFF (MM) and would accept bit 17. */
UINT32 cpuid_mxcsr_mask(void);

/* EDX right after RESET# — the part's signature (SDM Vol.3 §9.1.4): the only way
 * to identify a CPU without CPUID, and what a 486-era BIOS reads first. */
UINT32 cpuid_reset_edx(void);

/* The part has long mode (80000001h EDX bit 29) — none of today's classes does (486DX2 · PPro · PII · P4 Northwood).
 * §bar32: a 32-bit part's paravirt BARs are 32-bit (DESIGN-PARAVIRT-DEVICES §8.7.3 의 3). */
BOOLEAN cpuid_long_mode(void);

void cpuid_compute(UINT32 leaf, UINT32 subleaf,
                   UINT32 *eax, UINT32 *ebx, UINT32 *ecx, UINT32 *edx);

/* One CPUID leaf entry.  `flags` mirrors KVM's kvm_cpuid_entry2.flags; only
 * CPUID_FLAG_SIGNIFICANT_INDEX matters (set when ECX selects the sub-leaf). */
#define CPUID_FLAG_SIGNIFICANT_INDEX  1u   /* == KVM_CPUID_FLAG_SIGNIFCANT_INDEX */
typedef struct {
    UINT32 function, index, flags, eax, ebx, ecx, edx;
} cpuid_entry_t;

/* The canonical fixed CPUID table for the emulated machine (period-correct, see
 * cpuid.c).  RAW: host-capability adaptations are layered on afterwards, so this
 * is NOT necessarily what the guest sees — anything that needs guest-visible
 * values must go through cpuid_compute().  Returns the table; *count = entries. */
const cpuid_entry_t *cpuid_table(UINT32 *count);

/* Program the fixed CPUID table into the KVM backend's in-kernel CPUID (the
 * KVM-pivot path; jit resolves the table directly so it needs no equivalent).
 * Guest-side glue: it owns the table and hands it to the facility's generic
 * kvm_backend_set_cpuid.  Call once after kvm_backend_create_vcpu. */
void cpuid_program_kvm(vcpu_t *v);

#endif /* GUEST_CPUID_H */
