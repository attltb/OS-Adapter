/*
 * tools/tests/tcpustr.c
 *
 * String-operation correctness exerciser — the CLS_STR arm of the TESTCPU
 * oracle (DESIGN-TESTCPU-ORACLE §4 item 2, string ops).  Same VM-vs-jit deterministic-checksum
 * principle; the engine sets up the implicit string operands: ESI/EDI anchored
 * MID-region inside g_scratch (DS=ES=our segment in tiny model; upper halves
 * zeroed for the 67-prefix forms), ECX = a small REP count (directed 0/1/8 +
 * random 1..8), EAX = the data element, and the input FLAGS — including DF —
 * come from the PRNG sweep (popf, no forced CLD), so both forward and DF=1
 * BACKWARD movement are exercised and stay inside the regions.  FS is set to
 * DS-1 (base 16 bytes lower) so the fs:-override forms observably change the
 * bytes read.  The checksum folds EAX, the post-op SI/DI/CX, the defined
 * flags, the fault vector, and the scratch window — so MOVS/STOS copies, LODS
 * loads, CMPS/SCAS comparisons and REP termination are all captured.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- frame + scratch ---------------------------------------------------- */
/* EAX is 32-bit so the dword string ops (STOSD/LODSD/SCASD) are deterministic. */
static struct { unsigned long eax; unsigned short cx, flags; } g_in;
static struct { unsigned long eax; unsigned short si, di, cx, flags; } g_out;

/* Regions hold the worst-case span on BOTH sides of the anchor: count ≤ 8
 * dword elements = 32 bytes forward [anchor, anchor+32) and backward
 * [anchor-28, anchor+4).  SRC region [32,96) anchor 64; DST region [96,160)
 * anchor 128.  The fs: override shifts SRC reads down 16 more (backward
 * worst case scratch[20] — below the fold window but inside g_scratch and
 * never written, so deterministically zero).  Writes (MOVS/STOS dest, ES:DI
 * only — not overridable) always land in [96,160) ⊂ window. */
#define SRC_OFF 64
#define DST_OFF 128
#define WIN_LO  32
#define WIN_HI  160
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

/* Epilogue: [pushf] mov [g_out.eax/si/di/cx],regs [pop word [g_out.flags]] pop di/si/bp; ret.
 * with_flags=0 (g_epi_light, diff sweep) omits the pushf + flags store → flags stay in
 * the live RFLAGS, no pushed-flags image in memory. */
static int build_epi(unsigned char *b, int with_flags)
{
    int n = 0;
    if (with_flags) emit(b, &n, 0x9C);                                          /* pushf */
    emit(b, &n, 0x66); emit(b, &n, 0xA3); emit_off(b, &n, &g_out.eax);          /* mov [..],eax */
    emit(b, &n, 0x89); emit(b, &n, 0x36); emit_off(b, &n, &g_out.si);           /* mov [..],si */
    emit(b, &n, 0x89); emit(b, &n, 0x3E); emit_off(b, &n, &g_out.di);           /* mov [..],di */
    emit(b, &n, 0x89); emit(b, &n, 0x0E); emit_off(b, &n, &g_out.cx);           /* mov [..],cx */
    if (with_flags) { emit(b, &n, 0x8F); emit(b, &n, 0x06); emit_off(b, &n, &g_out.flags); }  /* pop [flags] */
    emit(b, &n, 0x5F); emit(b, &n, 0x5E); emit(b, &n, 0x5D);                    /* pop di/si/bp */
    emit(b, &n, 0xC3);                                                          /* ret */
    return n;
}

#ifndef TESTCPU_FS_LOAD
#define TESTCPU_FS_LOAD(b, pn) do {                                                  \
        emit((b), (pn), 0x8C); emit((b), (pn), 0xD8);                 /* mov ax,ds */ \
        emit((b), (pn), 0x48);                                        /* dec ax    */ \
        emit((b), (pn), 0x8E); emit((b), (pn), 0xE0);                 /* mov fs,ax */ \
    } while (0)
#endif

static void build_engine(void)
{
    unsigned src = (unsigned)(void *)g_scratch + SRC_OFF;
    unsigned dst = (unsigned)(void *)g_scratch + DST_OFF;
    int n = 0;
    emit(g_pro, &n, 0x55); emit(g_pro, &n, 0x56); emit(g_pro, &n, 0x57); /* push bp/si/di */
    /* FS = DS-1: base 16 bytes below DS so the fs: source-override forms read
     * observably different bytes (tiny model DS=ES=CS makes a same-base
     * override invisible).  Before the EAX load — clobbers AX. */
    /* ★«DS-1» 은 리얼모드 산수다 — PM 드라이버(`pm/tcpuc32s.c`)는 같은 뜻(베이스 16 아래)의
     * 서술자 선택자를 대신 싣는다 (TESTCPU_FS_LOAD).  0x10-1 = 0x0F 는 LDT 선택자라 #GP. */
    TESTCPU_FS_LOAD(g_pro, &n);
    /* Full 32-bit ESI/EDI/ECX loads (upper halves ZERO) — the 67-prefix forms
     * address with the full registers, and a stale upper half would walk the
     * access out of the segment (and make a32 REP run wild on ECX). */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x31); emit(g_pro, &n, 0xC9); /* xor ecx,ecx */
    emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x0E); emit_off(g_pro, &n, &g_in.cx); /* mov cx,[g_in.cx] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xBE);                       /* mov esi, imm32 */
    emit_imm16(g_pro, &n, src); emit_imm16(g_pro, &n, 0);
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xBF);                       /* mov edi, imm32 */
    emit_imm16(g_pro, &n, dst); emit_imm16(g_pro, &n, 0);
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1); emit_off(g_pro, &n, &g_in.eax); /* mov eax,[g_in.eax] */
    /* Input flags LAST — includes a swept DF (no forced CLD: backward is a
     * verification target).  The executor CLDs after each case for the C
     * harness ([[testcpu_engine.h]] run_one/run_one_diff). */
    emit(g_pro, &n, 0xFF); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.flags); /* push [flags] */
    emit(g_pro, &n, 0x9D);                                             /* popf */
    g_pro_len = n;

    g_epi_len       = build_epi(g_epi,       1);    /* checksum: capture flags */
    g_epi_light_len = build_epi(g_epi_light, 0);    /* diff sweep: flags in RFLAGS */
}


/* ---- per-instruction test ---------------------------------------------- */
#define NPRNG       20000     /* checksum: random cases per form */
#define NPRNG_SWEEP LIGHT_N   /* sweep: a few per form (full-state diff is slow) */


static void seed_scratch_val(unsigned short v)
{
    unsigned long d = ((unsigned long)v << 16) | v;
    int i;
    for (i = WIN_LO; i < WIN_HI; i += 4) *(unsigned long *)(g_scratch + i) = d;
}
static void seed_scratch_rand(void)
{
    int i;
    for (i = WIN_LO; i < WIN_HI; i += 4)
        *(unsigned long *)(g_scratch + i) =
            ((unsigned long)rand_operand() << 16) | rand_operand();
}
/* Input flags sweep DF (0x0400) too — with no CLD in the prologue this is
 * live: ~half the random cases run BACKWARD. */
static void set_flags_random(void)
{
    g_in.flags = (unsigned short)((prng16() & (F_DEFINED | 0x0400u)) | 0x0002u);
}
/* REP count 1..8 (regions hold the span on both sides of the anchor). */
static void set_count(void) { g_in.cx = (unsigned short)(1 + (prng16() & 7)); }

static void set_inputs_cross(int i, int j)
{
    g_in.eax = g_bound[i];         /* element under test (STOS/SCAS/LODS)     */
    seed_scratch_val(g_bound[j]);  /* source/dest memory                       */
    set_count();
    set_flags_random();
}
static void seed_random(void)
{
    g_in.eax = ((unsigned long)rand_operand() << 16) | rand_operand();
    seed_scratch_rand();
    set_count();
    set_flags_random();
}

/* Directed edge cases prepended to BOTH schedules — the random sweep makes
 * DF=1 and mid counts overwhelmingly likely over 20k checksum cases, but the
 * sweep mode runs only LIGHT_N randoms, so the cases that MUST appear are
 * pinned: REP (E)CX=0 (no-op early exit, both directions) and DF=1 backward
 * with min/max counts. */
#define NDIRECT 4
static void seed_direct(int r)
{
    g_in.eax = ((unsigned long)rand_operand() << 16) | rand_operand();
    seed_scratch_rand();
    g_in.cx  = (unsigned short)((r <= 1) ? 0 : (r == 2) ? 1 : 8);
    g_in.flags = (unsigned short)((prng16() & F_DEFINED) | 0x0002u
                                  | ((r == 0) ? 0 : 0x0400u));   /* r>0: DF=1 */
}

/* special schedule: NDIRECT directed cases, then the boundary cross-product
 * flattened to a 1-D index (row-major).  Sweep runs only the directed ones. */
#define NSPECIAL       (NDIRECT + NBOUND * NBOUND)
#define NSPECIAL_SWEEP NDIRECT
static void seed_special(int r)
{
    if (r < NDIRECT) { seed_direct(r); return; }
    r -= NDIRECT;
    set_inputs_cross(r / NBOUND, r % NBOUND);
}

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    /* Fold the SI/DI ADVANCE (delta from the region base), not the absolute
     * pointer — so the checksum is independent of where g_scratch lands in the
     * binary (the advance is the architecturally meaningful value anyway). */
    unsigned short sb = (unsigned short)((unsigned)(void *)g_scratch + SRC_OFF);
    unsigned short db = (unsigned short)((unsigned)(void *)g_scratch + DST_OFF);
    int i;
    h = fold(h, g_out.eax);
    h = fold(h, (unsigned short)(g_out.si - sb));
    h = fold(h, (unsigned short)(g_out.di - db));
    h = fold(h, g_out.cx);
    h = fold(h, (unsigned long)(g_out.flags & F_DEFINED & ~t->undef));
    h = fold(h, (unsigned long)g_fault_vec);
    for (i = WIN_LO; i < WIN_HI; i += 4) h = fold(h, *(unsigned long *)(g_scratch + i));
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
#ifndef TESTCPU_TABLE                 /* ★CS.D=1 래퍼(pm/tcpuc32*.c)가 `--bits 32` 표로 바꿔 include 한다 */
#define TESTCPU_TABLE "testcpu_table_str.inc"
#endif
#include TESTCPU_TABLE

#include "testcpu_engine.h"   /* shared run_one / run_test / main */
