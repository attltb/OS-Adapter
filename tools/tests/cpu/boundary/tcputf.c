/*
 * tools/tests/tcputf.c
 *
 * TRAP-FLAG single-step scenario oracle — the CLS_TF arm of the TESTCPU oracle.
 * Every instruction-class COM masks EFLAGS.TF off (testcpu.c F_DEFINED excludes
 * it; tcpustk explicitly clears it) precisely because a set TF single-steps →
 * #DB, "the separate TF/#DB track" those COMs defer.  THIS is that track: it
 * DELIBERATELY sets TF, installs a #DB (vector 1) handler, and verifies the
 * single-step machinery — the per-instruction #DB landing, the pushed-FLAGS TF
 * predicate, and the vectoring-clears-TF rule (INT n / INT3 / INTO clear TF as
 * part of gate delivery, so they leave NO trailing single-step trap; getting
 * this wrong stacks a spurious #DB frame — the SR V86 div-anchor class).
 *
 * Why a COM and not a live-guest scenario: real guests rarely set TF (a debugger
 * facility), so only a COM that sets it on purpose exercises the engine's TF
 * path — the JIT cap=1 single-step leg and the jit/HV #DB delivery.
 *
 * #DB handler = raw stub (SMC bytes), NOT a Watcom __interrupt: a real-mode INT
 * preserves segment registers, so the stub runs with DS = our tiny-model segment
 * (same argument as testcpu_common.h's fault capture and tcpuirq's ISR).  The
 * stub captures the pushed IP/FLAGS into globals, near-calls a C body for the
 * recording + stop decision, and (when the body says stop) clears TF in the
 * pushed FLAGS so IRET resumes WITHOUT single-stepping — bounding every form.
 *
 * Folds are deterministic invariants: the #DB count, the landing IPs (the COM
 * image is identical across legs, so g_code offsets match bit-for-bit), the
 * pushed-FLAGS TF predicate, and a per-form sentinel.  Forms run with IF=0 (set
 * TF clears IF) + tsc_pause so no async IRQ perturbs the step stream.
 */
#include "testcpu_common.h"   /* e9 logging, fold, out/in helpers, cli/sti_int */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

#define MAX_STEPS 32

/* ---- #DB-visible state (volatile: written by the handler body) ---------- */
static volatile unsigned g_db_ip;        /* stub -> body: pushed IP (the NEXT insn) */
static volatile unsigned g_db_fl;        /* stub -> body: pushed FLAGS              */
static volatile unsigned g_nstep;        /* # of #DBs delivered this form           */
static unsigned          g_land[MAX_STEPS]; /* landing IPs (offset within g_code)    */
static volatile unsigned g_tf_ok;        /* every pushed FLAGS had TF=1              */
static unsigned          g_stop_ip;      /* landing >= this → stop stepping           */
static volatile unsigned g_int3_ran;     /* int3 form: the IVT[3] handler ran         */

/* ---- #DB handler body (plain C, near data) ------------------------------ */
static int db_body(void)                 /* returns 1 = stop (stub clears pushed TF) */
{
    unsigned ip = g_db_ip, fl = g_db_fl;
    if (g_nstep < MAX_STEPS) g_land[g_nstep] = ip;
    g_nstep++;
    if (!(fl & 0x0100u)) g_tf_ok = 0;    /* a single-step trap leaves pushed TF=1 */
    if (g_stop_ip && ip >= g_stop_ip) return 1;
    if (g_nstep >= MAX_STEPS) return 1;  /* runaway safety bound */
    return 0;
}

static void w16b(unsigned char *p, unsigned v) { p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)(v>>8); }

/* ---- raw #DB stub (vector 1) -------------------------------------------- *
 *   push es; pusha; mov bp,sp        ; [bp+18]=IP [bp+20]=CS [bp+22]=FLAGS
 *   mov ax,[bp+18]; mov [g_db_ip],ax
 *   mov ax,[bp+22]; mov [g_db_fl],ax
 *   call db_body
 *   test ax,ax; jz .cont
 *   and word [bp+22],0xFEFF           ; clear TF (bit 8) in pushed FLAGS
 *  .cont: popa; pop es; iret
 */
static unsigned char  g_dbuf[64];
static unsigned short  g_db_off;

static void build_db_stub(void)
{
    int n = 0;
    unsigned body = (unsigned)(void *)db_body;
    g_db_off = (unsigned short)((unsigned)(void *)g_dbuf + n);
    g_dbuf[n++] = 0x06;                                          /* push es      */
    g_dbuf[n++] = 0x60;                                          /* pusha        */
    g_dbuf[n++] = 0x8B; g_dbuf[n++] = 0xEC;                      /* mov bp,sp    */
    g_dbuf[n++] = 0x8B; g_dbuf[n++] = 0x46; g_dbuf[n++] = 0x12;  /* mov ax,[bp+18] */
    g_dbuf[n++] = 0xA3; w16b(&g_dbuf[n], (unsigned)(void *)&g_db_ip); n += 2;
    g_dbuf[n++] = 0x8B; g_dbuf[n++] = 0x46; g_dbuf[n++] = 0x16;  /* mov ax,[bp+22] */
    g_dbuf[n++] = 0xA3; w16b(&g_dbuf[n], (unsigned)(void *)&g_db_fl); n += 2;
    {
        int rel = (int)body - (int)((unsigned)(void *)g_dbuf + n + 3);
        g_dbuf[n++] = 0xE8; w16b(&g_dbuf[n], (unsigned)rel); n += 2;  /* call db_body */
    }
    g_dbuf[n++] = 0x85; g_dbuf[n++] = 0xC0;                      /* test ax,ax   */
    g_dbuf[n++] = 0x74; g_dbuf[n++] = 0x05;                      /* jz +5        */
    g_dbuf[n++] = 0x81; g_dbuf[n++] = 0x66; g_dbuf[n++] = 0x16;  /* and word [bp+22],imm16 */
    g_dbuf[n++] = 0xFF; g_dbuf[n++] = 0xFE;                      /* 0xFEFF (~TF) */
    g_dbuf[n++] = 0x61;                                          /* popa         */
    g_dbuf[n++] = 0x07;                                          /* pop es       */
    g_dbuf[n++] = 0xCF;                                          /* iret         */
}

/* ---- trivial INT3 handler (vector 3): record + IRET (restores TF=1) ------ */
static unsigned char  g_int3buf[8];
static unsigned short g_int3_off;

static void build_int3_stub(void)
{
    int n = 0;
    g_int3_off = (unsigned short)((unsigned)(void *)g_int3buf + n);
    g_int3buf[n++] = 0xC7; g_int3buf[n++] = 0x06;               /* mov word [g_int3_ran],imm16 */
    w16b(&g_int3buf[n], (unsigned)(void *)&g_int3_ran); n += 2;
    w16b(&g_int3buf[n], 1); n += 2;
    g_int3buf[n++] = 0xCF;                                       /* iret */
}

/* ---- IVT setup: hook #DB (vec 1) + INT3 (vec 3) ------------------------- */
static unsigned short g_ivt1_save[2], g_ivt3_save[2];

static void tf_setup(void)
{
    unsigned short __far *ivt = (unsigned short __far *)0;
    unsigned short seg = read_cs();
    cli_int();
    g_ivt1_save[0] = ivt[1*2+0]; g_ivt1_save[1] = ivt[1*2+1];
    ivt[1*2+0] = g_db_off;   ivt[1*2+1] = seg;
    g_ivt3_save[0] = ivt[3*2+0]; g_ivt3_save[1] = ivt[3*2+1];
    ivt[3*2+0] = g_int3_off; ivt[3*2+1] = seg;
    sti_int();
}

static void tf_teardown(void)
{
    unsigned short __far *ivt = (unsigned short __far *)0;
    cli_int();
    ivt[1*2+0] = g_ivt1_save[0]; ivt[1*2+1] = g_ivt1_save[1];
    ivt[3*2+0] = g_ivt3_save[0]; ivt[3*2+1] = g_ivt3_save[1];
    sti_int();
}

/* ---- scenario snippet builder (SMC) ------------------------------------- */
static unsigned char g_code[96];
static int gn;
static void em(unsigned char b)  { g_code[gn++] = b; }
static void em_w(unsigned w)     { em((unsigned char)(w&0xFF)); em((unsigned char)(w>>8)); }
#define HERE() ((unsigned)(void *)g_code + (unsigned)gn)

/* pushf; pop ax; or ax,0x100 (set TF); and ax,0xFDFF (clear IF); push ax; popf.
 * popf sets TF with IF=0; per the SDM the single-step trap is delayed one
 * instruction, so stepping begins on the instruction AFTER popf. */
static void emit_set_tf(void)
{
    em(0x9C); em(0x58);
    em(0x0D); em_w(0x0100);
    em(0x25); em_w(0xFDFF);
    em(0x50); em(0x9D);
}

/* form 1: basic per-instruction single-step (4 #DBs, exact landings) */
static void build_basic(void)
{
    emit_set_tf();
    em(0xB8); em_w(0x1111);       /* mov ax,0x1111   #DB1 -> mov bx */
    em(0xBB); em_w(0x2222);       /* mov bx,0x2222   #DB2 -> add    */
    em(0x05); em_w(0x0003);       /* add ax,3        #DB3 -> nop    */
    em(0x90);                     /* nop             #DB4 -> stop   */
    g_stop_ip = HERE();
    em(0xFA); em(0xC3);           /* cli; ret  (runs with TF=0 after handler stops) */
}

/* form 2: INT3 clears TF + vectors → NO trailing #DB (insn_vectored; the cap=1
 * leg must surface g_last_mnemonic=INT3 or it stacks a spurious #DB → g_nstep
 * diverges from HV).  Correct: 3 #DBs (mov ax, mov bx, nop), int3 produces none. */
static void build_int3(void)
{
    emit_set_tf();
    em(0xB8); em_w(0x1111);       /* mov ax,0x1111   #DB1 -> int3 */
    em(0xCC);                     /* int3            clears TF, vectors; handler IRETs (TF=1); NO #DB */
    em(0xBB); em_w(0x2222);       /* mov bx,0x2222   #DB2 -> nop  */
    em(0x90);                     /* nop             #DB3 -> stop */
    g_stop_ip = HERE();
    em(0xFA); em(0xC3);           /* cli; ret */
}

/* form 3: REP under TF — the silicon traps #DB after EVERY iteration with the
 * pushed IP still ON the REP while (E)CX != 0, then once more past it when the
 * last iteration finishes.  CX=3 → landings: rep, rep, nop.  ★The JIT's REP
 * «런» fragment does ONE element under TF and side-exits (`again`)
 * with rip on the REP; the cap=1 single-step leg must read that as a clean end
 * (not a coverage miss) so the boundary delivers the #DB — this form is the gate. */
static unsigned char g_buf[8];
static void build_repstos(void)
{
    /* ★CX/DI are Watcom register locals of the caller (`main`'s loop index lives
     * in one of them) — save them OUTSIDE the stepped window (TF not yet set /
     * already cleared), so the #DB count stays 6. */
    em(0x51); em(0x57);                      /* push cx; push di (before TF)  */
    emit_set_tf();
    em(0xB9); em_w(0x0003);                  /* mov cx,3        #DB1 -> mov di */
    em(0xBF); em_w((unsigned)(void *)g_buf); /* mov di,buf      #DB2 -> rep    */
    em(0xF3); em(0xAA);                      /* rep stosb       #DB3 ip=rep · #DB4 ip=rep · #DB5 -> nop */
    em(0x90);                                /* nop             #DB6 -> stop   */
    g_stop_ip = HERE();
    em(0xFA);                                /* cli (TF=0 after the handler stopped) */
    em(0x5F); em(0x59); em(0xC3);            /* pop di; pop cx; ret */
}

/* ---- form table ---------------------------------------------------------- */
typedef struct {
    const char *tag;
    void      (*build)(void);
    unsigned    sweep_skip;   /* 1 = CKSUM-only (no marker-bounded sweep region) */
} tfform_t;

static const tfform_t g_forms[] = {
    { "basic",   build_basic,   1 },
    { "int3",    build_int3,    1 },
    { "repstos", build_repstos, 1 },
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

/* ---- per-form run + fold ------------------------------------------------- */
static unsigned      g_sweep;
static unsigned long g_results[16];

static void reset_state(void)
{
    int i;
    g_nstep = 0; g_tf_ok = 1; g_int3_ran = 0; g_stop_ip = 0;
    for (i = 0; i < MAX_STEPS; i++) g_land[i] = 0;
    gn = 0;
}

static void run_form(const tfform_t *f)
{
    reset_state();
    f->build();
    /* All forms are CKSUM-only for now (the single-step #DBs happen INSIDE the
     * region; a marker-bounded full-state sweep of the region is a later add).
     * Run the scenario so state stays consistent; emit no markers, so the sweep
     * differential never compares it (SWEEP-PASS trivially) — CKSUM validates. */
    if (g_sweep && f->sweep_skip) { e9s("[testcpu] "); e9s(f->tag); e9s(" sweep-skip(tf)\n"); }
    ((void (*)(void))(void *)g_code)();
}

static unsigned long fold_form(void)
{
    unsigned long h = 0x811c9dc5UL;
    int i;
    h = fold(h, (unsigned long)g_nstep | ((unsigned long)g_tf_ok << 8)
                                       | ((unsigned long)g_int3_ran << 16));
    for (i = 0; i < MAX_STEPS; i++) h = fold(h, (unsigned long)g_land[i]);
    return h;
}

/* ---- main ---------------------------------------------------------------- */
void main(void)
{
    int i;
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);   /* snapshot point */

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;

    build_db_stub();
    build_int3_stub();

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    if (g_sweep) e9s(" sweep");
    e9c('\n');

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);   /* silence PIT/RTC (IF=0 already blocks delivery) */
    tf_setup();

    for (i = 0; i < NFORMS; i++) {
        run_form(&g_forms[i]);
        g_results[i] = fold_form();
    }

    tf_teardown();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
}
