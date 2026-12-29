/*
 * tools/tests/tplflt.c
 *
 * OS Adapter Layer 2 scenario S56 — Triple fault → VM_EXIT_SHUTDOWN
 * (SVM) / EXIT_REASON_TRIPLE_FAULT (VMX, reason 2) → host_reset_warm
 * → UEFI ResetSystem → EFI app re-launch.
 *
 * Trigger:
 *   1. SIDT — record current IDTR for diagnostic
 *   2. LIDT with limit=0 base=0 — zero the IDT.  In real mode this
 *      really sets the CPU's IDTR.  In V86 mode (CPL=3) it #GPs,
 *      which V86 monitor either emulates as no-op or propagates.
 *   3. UD2 (0F 0B) — undefined instruction → #UD (vector 6).  With
 *      IDT limit=0 the CPU can't deliver #UD → #GP, can't deliver
 *      #GP → #DF, can't deliver #DF → triple fault → CPU SHUTDOWN.
 *
 * Expected (CPL=0 path):
 *   - Host log shows `[RESET SRC] triple fault (SHUTDOWN VMEXIT)`
 *     from src/guest/vcpu.c:143
 *   - Host log shows `[SMM] Initialized (SMBASE=0x30000)` second
 *     time (first time was at initial boot, second time after the
 *     UEFI ResetSystem cycle re-launches the EFI app)
 *
 * Expected (V86 path, if JEMMEX intercepts LIDT):
 *   - LIDT silently no-ops, UD2 then takes whatever IVT vector 6
 *     contains (BIOS handler or DOS error handler), test continues
 *     to "no_triple_fault FAIL" line.
 *
 * Verification axis (per [[feedback_power_hibernate_no_3way]]):
 *   single-axis (ours) observation of dispatch + post-reset SMM
 *   re-init.  Bochs / native QEMU don't have a comparable real-HW
 *   triple-fault → ResetSystem path.
 */

#include <i86.h>
#include "test_lib.h"

/* SIDT [bx] — opcode 0F 01 /1, ModR/M (00 001 111) = 0Fh.
 * Raw byte emission because wcc -0 (8086) rejects 286+ mnemonics. */
extern void sidt_into(void *p);
#pragma aux sidt_into =                                                 \
    "db 0Fh, 01h, 0Fh"          /* SIDT [BX] */                         \
    parm [bx] modify [];

/* LIDT [bx] — opcode 0F 01 /3, ModR/M (00 011 111) = 1Fh.
 * Caller passes a pointer to a zero'd 6-byte fword via BX. */
extern void lidt_from(const void *p);
#pragma aux lidt_from =                                                 \
    "db 0Fh, 01h, 1Fh"          /* LIDT [BX] */                         \
    parm [bx] modify [];

/* UD2 — opcode 0F 0B (P6+).  Raises #UD (vector 6) on execution. */
extern void trigger_ud2(void);
#pragma aux trigger_ud2 =                                               \
    "db 0Fh, 0Bh"               /* UD2 */                               \
    modify [];

#define TAG "[TPL] "

static void log_idtr_dump(const unsigned char *p)
{
    int i;
    log_str(TAG); log_str("idtr=");
    for (i = 0; i < 6; i++) {
        unsigned char b = p[i];
        log_hex8(b);
        if (i < 5) log_char(' ');
    }
    log_nl();
}

int main(void)
{
    unsigned char idt_before[6];
    unsigned char idt_after[6];

    log_str(TAG); log_str("begin\n");

    sidt_into(idt_before);
    log_idtr_dump(idt_before);
    log_str(TAG); log_str("before_lidt PASS\n");

    /* If in V86, LIDT #GPs.  JEMMEX's V86 monitor catches it.
     * Some monitors emulate (rare); most return without effect.
     * Either way, the instruction "completes" from the .COM's
     * perspective — control returns. */
    {
        static const unsigned char zero_idtr[6] = {0,0,0,0,0,0};
        lidt_from(zero_idtr);
    }

    sidt_into(idt_after);
    log_idtr_dump(idt_after);

    /* If idt_after limit == 0, LIDT took effect (real mode).
     * If idt_after matches idt_before, LIDT was a no-op (V86). */
    if (idt_after[0] == 0 && idt_after[1] == 0) {
        log_str(TAG); log_str("lidt_zero_effective REAL_MODE\n");
    } else {
        log_str(TAG); log_str("lidt_zero_intercepted V86_MODE\n");
    }

    log_str(TAG); log_str("triggering_ud2\n");

    /* If IDT limit=0, this UD2 → #UD → #GP → #DF → triple fault.
     * If IDT is intact, this UD2 → DOS error handler or BIOS halt. */
    trigger_ud2();

    /* Reached only when triple fault did NOT occur (V86 path, or
     * #UD was caught by something).  In that case the .COM either
     * lands here after UD2 returns (impossible, UD2 always faults)
     * or after a DOS/V86 monitor handles it (possible). */
    log_str(TAG); log_str("after_ud2 no_triple_fault FAIL\n");

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
