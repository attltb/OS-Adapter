/* Guest MSR emulation — see msr_emu.h for why this layer exists and where it
 * sits relative to the backend.
 *
 * The register set below is the P6 (Pentium Pro / Pentium II) model-specific
 * block, modelled on 86Box's CPU_PENTIUMPRO/CPU_PENTIUM2 RDMSR/WRMSR arms
 * (tools/86box/src/src/cpu/cpu.c) — the same oracle the chipset and KBC work
 * was diffed against.  It matches the CPUID we report (family 6, model 3 —
 * Klamath), which is what makes a period Award BIOS take the P6 path at all.
 *
 * Two kinds of entry:
 *   - STORED: a real guest-visible register.  Written through `wmask`, read
 *     back verbatim.  BIOS code write-then-reads these to size the L2 cache.
 *   - RAZ/WI: acknowledged but inert.  The P6 has a long tail of MSRs that are
 *     undocumented-but-touched; silicon accepts them, so a #GP here would be
 *     wrong even though the value is never observed.
 * An index in NEITHER list still #GPs — this table is a model of one CPU, not
 * a blanket "swallow every MSR", which would hide real guest bugs.
 */
#include "guest/cpu/x86/msr_emu.h"
#include "guest/command.h"   /* mem_read32 — BIOS_UPDT_TRIG reads the update header */
#include "guest/cpu/x86/cpu_clock.h"   /* the TSC and the multiplier come from the clock */
#include "guest/irq/lapic.h"           /* IA32_APIC_BASE (A2) */
#include "guest/cpuid/cpuid.h"         /* which part — P6 or NetBurst table (C5) */

#define MSR_TSC             0x10
#define MSR_EBL_CR_POWERON  0x2A
#define MSR_APIC_BASE       0x1B
#define MSR_EBC_FREQUENCY_ID 0x2C   /* P4 only */

/* BBL_CR_CTL3 (0x11E) — bits 25,23..20 are status/read-only; a write leaves
 * them as they were.  Everything else, including all of EDX, is writable. */
#define BBL_CR_CTL3_WMASK     (~0x02F00000ull)

typedef struct {
    UINT32 index;
    UINT64 wmask;   /* 0 = read-only (writes silently dropped) */
    UINT64 value;   /* initializer IS the power-on value — see msr_emu.h on reset */
} msr_stored_t;

static msr_stored_t g_stored[] = {
    /* idx     wmask                 value */
    { 0x20,  ~0ull,                  0 },  /* undocumented, written by some BIOSes */
    { 0x33,  0xFFFFFFFFull,          0 },  /* TEST_CTL — EAX only              */
    /* Microcode update pair.  86Box holds both as plain per-VM storage
     * (cpu.c: `case 0x79` → msr.bios_updt, `case 0x88 ... 0x8b` →
     * msr.bbl_cr_dx[]), and that is the whole of its microcode emulation — no
     * update is ever really applied.
     *
     * ★We had 0x88-0x8A but stopped one short of 0x8B, and had no 0x79 at all.
     * An MSR that is not in this table is not "ignored": msr_emu_read returns
     * FALSE, the JIT takes STEP_FALLBACK, and the access runs NATIVELY —
     * so RDMSR 0x8B handed the guest the HOST cpu's microcode patch level.  The
     * period BIOS writes 0x8B, CPUIDs, loads its update through 0x79 and reads
     * 0x8B back to confirm the revision took; against a host patch level it can
     * never match, and POST printed
     *     <BIOS:> BIOS update data incorrect (CPUID=00000634). Update not loaded.
     * ★That message is NOT "no microcode for this CPU" — the ROM's container
     * really does carry an entry for 0x634 (alongside 0x632/633/650/660/670;
     * extract it with `7z x` from AWD offset 0x18125 → cpucode.exe).  The data
     * was found and then rejected, which is what pointed at the read-back. */
    { 0x79,  ~0ull,                  0 },  /* BIOS_UPDT_TRIG — microcode load  */
    { 0x88,  ~0ull,                  0 },  /* BBL_CR_D0 — L2 chunk 0 data      */
    { 0x89,  ~0ull,                  0 },  /* BBL_CR_D1                        */
    { 0x8A,  ~0ull,                  0 },  /* BBL_CR_D2                        */
    { 0x8B,  ~0ull,                  0 },  /* BBL_CR_D3 / BIOS_SIGN            */
    { 0x116, ~0ull,                  0 },  /* BBL_CR_ADDR — L2 address         */
    { 0x118, ~0ull,                  0 },  /* BBL_CR_DECC — L2 data ECC        */
    { 0x119, ~0ull,                  0 },  /* BBL_CR_CTL  — L2 control         */
    { 0x11A, ~0ull,                  0 },  /* BBL_CR_TRIG — L2 trigger         */
    { 0x11B, ~0ull,                  0 },  /* BBL_CR_BUSY — L2 busy            */
    { 0x11E, BBL_CR_CTL3_WMASK,      0 },  /* BBL_CR_CTL3 — L2 control 3       */
    { 0x1E0, 0xFFFFFFFFull,          0 },  /* ROB_CR_BKUPTMPDR6 — EAX only     */
};

/* Read-as-zero / write-ignored.  Inclusive ranges; lo == hi for a single index.
 * These are the P6's undocumented-but-probed MSRs — 86Box accepts each with a
 * bare `break`, i.e. no #GP and no state. */
static const struct { UINT32 lo, hi; } g_raz_wi[] = {
    { 0x00,  0x01  },   /* machine check address / type (pre-MCA legacy pair) */
    { 0x18,  0x18  },
    { 0x21,  0x21  },
    { 0x32,  0x32  },
    { 0x34,  0x34  },
    { 0x3A,  0x3B  },
    { 0x50,  0x54  },
    { 0xAE,  0xAE  },
    { 0x131, 0x131 },
    { 0x14E, 0x151 },
    { 0x154, 0x154 },
    { 0x15B, 0x15B },
    { 0x15F, 0x15F },
    { 0x1D3, 0x1D3 },
    { 0x1DB, 0x1DE },   /* the P5-era branch-trace quartet, still probed on P6 */
    { 0x280, 0x280 },
};

/* ══ C5 — the Pentium 4 (NetBurst) table (DESIGN-P4-CLASS §5.2) ══════════════════════════════════════════════
 * Intel SDM vol 3C (older ed.) Table 35-41 «MSRs in the Pentium 4 and Intel Xeon Processors», read 2026-11-29 from
 * the xem.github.io mirror (pages …-1558 to …-1578).  What differs from the P6 block above:
 *   · the P6 L2 interface (88h-8Ah · 116h-11Eh) and the P6 RAZ tail are NOT in the table → not ours here (KVM's
 *     unknown-MSR exit answers #GP, as on silicon).
 *   · 2Ah MSR_EBC_HARD_POWERON — all bits are read-only pin straps sampled at RESET# (SMI# · INIT# · A7#-A15# ·
 *     BR[3:0]).  0 = the uniprocessor desktop straps: no tri-state · no BIST · in-order queue up to 12 · MCERR#
 *     observed · BINIT# not observed · APIC cluster 0 · bus park on · agent 0.  (Derived from the strap meanings,
 *     not a dump.)
 *   · 2Bh MSR_EBC_SOFT_POWERON — bits 6:0 R/W, all «disabled» by default → 0.
 *   · 2Ch MSR_EBC_FREQUENCY_ID — model ≥ 2 layout: 31:24 core:bus ratio (R, sampled at reset) · 18:16 scalable bus
 *     speed (000b = 100 MHz on model 2).  Derived from the clock (cpu_clock), as 2Ah is on the P6.
 *   · 1A0h IA32_MISC_ENABLE — R/W bits 0 (fast strings) 2 3 4 6 8 9 10 13 19 23 24; R bits 7 (perf monitoring
 *     available) 11 (BTS unavailable) 12 (PEBS unavailable); 18 · 22 are models 3+ (reserved on model 2), 34 XD
 *     needs NX.  Power-on: fast strings 1 (SDM Table 35-2) · 11 · 12 set — this tree models no BTS/PEBS · ★7 = 0:
 *     the NetBurst counters (ESCR/CCCR 300h-3FFh) are not modelled, and bit 7 is how an OS learns it may use them
 *     (the same scope rule as the C0 CPUID, which leaves out DS · ACPI · TM).  Reserved-bit writes are dropped.
 *   · 17h IA32_PLATFORM_ID (R) — 0 (platform bits 52:50 = 0).  ★Not from a dump: the value KVM answered before.
 *   · 79h · 8Bh — the microcode pair, architectural: same entries and protocol as the P6.
 *   Not here (each with its CPUID bit cleared or unmodelled, so a correct OS does not touch them): thermal 19Ah-19Dh
 *   (ACPI · TM clear) · ESCR/CCCR (no MISC_ENABLE bit 7) · MCG/MC banks stay KVM's (as on the P6 machines). */
static msr_stored_t g_stored_p4[] = {
    { 0x17,  0,                      0 },        /* IA32_PLATFORM_ID (R)           */
    { 0x2A,  0,                      0 },        /* MSR_EBC_HARD_POWERON (R straps) */
    { 0x2B,  0x7Full,                0 },        /* MSR_EBC_SOFT_POWERON           */
    { 0x79,  ~0ull,                  0 },        /* IA32_BIOS_UPDT_TRIG            */
    { 0x8B,  ~0ull,                  0 },        /* IA32_BIOS_SIGN_ID              */
    { 0x1A0, 0x0188275Dull,          0x1801 },   /* IA32_MISC_ENABLE               */
};

static BOOLEAN is_p4(void) { return ((cpuid_reset_edx() >> 8) & 0xFu) == 0xFu; }   /* family 0Fh (NetBurst) */

#define MSR_BIOS_UPDT_TRIG  0x79
#define MSR_BIOS_SIGN_ID    0x8B
#define UCODE_HDR_BYTES     0x30

/* Revision of the update currently loaded, 0 = none.  Kept separate from the
 * MSR's stored value on purpose — see msr_emu_ucode_latch. */
static UINT32 g_ucode_rev;
UINT32 msr_emu_ucode_rev(void) { return g_ucode_rev; }

/* ★DERIVED registers — no storage here, the value is a function of the clock.
 *
 * IA32_TIME_STAMP_COUNTER (0x10) is the guest TSC (cpu_clock.c), owned here so
 * the MSR filter deflects the hypervisor leg's RDMSR/WRMSR 0x10 to the same
 * counter the JIT reads.  Left to KVM, a guest WRMSR 0x10 would move KVM's offset
 * behind the counter's back and the two engines would read different clocks.
 *
 * IA32_APIC_BASE (0x1B) — the local APIC's (guest/irq/lapic.c · A2), owned here on every machine so both
 * engines read the one value (it used to be the backend's, with the enable forced clear; lapic_base_msr
 * still answers that on a machine without a local APIC).
 *
 * EBL_CR_POWERON (0x2A) — hard power-on configuration, read-only on silicon.
 * Bits 25:22 encode the core:bus multiplier; bit 19 (bus >= 84 MHz) stays 0 on
 * every 60/66 MHz part we model.  Encoding as 86Box's cpu.c (`cpu_dmulti`). */
static BOOLEAN is_derived(UINT32 index)
{
    if (index == MSR_TSC || index == MSR_APIC_BASE) return TRUE;
    return is_p4() ? index == MSR_EBC_FREQUENCY_ID : index == MSR_EBL_CR_POWERON;   /* 2Ah is stored on the P4 */
}

/* 2Ch (P4, model 2): ratio in 31:24 · bus 18:16 = 000b (100 MHz) — the only bus the i845 we model runs (400 MT/s). */
static UINT64 ebc_frequency_id(void)
{
    return (UINT64)((cpu_clock()->multi_x2 / 2u) & 0xFFu) << 24;
}

static UINT64 ebl_cr_poweron(void)
{
    UINT64 v = 0xC4000000ull;
    switch (cpu_clock()->multi_x2) {
    case 5: v |= (1u << 24) | (1u << 23) | (1u << 22); break;   /* 2.5x */
    case 6: v |= (1u << 22);                           break;   /* 3x   */
    case 7: v |= (1u << 24) | (1u << 22);              break;   /* 3.5x */
    case 8: v |= (1u << 23);                           break;   /* 4x   */
    case 9: v |= (1u << 24) | (1u << 23);              break;   /* 4.5x */
    default:                                           break;   /* 5x   */
    }
    return v;
}

static msr_stored_t *find_stored(UINT32 index)
{
    msr_stored_t *t = is_p4() ? g_stored_p4 : g_stored;
    UINTN n = is_p4() ? sizeof g_stored_p4 / sizeof g_stored_p4[0] : sizeof g_stored / sizeof g_stored[0];
    for (UINTN i = 0; i < n; i++)
        if (t[i].index == index) return &t[i];
    return NULL;
}

static BOOLEAN is_raz_wi(UINT32 index)
{
    if (is_p4()) return FALSE;                    /* the P6 tail — not in the P4 table */
    for (UINTN i = 0; i < sizeof g_raz_wi / sizeof g_raz_wi[0]; i++)
        if (index >= g_raz_wi[i].lo && index <= g_raz_wi[i].hi) return TRUE;
    return FALSE;
}

/* Does this layer model `index` itself?
 *
 * ★Load-bearing for ordering.  ih_rdmsr/ih_wrmsr ask the BACKEND first and only
 * fall back to us when it refuses.  That works for the P6 MSRs KVM does not
 * know (it refuses, we answer), but it silently loses for the ones it DOES know
 * — 0x79 and 0x8B are architectural on the host too, so KVM answered them with
 * HOST semantics and our entries were dead code.  The guest read the host CPU's
 * microcode patch level.  Callers use this to give us first refusal on exactly
 * the registers this table claims to model. */
/* C5 — a P6-block index the P4 does not have.  Still «ours» on the P4 (the filter keeps deflecting it) so the
 * answer is the part's #GP, not KVM's host semantics (0x33 TEST_CTRL is architectural to KVM). */
static BOOLEAN p6_only_on_p4(UINT32 index)
{
    if (!is_p4()) return FALSE;
    for (UINTN i = 0; i < sizeof g_stored / sizeof g_stored[0]; i++)
        if (g_stored[i].index == index) return find_stored(index) == NULL;
    for (UINTN i = 0; i < sizeof g_raz_wi / sizeof g_raz_wi[0]; i++)
        if (index >= g_raz_wi[i].lo && index <= g_raz_wi[i].hi) return TRUE;
    return FALSE;
}

BOOLEAN msr_emu_owns(UINT32 index)
{
    return find_stored(index) != NULL || is_raz_wi(index) || is_derived(index) || p6_only_on_p4(index);
}

BOOLEAN msr_emu_read(UINT32 index, UINT64 *value)
{
    if (index == MSR_TSC)            { *value = gtsc_read();       return TRUE; }
    if (index == MSR_APIC_BASE)      { *value = lapic_base_msr();  return TRUE; }
    if (is_derived(index) && index == MSR_EBL_CR_POWERON)   { *value = ebl_cr_poweron();   return TRUE; }
    if (is_derived(index) && index == MSR_EBC_FREQUENCY_ID) { *value = ebc_frequency_id(); return TRUE; }
    msr_stored_t *m = find_stored(index);
    if (m) {
        *value = m->value;
        /* ★IA32_BIOS_SIGN_ID when the latch could not be observed.
         *
         * msr_emu_ucode_latch() models the real protocol exactly — CPUID(1)
         * regenerates the revision — but it can only fire on an engine that SEES
         * the CPUID.  On the native path KVM answers CPUID in-kernel (there is no
         * userspace CPUID exit), so the latch never runs and the guest reads back
         * the zero it wrote one instruction earlier.  The period Award BIOS then
         * printed `<BIOS:> BIOS update data incorrect (CPUID=00000634)` on the HV
         * axis only, while the JIT axis was already correct.
         *
         * Reconstruct it at the read instead: a zero high dword with an update
         * loaded means "the latch was owed but unobservable".  The BIOS sequence
         * always CPUIDs between the clear and the read, so every read this
         * protocol performs gets the same answer the latch would have produced.
         * The only divergence is a read with NO intervening CPUID, which returns
         * the revision instead of the written zero — a shape no guest uses,
         * and far cheaper than being wrong about the whole check. */
        if (index == MSR_BIOS_SIGN_ID && (*value >> 32) == 0 && g_ucode_rev)
            *value = ((UINT64)g_ucode_rev << 32);
        return TRUE;
    }
    if (is_raz_wi(index)) { *value = 0; return TRUE; }
    return FALSE;
}

/* BIOS_UPDT_TRIG (0x79) — the guest hands us the LINEAR address of a microcode
 * update's DATA, i.e. 48 bytes past its Intel-format header.  Silicon loads it
 * and, from that point on, IA32_BIOS_SIGN_ID (0x8B) reports the loaded update's
 * revision in its high dword; that is exactly how a BIOS confirms the load:
 *
 *     wrmsr 0x79, <addr>              ; load
 *     wrmsr 0x8B, 0                   ; clear the signature
 *     cpuid(1)                        ; latch it
 *     rdmsr 0x8B / or edx,edx / jnz   ; non-zero high dword == loaded
 *
 * (Measured verbatim in the p65up5 Award ROM at E000:2007-204B.  Failing that
 * check is what printed `<BIOS:> BIOS update data incorrect (CPUID=...)`.)
 *
 * We do not execute microcode — nobody does — but we can be honest about the
 * observable: reflect the revision the guest's OWN header carries (offset 4 of
 * the header at addr-0x30) instead of inventing a constant.  Garbage in gives
 * a zero revision out, which reads back as "not loaded" just as it should.
 *
 * ★86Box holds 0x8B as plain storage and never does this, so its BIOS would
 * fail the same check — it escapes only because its default CPU for this board
 * is a Pentium Pro (signature 0x612), and the ROM skips the whole verification
 * for signatures <= 0x612 (`cmp eax,0x612 / jna`).  With a Klamath selected it
 * would print the message too.  So this is not a divergence from the oracle; it
 * is a place where the oracle's model is thinner than the hardware's. */
static void ucode_load_from_guest(UINT64 data_addr)
{
    /* A 32-bit linear address is all a real-mode BIOS can produce here. */
    if (data_addr < UCODE_HDR_BYTES || data_addr > 0xFFFFFFFFull) return;
    UINT32 hdr = (UINT32)(data_addr - UCODE_HDR_BYTES);

    if (mem_read32(hdr) != 1) return;   /* not an Intel update header */
    g_ucode_rev = mem_read32(hdr + 4);
}

/* CPUID(1) re-latches IA32_BIOS_SIGN_ID.
 *
 * ★This is the half I missed the first time, and it is the whole protocol: the
 * BIOS CLEARS 0x8B, executes CPUID(1), and only then reads it back —
 *
 *     wrmsr 0x79,<addr>   ; load          (E000:2020, measured)
 *     wrmsr 0x8B,0        ; clear         (E000:202E)
 *     cpuid(1)            ; ★re-latch     (E000:2030)
 *     rdmsr 0x8B          ; revision      (E000:2046)
 *
 * So the value must be REGENERATED by CPUID, not merely written by the load —
 * modelling it as "0x79 sets 0x8B" gets overwritten by the guest's own clear
 * one instruction later and reads back 0, which is exactly the failure the
 * period Award BIOS reports as "BIOS update data incorrect". */
void msr_emu_ucode_latch(void)
{
    msr_stored_t *sign = find_stored(MSR_BIOS_SIGN_ID);
    if (sign) sign->value = ((UINT64)g_ucode_rev << 32);
}

BOOLEAN msr_emu_write(UINT32 index, UINT64 value)
{
    if (index == MSR_TSC)            { gtsc_write(value); return TRUE; }
    if (is_derived(index) && (index == MSR_EBL_CR_POWERON || index == MSR_EBC_FREQUENCY_ID))
        return TRUE;                                       /* read-only: dropped */
    if (index == MSR_APIC_BASE)      return lapic_write_base_msr(value);   /* FALSE = reserved bit → #GP */
    if (index == MSR_BIOS_UPDT_TRIG) ucode_load_from_guest(value);

    msr_stored_t *m = find_stored(index);
    if (m) { m->value = (m->value & ~m->wmask) | (value & m->wmask); return TRUE; }
    return is_raz_wi(index);
}
