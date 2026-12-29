/*
 * tools/tests/device/strrun.c
 *
 * Directed gate for the JIT's REP MOVS/STOS **page-run** fast path
 * (§str-run, src/guest/cpu/x86/jit/handlers.c).
 *
 * WHY THIS EXISTS.  The testcpu class oracle (tcpustr) cannot verify that path:
 *   - its sweep leg runs one element per step by construction
 *     (`batch = !TF && !jit_in_markverify()`), so the batch-only fast path is
 *     excluded outright;
 *   - its checksum leg uses `set_count()` = CX 1..8, so the run's entry threshold
 *     (n >= 8) is essentially never crossed.  Measured 2026-08-24 with the
 *     KVM_STR_RUN_STAT counter: ONE firing of eight elements in the whole leg.
 * A 37-form CKSUM-PASS is therefore evidence about the ELEMENT path only.  This
 * test aims straight at the run path and at each of its exclusion conditions.
 *
 * HOW IT JUDGES.  No oracle, no golden: the answer is computed IN THE GUEST.
 * Every case runs twice — once as the REP instruction under test into segment W,
 * once as a plain C element loop (the hardware semantics, written out: 16-bit
 * index arithmetic that WRAPS, byte-at-a-time propagation for MOVS, DF honoured)
 * into segment R — and then compares all 64 KB.  Both segments are seeded with
 * the same pseudo-random bytes first, so an operation that writes too FEW bytes
 * fails just as loudly as one that writes too many.  An FNV of W is logged per
 * case so a second axis (86Box / Bochs) can be diffed against these numbers
 * without re-deriving what "correct" means.
 *
 * WHAT THE CASES AIM AT (the run's entry conditions, one per axis):
 *   run_*      — long aligned runs, many pages: the bulk path itself
 *   wrap_*     — the address-size wrap that cuts a run short (DI 0xFFFE + 2 = 0)
 *   thresh_*   — CX 7 / 8 / 9 around the n >= 8 entry threshold
 *   unalign_*  — odd DI with a word element (the #AC uniformity condition)
 *   bwd_*      — DF=1, which the run path must decline (delta > 0 required)
 *   ovl_*      — overlapping MOVS, where hardware propagates byte-by-byte and a
 *                bulk memcpy would NOT: the GPA-overlap exclusion.
 *
 * Output: one line per case, `[STRRUN] <name> cx=<n> <PASS|FAIL off=<x> w=<a>
 * r=<b>> fnv=<h>`, then a summary `P=<pass> F=<fail>`.  F must be 00.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[STRRUN] "

/* ------------------------------------------------------------------ */
/* The instructions under test.  Each saves and restores the segment    */
/* registers it borrows; nothing here touches memory through DS while   */
/* DS is not ours, so the tiny model's globals stay reachable.          */
/* ------------------------------------------------------------------ */

extern void rep_stosb_far(unsigned int es_seg, unsigned int di,
                          unsigned int cx, unsigned int ax);
#pragma aux rep_stosb_far =  \
    "push es"                \
    "mov es, bx"             \
    "cld"                    \
    "rep stosb"              \
    "pop es"                 \
    parm [bx] [di] [cx] [ax] \
    modify [cx di];

extern void rep_stosw_far(unsigned int es_seg, unsigned int di,
                          unsigned int cx, unsigned int ax);
#pragma aux rep_stosw_far =  \
    "push es"                \
    "mov es, bx"             \
    "cld"                    \
    "rep stosw"              \
    "pop es"                 \
    parm [bx] [di] [cx] [ax] \
    modify [cx di];

/* DF=1.  The run path requires delta > 0, so this must fall to the element
 * path — and the element path must still wrap DI downward (0x0000 - 2 =
 * 0xFFFE).  CLD on the way out: the C code after this call assumes DF=0. */
extern void rep_stosw_far_bwd(unsigned int es_seg, unsigned int di,
                              unsigned int cx, unsigned int ax);
#pragma aux rep_stosw_far_bwd = \
    "push es"                   \
    "mov es, bx"                \
    "std"                       \
    "rep stosw"                 \
    "cld"                       \
    "pop es"                    \
    parm [bx] [di] [cx] [ax]    \
    modify [cx di];

extern void rep_stosd_far(unsigned int es_seg, unsigned int di,
                          unsigned int cx, unsigned long eax);
/* Watcom hands a 32-bit argument in DX:AX; STOSD wants it in EAX, so glue the
 * halves before the REP (the run path's dword branch is a different code path
 * from its byte and word ones, so this case is not redundant). */
#pragma aux rep_stosd_far =  \
    "push es"                \
    "mov es, bx"             \
    "shl edx, 16"            \
    "and eax, 0FFFFh"        \
    "or eax, edx"            \
    "cld"                    \
    "rep stosd"              \
    "pop es"                 \
    parm [bx] [di] [cx] [ax dx] \
    modify [cx di ax dx];

extern void rep_movsb_far(unsigned int es_seg, unsigned int ds_seg,
                          unsigned int si, unsigned int di, unsigned int cx);
#pragma aux rep_movsb_far =      \
    "push ds"                    \
    "push es"                    \
    "mov es, bx"                 \
    "mov ds, dx"                 \
    "cld"                        \
    "rep movsb"                  \
    "pop es"                     \
    "pop ds"                     \
    parm [bx] [dx] [si] [di] [cx] \
    modify [cx si di];

extern void rep_movsw_far(unsigned int es_seg, unsigned int ds_seg,
                          unsigned int si, unsigned int di, unsigned int cx);
#pragma aux rep_movsw_far =      \
    "push ds"                    \
    "push es"                    \
    "mov es, bx"                 \
    "mov ds, dx"                 \
    "cld"                        \
    "rep movsw"                  \
    "pop es"                     \
    "pop ds"                     \
    parm [bx] [dx] [si] [di] [cx] \
    modify [cx si di];

extern void rep_movsd_far(unsigned int es_seg, unsigned int ds_seg,
                          unsigned int si, unsigned int di, unsigned int cx);
#pragma aux rep_movsd_far =      \
    "push ds"                    \
    "push es"                    \
    "mov es, bx"                 \
    "mov ds, dx"                 \
    "cld"                        \
    "rep movsd"                  \
    "pop es"                     \
    "pop ds"                     \
    parm [bx] [dx] [si] [di] [cx] \
    modify [cx si di];

/* ------------------------------------------------------------------ */
/* Far byte access — never a string instruction, so the reference and   */
/* the comparison cannot inherit the bug they are checking for.         */
/* ------------------------------------------------------------------ */

static void pokeb(unsigned int seg, unsigned int off, unsigned char v)
{
    *(unsigned char __far *)MK_FP(seg, off) = v;
}

static unsigned char peekb(unsigned int seg, unsigned int off)
{
    return *(unsigned char __far *)MK_FP(seg, off);
}

/* Deterministic 8-bit filler.  A plain LCG: the point is only that the two
 * segments start IDENTICAL and non-uniform, so a short write shows up. */
static unsigned long g_lcg;
static unsigned char nextb(void)
{
    g_lcg = g_lcg * 1103515245UL + 12345UL;
    return (unsigned char)((g_lcg >> 16) & 0xFFu);
}

static void seed_seg(unsigned int seg, unsigned long seed)
{
    unsigned int off = 0;
    g_lcg = seed;
    do {
        pokeb(seg, off, nextb());
        off++;
    } while (off != 0);              /* 0x0000..0xFFFF, wraps to 0 = done */
}

/* ------------------------------------------------------------------ */
/* The reference: the semantics, spelled out.                           */
/*   - the index is 16 bits and WRAPS (0xFFFE + 2 = 0x0000)             */
/*   - MOVS moves one element at a time, in order, so an overlapping    */
/*     forward move PROPAGATES (what memcpy would not do)               */
/* ------------------------------------------------------------------ */

#define OP_STOS 0
#define OP_MOVS 1

static void ref_run(unsigned int seg, int op, unsigned int esz,
                    unsigned int si, unsigned int di, unsigned int cx,
                    unsigned long val, int df)
{
    unsigned int k;
    while (cx--) {
        for (k = 0; k < esz; k++) {
            unsigned char b = (op == OP_MOVS)
                ? peekb(seg, (unsigned int)(si + k))
                : (unsigned char)((val >> (k * 8)) & 0xFFu);
            pokeb(seg, (unsigned int)(di + k), b);
        }
        if (df) { di -= esz; si -= esz; }     /* 16-bit wrap is the type's own */
        else    { di += esz; si += esz; }
    }
}

/* ------------------------------------------------------------------ */

static unsigned long fnv_seg(unsigned int seg)
{
    unsigned long h = 2166136261UL;
    unsigned int off = 0;
    do {
        h ^= (unsigned long)peekb(seg, off);
        h *= 16777619UL;
        off++;
    } while (off != 0);
    return h;
}

/* First differing offset, or 0x10000 (returned as "no diff" via *found). */
static unsigned int first_diff(unsigned int wseg, unsigned int rseg, int *found)
{
    unsigned int off = 0;
    *found = 0;
    do {
        if (peekb(wseg, off) != peekb(rseg, off)) { *found = 1; return off; }
        off++;
    } while (off != 0);
    return 0;
}

static unsigned int g_pass, g_fail;
static unsigned int WSEG, RSEG;

static void run_case(const char *name, int op, unsigned int esz,
                     unsigned int si, unsigned int di, unsigned int cx,
                     unsigned long val, int df)
{
    unsigned int off;
    int found;

    seed_seg(WSEG, 0x1234ABCDUL + cx);
    seed_seg(RSEG, 0x1234ABCDUL + cx);

    if (op == OP_STOS) {
        if (df)              rep_stosw_far_bwd(WSEG, di, cx, (unsigned int)val);
        else if (esz == 1)   rep_stosb_far(WSEG, di, cx, (unsigned int)val);
        else if (esz == 2)   rep_stosw_far(WSEG, di, cx, (unsigned int)val);
        else                 rep_stosd_far(WSEG, di, cx, val);
    } else {
        if (esz == 1)        rep_movsb_far(WSEG, WSEG, si, di, cx);
        else if (esz == 2)   rep_movsw_far(WSEG, WSEG, si, di, cx);
        else                 rep_movsd_far(WSEG, WSEG, si, di, cx);
    }

    ref_run(RSEG, op, esz, si, di, cx, val, df);

    off = first_diff(WSEG, RSEG, &found);

    log_str(TAG);
    log_str(name);
    log_str(" cx=");    log_hex16(cx);
    if (found) {
        g_fail++;
        log_str(" FAIL off="); log_hex16(off);
        log_str(" w=");        log_hex8(peekb(WSEG, off));
        log_str(" r=");        log_hex8(peekb(RSEG, off));
    } else {
        g_pass++;
        log_str(" PASS");
    }
    log_str(" fnv="); log_hex32(fnv_seg(WSEG));
    log_nl();
}

int main(void)
{
    unsigned int ds  = read_ds();
    unsigned int top = *(unsigned int __far *)MK_FP(ds, 0x0002);  /* PSP+2 = end of our block */

    log_str(TAG); log_str("begin"); log_nl();

    /* Two whole 64 KB segments of our own — the wrap cases write to the BOTTOM
     * of the segment, so owning only part of it would corrupt whatever lives
     * below.  PSP+2 is the first paragraph past our allocation; refuse rather
     * than scribble if DOS did not give us the room. */
    WSEG = (unsigned int)(ds + 0x2000u);
    RSEG = (unsigned int)(ds + 0x3000u);
    log_str(TAG);
    log_str("ds=");   log_hex16(ds);
    log_str(" top="); log_hex16(top);
    log_str(" w=");   log_hex16(WSEG);
    log_str(" r=");   log_hex16(RSEG);
    log_nl();
    if (top < (unsigned int)(ds + 0x4000u)) {
        log_str(TAG); log_str("NOROOM — need 256 KB past the PSP"); log_nl();
        log_str(TAG); log_str("end"); log_nl();
        halt_guest();
        return 0;
    }

    /* ---- the run path itself: long aligned runs spanning many pages ---- */
    run_case("run_stosw",   OP_STOS, 2, 0,      0x1000, 0x2000, 0xA5A5UL,     0);
    run_case("run_stosb",   OP_STOS, 1, 0,      0x0801, 0x1FFF, 0x5AUL,       0);
    run_case("run_stosd",   OP_STOS, 4, 0,      0x5000, 0x0800, 0xDEADBEEFUL, 0);
    run_case("run_movsw",   OP_MOVS, 2, 0x0000, 0x8000, 0x1000, 0,            0);
    run_case("run_movsb",   OP_MOVS, 1, 0x0000, 0x4000, 0x3000, 0,            0);
    run_case("run_movsd",   OP_MOVS, 4, 0x0000, 0x8000, 0x0800, 0,            0);

    /* ---- the address-size wrap that must cut a run short ---- */
    run_case("wrap_stosw",  OP_STOS, 2, 0,      0x8000, 0x8000, 0x3C3CUL,     0);
    run_case("wrap_stosb",  OP_STOS, 1, 0,      0xF000, 0x2000, 0x77UL,       0);
    run_case("wrap_movsw",  OP_MOVS, 2, 0x0000, 0xF000, 0x1000, 0,            0);

    /* ---- the n >= 8 entry threshold, both sides of it ---- */
    run_case("thresh_07",   OP_STOS, 2, 0,      0x2000, 7,      0x1111UL,     0);
    run_case("thresh_08",   OP_STOS, 2, 0,      0x2000, 8,      0x2222UL,     0);
    run_case("thresh_09",   OP_STOS, 2, 0,      0x2000, 9,      0x3333UL,     0);

    /* ---- odd DI with a word element: the alignment-uniformity condition ---- */
    run_case("unalign_w",   OP_STOS, 2, 0,      0x3001, 0x0100, 0x9696UL,     0);
    run_case("unalign_mov", OP_MOVS, 2, 0x0001, 0x6001, 0x0400, 0,            0);

    /* ---- DF=1: the run path must decline, the element path must wrap down ---- */
    run_case("bwd_stosw",   OP_STOS, 2, 0,      0x4000, 0x1000, 0x8181UL,     1);
    run_case("bwd_wrap",    OP_STOS, 2, 0,      0x0010, 0x0100, 0x4242UL,     1);

    /* ---- overlapping MOVS: hardware propagates, a bulk copy would not ---- */
    run_case("ovl_fwd_b1",  OP_MOVS, 1, 0x1000, 0x1001, 0x0800, 0,            0);
    run_case("ovl_fwd_w2",  OP_MOVS, 2, 0x2000, 0x2002, 0x0400, 0,            0);
    run_case("ovl_back_b",  OP_MOVS, 1, 0x3001, 0x3000, 0x0800, 0,            0);
    run_case("ovl_near",    OP_MOVS, 2, 0x7000, 0x7010, 0x0400, 0,            0);

    log_str(TAG);
    log_str("P="); log_hex16(g_pass);
    log_str(" F="); log_hex16(g_fail);
    log_nl();
    log_str(TAG); log_str("end"); log_nl();
    halt_guest();
    return 0;
}
