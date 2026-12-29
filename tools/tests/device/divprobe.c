/* tools/tests/divprobe.c
 *
 * HV undefined-flag probe for DIV/IDIV (no-undefined reverse-engineering).
 *
 * Runs NATIVELY under the hypervisor (no JIT, no markverify): it executes
 * DIV/IDIV over a controlled (dividend, divisor, seed-flags) sweep and dumps the
 * post-DIV RFLAGS straight to 0xE9.  Because the guest runs on the real silicon,
 * the dumped flags ARE the HV ground truth — a dense, UNBIASED input->flags table
 * from a single HV run.  This is the right tool for DIV: the marker-bounded
 * differential only logs MISMATCH cases (biased) and never the operands, so it
 * cannot reveal a rule the way a full sweep can.
 *
 * DIV/IDIV leave CF/OF/SF/ZF/AF/PF all architecturally undefined; markverify
 * narrowed the live divergence to AF/SF/PF.  Dump the whole flags word so the
 * offline miner sees everything.
 *
 * Build:  tools/build-testcpu-fixture.sh divprobe
 * Run:    experiments/ini/cpu/divprobe-rm.ini   (default HYPERVISOR config — the
 *         guest must execute DIV on real silicon, NOT the JIT).
 *
 * 8/16-bit forms only.  The undefined-flag rule is expected uniform across widths;
 * once implemented in jit it is verified at 32-bit through the normal markverify
 * loop (32-bit inline DIV needs a 386 assembler the tiny .COM toolchain avoids).
 */
#include "test_lib.h"

/* Each form: load seed flags (POPF), divide, capture post-DIV flags (PUSHF). */
unsigned int div8u(unsigned int ax, unsigned char bl, unsigned int cx);
#pragma aux div8u  = "push cx" "popf" "div bl"  "pushf" "pop ax" \
    parm [ax] [bl] [cx] value [ax] modify exact [ax];

unsigned int idiv8(unsigned int ax, unsigned char bl, unsigned int cx);
#pragma aux idiv8  = "push cx" "popf" "idiv bl" "pushf" "pop ax" \
    parm [ax] [bl] [cx] value [ax] modify exact [ax];

unsigned int div16u(unsigned int dx, unsigned int ax, unsigned int bx, unsigned int cx);
#pragma aux div16u = "push cx" "popf" "div bx"  "pushf" "pop ax" \
    parm [dx] [ax] [bx] [cx] value [ax] modify exact [ax dx];

unsigned int idiv16(unsigned int dx, unsigned int ax, unsigned int bx, unsigned int cx);
#pragma aux idiv16 = "push cx" "popf" "idiv bx" "pushf" "pop ax" \
    parm [dx] [ax] [bx] [cx] value [ax] modify exact [ax dx];

static unsigned long g_rng;
static unsigned int rnd(void)
{ g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return (unsigned int)(g_rng & 0xFFFF); }

static void dump(const char *tag, unsigned long dvd, unsigned int dvs,
                 unsigned int sf, unsigned int rf)
{
    log_str(tag);        log_str(" dvd="); log_hex32(dvd);
    log_str(" dvs=");    log_hex16(dvs);
    log_str(" sf=");     log_hex16(sf);
    log_str(" rf=");     log_hex16(rf);   log_nl();
}

void main(void)
{
    /* Seed-flag patterns: vary the incoming undefined bits to expose any
     * seed-dependence (bit1 reserved forced to 1). */
    static const unsigned int seedset[] = { 0x0002u, 0x00D5u, 0x0816u, 0x0046u };
    static const unsigned char bvals[]  = { 1,2,3,7,9,10,0x0F,0x10,0x7F,0x80,0x81,0xFF,0x55,0xAA };
    const int NSEED = (int)(sizeof seedset / sizeof seedset[0]);
    const int NB    = (int)(sizeof bvals   / sizeof bvals[0]);
    int s, bi; unsigned int it;

    g_rng = 0x12345678UL;
    irq_off();
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);   /* freeze guest time — no IRQ perturbs the run */
    log_str("[divprobe] begin"); log_nl();

    for (s = 0; s < NSEED; s++) {
        unsigned int sf = seedset[s] | 0x0002u;

        for (bi = 0; bi < NB; bi++) {
            unsigned char dvs = bvals[bi];
            for (it = 0; it < 16u; it++) {
                unsigned int dvd = rnd();
                if (dvs != 0 && (unsigned long)dvd / dvs <= 0xFFu)
                    dump("D8U", dvd, dvs, sf, div8u(dvd, dvs, sf));
                {
                    int sdvd = (int)dvd; signed char sdvs = (signed char)dvs;
                    if (sdvs != 0) {
                        int q = sdvd / sdvs;
                        if (q >= -128 && q <= 127)
                            dump("I8S", (unsigned long)(unsigned int)dvd,
                                 (unsigned int)(unsigned char)sdvs, sf,
                                 idiv8(dvd, (unsigned char)sdvs, sf));
                    }
                }
            }
        }

        for (bi = 0; bi < NB; bi++) {
            unsigned int dvs = ((unsigned int)bvals[bi] << 8) | bvals[(bi + 3) % NB];
            for (it = 0; it < 16u; it++) {
                unsigned int hi = rnd(), lo = rnd();
                unsigned long dvd = ((unsigned long)hi << 16) | lo;
                if (dvs != 0 && dvd / dvs <= 0xFFFFu)
                    dump("D16U", dvd, dvs, sf, div16u(hi, lo, dvs, sf));
                {
                    long sdvd = (long)dvd; int sdvs = (int)dvs;
                    if (sdvs != 0) {
                        long q = sdvd / sdvs;
                        if (q >= -32768L && q <= 32767L)
                            dump("I16S", dvd, (unsigned int)sdvs, sf, idiv16(hi, lo, dvs, sf));
                    }
                }
            }
        }
    }

    log_str("[divprobe] end"); log_nl();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    halt_guest();
}
