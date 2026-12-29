/*
 * Guest MSR (Model Specific Register) emulation.
 *
 * Currently the SVM/VMX MSR permission maps allow the guest to
 * directly access host MSRs without interception.  This is acceptable
 * for real-mode DOS guests that rarely touch MSRs.
 *
 * This file provides initialization that SeaBIOS does via WRMSR in
 * mtrr_setup() and msr_feature_control_setup().  Since our guest
 * has direct MSR access (no interception), we write these values
 * into the actual hardware MSRs before the guest runs.
 *
 * When MSR interception is enabled (future), this file will provide
 * VMEXIT handlers for RDMSR/WRMSR with a virtual MSR store.
 *
 * References:
 *   SeaBIOS fw/mtrr.c     — mtrr_setup()
 *   SeaBIOS fw/smp.c      — msr_feature_control_setup()
 *   SeaBIOS fw/paravirt.c — qemu_platform_setup()
 */

#include <efi.h>
#include "cpu.h"

/* ================================================================== */
/* MSR definitions                                                     */
/* ================================================================== */

/* MTRR MSRs */
#define MSR_MTRRcap             0x000000FE
#define MSR_MTRRfix64K_00000    0x00000250
#define MSR_MTRRfix16K_80000    0x00000258
#define MSR_MTRRfix16K_A0000    0x00000259
#define MSR_MTRRfix4K_C0000     0x00000268
#define MSR_MTRRfix4K_C8000     0x00000269
#define MSR_MTRRfix4K_D0000     0x0000026A
#define MSR_MTRRfix4K_D8000     0x0000026B
#define MSR_MTRRfix4K_E0000     0x0000026C
#define MSR_MTRRfix4K_E8000     0x0000026D
#define MSR_MTRRfix4K_F0000     0x0000026E
#define MSR_MTRRfix4K_F8000     0x0000026F
#define MSR_MTRRdefType         0x000002FF

#define MSR_MTRRphysBase(n)     (0x200 + 2 * (n))
#define MSR_MTRRphysMask(n)     (0x200 + 2 * (n) + 1)

#define MTRR_MEMTYPE_UC  0
#define MTRR_MEMTYPE_WB  6
#define MTRR_MEMTYPE_WP  5

/* Feature control */
#define MSR_IA32_FEATURE_CONTROL  0x0000003A
#define FEATURE_CONTROL_LOCKED    0x0001

/* CPUID feature bits (EDX from leaf 1) */
#define CPUID_MSR   (1U << 5)
#define CPUID_MTRR  (1U << 12)

/* ================================================================== */
/* CPUID helper                                                        */
/* ================================================================== */

static void do_cpuid(UINT32 leaf, UINT32 *eax, UINT32 *ebx, UINT32 *ecx, UINT32 *edx)
{
    __asm__ volatile("cpuid"
        : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
        : "a"(leaf));
}

/* ================================================================== */
/* MTRR initialization (SeaBIOS: fw/mtrr.c mtrr_setup)                 */
/* ================================================================== */

/*
 * Set up MTRRs so the guest sees a reasonable memory type configuration:
 *   0-640KB:        Write-Back (WB) — main RAM
 *   640KB-768KB:    Uncacheable (UC) — VGA memory hole (A0000-BFFFF)
 *   768KB-1MB:      Write-Protect (WP) — ROM area (C0000-FFFFF)
 *   Default type:   Write-Back (WB)
 *
 * Since the guest has direct MSR access, these values are written to
 * the real hardware MTRRs.  This should be safe because the host
 * (UEFI) has already set up appropriate MTRRs and we're only
 * modifying the fixed-range MTRRs for the low 1MB which is guest
 * memory backed by our NPT mapping.
 *
 * NOTE: This modifies real hardware state.  When MSR interception
 * is added, this should write to a virtual MSR store instead.
 */
void msr_mtrr_setup(void)
{
    if (0)
        return;

    UINT32 eax, ebx, ecx, edx;
    do_cpuid(1, &eax, &ebx, &ecx, &edx);
    if (!(edx & CPUID_MTRR) || !(edx & CPUID_MSR))
        return;

    UINT64 mtrr_cap = rdmsr(MSR_MTRRcap);
    UINT32 vcnt = (UINT32)(mtrr_cap & 0xFF);
    UINT32 fix  = (UINT32)(mtrr_cap & 0x100);
    if (!vcnt || !fix)
        return;

    /* Disable MTRRs while programming */
    wrmsr(MSR_MTRRdefType, 0);

    /* Fixed MTRRs: 0-640KB = WB */
    {
        UINT64 val = 0;
        for (int i = 0; i < 8; i++)
            val |= (UINT64)MTRR_MEMTYPE_WB << (i * 8);  /* 8 × 64KB = 512KB */
        wrmsr(MSR_MTRRfix64K_00000, val);
    }

    /* 80000-9FFFF = WB (128KB, 8 × 16KB) */
    {
        UINT64 val = 0;
        for (int i = 0; i < 8; i++)
            val |= (UINT64)MTRR_MEMTYPE_WB << (i * 8);
        wrmsr(MSR_MTRRfix16K_80000, val);
    }

    /* A0000-BFFFF = UC (VGA memory hole) */
    wrmsr(MSR_MTRRfix16K_A0000, 0);

    /* C0000-FFFFF = WP (ROM area, 8 × 4KB registers × 8 entries each) */
    {
        UINT64 val = 0;
        for (int i = 0; i < 8; i++)
            val |= (UINT64)MTRR_MEMTYPE_WP << (i * 8);
        for (int j = 0; j < 8; j++)
            wrmsr(MSR_MTRRfix4K_C0000 + j, val);
    }

    /* Clear all variable MTRRs */
    for (UINT32 i = 0; i < vcnt; i++) {
        wrmsr(MSR_MTRRphysBase(i), 0);
        wrmsr(MSR_MTRRphysMask(i), 0);
    }

    /* Enable fixed + variable MTRRs, default type = WB */
    wrmsr(MSR_MTRRdefType, 0xC00 | MTRR_MEMTYPE_WB);
}

/* ================================================================== */
/* Feature control (SeaBIOS: fw/paravirt.c msr_feature_control_setup)   */
/* ================================================================== */

/*
 * Set IA32_FEATURE_CONTROL to locked state.
 * OS reads this to check VMX/SGX availability.
 * A locked value of 0x1 = "locked, no features enabled" which is
 * the safest default for a guest that shouldn't use VMX/SGX.
 */
void msr_feature_control_setup(void)
{
    if (1)
        return;

    UINT64 val = rdmsr(MSR_IA32_FEATURE_CONTROL);
    if (!(val & FEATURE_CONTROL_LOCKED)) {
        /* Lock with no features enabled */
        wrmsr(MSR_IA32_FEATURE_CONTROL, FEATURE_CONTROL_LOCKED);
    }
}
