/*
 * tools/tests/cpu/pm/tcpusslu.c
 *
 * SS-LIMIT on IMPLICIT stack WRITES — the ring-3 (CPL3) arm of tcpusslm.
 *
 * ★Why a separate arm.  tcpusslm establishes that stack_read / stack_write /
 * stack_probe (handlers.c:915/936/962) compute SS.base + off with NO limit
 * check, and measures it on the READ side (pop / popa / ret) at CPL0.  The
 * WRITE side cannot be measured at CPL0 at all: the #SS a limit-violating PUSH
 * must raise is delivered by pushing a fault frame onto the SAME stack, and for
 * any width w <= 8 the frame range [SP-12, SP-1] CONTAINS the tested access
 * range — so the delivery re-faults into a double fault and then a triple.
 * There is no choice of SP that separates them.
 *
 * At CPL3 there is no such problem: both the #SS gate and the INT 0x45 exit
 * gate are ring-changing, so the CPU switches to SS0:ESP0 out of the TSS before
 * pushing anything.  The tiny ring-3 stack is never touched by the delivery.
 *
 * Scaffold = tcpumemu's validated ring-3 machinery (32-bit TSS + outer IRETD to
 * ring 3 + per-vector ring-0 capture stubs that jmp to recover, never IRET —
 * so the gate width is irrelevant there and 0x8E is correct, unlike tcpusslm's
 * pm_build_handlers path which needs 16-bit 0x86 gates).  Paging is OFF: the
 * limit check is independent of it and dropping it removes the PD/PT and U/S
 * machinery entirely.
 *
 * Axes
 *   segment kind : expand-UP (access 0xF2) and expand-DOWN (0xF6).  Expand-down
 *                  is how a real stack is declared and is the arm tcpusslm
 *                  could not reach safely at CPL0 either.
 *   limit L      : 0x40 / 0x80 / 0xFF / 0x1FF (byte granular, B=0)
 *   SP           : L + 1 + d, d swept.  ONE formula covers both kinds:
 *                    expand-up   valid [0, L]      : push [SP-w, SP-1] faults iff SP-1 > L   -> d >= 1
 *                    expand-down valid (L, 0xFFFF] : push [SP-w, SP-1] faults iff SP-w <= L  -> d <= w-1
 *                  so each kind gets both polarities out of the same sweep.
 *   forms        : push ax (w=2) / push eax (w=4) / pusha (w=16) / call near (w=2)
 *
 * fold = stage + fault vec + err + FNV of the whole 1 KB stack buffer.  The
 * buffer fold is the point: a write our engine performs where silicon faults
 * changes bytes OUTSIDE the segment, and that is the half of the defect that
 * matters more than the missing exception.
 *
 * SAFETY: the C stack pointer is saved to a DS-relative global before any
 * segment switch, every exit path funnels through `recover` (which reloads
 * SS = SEL_DATA0 and SP from that global before touching the stack), and every
 * tested write lands inside the dedicated buffer.
 */
/* CASE_TRACE — per-case e9 progress (diagnostic; perturbs block shape). */
#ifndef CASE_TRACE
#define CASE_TRACE 0
#endif
#ifndef ONLY_FORM
#define ONLY_FORM (-1)
#endif

#include "testcpu_common.h"
#include "pm_entry.h"          /* read_cs, w16/w32, set_desc/gate, put_pseudo */

/* LTR ax — load the task register (PM, CPL0).  0F 00 /3. */
extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

#define SEL_CODE0  0x08    /* GDT[1] code16 DPL0                                */
#define SEL_DATA0  0x10    /* GDT[2] data16 DPL0 — C stack / DS / record space   */
#define SEL_STK32  0x18    /* GDT[3] data32 FLAT B=1 DPL0 — CPL0 + TSS SS0 stack */
#define SEL_CODE3  0x23    /* GDT[4] | RPL3 — code16 DPL3                        */
#define SEL_TSS    0x30    /* GDT[6] 32-bit TSS (type 9)                         */
#define SEL_SS3    0x3B    /* GDT[7] | RPL3 — THE SWEPT STACK DESCRIPTOR         */
#define SS3_IDX    7
#define GDT_ENTS   8
#define NIDT       0x48

static unsigned char  g_gdt[GDT_ENTS * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[104];         /* 32-bit TSS: ESP0 @ +4, SS0 @ +8 */
static unsigned long  g_linbase;

#define STKSZ 1024
static unsigned char  g_stkbuf[STKSZ];    /* the swept ring-3 stack             */
static unsigned long  g_ss3_lin;
static unsigned char  g_stkA[256];        /* CPL0 scenario stack (flat SS:ESP)  */
static unsigned char  g_stk0[256];        /* ring-0 stack via TSS SS0:ESP0      */
static unsigned long  g_espA, g_esp3, g_seed_fld;
static unsigned short g_saved_sp;
static unsigned short g_pmfvec, g_pmferr;
static unsigned char  g_stage;
static unsigned long  g_results[4];
static unsigned g_sweep, g_count;

/* ---- ring-0 capture stubs + recover (tcpumemu's model) ------------------ *
 * Each stub reloads DS, records vec (+ the error-code low word), and JUMPS to
 * recover — it never IRETs, so the frame it abandons never has to be walked and
 * the gate may be a 32-bit one (0x8E).  The CPU already switched to SS0:ESP0 on
 * the ring3->ring0 transition, so the abandoned frame is on the ring-0 stack. */
static unsigned char  g_hbuf[1600];
static int            g_hn;
static unsigned short g_recover;
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v & 0xFF)); hb((unsigned char)(v >> 8)); }

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;

    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }             /* END marker (both paths)  */
    hb(0xB8); hw(SEL_DATA0);                         /* mov ax,SEL_DATA0         */
    hb(0x8E); hb(0xD8);                              /* mov ds,ax                */
    hb(0x8E); hb(0xC0);                              /* mov es,ax                */
    hb(0x8E); hb(0xE0);                              /* mov fs,ax                */
    hb(0x8E); hb(0xE8);                              /* mov gs,ax                */
    hb(0x8E); hb(0xD0);                              /* mov ss,ax  (shadow)      */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);   /* mov sp,[saved]   */
    hb(0x5F); hb(0x5E); hb(0x5D);                    /* pop di; pop si; pop bp   */
    hb(0xFC); hb(0xC3);                              /* cld; ret                 */

    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0);                     /* mov ax,SEL_DATA0         */
        hb(0x8E); hb(0xD8);                          /* mov ds,ax                */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);
        if (has_errcode(v)) {                        /* err low word off the 32-bit ring-0 stack */
            hb(0x67); hb(0x8B); hb(0x04); hb(0x24);  /* mov ax,[esp]             */
            hb(0xA3); hw((unsigned)(void *)&g_pmferr);
        }
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                 /* jmp near recover         */
    }
}

/* ---- scenarios ----------------------------------------------------------- */
enum { F_PUSH16 = 0, F_PUSH32, F_PUSHA, F_CALL, NFORMS };
static const char *g_ftag[NFORMS] = { "push16", "push32", "pusha", "callnr" };
static const unsigned char g_fw[NFORMS] = { 2, 4, 16, 2 };   /* bytes written */

static unsigned char g_scn[NFORMS][192];
static unsigned char *g_sb;
static int            g_sn;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v & 0xFF)); se((unsigned char)(v >> 8)); }
static void sd(unsigned long v) { sw((unsigned)(v & 0xFFFFul)); sw((unsigned)((v >> 16) & 0xFFFFul)); }

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        unsigned base = (unsigned)(void *)g_scn[f];
        int patch;
        g_sb = g_scn[f]; g_sn = 0;

        /* CPL0 prologue: save the C stack, move to the flat 32-bit CPL0 stack. */
        se(0x55); se(0x56); se(0x57);                        /* push bp,si,di    */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);
        se(0xB8); sw(SEL_STK32);                             /* mov ax,SEL_STK32 */
        se(0x8E); se(0xD0);                                  /* mov ss,ax        */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);  /* mov esp,[espA] */
        if (g_sweep) { se(0xE6); se(0xE9); }                 /* START marker     */

        /* outer IRETD frame -> ring 3  (SS3, ESP3, EFLAGS, CS3, EIP3) */
        se(0x66); se(0x68); sd(SEL_SS3);
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);
        se(0x66); se(0x68); sd(SEL_CODE3);
        se(0x66); se(0x68); patch = g_sn; sd(0);             /* EIP3 (backpatch) */
        se(0x66); se(0xCF);                                  /* iretd -> ring 3  */
        w32(&g_scn[f][patch], (unsigned long)(base + g_sn));

        /* ---- ring 3 (CPL3), SS = the swept tiny stack ------------------- *
         * No DS is loaded: the payload touches NO memory operand, only the
         * implicit stack write under test.  (The outer IRETD nulls DS/ES/FS/GS
         * because they held DPL0 selectors — harmless here, and recover
         * reloads them.)  A fault OR the INT 0x45 exit both switch to
         * SS0:ESP0 out of the TSS, so the tiny stack is never the frame's
         * destination and cannot double-fault the delivery. */
        switch (f) {
            case F_PUSH16: se(0xB8); sw(0x5AA5);                       /* mov ax,0x5AA5  */
                           se(0x50);                            break; /* push ax        */
            case F_PUSH32: se(0x66); se(0xB8); sd(0xC3D4E5F6ul);       /* mov eax,imm32  */
                           se(0x66); se(0x50);                  break; /* push eax       */
            case F_PUSHA:  se(0x60);                            break; /* pusha          */
            default:       se(0xE8); sw(0);                     break; /* call near +0   */
        }
        se(0xCD); se(0x45);                                  /* int 0x45 -> recover */
        se(0xF4);                                            /* hlt (unreachable)   */
    }
}

/* ---- the swept SS3 descriptor ------------------------------------------- */
enum { K_UP = 0, K_DOWN, NKIND };
static const char         *g_ktag[NKIND] = { "up", "down" };
static const unsigned char g_kacc[NKIND] = { 0xF2, 0xF6 };   /* DPL3 RW data, expand-up / expand-down */
static const unsigned short g_lim[] = { 0x40, 0x80, 0xFF, 0x1FF };
#define NLIM (int)(sizeof(g_lim) / sizeof(g_lim[0]))
static const unsigned char g_d[] = { 0, 1, 2, 3, 4, 5, 8, 15, 16, 17, 18 };
#define ND (int)(sizeof(g_d) / sizeof(g_d[0]))

static void set_ss3_desc(int k, unsigned long limit)
{
    set_desc(&g_gdt[SS3_IDX * 8], g_ss3_lin, limit, g_kacc[k], 0x00);  /* B=0, byte granular */
}

static void seed_frame(void)
{
    int i;
    for (i = 0; i < STKSZ; i++) g_stkbuf[i] = (unsigned char)(0x5A + i);
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA + sizeof(g_stkA);
    g_seed_fld = 0x00000002ul;            /* IF=0, IOPL=0, VM=0, NT=0 */
}

/* FNV of the whole buffer — a write outside the segment changes bytes here and
 * nowhere else, so this is the direct evidence for "the access happened". */
static unsigned long fold_buf(unsigned long h)
{
    int i;
    for (i = 0; i < STKSZ; i++) h = fold(h, (unsigned long)g_stkbuf[i]);
    return h;
}

static unsigned long run_form(int f, int reduced)
{
    unsigned long h = 0x811c9dc5UL;
    int k, l, dd, step = reduced ? 2 : 1;
    for (k = 0; k < NKIND; k++)
        for (l = 0; l < NLIM; l += step)
            for (dd = 0; dd < ND; dd++) {
                unsigned short sp = (unsigned short)(g_lim[l] + 1u + g_d[dd]);
                set_ss3_desc(k, (unsigned long)g_lim[l]);
                seed_frame();
                g_esp3  = (unsigned long)sp;
                g_stage = (unsigned char)(0x10 + k * 64 + l * ND + dd);
                if (CASE_TRACE && !g_sweep) {
                    e9s("[case] f="); e9hex((unsigned long)f, 1);
                    e9s(" k=");   e9s(g_ktag[k]);
                    e9s(" lim="); e9hex((unsigned long)g_lim[l], 4);
                    e9s(" sp=");  e9hex((unsigned long)sp, 4);
                    e9s(" d=");   e9hex((unsigned long)g_d[dd], 2);
                    e9c('\n');
                }
                ((void (*)(void))(void *)g_scn[f])();
                if (CASE_TRACE && !g_sweep) { e9s("[vec] "); e9hex((unsigned long)g_pmfvec, 4); e9c('\n'); }
                h = fold(h, (unsigned long)g_stage);
                h = fold(h, (unsigned long)g_pmfvec);
                h = fold(h, (unsigned long)g_pmferr);
                h = fold_buf(h);
            }
    return h;
}

void run_suite(void);
void run_suite(void)
{
    int f;
    load_tr(SEL_TSS);                    /* ring-change deliveries need TR */
    g_rng = 0x12345678UL;
    for (f = 0; f < NFORMS; f++) {
#if ONLY_FORM >= 0
        if (f != ONLY_FORM) continue;
#endif
        g_results[f] = run_form(f, g_sweep);
    }
}

/* ---- PM-entry stub (64-byte variant: restores the real IDTR so the COM can
 * return to DOS) ---------------------------------------------------------- */
static const unsigned char g_stub_tmpl[] = {
    0xFA,
    0x0F, 0x01, 0x16, 0x11, 0x11,
    0x0F, 0x01, 0x1E, 0x22, 0x22,
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,
    0xEA, 0x33, 0x33, 0x08, 0x00,
    0xB8, 0x10, 0x00,
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,
    0xB8, 0x55, 0x55,
    0xFF, 0xD0,
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0,
    0xEA, 0x66, 0x66, 0x77, 0x77,
    0x8C, 0xC8,
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,
    0x0F, 0x01, 0x1E, 0x88, 0x88,
    0xFB, 0xC3,
};
static unsigned char g_stub[96];

static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)g_stub;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  (unsigned)(void *)g_gdtr);
    w16(&g_stub[9],  (unsigned)(void *)g_idtr);
    w16(&g_stub[20], base + 24);
    w16(&g_stub[34], (unsigned)(void *)run_suite);
    w16(&g_stub[47], base + 51);
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], (unsigned)(void *)g_idtr_real);
}

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    g_ss3_lin = g_linbase + (unsigned long)(unsigned)(void *)g_stkbuf;

    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul,  0x9A, 0x00);   /* code16 DPL0    */
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul,  0x92, 0x00);   /* data16 DPL0    */
    set_desc(&g_gdt[3*8], 0ul,       0xFFFFFul, 0x92, 0xC0);   /* data32 flat B=1 DPL0 */
    set_desc(&g_gdt[4*8], g_linbase, 0xFFFFul,  0xFA, 0x00);   /* code16 DPL3    */
    set_desc(&g_gdt[6*8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);  /* 32-bit TSS     */
    set_ss3_desc(K_UP, 0x40ul);

    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w32(&g_tss[4],  g_linbase + (unsigned long)(unsigned)(void *)g_stk0 + sizeof(g_stk0)); /* ESP0 */
    w16(&g_tss[8],  SEL_STK32);                                                            /* SS0  */
    w16(&g_tss[102], (unsigned)sizeof(g_tss));   /* I/O map base = past the TSS (no bitmap) */

    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    /* 0x8E = 32-bit interrupt gate, DPL0.  Correct HERE (unlike tcpusslm): these
     * stubs jmp to recover and never IRET, so the frame width never has to
     * match, and the ring-0 stack is the flat B=1 SEL_STK32 the `mov ax,[esp]`
     * error-code read assumes. */
    for (i = 0; i < 32; i++)
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);
    /* INT 0x45 is issued from CPL3, so its gate DPL must be 3 (0xEE). */
    set_gate(&g_idt[0x45*8], g_recover, SEL_CODE0, 0xEE);
}

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

void main(void)
{
    int i;
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    (void)g_count; (void)g_fw;      /* the case set is enumerated, not PRNG-sized */

    build_tables();
    build_handlers();
    build_scenarios();
    build_idt();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    ((void (*)(void))(void *)g_stub)();

    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_ftag[i]); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
