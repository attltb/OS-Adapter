/* tools/tests/bcdprobe.c
 *
 * HV undefined-flag probe for AAA / AAS / DAA / DAS (no-undefined reverse-eng).
 *
 * Same idea as divprobe.c: run the instruction NATIVELY under the hypervisor over
 * a controlled (AX, seed-flags) sweep and dump the post-instruction RFLAGS straight
 * to 0xE9.  The guest runs on real silicon, so the dumped flags ARE the HV ground
 * truth — an unbiased input->flags table from one run.
 *
 * AAA/AAS/DAA/DAS leave OF (and per-insn other bits) architecturally UNDEFINED.
 * markverify narrowed the live OF divergence to sign-boundary seeds; this dumps
 * the whole flags word so the rule (preserve input OF? compute? always 0/1?) is
 * visible across input OF=0/1.
 *
 * Build:  tools/build-testcpu-fixture.sh bcdprobe
 * Run:    experiments/ini/cpu/bcdprobe-rm.ini  (HYPERVISOR config — native exec).
 *
 * CONCLUSION (2026-06-11): exhaustive (ax x 64 flag combos) shows the native HV
 * OF for AAA(ax=8000) is 0 for EVERY input — matching the JIT.  Yet the
 * markverify HV-replay yields OF=1 for the same AAA, same input (both stable).
 * The only difference is execution context (this probe's `popf`-preceded native
 * run vs the VMRUN-replay entry), so AAA/DAA OF is CONTEXT-(micro-arch-)dependent
 * undefined: there is no stable HV value to match.  => the no-undefined "compute
 * to match HV" cannot apply to this bit; the right fix is to mask OF for the
 * AAA/AAS/DAA/DAS forms ONLY (per-form AAA_UNDEF/DAA_UNDEF), never globally.
 * See [[project_no_undefined_rflags_parity]].
 */
#include "test_lib.h"

/* Each form: load AX + seed flags (POPF), adjust, capture post-flags (PUSHF). */
unsigned int aaa_f(unsigned int ax, unsigned int cx);
#pragma aux aaa_f = "push cx" "popf" "aaa" "pushf" "pop ax" \
    parm [ax] [cx] value [ax] modify exact [ax];
unsigned int aas_f(unsigned int ax, unsigned int cx);
#pragma aux aas_f = "push cx" "popf" "aas" "pushf" "pop ax" \
    parm [ax] [cx] value [ax] modify exact [ax];
unsigned int daa_f(unsigned int ax, unsigned int cx);
#pragma aux daa_f = "push cx" "popf" "daa" "pushf" "pop ax" \
    parm [ax] [cx] value [ax] modify exact [ax];
unsigned int das_f(unsigned int ax, unsigned int cx);
#pragma aux das_f = "push cx" "popf" "das" "pushf" "pop ax" \
    parm [ax] [cx] value [ax] modify exact [ax];

static void dump(const char *tag, unsigned int axin, unsigned int sf, unsigned int rf)
{
    log_str(tag);     log_str(" ax="); log_hex16(axin);
    log_str(" sf=");  log_hex16(sf);
    log_str(" rf=");  log_hex16(rf);   log_nl();
}

void main(void)
{
    /* AX values: low-nibble boundaries (9/A), AL boundaries (99/9A), sign bytes,
     * and AH-loaded cases (so the 16-bit internal result spans the sign). */
    static const unsigned int axvals[] = {
        0x0000u,0x0009u,0x000Au,0x000Fu,0x0019u,0x001Au,0x003Au,0x0080u,
        0x008Au,0x0099u,0x009Au,0x00FAu,0x00FFu,0x7F00u,0x7F0Au,0x7FFAu,
        0x7FFFu,0x8000u,0x800Au,0x8099u,0xFA0Au,0xFF0Au,0xFFFFu };
    /* The 6 user flags AAA/DAA could read or compute from: CF/PF/AF/ZF/SF/OF.
     * Exhaustive over all 64 combos so any flag dependence in the undefined-OF
     * rule is exposed (the first sparse seedset missed CF+SF combos). */
    static const unsigned int fbit[6] = { 0x001u,0x004u,0x010u,0x040u,0x080u,0x800u };
    const int NAX = (int)(sizeof axvals / sizeof axvals[0]);
    int a; unsigned int fc;

    irq_off();
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);   /* freeze guest time */
    log_str("[bcdprobe] begin"); log_nl();

    for (a = 0; a < NAX; a++) {
        unsigned int ax = axvals[a];
        for (fc = 0; fc < 64u; fc++) {
            unsigned int sf = 0x0002u; int k;
            for (k = 0; k < 6; k++) if (fc & (1u << k)) sf |= fbit[k];
            dump("AAA", ax, sf, aaa_f(ax, sf));
            dump("AAS", ax, sf, aas_f(ax, sf));
            dump("DAA", ax, sf, daa_f(ax, sf));
            dump("DAS", ax, sf, das_f(ax, sf));
        }
    }

    log_str("[bcdprobe] end"); log_nl();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    halt_guest();
}
