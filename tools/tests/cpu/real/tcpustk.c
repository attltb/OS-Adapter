/*
 * tools/tests/tcpustk.c
 *
 * Stack-operation correctness exerciser — the CLS_STK arm of the TESTCPU oracle.
 * PUSH/POP/PUSHA/POPA move SP, so the engine cannot run them on its own live
 * stack: it saves the real SP, switches SP to a dedicated scratch stack
 * (g_stack, in our tiny-model segment so SS already points at it), runs the
 * instruction, captures the result, then restores the real SP and returns.
 * Interrupts are masked (CLI) for the whole scratch-SP window — the batch-1
 * forms never touch IF, so this keeps the scratch stack deterministic.
 *
 * 32-bit register frame (EAX..EBP) so PUSHAD/POPAD push/pop deterministic
 * dwords.  The checksum folds the GPRs (POP/POPA load them), the SP ADVANCE
 * (delta from the scratch top — layout-independent), the fault vector, and the
 * scratch window (PUSH/PUSHA write it; POP/POPA read seeded data from it).
 *
 * (PUSHF/POPF/PUSHFD/POPFD touch IF and ENTER/LEAVE build frames — later batch.)
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- 32-bit data frame ------------------------------------------------- */
static struct { unsigned long eax, ebx, ecx, edx, esi, edi, ebp;
                unsigned short flags; } g_in;
static struct { unsigned long eax, ebx, ecx, edx, esi, edi, ebp;
                unsigned short sp, flags; } g_out;

/* ---- scratch stack ----------------------------------------------------- */
#define STACK_TOP 128           /* SP starts here; pushes grow down, pops up   */
#define WIN_LO    96            /* pushad reaches 96; popad reaches 160         */
#define WIN_HI    160
static unsigned char  g_stack[256];
static unsigned short g_saved_sp;

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_pro[80];   static int g_pro_len;
static unsigned char g_epi[80];   static int g_epi_len;
static unsigned char g_epi_light[80];  static int g_epi_light_len;  /* diff sweep: no flags store */

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
static void emit_off(unsigned char *b, int *n, void *p)
{
    unsigned off = (unsigned)p;
    emit(b, n, (unsigned char)(off & 0xFF));
    emit(b, n, (unsigned char)(off >> 8));
}
static void emit66_off(unsigned char *b, int *n, unsigned char op0,
                       unsigned char op1, void *p)
{ emit(b, n, 0x66); emit(b, n, op0); emit(b, n, op1); emit_off(b, n, p); }

/* Epilogue: [pushf; pop word [g_out.flags]] capture E{ax..bp}+sp; restore sp; sti; pop; ret.
 * with_flags=0 (g_epi_light, diff sweep) omits the pushf + flags store.  This matters
 * doubly for the stack engine: the pushf would write the output flags onto the TEST's
 * own scratch stack (below its SP), which the full-RAM compare DOES inspect — so leaving
 * flags in the live RFLAGS keeps that scratch free of an undefined-flag image. */
static int build_epi(unsigned char *b, int with_flags)
{
    int n = 0;
    if (with_flags) {                                                  /* pushf; pop [flags] */
        emit(b, &n, 0x9C);
        emit(b, &n, 0x8F); emit(b, &n, 0x06); emit_off(b, &n, &g_out.flags);
    }
    emit(b, &n, 0x66); emit(b, &n, 0xA3); emit_off(b, &n, &g_out.eax);  /* mov [..],eax */
    emit66_off(b, &n, 0x89, 0x1E, &g_out.ebx);
    emit66_off(b, &n, 0x89, 0x0E, &g_out.ecx);
    emit66_off(b, &n, 0x89, 0x16, &g_out.edx);
    emit66_off(b, &n, 0x89, 0x36, &g_out.esi);
    emit66_off(b, &n, 0x89, 0x3E, &g_out.edi);
    emit66_off(b, &n, 0x89, 0x2E, &g_out.ebp);
    emit(b, &n, 0x89); emit(b, &n, 0x26); emit_off(b, &n, &g_out.sp);   /* mov [out.sp],sp */
    emit(b, &n, 0x8B); emit(b, &n, 0x26); emit_off(b, &n, &g_saved_sp); /* mov sp,[saved] */
    emit(b, &n, 0xFB);                                                  /* sti */
    emit(b, &n, 0x5F); emit(b, &n, 0x5E); emit(b, &n, 0x5D);            /* pop di/si/bp */
    emit(b, &n, 0xC3);                                                  /* ret */
    return n;
}

static void build_engine(void)
{
    unsigned top = (unsigned)(void *)g_stack + STACK_TOP;
    int n = 0;
    /* prologue: save callee regs + real SP, mask interrupts, load EAX..EBP,
     * switch SP to the scratch stack top */
    emit(g_pro, &n, 0x55); emit(g_pro, &n, 0x56); emit(g_pro, &n, 0x57); /* push bp/si/di */
    emit(g_pro, &n, 0xFA);                                              /* cli */
    emit(g_pro, &n, 0x89); emit(g_pro, &n, 0x26); emit_off(g_pro, &n, &g_saved_sp); /* mov [saved],sp */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1); emit_off(g_pro, &n, &g_in.eax);   /* mov eax,[..] */
    emit66_off(g_pro, &n, 0x8B, 0x1E, &g_in.ebx);
    emit66_off(g_pro, &n, 0x8B, 0x0E, &g_in.ecx);
    emit66_off(g_pro, &n, 0x8B, 0x16, &g_in.edx);
    emit66_off(g_pro, &n, 0x8B, 0x36, &g_in.esi);
    emit66_off(g_pro, &n, 0x8B, 0x3E, &g_in.edi);
    emit66_off(g_pro, &n, 0x8B, 0x2E, &g_in.ebp);
    /* load flags (for PUSHF) on the real stack, before the SP switch; g_in.flags
     * has IF/TF masked off (set_inputs), so IF stays 0 through the scratch window */
    emit(g_pro, &n, 0xFF); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.flags);
    emit(g_pro, &n, 0x9D);                                             /* popf */
    emit(g_pro, &n, 0xBC); emit(g_pro, &n, (unsigned char)(top & 0xFF));
    emit(g_pro, &n, (unsigned char)(top >> 8));                        /* mov sp, scratch_top */
    g_pro_len = n;

    g_epi_len       = build_epi(g_epi,       1);    /* checksum: capture flags */
    g_epi_light_len = build_epi(g_epi_light, 0);    /* diff sweep: flags in RFLAGS */
}


/* ---- per-instruction test ---------------------------------------------- */
#define NPRNG       20000     /* checksum: random cases per form */
#define NPRNG_SWEEP LIGHT_N   /* sweep: a few per form (full-state diff is slow) */


static unsigned long rand_operand32(void)
{ return ((unsigned long)rand_operand() << 16) | rand_operand(); }

/* completed below by the generated table / shared engine includes; the
 * per-form seed fix-up references them (tentative decls, as in tcpua32). */
static const test_t g_tests[];
static const test_t *g_cur_test;

static int streq(const char *a, const char *b)
{ while (*a && *a == *b) { a++; b++; } return *a == *b; }

/* mov ax,fs as raw bytes — the suite builds with wcc -0 (8086 codegen), whose
 * inline assembler rejects 386 segment registers; the CPU executes it fine. */
extern unsigned short read_fs(void);
#pragma aux read_fs = 0x8C 0xE0 value [ax];

/* Per-form seed fix-ups (run LAST, after the window seed + flag mask):
 *  - pop_sp: the word the POP will load becomes the new SP — plant a safe
 *    in-window value at the stack top so the epilogue's flag capture lands
 *    inside the folded window instead of smashing arbitrary memory.
 *  - push_m16/pop_m16: EBX = the memory operand, pointed into the window.
 *  - enter_lvl*: BP anchored at the window top so the level-1 display copies
 *    read seeded window bytes ([bp-2], [bp-4], …). */
static void fix_form_seed(void)
{
    const char *tg = g_cur_test->tag;
    if (streq(tg, "pop_sp")) {
        unsigned v = (unsigned)(void *)g_stack + STACK_TOP - 16u
                     + (unsigned)(prng16() & 15);
        *(unsigned short *)(g_stack + STACK_TOP) = (unsigned short)v;
    } else if (streq(tg, "push_m16") || streq(tg, "pop_m16")) {
        g_in.ebx = (unsigned long)((unsigned)(void *)g_stack + WIN_LO
                     + (unsigned)(prng16() & 31));
    } else if (streq(tg, "enter_lvl3") || streq(tg, "enter_lvl8")) {
        g_in.ebp = (unsigned long)((unsigned)(void *)g_stack + WIN_HI - 8u);
    }
}

static void seed_scratch_val(unsigned short v)
{
    unsigned long d = ((unsigned long)v << 16) | v;
    int i;
    for (i = WIN_LO; i < WIN_HI; i += 4) *(unsigned long *)(g_stack + i) = d;
}
static void seed_scratch_rand(void)
{
    int i;
    for (i = WIN_LO; i < WIN_HI; i += 4)
        *(unsigned long *)(g_stack + i) =
            ((unsigned long)rand_operand() << 16) | rand_operand();
}
/* set input flags — the prologue still enters with IF=0 (the test body runs masked).
 * The word POPF/POPFD READS (scratch top) keeps random IF/IOPL/NT (now that the marker
 * oracle no longer uses TF/DR breakpoints, the PIC IMR mask in the engine main holds any
 * latched IRQ so a popped IF=1 can't derail the region) — so the flag-restore mask is
 * exercised.  Only TF stays cleared in that word: a popped TF=1 single-steps the next
 * insn (#DB), which needs a debug-exception handler this engine doesn't install yet
 * (the separate TF/#DB track). */
static void set_flags_and_mask_seed(void)
{
    g_in.flags = (unsigned short)((prng16() & (F_DEFINED | 0x0400u)) | 0x0002u);
    g_stack[STACK_TOP + 1] = (unsigned char)(g_stack[STACK_TOP + 1] & ~0x01);  /* clear TF (bit8); keep IF random */
}
static void set_inputs_cross(int i, int j)
{
    unsigned long v = g_bound[i];
    g_in.eax = g_in.ebx = g_in.ecx = g_in.edx = g_in.esi = g_in.edi = g_in.ebp = v;
    seed_scratch_val(g_bound[j]);
    set_flags_and_mask_seed();
    fix_form_seed();
}
static void seed_random(void)
{
    g_in.eax = rand_operand32(); g_in.ebx = rand_operand32();
    g_in.ecx = rand_operand32(); g_in.edx = rand_operand32();
    g_in.esi = rand_operand32(); g_in.edi = rand_operand32();
    g_in.ebp = rand_operand32();
    seed_scratch_rand();
    set_flags_and_mask_seed();
    fix_form_seed();
}

/* phase-1 special schedule: boundary cross-product flattened to a 1-D index
 * (r = i*NBOUND + j, row-major = old nested-loop order).  NSPECIAL=0 skips it in LIGHT. */
#define NSPECIAL       (NBOUND * NBOUND)   /* checksum: boundary cross-product */
#define NSPECIAL_SWEEP 0                   /* sweep skips the swap-blind edge pass */
static void seed_special(int r) { set_inputs_cross(r / NBOUND, r % NBOUND); }

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    unsigned short top = (unsigned short)((unsigned)(void *)g_stack + STACK_TOP);
    int i;
    (void)t;
    h = fold(h, g_out.eax); h = fold(h, g_out.ebx); h = fold(h, g_out.ecx);
    h = fold(h, g_out.edx); h = fold(h, g_out.esi); h = fold(h, g_out.edi);
    h = fold(h, g_out.ebp);
    h = fold(h, (unsigned short)(g_out.sp - top));    /* SP advance (layout-independent) */
    h = fold(h, (unsigned long)(g_out.flags & F_DEFINED & ~t->undef)); /* POPF loads them */
    h = fold(h, (unsigned long)read_fs());            /* POP FS's loaded selector */
    h = fold(h, (unsigned long)g_fault_vec);
    for (i = WIN_LO; i < WIN_HI; i += 4) h = fold(h, *(unsigned long *)(g_stack + i));
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
#ifndef TESTCPU_TABLE                 /* ★CS.D=1 래퍼(pm/tcpuc32*.c)가 `--bits 32` 표로 바꿔 include 한다 */
#define TESTCPU_TABLE "testcpu_table_stk.inc"
#endif
#include TESTCPU_TABLE

#include "testcpu_engine.h"   /* shared run_one / run_test / main */
