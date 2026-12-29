/* Guest MSR emulation — model-specific MSRs the host cannot pass through.
 *
 * A period BIOS written for a P6 (Pentium Pro / Pentium II) touches a set of
 * Intel model-specific MSRs — the BBL_CR_* L2 cache control block above all —
 * that no hypervisor backend exposes: the host CPU is not that model, and KVM
 * rejects the index outright (guest #GP).  Award POST then dies on the very
 * first WRMSR(0x11E) it issues.
 *
 * These MSRs carry no host state.  They are pure guest-visible registers, so
 * we hold them here and answer from this table.  The layer sits BEHIND the
 * backend: RDMSR/WRMSR try the backend first, and only a backend-rejected
 * index reaches us.  That ordering matters — MSRs the backend implements for
 * real (IA32_APIC_BASE, the MTRRs, SYSENTER, the MCG banks) must keep their
 * real semantics, and this table must never shadow them.  The exceptions are
 * the indices msr_emu_owns() claims, the guest TSC among them (cpu_clock.h).
 *
 * Scope: the JIT's RDMSR/WRMSR path.  An MSR executed natively by the
 * hardware VM never reaches here — covering that needs KVM_X86_SET_MSR_FILTER.
 * BIOS POST runs sustained-jit, so the JIT path is what POST uses.
 */
#ifndef GUEST_CPU_X86_MSR_EMU_H
#define GUEST_CPU_X86_MSR_EMU_H

#include <efi.h>

/* Answer a guest RDMSR from the emulated table.  TRUE = handled (*value set),
 * FALSE = this index is not ours (caller raises #GP as before). */
/* TRUE when this layer models `index` — callers must consult msr_emu_read/
 * write BEFORE the backend for these, or a backend that happens to know the
 * MSR answers with HOST state.  See msr_emu.c. */
BOOLEAN msr_emu_owns(UINT32 index);

/* Highest index this layer can claim.  Lets a backend enumerate the model with
 * msr_emu_owns() instead of keeping its own copy of the register list — the KVM
 * MSR-filter bitmap is built exactly that way (src/kvm.c), so adding a register
 * to the table below cannot leave the filter behind.  Raise this if the table
 * ever grows past it; the P6 block ends at 0x280. */
#define MSR_EMU_MAX_INDEX  0x280u

/* CPUID leaf 1 re-latches IA32_BIOS_SIGN_ID (0x8B) from the microcode update
 * last loaded through BIOS_UPDT_TRIG (0x79).  Callers implementing CPUID must
 * invoke this for leaf 1 — the BIOS clears 0x8B and expects CPUID to bring the
 * revision back.  See msr_emu.c. */
void msr_emu_ucode_latch(void);
/* The loaded update's revision (0 = none) — what IA32_BIOS_SIGN_ID reports after CPUID(1). */
UINT32 msr_emu_ucode_rev(void);

BOOLEAN msr_emu_read(UINT32 index, UINT64 *value);

/* Apply a guest WRMSR to the emulated table.  TRUE = handled. */
BOOLEAN msr_emu_write(UINT32 index, UINT64 value);

/* No reset entry point: a CPU INIT (our SOFT reset) does NOT clear P6
 * model-specific MSRs on silicon, and chipset RESET# is realized by re-exec'ing
 * the VMM — which reinitializes these statics to their power-on values anyway. */

#endif /* GUEST_CPU_X86_MSR_EMU_H */
