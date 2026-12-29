/*
 * tools/tests/tcpua32.c
 *
 * 32-bit addressing-mode (67-prefix ModRM/SIB) correctness exerciser — the
 * CLS_A32 arm of the TESTCPU oracle.  Same VM-vs-jit deterministic-checksum
 * principle, with two twists that make full 32-bit EA arithmetic verifiable
 * from a real-mode COM:
 *
 *  - UNREAL MODE: build_engine runs a one-time PE round-trip (lgdt; CR0.PE=1;
 *    load DS/ES with a flat 4GB descriptor and FS with a base-0xFFFFFFF0 one;
 *    PE=0; reload DS/ES with the real selector).  The CACHED 4GB limits
 *    survive the return to real mode (and the real-mode reload — descriptor-
 *    cache preservation is itself one of the verified behaviors), so 67-prefix
 *    accesses can reach a scratch window at linear 8MB.  FS keeps the shifted
 *    base (-16): the fs: form reads observably different bytes, unlike a
 *    same-base override in the tiny model.  CS/SS are never touched.
 *
 *  - INVERSE-SOLVED SEEDS: feeding wild 32-bit registers forward would make
 *    nearly every EA fault (real-mode limit) or scatter (unreal).  Instead the
 *    seed picks the TARGET EA inside the window and solves the form's base
 *    register backwards: base = target - index*scale - disp (mod 2^32).  The
 *    index is full-range random and the disp32 constants are wild, so the
 *    solved bases are arbitrary 32-bit values and the mod-2^32 add chain
 *    (wrap-around included) is exercised on every case — with zero spurious
 *    faults.  A 16-bit-truncation bug in the JIT's EA math lands the
 *    access kilometers away and diverges immediately.  Registers the form does
 *    NOT use are seeded wild, so a decode bug that picks the wrong register as
 *    base/index is loud, not masked.
 *
 * The checksum folds all GPRs (except ESP), the defined flags, the fault
 * vector, the LOW window (for the SS-default EBP form), and the HIGH window
 * (read back through an emitted a32-rep-movsd copier — 16-bit C can't address
 * 8MB).  #GP (vector 13) is hooked via TESTCPU_HOOK_GP: IRQ5 cannot fire under
 * irq_off+tsc_pause, and a limit mishap folds a vector instead of hanging.
 *
 * ★ g_a32m[] below is index-aligned with the generated catalog — see the
 *   ORDER CONTRACT note in tools/gen-testcpu.py (CLS_A32 section).
 */
#define TESTCPU_HOOK_GP        /* hook #GP too — IRQ5 moot under irq_off+tsc_pause */
#include "testcpu_common.h"    /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- frame: r[slot] = EAX..EDI by GPR slot number (slot 4 = ESP unused) ---- */
static struct { unsigned long r[8]; unsigned short flags; } g_in;
static struct { unsigned long r[8]; unsigned short flags; } g_out;

#define HI_LIN   0x00800000ul   /* high window: linear 8MB (32 bytes) */
#define HI_SZ    32
static unsigned char g_lo[96];          /* low window = g_lo[32..64) (EBP/SS form) */
static unsigned char g_shadow[HI_SZ];   /* staging (seed) / readback (fold) for HI */
static unsigned long g_dsbase;          /* DS linear base = seg<<4 (runtime) */

/* ---- per-form addressing meta (★ index-aligned with g_tests) -------------- */
#define NOSLOT 0xFF
#define W_HI   0    /* high window, DS-reachable (unreal) */
#define W_LO   1    /* low window in g_lo (SS-default EBP form) */
#define W_NONE 2    /* no solve (fixed EA, or live-stack read) */
typedef struct {
    unsigned char base, idx, scale, win, fs;
    unsigned long disp;
} a32m_t;
static const a32m_t g_a32m[] = {
    /* base  idx     scale win     fs  disp        — form */
    {  3,    NOSLOT, 1,    W_HI,   0,  0x00000000ul }, /* a32m_ebx       */
    {  3,    NOSLOT, 1,    W_HI,   0,  0x00000000ul }, /* a32m_ebx_st    */
    {  3,    NOSLOT, 1,    W_HI,   0,  0x00000000ul }, /* a32m_ebx32     */
    {  3,    NOSLOT, 1,    W_HI,   0,  0x00000000ul }, /* a32m_ebx32_st  */
    {  3,    NOSLOT, 1,    W_HI,   0,  0x00000000ul }, /* a32m_add       */
    {  3,    NOSLOT, 1,    W_HI,   0,  0x00000000ul }, /* a32m_add32     */
    {  1,    NOSLOT, 1,    W_HI,   0,  0x00000040ul }, /* a32m_ecx_d8    */
    {  7,    NOSLOT, 1,    W_HI,   0,  0x12345678ul }, /* a32m_edi_d32   */
    {  6,    NOSLOT, 1,    W_HI,   0,  0x00000000ul }, /* a32m_esi       */
    {  3,    6,      1,    W_HI,   0,  0x00000000ul }, /* a32m_bi        */
    {  3,    6,      2,    W_HI,   0,  0x00000000ul }, /* a32m_bi2       */
    {  1,    7,      4,    W_HI,   0,  0x00000000ul }, /* a32m_bi4       */
    {  2,    6,      8,    W_HI,   0,  0x00000000ul }, /* a32m_bi8       */
    {  3,    6,      4,    W_HI,   0,  0x00000040ul }, /* a32m_sib_d8    */
    {  3,    6,      2,    W_HI,   0,  0x12345678ul }, /* a32m_sib_d32   */
    {  NOSLOT, 6,    4,    W_HI,   0,  0x00800000ul }, /* a32m_idx       */
    {  3,    NOSLOT, 1,    W_HI,   0,  0x00000040ul }, /* a32m_noidx     */
    {  5,    NOSLOT, 1,    W_LO,   0,  0x00000040ul }, /* a32m_ebp_lo    */
    {  NOSLOT, NOSLOT, 1,  W_NONE, 0,  0x00000000ul }, /* a32m_esp       */
    {  5,    NOSLOT, 1,    W_HI,   0,  0x00000040ul }, /* a32m_ebp_ds    */
    {  5,    NOSLOT, 1,    W_HI,   0,  0x00000040ul }, /* a32m_ebp_sib   */
    {  3,    NOSLOT, 1,    W_HI,   1,  0x00000000ul }, /* a32m_fs        */
    {  NOSLOT, NOSLOT, 1,  W_NONE, 0,  0x00000000ul }, /* a32m_moffs_st  */
};

/* ---- GDT for the unreal round-trip ---------------------------------------- */
/* [1] flat data: base 0, limit 4GB (G=1), RW, accessed (A=1 — the jit's
 *     descriptor walk declines A=0, which would need a descriptor write).
 * [2] fs-shift:  base 0xFFFFFFF0 = linear -16, observable override shift. */
static const unsigned char k_gdt[24] = {
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0xFF,0xFF,0x00,0x00,0x00,0x93,0xCF,0x00,
    0xFF,0xFF,0xF0,0xFF,0xFF,0x93,0xCF,0xFF,
};
#define SEL_FLAT 0x08
#define SEL_FSSH 0x10
static unsigned char g_gdtr[6];

/* ---- emitted routines ------------------------------------------------------ */
static unsigned char g_unreal[48];          /* one-time PE round-trip */
static unsigned char g_hiwr[32], g_hird[32];/* shadow<->HI window copiers (a32 rep movsd) */

static unsigned char g_pro[80];   static int g_pro_len;
static unsigned char g_epi[96];   static int g_epi_len;
static unsigned char g_epi_light[96];  static int g_epi_light_len;  /* diff sweep: no flags store */

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
static void emit_off(unsigned char *b, int *n, void *p)
{
    unsigned off = (unsigned)p;
    emit(b, n, (unsigned char)(off & 0xFF));
    emit(b, n, (unsigned char)(off >> 8));
}
static void emit_dword(unsigned char *b, int *n, unsigned long v)
{
    emit(b, n, (unsigned char)(v & 0xFF));        emit(b, n, (unsigned char)((v >> 8) & 0xFF));
    emit(b, n, (unsigned char)((v >> 16) & 0xFF)); emit(b, n, (unsigned char)((v >> 24) & 0xFF));
}

/* Unreal round-trip.  CS/SS untouched; DS/ES end with the REAL selector (base
 * seg<<4) but the cached 4GB limit; FS keeps the PM selector + shifted base
 * (a real-mode FS reload would overwrite the shift, so it is NOT reloaded). */
static void build_unreal(void)
{
    int n = 0;
    g_gdtr[0] = 23; g_gdtr[1] = 0;
    *(unsigned long *)(g_gdtr + 2) = g_dsbase + (unsigned)(void *)k_gdt;

    emit(g_unreal, &n, 0x0F); emit(g_unreal, &n, 0x01); emit(g_unreal, &n, 0x16);
    emit_off(g_unreal, &n, g_gdtr);                                  /* lgdt [g_gdtr] */
    emit(g_unreal, &n, 0x0F); emit(g_unreal, &n, 0x20); emit(g_unreal, &n, 0xC0); /* mov eax,cr0 */
    emit(g_unreal, &n, 0x0C); emit(g_unreal, &n, 0x01);              /* or al,1 */
    emit(g_unreal, &n, 0x0F); emit(g_unreal, &n, 0x22); emit(g_unreal, &n, 0xC0); /* mov cr0,eax */
    emit(g_unreal, &n, 0xBB); emit(g_unreal, &n, SEL_FLAT); emit(g_unreal, &n, 0x00); /* mov bx,SEL_FLAT */
    emit(g_unreal, &n, 0x8E); emit(g_unreal, &n, 0xDB);              /* mov ds,bx */
    emit(g_unreal, &n, 0x8E); emit(g_unreal, &n, 0xC3);              /* mov es,bx */
    emit(g_unreal, &n, 0xBB); emit(g_unreal, &n, SEL_FSSH); emit(g_unreal, &n, 0x00); /* mov bx,SEL_FSSH */
    emit(g_unreal, &n, 0x8E); emit(g_unreal, &n, 0xE3);              /* mov fs,bx */
    emit(g_unreal, &n, 0x24); emit(g_unreal, &n, 0xFE);              /* and al,0xFE */
    emit(g_unreal, &n, 0x0F); emit(g_unreal, &n, 0x22); emit(g_unreal, &n, 0xC0); /* mov cr0,eax (PE=0) */
    emit(g_unreal, &n, 0x8C); emit(g_unreal, &n, 0xCB);              /* mov bx,cs */
    emit(g_unreal, &n, 0x8E); emit(g_unreal, &n, 0xDB);              /* mov ds,bx (limit stays 4GB) */
    emit(g_unreal, &n, 0x8E); emit(g_unreal, &n, 0xC3);              /* mov es,bx */
    emit(g_unreal, &n, 0xC3);                                        /* ret */
}

/* shadow <-> HI window copier: a32 rep movsd, 8 dwords (DS/ES unreal). */
static void build_copier(unsigned char *b, unsigned long src_ea, unsigned long dst_ea)
{
    int n = 0;
    emit(b, &n, 0x56); emit(b, &n, 0x57);                            /* push si; push di */
    emit(b, &n, 0x66); emit(b, &n, 0xBE); emit_dword(b, &n, src_ea); /* mov esi,src */
    emit(b, &n, 0x66); emit(b, &n, 0xBF); emit_dword(b, &n, dst_ea); /* mov edi,dst */
    emit(b, &n, 0x66); emit(b, &n, 0xB9); emit_dword(b, &n, HI_SZ / 4); /* mov ecx,8 */
    emit(b, &n, 0x67); emit(b, &n, 0xF3); emit(b, &n, 0x66); emit(b, &n, 0xA5); /* a32 rep movsd */
    emit(b, &n, 0x5F); emit(b, &n, 0x5E);                            /* pop di; pop si */
    emit(b, &n, 0xC3);                                               /* ret */
}

/* Epilogue: [pushf; pop [flags]] capture EAX..EDI (not ESP); pop di/si/bp; ret. */
static int build_epi(unsigned char *b, int with_flags)
{
    static const unsigned char st_modrm[8] = { 0, 0x0E, 0x16, 0x1E, 0, 0x2E, 0x36, 0x3E };
    int n = 0, k;
    if (with_flags) {
        emit(b, &n, 0x9C);                                           /* pushf */
        emit(b, &n, 0x8F); emit(b, &n, 0x06); emit_off(b, &n, &g_out.flags);
    }
    emit(b, &n, 0x66); emit(b, &n, 0xA3); emit_off(b, &n, &g_out.r[0]); /* mov [..],eax */
    for (k = 1; k < 8; k++) {
        if (k == 4) continue;                                        /* ESP: live stack */
        emit(b, &n, 0x66); emit(b, &n, 0x89); emit(b, &n, st_modrm[k]);
        emit_off(b, &n, &g_out.r[k]);
    }
    emit(b, &n, 0x5F); emit(b, &n, 0x5E); emit(b, &n, 0x5D);         /* pop di/si/bp */
    emit(b, &n, 0xC3);                                               /* ret */
    return n;
}

static void build_engine(void)
{
    static const unsigned char ld_modrm[8] = { 0, 0x0E, 0x16, 0x1E, 0, 0x2E, 0x36, 0x3E };
    int n = 0, k;

    g_dsbase = ((unsigned long)(unsigned)read_ds()) << 4;
    build_unreal();
    ((void (*)(void))(void *)g_unreal)();        /* enter unreal ONCE (persists: IRQs masked) */
    build_copier(g_hiwr, (unsigned long)(unsigned)g_shadow, HI_LIN - g_dsbase);
    build_copier(g_hird, HI_LIN - g_dsbase, (unsigned long)(unsigned)g_shadow);

    /* prologue: save bp/si/di; zero ESP's upper half (boot leftovers would send
     * the [esp] form's full-ESP EA past the 64K SS limit — #GP on the HV leg
     * only, since the jit doesn't model limits); load EAX..EDI; flags */
    emit(g_pro, &n, 0x55); emit(g_pro, &n, 0x56); emit(g_pro, &n, 0x57);
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x0F); emit(g_pro, &n, 0xB7);
    emit(g_pro, &n, 0xE4);                                           /* movzx esp,sp */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1); emit_off(g_pro, &n, &g_in.r[0]);
    for (k = 1; k < 8; k++) {
        if (k == 4) continue;
        emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x8B); emit(g_pro, &n, ld_modrm[k]);
        emit_off(g_pro, &n, &g_in.r[k]);
    }
    emit(g_pro, &n, 0xFF); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.flags);
    emit(g_pro, &n, 0x9D);                                           /* popf */
    g_pro_len = n;

    g_epi_len       = build_epi(g_epi,       1);
    g_epi_light_len = build_epi(g_epi_light, 0);
}

/* ---- per-instruction test --------------------------------------------------- */
#define NPRNG       20000     /* checksum: random cases per form */
#define NPRNG_SWEEP LIGHT_N   /* sweep: a few per form */

static unsigned long rand32(void)
{ return ((unsigned long)rand_operand() << 16) | rand_operand(); }

/* completed below by the generated table / shared engine includes; the seed
 * hooks reference them to locate the form under test (tentative decls). */
static const test_t g_tests[];
static const test_t *g_cur_test;

/* Inverse-solve the addressing registers for the form under test (g_cur_test).
 * Unused registers stay WILD so a wrong-register decode bug diverges loudly. */
static void seed_case(void)
{
    int fi = (int)(g_cur_test - g_tests);
    const a32m_t *m = &g_a32m[fi];
    unsigned long off, ea, sum;
    int k;
    for (k = 0; k < 8; k++) if (k != 4) g_in.r[k] = rand32();
    if (m->win != W_NONE) {
        if (m->base == NOSLOT)
            off = (unsigned long)(prng16() & 7) * m->scale;   /* scale-aligned (solvable) */
        else
            off = (unsigned long)(prng16() % 28);             /* any byte offset (unaligned too) */
        if (m->win == W_LO)
            ea = (unsigned long)(unsigned)&g_lo[32] + off;    /* EA(=offset); SS base = DS base */
        else if (m->fs)
            ea = HI_LIN + off + 16ul;                         /* FS base = -16 → EA shifted up */
        else
            ea = HI_LIN + off - g_dsbase;                     /* DS base = seg<<4 */
        sum = ea - m->disp;                                   /* base + idx*scale ≡ sum (mod 2^32) */
        if (m->base != NOSLOT && m->idx != NOSLOT) {
            g_in.r[m->base] = sum - g_in.r[m->idx] * (unsigned long)m->scale;
        } else if (m->base != NOSLOT) {
            g_in.r[m->base] = sum;
        } else {                                              /* index-only: divide, randomize top */
            unsigned long idx = sum;
            switch (m->scale) {
            case 2: idx = (sum >> 1) | ((unsigned long)(prng16() & 1) << 31); break;
            case 4: idx = (sum >> 2) | ((unsigned long)(prng16() & 3) << 30); break;
            case 8: idx = (sum >> 3) | ((unsigned long)(prng16() & 7) << 29); break;
            }
            g_in.r[m->idx] = idx;
        }
    }
    g_in.flags = (unsigned short)((prng16() & (F_DEFINED | 0x0400u)) | 0x0002u);
}

static void seed_windows_rand(void)
{
    int i;
    for (i = 32; i < 64; i += 4)   *(unsigned long *)(g_lo + i)     = rand32();
    for (i = 0; i < HI_SZ; i += 4) *(unsigned long *)(g_shadow + i) = rand32();
    ((void (*)(void))(void *)g_hiwr)();          /* staging → HI window */
}
static void seed_windows_val(unsigned short v)
{
    unsigned long d = ((unsigned long)v << 16) | v;
    int i;
    for (i = 32; i < 64; i += 4)   *(unsigned long *)(g_lo + i)     = d;
    for (i = 0; i < HI_SZ; i += 4) *(unsigned long *)(g_shadow + i) = d;
    ((void (*)(void))(void *)g_hiwr)();
}

static void seed_random(void)
{
    seed_case();
    seed_windows_rand();
}
/* boundary cross-product: data register = edge i, window memory = edge j
 * (the addressing registers stay inverse-solved — they are not free inputs). */
static void set_inputs_cross(int i, int j)
{
    seed_case();
    g_in.r[0] = ((unsigned long)g_bound[i] << 16) | g_bound[i];
    seed_windows_val(g_bound[j]);
}
#define NSPECIAL       (NBOUND * NBOUND)
#define NSPECIAL_SWEEP 0
static void seed_special(int r) { set_inputs_cross(r / NBOUND, r % NBOUND); }

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    int i;
    for (i = 0; i < 8; i++) if (i != 4) h = fold(h, g_out.r[i]);
    h = fold(h, (unsigned long)(g_out.flags & F_DEFINED & ~t->undef));
    h = fold(h, (unsigned long)g_fault_vec);
    for (i = 32; i < 64; i += 4)   h = fold(h, *(unsigned long *)(g_lo + i));
    ((void (*)(void))(void *)g_hird)();          /* HI window → shadow */
    for (i = 0; i < HI_SZ; i += 4) h = fold(h, *(unsigned long *)(g_shadow + i));
    return h;
}

/* ---- instruction templates (generated catalog) ------------------------- */
#include "testcpu_table_a32.inc"

#include "testcpu_engine.h"   /* shared run_one / run_test / main */
