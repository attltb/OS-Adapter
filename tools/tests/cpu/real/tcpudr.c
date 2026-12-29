/*
 * tools/tests/tcpudr.c
 *
 * Debug-register MOV exerciser — the CLS_DR arm of the TESTCPU oracle.  Verifies
 * MOV DR6/DR7 read-back masking (ih_mov_dr): a write forces the architecturally
 * reserved/fixed bits, so the value read back is NOT the value written.
 *
 * MOV DRn is privileged (CPL0) but valid in real mode (real mode runs at CPL0), so
 * this needs no PM stub — each form just writes a seeded value to the DR then reads
 * it straight back into EBX.  The marker-bounded full-snapshot sweep compares the
 * resulting DR register (the masking, since DR6/DR7 live in the captured hw_state)
 * AND the read-back EBX; the checksum folds EAX/EBX.
 *
 * Deferred to a separate harness (see DR0-3 below): MOV DR0-3 is still a passthrough
 * to the PHYSICAL debug registers on the HV leg (the VM does not yet intercept it into
 * the backend-neutral guest shadow), so an jit-vs-HV diff would compare jit's
 * shadow against the host's hardware DR — out of scope here.  Likewise the DR4/5
 * CR4.DE=1 #UD and the CPL>0/V86 #GP variants live in the pm/v86 scenario harnesses.
 *
 * SAFETY: DR7's breakpoint-enable bits (L0..G3/LE/GE = bits 0-9) and GD (bit 13) are
 * seeded 0, so no hardware breakpoint arms and the read-back MOV DR raises no #DB.
 * Only the masking of the R/W/LEN fields + reserved bits is exercised.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- SMC inputs / outputs ---------------------------------------------- */
static struct { unsigned long eax, ebx; } g_in;
static struct { unsigned long eax, ebx; } g_out;

/* ---- self-modifying executor (engine.h fills pro/epi) ------------------ */
static unsigned char g_pro[16];       static int g_pro_len;
static unsigned char g_epi[16];       static int g_epi_len;
static unsigned char g_epi_light[16]; static int g_epi_light_len;

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
static void emit_off(unsigned char *b, int *n, void *p)
{ unsigned o = (unsigned)p; emit(b, n, (unsigned char)(o & 0xFF)); emit(b, n, (unsigned char)(o >> 8)); }

/* capture EAX/EBX (32-bit) — MOV DR touches no flags, so the light (sweep) epilogue
 * is identical to the full one (nothing to strip). */
static int build_epi_dr(unsigned char *b)
{
    int n = 0;
    emit(b, &n, 0x66); emit(b, &n, 0xA3); emit_off(b, &n, &g_out.eax);                 /* mov [g_out.eax],eax */
    emit(b, &n, 0x66); emit(b, &n, 0x89); emit(b, &n, 0x1E); emit_off(b, &n, &g_out.ebx); /* mov [g_out.ebx],ebx */
    emit(b, &n, 0xC3);                                                                 /* ret */
    return n;
}

void build_engine(void)
{
    int n = 0;
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1); emit_off(g_pro, &n, &g_in.eax);                 /* mov eax,[g_in.eax] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x1E); emit_off(g_pro, &n, &g_in.ebx); /* mov ebx,[g_in.ebx] */
    g_pro_len = n;
    g_epi_len       = build_epi_dr(g_epi);
    g_epi_light_len = build_epi_dr(g_epi_light);
}

/* ---- seeding ----------------------------------------------------------- */
static const test_t *g_cur_test;   /* tentative — engine.h also declares it */
static unsigned long rand_operand32(void) { return ((unsigned long)rand_operand() << 16) | rand_operand(); }

static int form_is_dr7(void) { return g_cur_test->tag[2] == '7'; }   /* "dr7_rt" */

/* DR7 only: clear the breakpoint-enable bits (L0..G3,LE,GE = bits 0-9) and GD (bit 13)
 * so the write arms no hardware breakpoint and the read-back MOV DR takes no #DB.  The
 * reserved bits (11/12/14/15) are NOT masked here — DR7 bit 11 is implementation-defined
 * (Bochs keeps it, the AMD silicon clears it), exactly the kind of don't-care the
 * markverify no-undefined mode forces jit to compute HV-identically, so the input
 * varies it and the comparison stays honest (no test-side masking → no derived
 * false-positives). */
static unsigned long dr_seed(unsigned long v)
{ return form_is_dr7() ? (v & ~0x000023FFul) : v; }

#define NSPECIAL       NBOUND
#define NPRNG          2000
#define NSPECIAL_SWEEP NBOUND
#define NPRNG_SWEEP    LIGHT_N

static void seed_special(int r)
{ g_in.eax = dr_seed(((unsigned long)g_bound[r] << 16) | g_bound[r]); g_in.ebx = 0; }
static void seed_random(void)
{ g_in.eax = dr_seed(rand_operand32()); g_in.ebx = 0; }

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    (void)t;
    h = fold(h, g_out.eax);
    h = fold(h, g_out.ebx);
    return h;
}

/* ---- form table -------------------------------------------------------- */
static const unsigned char t_dr6[] = { 0x0F, 0x23, 0xF0, 0x0F, 0x21, 0xF3 };  /* mov dr6,eax ; mov ebx,dr6 */
static const unsigned char t_dr7[] = { 0x0F, 0x23, 0xF8, 0x0F, 0x21, 0xFB };  /* mov dr7,eax ; mov ebx,dr7 */
static const test_t g_tests[] = {
    { "dr6_rt", t_dr6, 6, 0, 0, 0, 0 },
    { "dr7_rt", t_dr7, 6, 0, 0, 0, 0 },
};
#define NTESTS (int)(sizeof(g_tests) / sizeof(g_tests[0]))

#include "testcpu_engine.h"   /* shared run_one / run_test / main (PIC mask + 0xE9 markers) */
