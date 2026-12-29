/*
 * tools/tests/tcpuctl.c
 *
 * Control-flow correctness exerciser — the CLS_CTL arm of the TESTCPU oracle
 * (DESIGN-TESTCPU-ORACLE §4 item 3).  Branches redirect IP, so the "template" is not a single
 * instruction between prologue/epilogue but a STRUCTURED SNIPPET that leaves a
 * distinct marker in AX: a Jcc snippet writes 0x2222 on the taken path and
 * 0x1111 on the not-taken path; an unconditional JMP / CALL writes 0x1234 /
 * 0x2222 only if control reached the right target (a derail corrupts AX).  The
 * checksum folds AX, so the branch DECISION (Jcc) and the transfer correctness
 * (JMP/CALL/RET) are captured.
 *
 * The snippets use only RELATIVE transfers (Jcc rel8, JMP rel8/rel16, CALL near
 * + RET) so they are position-independent when spliced into g_codebuf.  Indirect
 * and far transfers (absolute targets) are a later increment.
 *
 * Coverage: the boundary phase is EXHAUSTIVE over all 64 combinations of the six
 * arithmetic flags — so a conditional branch is verified for every flag state.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- frame ------------------------------------------------------------- */
static struct { unsigned short flags; } g_in;
static struct { unsigned short ax; }    g_out;

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_pro[32];   static int g_pro_len;
static unsigned char g_epi[32];   static int g_epi_len;
/* No EFLAGS image in this epilogue (the flag effect is captured into g_out.ax by the
 * template itself, e.g. LAHF/PUSHF) → the diff sweep's light epilogue is identical. */
#define g_epi_light     g_epi
#define g_epi_light_len g_epi_len

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
static void emit_off(unsigned char *b, int *n, void *p)
{
    unsigned off = (unsigned)p;
    emit(b, n, (unsigned char)(off & 0xFF));
    emit(b, n, (unsigned char)(off >> 8));
}

static void build_engine(void)
{
    int n = 0;
    emit(g_pro, &n, 0x55); emit(g_pro, &n, 0x56); emit(g_pro, &n, 0x57); /* push bp/si/di */
    emit(g_pro, &n, 0x31); emit(g_pro, &n, 0xC0);                       /* xor ax,ax (AX=0) */
    emit(g_pro, &n, 0xFF); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.flags); /* push [flags] */
    emit(g_pro, &n, 0x9D);                                             /* popf */
    g_pro_len = n;

    n = 0;
    emit(g_epi, &n, 0xA3); emit_off(g_epi, &n, &g_out.ax);             /* mov [g_out.ax],ax */
    emit(g_epi, &n, 0x5F); emit(g_epi, &n, 0x5E); emit(g_epi, &n, 0x5D); /* pop di/si/bp */
    emit(g_epi, &n, 0xC3);                                             /* ret */
    g_epi_len = n;
}


/* ---- per-instruction test ---------------------------------------------- */
#define CTL_NCOMBO     64        /* all arithmetic-flag combinations */
#define NPRNG          2000      /* checksum: the 64 combos already cover every state */
#define NPRNG_SWEEP    0         /* sweep: the flag combos suffice, no random pass */
/* CTL's "special" cases ARE the flag combos (the instruction-under-test is flag-
 * consuming).  Sweep runs a capped set; checksum runs them all. */
#define NSPECIAL       CTL_NCOMBO
#define NSPECIAL_SWEEP LIGHT_N


/* Map a 0..63 index to the six arithmetic flag bits (+ reserved-1). */
static unsigned short flags_from_combo(int c)
{
    unsigned short f = 0x0002u;
    if (c & 0x01) f |= F_CF;
    if (c & 0x02) f |= F_PF;
    if (c & 0x04) f |= F_AF;
    if (c & 0x08) f |= F_ZF;
    if (c & 0x10) f |= F_SF;
    if (c & 0x20) f |= F_OF;
    return f;
}

/* phase-1 special = exhaustive arithmetic-flag combinations; phase-2 = random flags.
 * CTL sets g_in.flags directly — the instruction-under-test is flag-consuming
 * (LAHF/PUSHF/Jcc-family), so the flags ARE the input.  The random phase now also varies
 * IF / IOPL / NT (formerly forced 0 by the TF/DR oracle) so PUSHF's save of those bits is
 * verified by the full-snapshot sweep; the engine main masks the PIC so a popped IF=1
 * can't deliver an IRQ mid-form.  TF stays 0 (a set TF single-steps → #DB, the separate
 * debug-exception track). */
static void seed_special(int c) { g_in.flags = flags_from_combo(c); }
static void seed_random(void)
{
    g_in.flags = (unsigned short)((prng16() & (F_DEFINED | 0x0400u | 0x0200u | 0x3000u | 0x4000u)) | 0x0002u);
}

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    (void)t;                          /* CTL has no per-form undef mask */
    h = fold(h, g_out.ax);
    h = fold(h, (unsigned long)g_fault_vec);
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
#ifndef TESTCPU_TABLE                 /* ★CS.D=1 래퍼(pm/tcpuc32*.c)가 `--bits 32` 표로 바꿔 include 한다 */
#define TESTCPU_TABLE "testcpu_table_ctl.inc"
#endif
#include TESTCPU_TABLE

#include "testcpu_engine.h"   /* shared run_one / run_test / main (seed_special/seed_random hooks) */

