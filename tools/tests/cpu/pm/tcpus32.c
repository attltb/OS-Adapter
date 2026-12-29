/*
 * tools/tests/tcpus32.c
 *
 * 32-bit-STACK exerciser — the CLS_STK32 arm of the TESTCPU oracle.  This is the
 * axis-8 (stack B-bit) leg: it re-runs stack ops on a 32-bit stack (SS.B=1), the
 * orthogonal dimension the SS.B=0 stk class (real mode) can never reach.
 *   - ENTER/LEAVE: ih_enter's mixed case ssz32=1, wo=2 (ESP-wide running pointer,
 *     16-bit push/BP) — the actual Doom DOS4GW prologue `enter 0,0` @80:ba4 the
 *     6fb3487 fix targeted, the OPPOSITE mix from the stk class's enter32/leave32.
 *   - axis-8 ① (s32_push_r*, s32_pop_r*, pusha/popa, push_i*): the pure GPR and
 *     immediate push/pop path on SS.B=1 — ih_push / ih_pop / ih_pusha / ih_popa taking the
 *     ssz32=1 branch (spmask=0xFFFFFFFF, full-ESP running pointer + writeback).
 *     No flags/seg-load/mem-operand, so the generic register+window seed drives
 *     them; the flat B=1 SS (base 0, ESP=LINEAR scratch top) makes a 16-bit-vs-
 *     32-bit-SS confusion divergent (wrong ESP → wrong linear stack address).
 *
 * Real mode can't set SS.B=1, so this COM enters PM16 (like tcpupm16.c).  The C
 * run loop keeps SS = a base=COMseg<<4 data16 (sel 0x10) so [BP] locals work.
 * Only the spliced form runs on SS = a FLAT base-0, 4 GB, B=1 data32 (sel 0x18):
 * the codebuf prologue switches SS and loads ESP = the LINEAR address of the
 * scratch top, so ESP/EBP carry real upper bits (the 32-bit-ness ih_enter's
 * spmask must honor — a base=COMseg stack would keep ESP<64K and make ssz32=1
 * indistinguishable from ssz32=0).  The form's stack writes (flat SS:ESP linear)
 * and the C seeding/capture (DS:&g_stack, same linear) hit the same bytes.
 * EBP is seeded into the scratch window so LEAVE/display reads stay mapped (a
 * 16-op ENTER preserves EBP[31:16], so the input upper must match the stack
 * region — exactly Doom's flat-stack invariant).
 *
 * Capture = the tcpustk.c engine (32-bit GPR frame + SP advance + window).
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* mov ax,fs as raw bytes — wcc -0 (8086 codegen) rejects 386 segment registers
 * in its inline asm; the CPU runs it fine.  Folded so POP FS's loaded selector
 * reaches the checksum (axis-8 ②). */
extern unsigned short read_fs(void);
#pragma aux read_fs = 0x8C 0xE0 value [ax];

static int streq(const char *a, const char *b)
{ while (*a && *a == *b) { a++; b++; } return *a == *b; }

/* ---- descriptor tables ------------------------------------------------- */
static unsigned char  g_gdt[8 * 8];        /* null, code16, data16, data32-flat */
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;           /* COMseg<<4 */
static unsigned long  g_scr_lin;           /* linear addr of g_stack            */

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0] = (unsigned char)(limit & 0xFF);          d[1] = (unsigned char)((limit >> 8) & 0xFF);
    d[2] = (unsigned char)(base & 0xFF);           d[3] = (unsigned char)((base >> 8) & 0xFF);
    d[4] = (unsigned char)((base >> 16) & 0xFF);   d[5] = access;
    d[6] = (unsigned char)((flags & 0xF0) | ((limit >> 16) & 0x0F));
    d[7] = (unsigned char)((base >> 24) & 0xFF);
}
static void set_gate(unsigned char *g, unsigned short off, unsigned short sel, unsigned char type)
{
    g[0] = (unsigned char)(off & 0xFF);  g[1] = (unsigned char)(off >> 8);
    g[2] = (unsigned char)(sel & 0xFF);  g[3] = (unsigned char)(sel >> 8);
    g[4] = 0; g[5] = type; g[6] = 0; g[7] = 0;
}
static void put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{
    p[0] = (unsigned char)(limit & 0xFF);           p[1] = (unsigned char)(limit >> 8);
    p[2] = (unsigned char)(linbase & 0xFF);         p[3] = (unsigned char)((linbase >> 8) & 0xFF);
    p[4] = (unsigned char)((linbase >> 16) & 0xFF); p[5] = (unsigned char)((linbase >> 24) & 0xFF);
}
static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }
static void w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }

/* ---- PM-entry SMC stub: real -> PM16 (SS=0x10) -> run_suite() -> real --- */
/* ★실모드 IDTR 복원.  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리키면 첫 IRQ 가 PM 게이트 바이트를 IVT 로 읽는다 (HV 골든 레그 DELIVERY_EV/EMULATION 내부 오류 —
 *   타이밍에 따라 간헐적).  tcpupmi 와 같은 복원 — limit 0x3FF, base 0. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
static const unsigned char g_stub_tmpl[] = {
    0xFA,                               /*  0: cli                            */
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [g_gdtr]      patch @4    */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [g_idtr]      patch @9    */
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,  /* 11: cr0.PE=1          */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20     */
    /* pm_entry @24: */
    0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,  /* 24: ds/es/ss=0x10 */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34   */
    0xFF, 0xD0,                         /* 36: call ax                        */
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0,  /* 38: cr0.PE=0          */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 46: jmp seg:real  off@47 seg@49    */
    /* real_entry @51: */
    0x8C, 0xC8, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,  /* 51: ds/es/ss=cs       */
    0x0F, 0x01, 0x1E, 0x44, 0x44,       /* 59: lidt [g_idtr_real] patch @62 */
    0xFB, 0xC3,                         /* 64: sti ; ret                      */
    0xF4,                               /* 66: hlt  (IDT catch-all)           */
};
static unsigned char g_stub[96];

/* ---- 32-bit data frame + scratch stack (tcpustk.c engine) -------------- */
static struct { unsigned long eax, ebx, ecx, edx, esi, edi, ebp;
                unsigned short flags; } g_in;
static struct { unsigned long eax, ebx, ecx, edx, esi, edi, ebp;
                unsigned short sp, flags; } g_out;

#define STACK_TOP 128
#define WIN_LO    96
#define WIN_HI    160
static unsigned char  g_stack[256];
static unsigned short g_saved_sp;
static unsigned long  g_results[32];   /* ≥ NTESTS (axis-8 ① grew stk32 to 13) */

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_codebuf[112];
static unsigned char g_pro[96];   static int g_pro_len;
static unsigned char g_epi[96];   static int g_epi_len;
static unsigned char g_epi_light[96]; static int g_epi_light_len;

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
static void emit_off(unsigned char *b, int *n, void *p)
{ unsigned o = (unsigned)p; emit(b, n, (unsigned char)(o & 0xFF)); emit(b, n, (unsigned char)(o >> 8)); }
static void emit66_off(unsigned char *b, int *n, unsigned char op0, unsigned char op1, void *p)
{ emit(b, n, 0x66); emit(b, n, op0); emit(b, n, op1); emit_off(b, n, p); }

static int build_epi(unsigned char *b, int with_flags)
{
    int n = 0;
    if (with_flags) { emit(b, &n, 0x9C); emit(b, &n, 0x8F); emit(b, &n, 0x06); emit_off(b, &n, &g_out.flags); }
    emit(b, &n, 0x66); emit(b, &n, 0xA3); emit_off(b, &n, &g_out.eax);
    emit66_off(b, &n, 0x89, 0x1E, &g_out.ebx);
    emit66_off(b, &n, 0x89, 0x0E, &g_out.ecx);
    emit66_off(b, &n, 0x89, 0x16, &g_out.edx);
    emit66_off(b, &n, 0x89, 0x36, &g_out.esi);
    emit66_off(b, &n, 0x89, 0x3E, &g_out.edi);
    emit66_off(b, &n, 0x89, 0x2E, &g_out.ebp);
    emit(b, &n, 0x89); emit(b, &n, 0x26); emit_off(b, &n, &g_out.sp);   /* mov [out.sp],sp (low16 of form ESP) */
    emit(b, &n, 0xB8); emit(b, &n, 0x10); emit(b, &n, 0x00);            /* mov ax,0x10 */
    emit(b, &n, 0x8E); emit(b, &n, 0xD0);                              /* mov ss,ax (restore C stack seg) */
    emit(b, &n, 0x8B); emit(b, &n, 0x26); emit_off(b, &n, &g_saved_sp); /* mov sp,[saved] */
    emit(b, &n, 0x5F); emit(b, &n, 0x5E); emit(b, &n, 0x5D);            /* pop di/si/bp */
    emit(b, &n, 0xC3);
    return n;
}
static void build_engine(void)
{
    unsigned long lin_top = g_scr_lin + STACK_TOP;
    int n = 0;
    emit(g_pro, &n, 0x55); emit(g_pro, &n, 0x56); emit(g_pro, &n, 0x57);            /* push bp/si/di */
    emit(g_pro, &n, 0x89); emit(g_pro, &n, 0x26); emit_off(g_pro, &n, &g_saved_sp); /* mov [saved],sp */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1); emit_off(g_pro, &n, &g_in.eax);   /* mov eax,[..] */
    emit66_off(g_pro, &n, 0x8B, 0x1E, &g_in.ebx);
    emit66_off(g_pro, &n, 0x8B, 0x0E, &g_in.ecx);
    emit66_off(g_pro, &n, 0x8B, 0x16, &g_in.edx);
    emit66_off(g_pro, &n, 0x8B, 0x36, &g_in.esi);
    emit66_off(g_pro, &n, 0x8B, 0x3E, &g_in.edi);
    emit66_off(g_pro, &n, 0x8B, 0x2E, &g_in.ebp);
    emit(g_pro, &n, 0xFF); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.flags); /* push [flags] */
    emit(g_pro, &n, 0x9D);                                                          /* popf */
    emit(g_pro, &n, 0xB8); emit(g_pro, &n, 0x18); emit(g_pro, &n, 0x00);            /* mov ax,0x18 */
    emit(g_pro, &n, 0x8E); emit(g_pro, &n, 0xD0);                                  /* mov ss,ax (flat B=1) */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xBC); w32(&g_pro[n], lin_top); n += 4; /* mov esp,lin_top */
    g_pro_len = n;
    g_epi_len       = build_epi(g_epi,       1);
    g_epi_light_len = build_epi(g_epi_light, 0);
}

static const unsigned char *g_epi_cur; static int g_epi_cur_len;
static void run_one(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++)     g_codebuf[n++] = g_pro[i];
    for (i = 0; i < tlen; i++)          g_codebuf[n++] = tmpl[i];
    for (i = 0; i < g_epi_cur_len; i++) g_codebuf[n++] = g_epi_cur[i];
    ((void (*)(void))(void *)g_codebuf)();
}

/* ---- seeding ----------------------------------------------------------- */
static const test_t g_tests[];
static const test_t *g_cur_test;
static unsigned long rand_operand32(void) { return ((unsigned long)rand_operand() << 16) | rand_operand(); }

/* EBP must be a LINEAR pointer into the scratch window: a 16-op ENTER keeps
 * EBP[31:16], so its upper half must equal the stack region's for LEAVE / the
 * display reads to stay mapped — exactly Doom's flat-stack invariant. */
static void seed_ebp_in_window(void)
{ g_in.ebp = g_scr_lin + (unsigned long)(WIN_HI - 16) + (unsigned long)(prng16() & 6u); }

static void seed_scratch_val(unsigned short v)
{ unsigned long d = ((unsigned long)v << 16) | v; int i; for (i = WIN_LO; i < WIN_HI; i += 4) *(unsigned long *)(g_stack + i) = d; }
static void seed_scratch_rand(void)
{ int i; for (i = WIN_LO; i < WIN_HI; i += 4) *(unsigned long *)(g_stack + i) = ((unsigned long)rand_operand() << 16) | rand_operand(); }
static void set_flags_and_mask_seed(void)
{ g_in.flags = (unsigned short)((prng16() & (F_DEFINED | 0x0400u)) | 0x0002u); }

/* Per-form seed fix-ups for the word the form POPs off the 32-bit stack top
 * (ESP=lin_top → g_stack[STACK_TOP]) — run LAST, after the generic window seed.
 * Axis-8 ②, the distinct ssz32 helpers ① never reached:
 *  - popf/popfd (do_popf): the flags image loaded.  IF/TF/IOPL/NT are masked
 *    OFF — this harness (unlike the shared stk engine) does NOT PIC-mask IRQs
 *    and runs at CPL0, so a popped IF=1 would enable delivery mid-form and a
 *    popped IOPL is folded noise.  Only the arithmetic flags + DF vary, so the
 *    form verifies do_popf's ssz32 ESP-wide stack READ + writeback, not the
 *    flag-restore mask (tcpuflag's job).
 *  - pop_fs/pop_fs32 (ih_pop_seg): a VALID selector (0x10 = the data16 GDT
 *    slot) so the PM descriptor load succeeds — the point is the opw-wide SP
 *    consumption on a 32-bit stack (the Doom push ds;pop es case × B-bit), not
 *    the descriptor walk (tcpupop/tcpusegu). */
static void fix_form_seed(void)
{
    const char *tg = g_cur_test->tag;
    if (streq(tg, "s32_popf") || streq(tg, "s32_popfd"))
        *(unsigned long *)(g_stack + STACK_TOP) =
            (unsigned long)((prng16() & (F_DEFINED | 0x0400u)) | 0x0002u);
    else if (streq(tg, "s32_pop_fs") || streq(tg, "s32_pop_fs32"))
        *(unsigned long *)(g_stack + STACK_TOP) = 0x00000010UL;
}
static void set_inputs_cross(int i, int j)
{
    unsigned long v = g_bound[i];
    g_in.eax = g_in.ebx = g_in.ecx = g_in.edx = g_in.esi = g_in.edi = v;
    seed_scratch_val(g_bound[j]); set_flags_and_mask_seed(); seed_ebp_in_window(); fix_form_seed();
}
static void seed_random(void)
{
    g_in.eax = rand_operand32(); g_in.ebx = rand_operand32(); g_in.ecx = rand_operand32();
    g_in.edx = rand_operand32(); g_in.esi = rand_operand32(); g_in.edi = rand_operand32();
    seed_scratch_rand(); set_flags_and_mask_seed(); seed_ebp_in_window(); fix_form_seed();
}
#define NSPECIAL (NBOUND * NBOUND)
#define NPRNG    20000
static void seed_special(int r) { set_inputs_cross(r / NBOUND, r % NBOUND); }

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    unsigned short top = (unsigned short)((g_scr_lin + STACK_TOP) & 0xFFFFu);
    int i;
    h = fold(h, g_out.eax); h = fold(h, g_out.ebx); h = fold(h, g_out.ecx);
    h = fold(h, g_out.edx); h = fold(h, g_out.esi); h = fold(h, g_out.edi);
    h = fold(h, g_out.ebp);
    h = fold(h, (unsigned short)(g_out.sp - top));     /* SP advance (layout-independent) */
    h = fold(h, (unsigned long)(g_out.flags & F_DEFINED & ~t->undef));
    h = fold(h, (unsigned long)read_fs());             /* POP FS's loaded selector (axis-8 ②) */
    for (i = WIN_LO; i < WIN_HI; i += 4) h = fold(h, *(unsigned long *)(g_stack + i));
    return h;
}

/* ---- per-form drivers (run in PM16) ------------------------------------ */
static unsigned g_count;
static unsigned long compute_cksum(const test_t *t)
{
    unsigned long h = 0x811c9dc5UL; int r; unsigned i;
    g_cur_test = t; g_epi_cur = g_epi; g_epi_cur_len = g_epi_len;
    for (r = 0; r < NSPECIAL; r++) { seed_special(r); run_one(t->tmpl, t->tlen); h = fold_out(h, t); }
    for (i = 0; i < NPRNG;    i++) { seed_random();   run_one(t->tmpl, t->tlen); h = fold_out(h, t); }
    return h;
}
/* SWEEP: E6 E9 (OUT 0xE9,AL) START/END markers carried in the codebuf around JUST the
 * template (body-bounding — see testcpu_engine.h / project_codepatch_bp_diff_methodology),
 * so the host's marker-bounded differential snapshots the instruction-under-test alone.
 * The immediate-port OUT preserves every register/flag (no AX/DX setup), so it sits
 * between the SS/ESP-setup prologue and the template.  ENTER/LEAVE don't fault here, so a
 * single post-template END suffices.  Uses the light epilogue (regs to g_out, flags left
 * live) and the new zero-tolerance full-snapshot compare needs no undef mask. */
static void run_one_diff(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++)       g_codebuf[n++] = g_pro[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* START marker */
    for (i = 0; i < tlen; i++)            g_codebuf[n++] = tmpl[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* END marker */
    for (i = 0; i < g_epi_light_len; i++) g_codebuf[n++] = g_epi_light[i];
    ((void (*)(void))(void *)g_codebuf)();
}

static void compute_sweep(const test_t *t)
{
    unsigned i, n = g_count ? g_count : LIGHT_N;
    g_cur_test = t;
    for (i = 0; i < n; i++) {
        seed_random();
        run_one_diff(t->tmpl, t->tlen);
    }
}

#include "testcpu_table_stk32.inc"

static unsigned g_sweep;
void run_suite(void)
{
    int i;
    g_rng = 0x12345678UL;
    for (i = 0; i < NTESTS; i++) {
        if (g_sweep) compute_sweep(&g_tests[i]);
        else         g_results[i] = compute_cksum(&g_tests[i]);
    }
}

/* ---- table / stub builders (real mode) --------------------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    g_scr_lin = g_linbase + (unsigned long)(unsigned)(void *)g_stack;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul,   0x9A, 0x00);  /* code16          sel 0x08 */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul,   0x92, 0x00);  /* data16 (C/DS/ES/SS) 0x10 */
    set_desc(&g_gdt[24], 0ul,       0xFFFFFul,  0x92, 0xC0);  /* data32 FLAT B=1 G=1  0x18 */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}
extern void run_suite(void);
static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)g_stub;
    unsigned short hlt_off;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  (unsigned)(void *)g_gdtr);
    w16(&g_stub[9],  (unsigned)(void *)g_idtr);
    w16(&g_stub[20], base + 24);
    w16(&g_stub[34], (unsigned)(void *)run_suite);
    w16(&g_stub[47], base + 51);
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], (unsigned)(const void *)g_idtr_real);
    hlt_off = (unsigned short)(base + 66);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], hlt_off, 0x08, 0x8E);
}

void main(void)
{
    int i;
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    build_tables();
    build_engine();
    build_stub();
    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(g_sweep ? " sweep" : " prng="); if (!g_sweep) e9hex(NPRNG, 4); e9c('\n');
    ((void (*)(void))(void *)g_stub)();
    if (!g_sweep) {
        for (i = 0; i < NTESTS; i++) {
            e9s("[testcpu] "); e9s(g_tests[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
}
