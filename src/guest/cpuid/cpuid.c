/*
 * cpuid.c — guest CPUID intercept handler.
 *
 * See cpuid.h for the contract.  This file holds the feature-mask
 * policy; the SVM/VMX backends only need to enable the intercept
 * (SVM) and translate the exit code to VM_EXIT_CPUID — the actual
 * register marshalling and masking lives here.
 */

#include "tools/serial.h"     /* serial_print */
#include <efi.h>
#include "vm.h"
#include "cpu.h"
#include "kvm.h"
#include "guest/cpuid/cpuid.h"
#include "guest/irq/lapic.h"   /* A2 — the APIC feature bit follows the base MSR */

/* ---- fixed period-correct CPUID table ------------------------------- *
 *
 * We present a FIXED CPUID rather than passing the host CPU's through.  Two
 * reasons: (1) period correctness — the emulated machine is a mid/late-90s
 * top-end PC, not the AMD/Intel host the VMM happens to run on; (2) the
 * jit-vs-HV differential oracle requires byte-identical CPUID, and on the
 * KVM pivot KVM answers CPUID in-kernel (no userspace exit), so the only way to
 * make both legs agree is to feed KVM the SAME table (KVM_SET_CPUID2) that
 * cpuid_compute() resolves and to resolve it with KVM-identical lookup
 * semantics (below).  A fixed pre-XSAVE table also avoids KVM's per-CR4 runtime
 * CPUID adjustments (OSXSAVE/OSPKE/xsave-sizes), which would otherwise diverge
 * by executor.  The one adaptation the host may still force onto this table is
 * applied to BOTH legs by host_masked_edx() below — never to one of them.
 *
 * Model: Intel Pentium II (Klamath), family 6 / model 3 / stepping 4 — the
 * signature 86Box reports for the Slot-1 CPU on the very board we model
 * (p65up5, i440FX; cpu_table.c cpuid_model = 0x634).  It used to claim a
 * Pentium III (Coppermine, 0x683), which is anachronistic on a 1996-98 440FX
 * chassis and is not a CPU any period BIOS knows: a 1998 Award ROM walking its
 * CPU-identification table found no matching entry (2026-08-04).
 * Leaves 0-2 are 86Box `cpu_CPUID()`'s CPU_PENTIUM2 arm, word for word
 * (2026-11-01, user decision «CPUID 표 86Box 랑 맞추고»): leaf 0 max = 2,
 * leaf 1 EDX = FPU VME DE PSE TSC MSR PAE MCE CX8 SEP MTRR PGE MCA CMOV MMX
 * = 0x0080F9FF, leaf 2 = the Klamath TLB / cache descriptors (512 KB L2).
 * The table used to add PAT · PSE36 · FXSR and drop PAE · SEP; FXSR is a
 * Deschutes feature (86Box CPU_PENTIUM2D), and a Win98 that booted here
 * picked VMCPD's FXSAVE path, so its snapshot died on 86Box with VMCPD 06
 * (0F AE = #UD there).  SSE is absent as on the real part.  APIC(bit9) is
 * absent on both — we do not emulate the per-CPU LAPIC, so SeaBIOS/the guest
 * stay in 8259 PIC mode.  Leaf 0x80000008
 * advertises 36 physical-address bits (PSE-36 era): SeaBIOS mtrr_setup() builds
 * its variable-MTRR physMask from this width, and a wider mask is rejected by
 * KVM_SET_MSRS (reserved bits above the vCPU's MAXPHYADDR).  None of the entries
 * are index-significant, so ECX never selects a sub-leaf here. */
static const cpuid_entry_t g_cpuid_table[] = {
    /* fn          idx flg  eax         ebx         ecx         edx        */
    { 0x00000000,  0,  0,  0x00000002, 0x756E6547, 0x6C65746E, 0x49656E69 }, /* max basic=2, "GenuineIntel" */
    { 0x00000001,  0,  0,  0x00000634, 0x00000000, 0x00000000, 0x0080F9FF }, /* fam6/mod3/step4 (PII Klamath) = 86Box CPU_PENTIUM2 */
    { 0x00000002,  0,  0,  0x03020101, 0x00000000, 0x00000000, 0x0C040843 }, /* TLB + cache descriptors (86Box CPU_PENTIUM2) */
    { 0x80000000,  0,  0,  0x80000008, 0x00000000, 0x00000000, 0x00000000 }, /* max ext leaf = 0x80000008 */
    { 0x80000001,  0,  0,  0x00000000, 0x00000000, 0x00000000, 0x00000000 }, /* no extended features */
    { 0x80000008,  0,  0,  0x00000024, 0x00000000, 0x00000000, 0x00000000 }, /* phys=36; linear bits 0 (KVM_SET_CPUID2 only accepts 48/57/0) */
};

/* ---- Optional profile: Pentium Pro, mirroring the 86Box oracle ----------
 *
 * Opt-in through the experiment ini (`cpu_model = pentiumpro`), never a default
 * — the D4b rule for "세부 일치": matching the oracle here is not obviously good
 * for the product, so the experiment that needs it asks, and everything else
 * keeps the table above.
 *
 * Values are transcribed from 86Box `cpu_CPUID()`'s CPU_PENTIUMPRO arm
 * (cpu/cpu.c) rather than from a datasheet reading, because the POINT of this
 * profile is to agree with that axis byte for byte: leaf 0 max = 2, leaf 1
 * EDX = FPU|VME|DE|PSE|TSC|MSR|PAE|MCE|CX8|MTRR|PGE|MCA|SEP|CMOV = 0x0000F9FB
 * (no MMX — that is the Pentium II), and leaf 2's TLB/cache descriptor bytes.
 * The signature 0x612 (family 6, model 1, stepping 2) is that axis's `CPUID`
 * value for the part, confirmed by reading the descriptor out of a snapshot it
 * wrote rather than by trusting the table.
 *
 * ★DELIBERATE DEVIATION: the 0x8000xxxx leaves stay.  86Box returns zero for
 *   them here, but our firmware is SeaBIOS, whose mtrr_setup() builds its
 *   variable-MTRR physMask from leaf 0x80000008's physical-address width — drop
 *   it and the guest does not boot.  The oracle runs a period Award ROM and
 *   never asks.  Nothing the cross-load descriptor compares (vendor, signature,
 *   feature words, time base) is affected, and the alternative would be a
 *   profile that cannot boot its own machine.                                 */
static const cpuid_entry_t g_cpuid_table_ppro[] = {
    /* fn          idx flg  eax         ebx         ecx         edx        */
    { 0x00000000,  0,  0,  0x00000002, 0x756E6547, 0x6C65746E, 0x49656E69 }, /* max basic=2, "GenuineIntel" */
    { 0x00000001,  0,  0,  0x00000612, 0x00000000, 0x00000000, 0x0000F9FB }, /* fam6/mod1/step2, no MMX/PAT/FXSR */
    { 0x00000002,  0,  0,  0x03020101, 0x00000000, 0x00000000, 0x06040A42 }, /* TLB + cache descriptors */
    { 0x80000000,  0,  0,  0x80000008, 0x00000000, 0x00000000, 0x00000000 }, /* kept — see note above */
    { 0x80000001,  0,  0,  0x00000000, 0x00000000, 0x00000000, 0x00000000 },
    { 0x80000008,  0,  0,  0x00000024, 0x00000000, 0x00000000, 0x00000000 },
};

/* ---- Pentium 4 Northwood B0 (DESIGN-P4-CLASS §5 C0 · Q6 · 2026-11-28 user) --------
 *
 * The part: 2.40 GHz / 400 MHz FSB, SL65R — Intel spec update 249199-071 (B0
 * stepping, CPUID 0F24h, 512 KB L2).  400 FSB because the i845 (DDR, 1A30) MCH we
 * model runs the system bus at 400 MHz only (datasheet 298604-001 §1.3) — 533 is 845E.
 * Other bins of the same B0 part (1.80/2.00/2.20) share the table; the brand string
 * carries the clock (cpuid_bind_clock).
 *
 *   leaf 0  max basic 2 (Northwood · Bochs p4_willamette the same).
 *   leaf 1  EAX 0F24h · EBX = brand ID 09h (249199 Table 1: model 2 → 09h) |
 *           CLFLUSH line 8 (×8 = 64 B) | logical processors 1 | initial APIC ID 0.
 *           EDX = Bochs p4_willamette 0x3FEBFBFF minus what this tree does not model:
 *             APIC (9 — not in the table: it follows IA32_APIC_BASE's enable at run time, cpuid_compute · A2),
 *             DS (21) · ACPI (22 — thermal clock modulation MSRs) · TM (29) — the C5 MSRs,
 *             HTT (28 — a single logical processor; the Northwood B0 2.40 has no HT).
 *           ★Deliberate deviation from silicon until C5 / A: advertising those would send
 *             an OS to MSRs nobody answers.  ECX 0 (no SSE3).
 *   leaf 2  Bochs p4_willamette's descriptors with the L2 byte 7Ah (256 KB) → 7Bh (512 KB
 *           8-way 64 B sectored) — the Northwood difference.
 *   ext     max 0x80000004 (no 0x80000008 on the part): SeaBIOS mtrr_setup then takes
 *           36 physical bits by itself, and KVM's MAXPHYADDR defaults to 36 — the same
 *           width the PII table states explicitly.  0x80000001 all zero.
 *           0x80000002-4 = the brand string, right-justified in 47 bytes + NUL. */
static cpuid_entry_t g_cpuid_table_p4[] = {
    /* fn          idx flg  eax         ebx         ecx         edx        */
    { 0x00000000,  0,  0,  0x00000002, 0x756E6547, 0x6C65746E, 0x49656E69 }, /* max basic=2, "GenuineIntel" */
    { 0x00000001,  0,  0,  0x00000F24, 0x00010809, 0x00000000, 0x0F8BF9FF }, /* fam F/mod 2/step 4 (Northwood B0) */
    { 0x00000002,  0,  0,  0x665B5001, 0x00000000, 0x00000000, 0x007B7040 }, /* TLB · trace cache · L1 8 KB · L2 512 KB */
    { 0x80000000,  0,  0,  0x80000004, 0x00000000, 0x00000000, 0x00000000 }, /* max ext leaf = brand string */
    { 0x80000001,  0,  0,  0x00000000, 0x00000000, 0x00000000, 0x00000000 },
    { 0x80000002,  0,  0,  0, 0, 0, 0 },                                     /* brand — cpuid_bind_clock */
    { 0x80000003,  0,  0,  0, 0, 0, 0 },
    { 0x80000004,  0,  0,  0, 0, 0, 0 },
};

/* Which table every engine resolves through.  Set once at boot from the
 * experiment config, BEFORE cpuid_program_kvm pushes it into the kernel — the
 * JIT and the KVM path must not be able to disagree. */
/* What each part has (cpuid.h CPUF_*) and its RESET# EDX.
 *   PII / PPro = CPUF_P6: no FXSR / SSE (Q7, 2026-11-28 user «실기대로» — the JIT ran
 *   them on every part until then).  ★PPro keeps MMX, which the real part lacks: that
 *   is a separate decision (it changes the 86Box-matching axis) and was not asked. */
static UINT32 g_cpu_feat      = CPUF_P6;
static UINT32 g_cpu_reset_edx = 0x00000634u;   /* PII Klamath — the table's leaf 1 EAX */
UINT32 cpuid_features(void)  { return g_cpu_feat; }
UINT32 cpuid_reset_edx(void) { return g_cpu_reset_edx; }
UINT32 cpuid_mxcsr_mask(void) { return (g_cpu_feat & CPUF_SSE2) ? 0x0000FFFFu : 0x0000FFBFu; }

static const cpuid_entry_t g_cpuid_table_none[1];   /* no CPUID: count 0 below */

static const cpuid_entry_t *g_tbl       = g_cpuid_table;
static UINT32               g_tbl_count =
    (UINT32)(sizeof g_cpuid_table / sizeof g_cpuid_table[0]);

void cpuid_select_profile(UINT8 profile)
{
    if (profile == CPUID_PROFILE_I486DX2) {
        g_tbl           = g_cpuid_table_none;
        g_tbl_count     = 0;
        g_cpu_feat      = 0;            /* none of CPUF_* — a plain 486 */
        g_cpu_reset_edx = 0x00000433u;  /* 86Box i486dx2 66: edx_reset 0x433 */
        serial_print("[CPUID] profile: Intel 486DX2 — no CPUID instruction, reset EDX 0433 "
                     "(cpu_model = i486dx2)\n");
        return;
    }
    if (profile == CPUID_PROFILE_PENTIUM4) {
        g_tbl           = g_cpuid_table_p4;
        g_tbl_count     = (UINT32)(sizeof g_cpuid_table_p4 / sizeof g_cpuid_table_p4[0]);
        g_cpu_feat      = CPUF_P4;
        g_cpu_reset_edx = 0x00000F24u;  /* 249199: family/model at RESET# = CPUID.1 EAX */
        serial_print("[CPUID] profile: Intel Pentium 4 Northwood B0 (0F24h · SSE2 · cpu_model = pentium4)\n");
        return;
    }
    if (profile == CPUID_PROFILE_PENTIUMPRO) {
        g_cpu_reset_edx = 0x00000612u;
        g_tbl       = g_cpuid_table_ppro;
        g_tbl_count = (UINT32)(sizeof g_cpuid_table_ppro /
                               sizeof g_cpuid_table_ppro[0]);
        serial_print("[CPUID] profile: Pentium Pro (86Box 오라클과 맞춤 — "
                     "cpu_model = pentiumpro)\n");
    } else {
        g_tbl       = g_cpuid_table;
        g_tbl_count = (UINT32)(sizeof g_cpuid_table / sizeof g_cpuid_table[0]);
    }
}

void cpuid_bind_clock(UINT32 mhz)
{
    if (g_tbl != g_cpuid_table_p4) return;
    /* «Intel(R) Pentium(R) 4 CPU 2.40GHz», right-justified with leading spaces in
     * 48 bytes (the last is NUL) — the Northwood form (Bochs p4_willamette: 14 spaces
     * before «Intel» with a 4-character clock). */
    char clk[8], s[48];
    UINT32 g = mhz / 1000u, c = (mhz % 1000u + 5u) / 10u;   /* 2400 → 2.40 */
    if (c >= 100u) { g++; c -= 100u; }
    clk[0] = (char)('0' + g % 10u); clk[1] = '.'; clk[2] = (char)('0' + c / 10u); clk[3] = (char)('0' + c % 10u); clk[4] = 0;
    static const char head[] = "Intel(R) Pentium(R) 4 CPU ";
    char body[48]; UINTN n = 0;
    for (const char *q = head; *q; q++) body[n++] = *q;
    for (const char *q = clk;  *q; q++) body[n++] = *q;
    body[n++] = 'G'; body[n++] = 'H'; body[n++] = 'z';
    UINTN pad = 47u - n;
    for (UINTN i = 0; i < 48u; i++) s[i] = 0;
    for (UINTN i = 0; i < pad; i++) s[i] = ' ';
    for (UINTN i = 0; i < n; i++)   s[pad + i] = body[i];
    for (UINTN l = 0; l < 3u; l++) {
        cpuid_entry_t *e = &g_cpuid_table_p4[5u + l];
        UINT32 w[4];
        for (UINTN j = 0; j < 4u; j++) {
            const UINT8 *b = (const UINT8 *)&s[l * 16u + j * 4u];
            w[j] = (UINT32)b[0] | ((UINT32)b[1] << 8) | ((UINT32)b[2] << 16) | ((UINT32)b[3] << 24);
        }
        e->eax = w[0]; e->ebx = w[1]; e->ecx = w[2]; e->edx = w[3];
    }
    serial_printf("[CPUID] brand string: \"%a\"\n", s);
}

const cpuid_entry_t *cpuid_table(UINT32 *count)
{
    *count = g_tbl_count;
    return g_tbl;
}

/* ---- host-capability adaptation (the ONLY place the table is altered) ----
 *
 * The table above is what the emulated MACHINE has.  A very small number of
 * leaves must additionally answer to what the HOST can be trusted to execute —
 * today just CPUID.1.EDX.VME, which we hide on AMD family-0x17 parts carrying
 * the V86+VME interrupt-redirection erratum (kvm.c documents the defect).
 *
 * Such a mask MUST be applied here, at the single point every engine resolves
 * through, and never in one engine's push path: hiding VME from KVM alone gave
 * the same guest a different CPU depending on which engine ran the CPUID, which
 * (a) voids the jit-vs-HV differential oracle this file exists to serve and
 * (b) is visible to the guest — a period Award BIOS stores CPUID.1 EAX/EDX in
 * its DMI Processor Information block, found it stale on every HV boot, and
 * reprogrammed the BIOS flash each time (measured 2026-08-05).  A run that
 * switches engines mid-flight (JIT_BUDGET) would even hand CR4.VME set by one
 * engine to another that never advertised VME.
 *
 * Masking the JIT too costs it nothing real: the JIT has no
 * erratum, but uniformity across the handoff is worth more than VME on a leg
 * that only ever shares a guest with the hardware one. */
static UINT32 host_masked_edx(UINT32 function, UINT32 edx)
{
    if (function != 0x00000001) return edx;
    if (kvm_host_needs_vme_mask()) edx &= ~0x2u;   /* VME (bit 1) */
    return edx;
}

/* ---- KVM-identical lookup (arch/x86/kvm/cpuid.c kvm_cpuid) ----------- */

#define CPUID_INDEX_NONE  (~0ull)   /* == KVM_CPUID_INDEX_NOT_SIGNIFICANT */

static BOOLEAN vendor_is_amd(UINT32 ebx, UINT32 ecx, UINT32 edx)
{
    /* "AuthenticAMD" / "HygonGenuine" — AMD CPUID returns zeros for any
     * undefined leaf, where Intel redirects out-of-range to the max basic leaf
     * (kvm_cpuid()'s get_out_of_range_cpuid_entry).  Our table is Intel. */
    return (ebx == 0x68747541 && ecx == 0x444D4163 && edx == 0x69746E65) ||
           (ebx == 0x6F677948 && ecx == 0x656E6975 && edx == 0x6E65476E);
}

/* cpuid_entry2_find: first entry whose function matches and (if its index is
 * significant) whose index matches — or, for a not-significant lookup, the
 * first function match. */
static const cpuid_entry_t *tbl_find(UINT32 func, UINT64 index)
{
    UINT32 n; const cpuid_entry_t *t = cpuid_table(&n);
    for (UINT32 i = 0; i < n; i++) {
        if (t[i].function != func) continue;
        if (!(t[i].flags & CPUID_FLAG_SIGNIFICANT_INDEX) || t[i].index == index)
            return &t[i];
        if (index == CPUID_INDEX_NONE)
            return &t[i];
    }
    return NULL;
}

/* get_out_of_range_cpuid_entry: Intel semantics redirect a query outside its
 * class to the max basic leaf (preserving the requested index); AMD returns
 * NULL (→ zeros). */
static const cpuid_entry_t *tbl_out_of_range(UINT32 *func, UINT64 index)
{
    const cpuid_entry_t *basic = tbl_find(0, CPUID_INDEX_NONE);
    if (!basic) return NULL;
    if (vendor_is_amd(basic->ebx, basic->ecx, basic->edx)) return NULL;

    const cpuid_entry_t *cls;
    if (*func >= 0x40000000 && *func <= 0x4FFFFFFF)
        cls = tbl_find(*func & 0xFFFFFF00u, CPUID_INDEX_NONE);
    else if (*func >= 0xC0000000)
        cls = tbl_find(0xC0000000u, CPUID_INDEX_NONE);
    else
        cls = tbl_find(*func & 0x80000000u, CPUID_INDEX_NONE);

    if (cls && *func <= cls->eax) return NULL;   /* in range, just undefined → zeros */
    *func = basic->eax;
    return tbl_find(basic->eax, index);
}

/* Resolve the guest-visible CPUID for leaf/subleaf, byte-for-byte as KVM's
 * kvm_cpuid() would over the same table.  (KVM's leaf-7 TSX and leaf-0x80000007
 * invtsc runtime tweaks do not apply — this table advertises neither leaf — so
 * the HV and jit legs stay identical for any input.) */
BOOLEAN cpuid_long_mode(void)
{
    const cpuid_entry_t *ext = tbl_find(0x80000000u, CPUID_INDEX_NONE);
    if (!ext || ext->eax < 0x80000001u) return FALSE;
    const cpuid_entry_t *e = tbl_find(0x80000001u, CPUID_INDEX_NONE);
    return e && (e->edx & (1u << 29));
}

void cpuid_compute(UINT32 leaf, UINT32 subleaf,
                   UINT32 *eax, UINT32 *ebx, UINT32 *ecx, UINT32 *edx)
{
    UINT32 func = leaf;
    const cpuid_entry_t *e = tbl_find(func, subleaf);
    if (!e)
        e = tbl_out_of_range(&func, subleaf);
    if (e) {
        *eax = e->eax; *ebx = e->ebx; *ecx = e->ecx;
        *edx = host_masked_edx(e->function, e->edx);
        /* A2 — CPUID.1:EDX.APIC (9) follows IA32_APIC_BASE's global enable, as on silicon (and as KVM does
         * for the HV leg from the base kvm.c hands it). */
        if (e->function == 1 && lapic_present()) *edx = lapic_enabled() ? (*edx | 0x200u) : (*edx & ~0x200u);
    } else {
        *eax = *ebx = *ecx = *edx = 0;
    }
}

/* ---- VMEXIT entry point --------------------------------------------- */

void cpuid_handle_exit(vcpu_t *v)
{
    UINT32 leaf    = (UINT32)vcpu_rax(v);
    UINT32 subleaf = (UINT32)vcpu_gpr(v, VM_GPR_RCX);

    UINT32 eax, ebx, ecx, edx;
    cpuid_compute(leaf, subleaf, &eax, &ebx, &ecx, &edx);

    /* CPUID always writes the full 32-bit halves of RAX/RBX/RCX/RDX
     * (upper 32 bits zeroed in 64-bit mode).  Match that.  Accessor-
     * routed (not raw vcpu->gprs) so the active backend's register
     * file gets the result (§2.7 (B)). */
    vcpu_set_rax(v, eax);
    vcpu_set_gpr(v, VM_GPR_RBX, ebx);
    vcpu_set_gpr(v, VM_GPR_RCX, ecx);
    vcpu_set_gpr(v, VM_GPR_RDX, edx);

    /* CPUID is a fixed 2-byte opcode (0F A2). */
    vcpu_set_rip(v, vcpu_rip(v) + 2);
}

/* Hand our fixed period-correct table to the KVM facility's generic CPUID
 * programmer.  cpuid_entry_t and kvm_cpuid_spec_t share a layout, but we copy
 * field-by-field rather than cast so the two stay independently free to change —
 * and so EDX passes through the same host_masked_edx() cpuid_compute() uses.
 * KVM then answers CPUID in-kernel byte-for-byte with cpuid_compute() — the
 * jit-vs-HV oracle's requirement. */
void cpuid_program_kvm(vcpu_t *v)
{
    UINT32 n; const cpuid_entry_t *t = cpuid_table(&n);
    kvm_cpuid_spec_t spec[64];
    if (n > 64) n = 64;
    for (UINT32 i = 0; i < n; i++) {
        spec[i].function = t[i].function;
        spec[i].index    = t[i].index;
        spec[i].flags    = t[i].flags;
        spec[i].eax = t[i].eax; spec[i].ebx = t[i].ebx; spec[i].ecx = t[i].ecx;
        spec[i].edx = host_masked_edx(t[i].function, t[i].edx);
    }
    {   extern BOOLEAN g_vm_soft;            /* §soft — no kernel table; the JIT resolves the same table live */
        if (!g_vm_soft) kvm_backend_set_cpuid(v, spec, n); }
}

