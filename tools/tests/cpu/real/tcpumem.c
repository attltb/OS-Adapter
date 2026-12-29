/*
 * tools/tests/testcpu-mem.c
 *
 * Memory-operand correctness exerciser for the hybrid JIT — the CLS_MEM
 * arm of the TESTCPU oracle (docs/cpu/DESIGN-TESTCPU-ORACLE.md §4 item 2).  Same VM-vs-
 * jit deterministic-checksum principle as the register engine (testcpu.c),
 * but the instruction under test has a MEMORY operand, so the engine adds a
 * scratch region and folds it into the checksum.
 *
 * Engine: a self-modifying executor like testcpu.c, but the prologue points the
 * 16-bit base registers BX and BP at g_scratch + CENTER, loads the index
 * registers SI/DI with a SMALL bounded value (so [bx+si]/[bp+di] exercise
 * base+index instead of degenerating to [bx]), and loads AX/CX/DX as the data
 * operands.  A patched displacement (RND_MEMOFF) is likewise bounded.  Every
 * register-based 16-bit addressing mode ([bx], [bp+0], [bx+si], [bp+di],
 * [bx+disp], …) therefore lands inside a known scratch window, no fault.  (The
 * absolute [disp16] and SI/DI-standalone modes need a different seed — later.)  The
 * tiny-model collapse DS=ES=SS=CS means [bp] (which defaults to SS) reaches the
 * same segment, so it is an asset here.
 *
 * Determinism: the scratch window is seeded each case from the same fixed-seed
 * PRNG stream as the registers, so HV and jit see identical memory; the
 * post-state checksum folds AX/CX/DX, the defined flags, the fault vector, and
 * the scratch window.
 *
 * Snapshot / output / case-generation model is identical to testcpu.c.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* undef-mask shorthands referenced by the generated table. */
#define MUL_UNDEF (F_SF | F_ZF | F_AF | F_PF)
#define SHF_UNDEF (F_AF | F_OF)
#define DIV_UNDEF (F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF)
#define BSF_UNDEF (F_CF | F_OF | F_SF | F_AF | F_PF) /* BSF/BSR: only ZF defined (bsf_m/bsr_m mem forms) */
#define DAA_UNDEF (F_OF)
#define BT_UNDEF  (F_OF | F_SF | F_AF | F_PF)   /* BT*: CF=bit, ZF kept, rest undef */

/* ---- data-register frame + scratch ------------------------------------- */
/* EAX/ECX/EDX are the register operands — full 32-bit since the 66-prefix
 * dword-on-memory forms need controlled upper halves and a folded 32-bit
 * result (byte/word forms just use the low parts as before).  BX/BP are
 * anchored at scratch+CENTER by the prologue.  SI/DI are the index registers —
 * loaded from g_in with a SMALL bounded value (not 0) so [bx+si]/[bp+di]
 * actually exercise base+index (with si=0 an jit bug in the index add would
 * be masked); the bound keeps the EA inside the scratch window.  The two
 * SI/DI-BASE forms (add_sibase/add_dibase, rm=100/101) are re-seeded by
 * fix_form_seed() to point INTO scratch instead.  flags is the input EFLAGS. */
typedef struct { unsigned long eax, ecx, edx; unsigned short flags, si, di; } regs_t;
static regs_t g_in;
static regs_t g_out;

/* Index/displacement bound: EA = CENTER(64) + si + disp must stay in WIN[48,112)
 * with a ≤2-byte access.  si in [0,IDX_BOUND), disp in [-IDX_BOUND,IDX_BOUND) →
 * EA in [48, 96), +2 ≤ 98 < 112.  Small but enough to unmask the index/disp add. */
#define IDX_BOUND 16

/* Scratch memory region.  Base registers point at g_scratch + CENTER; every
 * tested addressing mode resolves into [WIN_LO, WIN_HI). */
#define SCR_CENTER  64
#define WIN_LO      48
#define WIN_HI      112
static unsigned char g_scratch[256];

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_pro[64];   static int g_pro_len;
static unsigned char g_epi[64];   static int g_epi_len;
static unsigned char g_epi_light[64];  static int g_epi_light_len;  /* diff sweep: no flags store */

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
static void emit_off(unsigned char *b, int *n, void *p)
{
    unsigned off = (unsigned)p;
    emit(b, n, (unsigned char)(off & 0xFF));
    emit(b, n, (unsigned char)(off >> 8));
}
static void emit_imm16(unsigned char *b, int *n, unsigned v)
{
    emit(b, n, (unsigned char)(v & 0xFF));
    emit(b, n, (unsigned char)(v >> 8));
}

/* Epilogue: [pushf] mov [g_out.eax/ecx/edx],regs [pop word [g_out.flags]] pop di/si/bp; ret.
 * with_flags=1 (g_epi, checksum) captures the output flags; with_flags=0 (g_epi_light,
 * diff sweep) omits the pushf + flags store, leaving flags in the live RFLAGS so no
 * pushed-flags image lands in memory. */
static int build_epi(unsigned char *b, int with_flags)
{
    int n = 0;
    if (with_flags) emit(b, &n, 0x9C);                                 /* pushf */
    emit(b, &n, 0x66); emit(b, &n, 0xA3); emit_off(b, &n, &g_out.eax); /* mov [..],eax */
    emit(b, &n, 0x66); emit(b, &n, 0x89); emit(b, &n, 0x0E); emit_off(b, &n, &g_out.ecx);
    emit(b, &n, 0x66); emit(b, &n, 0x89); emit(b, &n, 0x16); emit_off(b, &n, &g_out.edx);
    if (with_flags) { emit(b, &n, 0x8F); emit(b, &n, 0x06); emit_off(b, &n, &g_out.flags); }  /* pop [flags] */
    emit(b, &n, 0x5F); emit(b, &n, 0x5E); emit(b, &n, 0x5D);           /* pop di/si/bp */
    emit(b, &n, 0xC3);                                                 /* ret */
    return n;
}

static void build_engine(void)
{
    unsigned base = (unsigned)(void *)g_scratch + SCR_CENTER;
    int n = 0;
    /* prologue: save callee-saved bp/si/di; point bx,bp at scratch+CENTER;
     * load bounded si,di; load eax,ecx,edx data (full 32-bit); load flags */
    emit(g_pro, &n, 0x55); emit(g_pro, &n, 0x56); emit(g_pro, &n, 0x57); /* push bp/si/di */
    emit(g_pro, &n, 0xBB); emit_imm16(g_pro, &n, base);                  /* mov bx, scratch+C */
    emit(g_pro, &n, 0xBD); emit_imm16(g_pro, &n, base);                  /* mov bp, scratch+C */
    emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.si); /* mov si,[g_in.si] */
    emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x3E); emit_off(g_pro, &n, &g_in.di); /* mov di,[g_in.di] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1); emit_off(g_pro, &n, &g_in.eax); /* mov eax,[..] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x0E); emit_off(g_pro, &n, &g_in.ecx);
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x16); emit_off(g_pro, &n, &g_in.edx);
    emit(g_pro, &n, 0xFF); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.flags); /* push [flags] */
    emit(g_pro, &n, 0x9D);                                              /* popf */
    g_pro_len = n;

    g_epi_len       = build_epi(g_epi,       1);    /* checksum: capture flags */
    g_epi_light_len = build_epi(g_epi_light, 0);    /* diff sweep: flags in RFLAGS */
}



/* ---- per-instruction test ---------------------------------------------- */
#define NPRNG       20000     /* checksum: random cases per form */
#define NPRNG_SWEEP LIGHT_N   /* sweep: a few per form (full-state diff is slow) */


static void set_flags_random(void)
{
    g_in.flags = (unsigned short)((prng16() & (F_DEFINED | 0x0400u)) | 0x0002u);
}
/* Fill the scratch window with a value (boundary) or random bytes; the memory
 * operand the form reads/writes lives inside it. */
/* Seed/fold the scratch window a DWORD at a time (WIN spans a whole number of
 * dwords) so the per-case cost is ~4× lower than byte-at-a-time — the dominant
 * cost when the harness itself runs on the JIT. */
static void seed_scratch_val(unsigned short v)
{
    unsigned long d = ((unsigned long)v << 16) | v;
    int i;
    for (i = WIN_LO; i < WIN_HI; i += 4)
        *(unsigned long *)(g_scratch + i) = d;
}
static void seed_scratch_rand(void)
{
    int i;
    for (i = WIN_LO; i < WIN_HI; i += 4)
        *(unsigned long *)(g_scratch + i) =
            ((unsigned long)rand_operand() << 16) | rand_operand();
}
static unsigned long rand32(void)
{ return ((unsigned long)rand_operand() << 16) | rand_operand(); }

/* completed below by the generated table / shared engine includes; the
 * per-form seed fix-up references them (tentative decls, as in tcpua32). */
static const test_t g_tests[];
static const test_t *g_cur_test;

static int streq(const char *a, const char *b)
{ while (*a && *a == *b) { a++; b++; } return *a == *b; }

/* The two SI/DI-BASE rows (rm=100/101) need the register to BE the pointer:
 * re-seed it to scratch+CENTER ± the usual bounded jitter.  Every other form
 * keeps the small-index seeding (the bug-detection rationale above). */
static void fix_form_seed(void)
{
    unsigned anchor = (unsigned)(void *)g_scratch + SCR_CENTER;
    long j = (long)(prng16() & (2 * IDX_BOUND - 1)) - IDX_BOUND;
    if      (streq(g_cur_test->tag, "add_sibase")) g_in.si = (unsigned short)((long)anchor + j);
    else if (streq(g_cur_test->tag, "add_dibase")) g_in.di = (unsigned short)((long)anchor + j);
    /* BT/BTS/BTR/BTC [bx],reg: the bit offset is in CX/ECX and is NOT masked —
     * a signed value byte-addressing outside the operand.  Bound it to [-64,127]
     * (sign-extended into ECX) so byte_disp = (off & ~(bits-1))/8 lands an adjacent
     * word up/down INSIDE the scratch window (EA = CENTER ± ≤8 bytes), exercising
     * the cross-operand displacement while never wild-faulting or clobbering the
     * COM.  idx = off & (bits-1) still sweeps the in-word bit.  (tag[0..2]=="bt"
     * matches bt_/bts_/btr_/btc_ but no other mem form starts with "bt".) */
    else if (g_cur_test->tag[0] == 'b' && g_cur_test->tag[1] == 't')
        g_in.ecx = (unsigned long)(long)(short)((prng16() & 0xBF) - 64);
}

static void set_inputs_cross(int i, int j)
{
    unsigned long v = ((unsigned long)g_bound[i] << 16) | g_bound[i];
    g_in.eax = g_in.ecx = g_in.edx = v;            /* register operand = edge i */
    g_in.si = prng16() & (IDX_BOUND - 1);          /* small bounded index */
    g_in.di = prng16() & (IDX_BOUND - 1);
    fix_form_seed();
    seed_scratch_val(g_bound[j]);                  /* memory operand   = edge j */
    set_flags_random();
}
static void seed_random(void)
{
    g_in.eax = rand32(); g_in.ecx = rand32(); g_in.edx = rand32();
    g_in.si = prng16() & (IDX_BOUND - 1);          /* small bounded index */
    g_in.di = prng16() & (IDX_BOUND - 1);
    fix_form_seed();
    seed_scratch_rand();
    set_flags_random();
}

/* phase-1 special schedule: boundary cross-product flattened to a 1-D index
 * (r = i*NBOUND + j, row-major = old nested-loop order).  NSPECIAL=0 skips it in LIGHT. */
#define NSPECIAL       (NBOUND * NBOUND)   /* checksum: boundary cross-product */
#define NSPECIAL_SWEEP 0                   /* sweep skips the swap-blind edge pass */
static void seed_special(int r) { set_inputs_cross(r / NBOUND, r % NBOUND); }

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    int i;
    h = fold(h, g_out.eax); h = fold(h, g_out.ecx); h = fold(h, g_out.edx);
    h = fold(h, (unsigned long)(g_out.flags & F_DEFINED & ~t->undef));
    h = fold(h, (unsigned long)g_fault_vec);
    for (i = WIN_LO; i < WIN_HI; i += 4) h = fold(h, *(unsigned long *)(g_scratch + i));
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
#ifndef TESTCPU_TABLE                 /* ★CS.D=1 래퍼(pm/tcpuc32*.c)가 `--bits 32` 표로 바꿔 include 한다 */
#define TESTCPU_TABLE "testcpu_table_mem.inc"
#endif
#include TESTCPU_TABLE

/* memory-access disp: small SIGNED value so EA = CENTER + si + disp stays in the
 * scratch window (WIN).  Used by the shared executor's RND_MEMOFF patch. */
#define RND_MEMOFF_VALUE() ((long)((imm_prng16() & (2 * IDX_BOUND - 1)) - IDX_BOUND))
/* [disp16] absolute address: the scratch anchor ± the same bounded jitter. */
#define RND_ABS16_VALUE() ((long)((unsigned)(void *)g_scratch + SCR_CENTER) \
                           + (long)(imm_prng16() & (2 * IDX_BOUND - 1)) - IDX_BOUND)
#include "testcpu_engine.h"   /* shared run_one / run_test / main */
