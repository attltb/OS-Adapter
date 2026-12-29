/*
 * tools/tests/cpu/pm/tcpusslm.c
 *
 * SS-LIMIT on IMPLICIT stack access — the corner the whole stack catalog
 * structurally misses.
 *
 * ★Why this exists.  A PM data access through an explicit SS-relative operand
 * (`mov [bp+x],ax`) is limit/type-checked: lmem_get / lmem_put call
 * seg_limit_vec (handlers.c:63), which is expand-down aware and raises #SS(0)
 * for the stack segment.  But the IMPLICIT stack accesses — PUSH / POP / PUSHA
 * / POPA / CALL / RET / ENTER / LEAVE / the INT and IRET frames — do NOT go
 * through that path.  They go through stack_write / stack_read / stack_probe
 * (handlers.c:915 / 936 / 962), which compute
 *     lin = c->seg[VM_SEG_SS].base + off
 * and translate.  There is NO limit check, and no write-permission check,
 * anywhere on that path — neither in the C handlers (ih_push / ih_pop / ...)
 * nor in the JIT's helpers (jit_helper_push / jit_helper_pop / ...).
 *
 * ★Why no existing oracle sees it.  The stack classes never put a SMALL limit
 * on SS:
 *   - tcpustk  : REAL mode (segment limits are a fixed 0xFFFF, meaningless),
 *   - tcpus32  : SS = a FLAT base-0 4 GB B=1 data32 (limit can never be hit),
 *   - tcpuspan : explicitly DEFERS stack-frame straddles ("needs a TSS-switch
 *                harness"),
 *   - tcpusegs / tcpussu : SS *LOAD* faults, not SS *ACCESS* faults.
 * So "small-limit SS + an implicit stack access across the limit" is a blank.
 *
 * ★What this arm covers, and what it cannot.  A limit-violating PUSH at CPL0
 * cannot be tested: the #SS it must raise is delivered by pushing a fault frame
 * onto the SAME broken stack, so the delivery re-faults into a double fault
 * (the frame range [SP-12, SP-1] always CONTAINS the tested access range for
 * any width <= 8 — there is no offset that separates them).  This file is the
 * READ arm at CPL0: POP / POPA / RET, where the tested access grows UP from SP
 * while the fault frame grows DOWN, so choosing SP <= limit+1 keeps the frame
 * inside the limit and the fault is deliverable.  The WRITE arm (PUSH / PUSHA /
 * CALL) needs a ring-3 scaffold so the #SS switches to SS0:ESP0 from the TSS —
 * that is the sibling arm, not this one.
 *
 * Cases: SS = expand-up RW data16 (DPL0, B=0, byte-granular), base = a
 * dedicated 1 KB buffer seeded with a KNOWN pattern so a check-free read yields
 * recognizable bytes rather than zero.  limit L swept; SP = L + 1 - j so the
 * access range [SP, SP+w-1] straddles L for small j and sits safely inside for
 * large j (both polarities in one sweep — a missing check shows as a MISSING
 * fault, and a spurious check would show as an EXTRA one).
 *   forms : pop ax (w=2) / pop eax (w=4) / ret (w=2).  POPA is NOT here — see
 *           the KNOWN LIMITATION note below.
 *   limits: 0x40 / 0x80 / 0xFF / 0x1FF
 *   j     : 0,1,2,3,4,5,8,15,16,17,18
 * fold = stage + fault vec + err + the 7 captured GPRs + SP.
 *
 * SAFETY: only SS is repointed (never DS/ES/CS), the C stack pointer is saved
 * to a DS-relative global before the switch, and every exit path — faulting or
 * not — funnels through `recover`, which reloads SS = SEL_DATA0 and SP from
 * that global before touching the stack.
 */
/* CASE_TRACE — per-case e9 progress.  It is a DIAGNOSTIC, and it perturbs both
 * the data layout and the emitted block shape, so it is a compile-time switch
 * that can be turned off to A/B a crash against it. */
#ifndef CASE_TRACE
#define CASE_TRACE 0
#endif
/* ONLY_FORM — bisection knob: >=0 runs just that one form.  -1 = all forms,
 * the normal setting. */
#ifndef ONLY_FORM
#define ONLY_FORM (-1)
#endif

/* J_LO/J_HI — bisection window over the g_j[] index (crash triage only). */
#ifndef J_LO
#define J_LO 0
#endif
#ifndef J_HI
#define J_HI 10
#endif

#include "testcpu_common.h"
#include "pm_entry.h"          /* read_cs, w16/w32, set_desc/gate, put_pseudo, pm_build_handlers */

#define SEL_CODE0  0x08
#define SEL_DATA0  0x10
#define SEL_SS     0x18                  /* GDT index 3: the swept stack descriptor */
#define SS_IDX     3
#define GDT_ENTS   4
#define NIDT       0x48

static unsigned char  g_gdt[GDT_ENTS * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned long  g_linbase;

/* The swept stack.  1 KB so the largest case (limit 0x1FF, SP = 0x200, popa
 * reaching SP+15 = 0x20F) stays inside the object. */
#define STKSZ 1024
static unsigned char  g_stkbuf[STKSZ];
static unsigned long  g_ss_lin;
static unsigned short g_saved_sp;

static unsigned short g_pmfvec;                  /* 0xFFFF = no fault              */
static unsigned short g_pmferr;
static unsigned short g_resume;                  /* handler frame IP patch target  */
static unsigned char  g_stage;
static unsigned long  g_ceax, g_cebx, g_cecx, g_cedx, g_cesi, g_cedi, g_cebp;
static unsigned short g_csp;
static unsigned long  g_results[3];   /* NFORMS — the enum is declared below */
static unsigned g_sweep, g_count;

/* ---- fault handlers + recover -------------------------------------------
 * Handlers come from pm_entry.h's shared emitter (16-bit SS-relative frame
 * access — tcpusegp's `mov ax,[esp]` variant assumes a B=1 stack and would read
 * through a stale ESP high half here).  It records vec/err, patches the frame
 * IP to *g_resume and IRETs; g_resume points at `recover`. */
static unsigned char  g_hbuf[1600];
static unsigned short g_hoff[32];
static unsigned char  g_recbuf[64];
static unsigned short g_recover;

static void build_recover(void)
{
    int n = 0;
    unsigned char *b = g_recbuf;
    g_recover = (unsigned short)(unsigned)(void *)g_recbuf;
    b[n++] = 0xB8; w16(&b[n], SEL_DATA0); n += 2;      /* mov ax, SEL_DATA0        */
    b[n++] = 0x8E; b[n++] = 0xD8;                      /* mov ds,ax                */
    b[n++] = 0x8E; b[n++] = 0xC0;                      /* mov es,ax                */
    b[n++] = 0x8E; b[n++] = 0xD0;                      /* mov ss,ax  (shadow)      */
    b[n++] = 0x8B; b[n++] = 0x26; w16(&b[n], (unsigned)(void *)&g_saved_sp); n += 2; /* mov sp,[saved] */
    b[n++] = 0x5F; b[n++] = 0x5E; b[n++] = 0x5D;       /* pop di; pop si; pop bp   */
    b[n++] = 0xFC;                                     /* cld                      */
    b[n++] = 0xC3;                                     /* ret                      */
}

/* ---- scenarios ----------------------------------------------------------- */
enum { F_POP16 = 0, F_POP32, F_RET, NFORMS };
static const char *g_ftag[NFORMS] = { "pop16", "pop32", "ret" };
/* access widths, in form order: 2 / 4 / 2 — see the j sweep below. */

static unsigned char g_scn[NFORMS][160];
static unsigned char *g_sb;
static int            g_sn;
static int            g_sp_off[NFORMS];      /* patch site: the `mov sp,imm16`   */
static unsigned short g_tail[NFORMS];        /* RET's landing offset (seeded IP) */

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v & 0xFF)); se((unsigned char)(v >> 8)); }
static void scap(void)                        /* capture the post-state via DS */
{
    se(0x66); se(0xA3); sw((unsigned)(void *)&g_ceax);              /* mov [ceax],eax */
    se(0x66); se(0x89); se(0x1E); sw((unsigned)(void *)&g_cebx);    /* mov [cebx],ebx */
    se(0x66); se(0x89); se(0x0E); sw((unsigned)(void *)&g_cecx);
    se(0x66); se(0x89); se(0x16); sw((unsigned)(void *)&g_cedx);
    se(0x66); se(0x89); se(0x36); sw((unsigned)(void *)&g_cesi);
    se(0x66); se(0x89); se(0x3E); sw((unsigned)(void *)&g_cedi);
    se(0x66); se(0x89); se(0x2E); sw((unsigned)(void *)&g_cebp);
    se(0x89); se(0x26); sw((unsigned)(void *)&g_csp);               /* mov [csp],sp   */
}

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        int rel;
        g_sb = g_scn[f]; g_sn = 0;
        se(0x55); se(0x56); se(0x57);                              /* push bp,si,di  */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);      /* mov [saved],sp */
        se(0xB8); sw(SEL_SS);                                      /* mov ax,SEL_SS  */
        if (g_sweep) { se(0xE6); se(0xE9); }                       /* START marker   */
        se(0x8E); se(0xD0);                                        /* mov ss,ax      */
        se(0xBC); g_sp_off[f] = g_sn; sw(0);                       /* mov sp,<SP>    */
        switch (f) {
            case F_POP16: se(0x58);              break;            /* pop ax         */
            case F_POP32: se(0x66); se(0x58);    break;            /* pop eax        */
            default:      se(0xC3);              break;            /* ret -> tail    */
        }
        /* RET lands HERE (the seeded return address), so both the faulting and
         * the non-faulting path converge on one capture + one END marker. */
        g_tail[f] = (unsigned short)((unsigned)(void *)g_scn[f] + g_sn);
        scap();
        if (g_sweep) { se(0xE6); se(0xE9); }                       /* END marker     */
        rel = (int)g_recover - (int)((unsigned)(void *)g_scn[f] + g_sn + 3);
        se(0xE9); sw((unsigned)rel);                               /* jmp recover    */
    }
}

/* ---- the swept SS descriptor -------------------------------------------- */
static const unsigned short g_lim[] = { 0x40, 0x80, 0xFF, 0x1FF };
#define NLIM (int)(sizeof(g_lim) / sizeof(g_lim[0]))
/* SP = limit + 1 - j.  j < w  => the access straddles/exceeds the limit (must
 * #SS(0));  j >= w => it fits (must NOT fault).  Both polarities every sweep. */
static const unsigned char g_j[] = { 0, 1, 2, 3, 4, 5, 8, 15, 16, 17, 18 };
#define NJ (int)(sizeof(g_j) / sizeof(g_j[0]))

static void set_ss_desc(unsigned long limit)
{
    set_desc(&g_gdt[SS_IDX * 8], g_ss_lin, limit, 0x92, 0x00);   /* RW data, DPL0, B=0 */
}

static void seed_frame(void)
{
    int i;
    for (i = 0; i < STKSZ; i++) g_stkbuf[i] = (unsigned char)(0x5A + i);
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_ceax = g_cebx = g_cecx = g_cedx = 0xFFFFFFFFul;
    g_cesi = g_cedi = g_cebp = 0xFFFFFFFFul;
    g_csp  = 0xFFFF;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_stage);
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, g_ceax); h = fold(h, g_cebx); h = fold(h, g_cecx); h = fold(h, g_cedx);
    h = fold(h, g_cesi); h = fold(h, g_cedi); h = fold(h, g_cebp);
    h = fold(h, (unsigned long)g_csp);
    return h;
}

static unsigned long run_form(int f, int reduced)
{
    unsigned long h = 0x811c9dc5UL;
    /* Reduce by dropping LIMITS, never j: j is the axis that straddles the
     * boundary, and the partial-straddle cases (j = 1 for w=2, j = 1..3 for
     * w=4) are the whole point of the oracle. */
    int l, jj, step = reduced ? 2 : 1;
    for (l = 0; l < NLIM; l += step)
        for (jj = J_LO; jj <= J_HI && jj < NJ; jj++) {
            unsigned short sp = (unsigned short)(g_lim[l] + 1u - g_j[jj]);
            set_ss_desc((unsigned long)g_lim[l]);
            w16(&g_scn[f][g_sp_off[f]], sp);
            seed_frame();
            if (f == F_RET) w16(&g_stkbuf[sp], g_tail[f]);   /* RET's landing IP */
            g_stage = (unsigned char)(0x10 + l * NJ + jj);
            /* ★per-case progress (checksum leg only — the sweep leg must stay
             * quiet).  A crash inside the scenario leaves the LAST printed line
             * naming the exact case, which is the only cheap way to localize a
             * triple fault: the guest reboots and takes its state with it. */
            if (CASE_TRACE && !g_sweep) {
                e9s("[case] f="); e9hex((unsigned long)f, 1);
                e9s(" lim=");    e9hex((unsigned long)g_lim[l], 4);
                e9s(" sp=");     e9hex((unsigned long)sp, 4);
                e9s(" j=");      e9hex((unsigned long)g_j[jj], 2);
                e9c('\n');
            }
            ((void (*)(void))(void *)g_scn[f])();
            if (CASE_TRACE && !g_sweep) { e9s("[vec] "); e9hex((unsigned long)g_pmfvec, 4); e9c('\n'); }
            h = fold_case(h);
        }
    return h;
}

void run_suite(void);
void run_suite(void)
{
    int f;
    g_rng = 0x12345678UL;
    for (f = 0; f < NFORMS; f++) {
#if ONLY_FORM >= 0
        if (f != ONLY_FORM) continue;
#endif
        g_results[f] = run_form(f, g_sweep);
    }
}

/* ---- PM-entry stub (tcpusegu/tcpusegc's 64-byte variant: it reloads the
 * real-mode IDTR on the way out, which this COM needs to return to DOS) ---- */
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
    g_ss_lin  = g_linbase + (unsigned long)(unsigned)(void *)g_stkbuf;

    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code0             */
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data0 (C env)     */
    set_ss_desc(0x40ul);

    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    /* ★0x86 = 16-bit interrupt gate, NOT 0x8E.  pm_build_handlers emits a
     * 16-bit frame walker (`mov ax,[bp+4]` for the error code, `mov [bp+6],ax`
     * to patch IP, `add sp,2; iret`), so the gate MUST push WORDs.  A 0x8E
     * (32-bit) gate pushes DWORDs: the IP patch lands in the error code's high
     * half and the IRET pops garbage CS:IP — a triple fault at the first
     * delivered fault.  Every other pm_build_handlers caller (tcpupf,
     * tcpupmf, tcpumemp) uses 0x86; tcpusegp's 0x8E goes with ITS OWN handlers,
     * which never IRET (they jmp to recover), so the frame width is moot there.
     * Copied the gate type from one class and the handler emitter from another
     * — [[feedback_copy_the_rule_not_its_paraphrase]]. */
    for (i = 0; i < 32; i++)
        set_gate(&g_idt[i*8], g_hoff[i], SEL_CODE0, 0x86);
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
    (void)g_count;                 /* the case set is enumerated, not PRNG-sized */

    build_tables();
    build_recover();
    g_resume = g_recover;
    pm_build_handlers(g_hbuf, g_hoff, &g_pmfvec, &g_pmferr, 0, &g_resume, (int)g_sweep);
    build_scenarios();
    build_idt();
    build_stub();

    e9s("[addr] saved_sp="); e9hex((unsigned long)(unsigned)(void *)&g_saved_sp, 4);
    e9s(" scn2=");   e9hex((unsigned long)(unsigned)(void *)g_scn[2], 4);
    e9s(" sp_off2="); e9hex((unsigned long)g_sp_off[2], 4);
    e9s(" site2=");  e9hex((unsigned long)((unsigned)(void *)g_scn[2] + g_sp_off[2]), 4);
    e9s(" stkbuf="); e9hex((unsigned long)(unsigned)(void *)g_stkbuf, 4);
    e9s(" hbuf=");   e9hex((unsigned long)(unsigned)(void *)g_hbuf, 4);
    e9s(" recbuf="); e9hex((unsigned long)(unsigned)(void *)g_recbuf, 4);
    e9c('\n');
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
