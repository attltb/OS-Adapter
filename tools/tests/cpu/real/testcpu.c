/*
 * tools/tests/testcpu.c
 *
 * CPU instruction-correctness exerciser for the hybrid JIT
 * (DESIGN-TESTCPU-ORACLE §4 item 1).  NOT self-checking: it produces a
 * DETERMINISTIC per-instruction checksum of (output GPRs + defined output
 * flags) over a large case set, emitted to debug port 0xE9 (host.log).  The
 * oracle is VM-vs-jit: run this same snapshot under the hypervisor (native
 * VT-x/SVM = ground truth) and under sustained JIT, then diff the
 * host.logs.  A differing checksum line pinpoints the wrong instruction; a
 * verbose rebuild (TESTCPU_VERBOSE) then dumps every case to find which.
 *
 * Snapshot model: main() first issues outw(0x8A00,0x8AE0) = checkpoint BREAK —
 * the host snap-exports HERE (before any test runs).  Resuming that snapshot
 * (under HV or jit) runs every test from a byte-identical start, so the two
 * runs are directly comparable.
 *
 * Engine: a generic self-modifying executor.  g_codebuf is assembled as
 * [prologue | TEMPLATE | epilogue]; the prologue loads g_in into the 7 testable
 * GPRs (AX BX CX DX SI DI BP — SP excluded, it is the live stack) + FLAGS, the
 * TEMPLATE is the instruction under test, the epilogue captures the post-state
 * to g_out.  One executor covers every DATA instruction; only the TEMPLATE
 * bytes change.  Control-flow / stack ops (which move SP or redirect flow) need
 * structured snippets instead — a later increment.
 *
 * Architecturally-UNDEFINED output flags (e.g. SF/ZF/AF/PF after MUL/IMUL,
 * AF/OF after a variable-count shift) are masked out of the checksum per
 * instruction, so a legitimate undefined-bit divergence between VM and jit
 * is not a false mismatch (matches the §5.3 don't-care policy).
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- guest register frame (matches prologue/epilogue field order) -------
 * 32-bit (EAX..EBP + EFLAGS) so one real-mode COM tests both the 16-bit and
 * the 0x66-prefixed 32-bit operand variants of a form: a 16-bit instruction
 * leaves the high halves as loaded (still deterministic and captured), a
 * 32-bit one exercises the full register.  ESP is excluded — it is the live
 * stack.  EFLAGS high bits (RF/VM/AC/VIF/VIP/ID/reserved) are NEVER folded
 * (see F_DEFINED) — they are meaningless / transient across a popfd image. */
typedef struct {
    unsigned long ax, bx, cx, dx, si, di, bp, flags;
} regs_t;
static regs_t g_in;
static regs_t g_out;

/* ---- self-modifying executor ------------------------------------------- */
/* Fixed prologue/epilogue byte templates, patched with the g_in/g_out field
 * offsets at startup.  Encodings (8086, default DS = COM segment):
 *   prologue: push bp/si/di; mov {bx,cx,dx,si,di,bp},[g_in.*];
 *             push word [g_in.flags]; mov ax,[g_in.ax]; popf
 *   epilogue: pushf; mov [g_out.*],{ax,bx,cx,dx,si,di,bp};
 *             pop word [g_out.flags]; pop di/si/bp; ret                     */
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

/* All transfers carry the 0x66 operand-size override so they move full 32-bit
 * EAX..EBP / EFLAGS (the field addresses are still 16-bit near offsets). */
static void emit66_off(unsigned char *b, int *n, unsigned char op0,
                       unsigned char op1, void *p)
{
    emit(b, n, 0x66); emit(b, n, op0); emit(b, n, op1); emit_off(b, n, p);
}

/* Epilogue: [pushfd]  mov [g_out.*],E{ax..bp}  [pop dword [g_out.flags]]  pop EDI/ESI/EBP; ret.
 * with_flags=1 (g_epi, checksum): captures the output EFLAGS via pushfd → g_out.flags.
 * with_flags=0 (g_epi_light, diff sweep): omits BOTH the pushfd and the flags store, so
 * the output flags stay only in the live RFLAGS (the host compares that, undef-masked)
 * and no pushed-flags image is left in memory — nothing for the host to special-case. */
static int build_epi(unsigned char *b, int with_flags)
{
    int n = 0;
    if (with_flags) { emit(b, &n, 0x66); emit(b, &n, 0x9C); }              /* pushfd */
    emit(b, &n, 0x66); emit(b, &n, 0xA3); emit_off(b, &n, &g_out.ax);      /* mov [..],eax */
    emit66_off(b, &n, 0x89, 0x1E, &g_out.bx);   /* mov [..],ebx */
    emit66_off(b, &n, 0x89, 0x0E, &g_out.cx);   /* mov [..],ecx */
    emit66_off(b, &n, 0x89, 0x16, &g_out.dx);   /* mov [..],edx */
    emit66_off(b, &n, 0x89, 0x36, &g_out.si);   /* mov [..],esi */
    emit66_off(b, &n, 0x89, 0x3E, &g_out.di);   /* mov [..],edi */
    emit66_off(b, &n, 0x89, 0x2E, &g_out.bp);   /* mov [..],ebp */
    if (with_flags) { emit(b, &n, 0x66); emit(b, &n, 0x8F); emit(b, &n, 0x06);
                      emit_off(b, &n, &g_out.flags); }                     /* pop dword [flags] */
    emit(b, &n, 0x66); emit(b, &n, 0x5F);   /* pop edi */
    emit(b, &n, 0x66); emit(b, &n, 0x5E);   /* pop esi */
    emit(b, &n, 0x66); emit(b, &n, 0x5D);   /* pop ebp */
    emit(b, &n, 0xC3);                      /* ret (near) */
    return n;
}

static void build_engine(void)
{
    int n = 0;
    /* prologue: push EBP/ESI/EDI; mov E{bx,cx,dx,si,di,bp},[g_in.*];
     * push dword [g_in.flags]; mov eax,[g_in.eax]; popfd */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x55);   /* push ebp */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x56);   /* push esi */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x57);   /* push edi */
    emit66_off(g_pro, &n, 0x8B, 0x1E, &g_in.bx);    /* mov ebx,[..] */
    emit66_off(g_pro, &n, 0x8B, 0x0E, &g_in.cx);    /* mov ecx,[..] */
    emit66_off(g_pro, &n, 0x8B, 0x16, &g_in.dx);    /* mov edx,[..] */
    emit66_off(g_pro, &n, 0x8B, 0x36, &g_in.si);    /* mov esi,[..] */
    emit66_off(g_pro, &n, 0x8B, 0x3E, &g_in.di);    /* mov edi,[..] */
    emit66_off(g_pro, &n, 0x8B, 0x2E, &g_in.bp);    /* mov ebp,[..] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xFF); emit(g_pro, &n, 0x36);
    emit_off(g_pro, &n, &g_in.flags);               /* push dword [flags] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1); emit_off(g_pro, &n, &g_in.ax); /* mov eax,[..] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x9D);   /* popfd */
    g_pro_len = n;

    g_epi_len       = build_epi(g_epi,       1);    /* checksum: capture regs + flags */
    g_epi_light_len = build_epi(g_epi_light, 0);    /* diff sweep: regs only, flags in RFLAGS */
}


/* 32-bit operand: each 16-bit half independently random-or-boundary, so both
 * the low half (16-bit forms) and the full dword (32-bit forms) see edges. */
static unsigned long rand_operand32(void)
{
    unsigned long hi = rand_operand();
    return (hi << 16) | rand_operand();
}
/* 32-bit boundary edges (low halves are themselves 16-bit edges). */
static const unsigned long g_bound32[] = {
    0x00000000UL, 0x00000001UL, 0xFFFFFFFFUL, 0x7FFFFFFFUL, 0x80000000UL,
    0x00000002UL, 0x000000FFUL, 0x0000FFFFUL, 0xFFFF0000UL, 0x7FFF8000UL,
    0x80007FFFUL, 0x0000007FUL, 0x00008000UL, 0x40000000UL,
};

/* ---- per-instruction test ---------------------------------------------- */
/* Trustworthy case count (user requirement: enough that a wrong handler cannot
 * pass by luck).  Two phases per form:
 *   (1) boundary CROSS-PRODUCT: AX = edge_i, all other regs = edge_j, for every
 *       (i,j) — NBOUND*NBOUND cases.  This nails edge×edge combinations of the
 *       two operands (generic: operand1 lands in AX, operand2 in whichever of
 *       BX/CX/SI/DX/.. the form reads), which the old "all regs = same edge"
 *       round missed entirely.
 *   (2) large pseudo-random sweep (fixed seed → identical HV/jit streams),
 *       each register independently random-or-boundary (~1/4 boundary/half). */
#define NPRNG       20000     /* checksum: random cases per form */
#define NPRNG_SWEEP LIGHT_N   /* sweep: a few per form (full-state diff is slow) */


/* input flags: vary the arithmetic bits (so flag-consuming insns get coverage);
 * bit1 reserved-1, IF/TF/etc held 0 so they cancel.  High EFLAGS bits left 0 —
 * never folded (F_DEFINED). */
static void set_flags_random(void)
{
    g_in.flags = (unsigned long)((prng16() & (F_DEFINED | 0x0400u)) | 0x0002u);
}

/* boundary cross-product case: operand1 = edge i (AX), operand2 = edge j (all
 * other GPRs, so whichever the form reads gets edge j). */
static void set_inputs_cross(int i, int j)
{
    g_in.ax = g_bound32[i];
    g_in.bx = g_in.cx = g_in.dx = g_in.si = g_in.di = g_in.bp = g_bound32[j];
    set_flags_random();
}

static void seed_random(void)
{
    g_in.ax = rand_operand32(); g_in.bx = rand_operand32();
    g_in.cx = rand_operand32(); g_in.dx = rand_operand32();
    g_in.si = rand_operand32(); g_in.di = rand_operand32();
    g_in.bp = rand_operand32();
    set_flags_random();
}

/* phase-1 special schedule: the boundary cross-product flattened to a 1-D index
 * (r = i*NBOUND + j → row-major, identical order to the old nested loop).  NSPECIAL
 * bakes in the LIGHT policy: 0 skips this swap-blind edge pass in the diff sweep. */
#define NSPECIAL       (NBOUND * NBOUND)   /* checksum: boundary cross-product */
#define NSPECIAL_SWEEP 0                   /* sweep skips the swap-blind edge pass */
static void seed_special(int r) { set_inputs_cross(r / NBOUND, r % NBOUND); }

/* Fold the captured post-state into the running checksum: the 7 GPRs, the
 * defined-and-not-masked flag bits, and the fault vector (0xFF when no fault),
 * so "which cases fault" is part of the comparison. */
static unsigned long fold_out(unsigned long h, const test_t *t)
{
    h = fold(h, g_out.ax); h = fold(h, g_out.bx); h = fold(h, g_out.cx);
    h = fold(h, g_out.dx); h = fold(h, g_out.si); h = fold(h, g_out.di);
    h = fold(h, g_out.bp);
    h = fold(h, (unsigned long)(g_out.flags & F_DEFINED & ~t->undef));
    h = fold(h, (unsigned long)g_fault_vec);
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
/* undef-mask shorthands referenced by the generated table below.           */
#define MUL_UNDEF (F_SF | F_ZF | F_AF | F_PF)
#define SHF_UNDEF (F_AF | F_OF)   /* AF undef; OF undef for count != 1     */
#define DIV_UNDEF (F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF) /* all undef after DIV/IDIV */
#define AAA_UNDEF (F_OF | F_SF | F_ZF | F_PF)   /* AAA/AAS: only AF,CF defined */
#define AAM_UNDEF (F_OF | F_AF | F_CF)          /* AAM/AAD: only SF,ZF,PF defined */
#define DAA_UNDEF (F_OF)                        /* DAA/DAS: OF undefined */
#define BT_UNDEF  (F_OF | F_SF | F_AF | F_PF)   /* BT*: CF=bit, ZF kept, rest undef */
#define BSF_UNDEF (F_CF | F_OF | F_SF | F_AF | F_PF) /* BSF/BSR: only ZF defined */

/* TPL_BLOB[] + g_tests[] + NTESTS are emitted by tools/gen-testcpu.py — the
 * encoding authority (catalog owns the exact opcode bytes; nasm output is
 * asserted against the catalog at generation time).  Regenerate with:
 *   tools/gen-testcpu.py --class int                                        */
/* ★CS.D=1 드라이버(`pm/tcpuc32.c`)가 이 파일을 통째로 include 하며 표만 바꾼다
 *   (`--bits 32` 로 조립한 같은 카탈로그) — 엔진·시드·fold 는 한 벌이다. */
#ifndef TESTCPU_TABLE
#define TESTCPU_TABLE "testcpu_table.inc"
#endif
#include TESTCPU_TABLE

#include "testcpu_engine.h"   /* shared run_one / run_test / main */
