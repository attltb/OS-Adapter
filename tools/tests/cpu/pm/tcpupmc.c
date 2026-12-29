/*
 * tools/tests/tcpupmc.c
 *
 * Protected-mode far control transfer — the CLS_PMC arm of the TESTCPU oracle
 * (Stage 6c).  Far CALL/JMP reload CS through a descriptor walk (is it a code
 * segment? conforming? DPL/RPL/present/limit?), a path neither 6a (descriptor
 * queries) nor 6b (DS/ES/FS/GS loads) exercises — only CS is loaded this way.
 *
 * Built on the 6b PM16 machinery (GDT + real->PM16->real stub + PM IDT fault
 * capture + the DBG_TSC_PAUSE virtual-time freeze that keeps the long
 * interrupts-disabled run from stalling on the timer-IRQ backlog).
 *
 * The selector is swept over a GDT seeded with all 256 access-byte values
 * (every type/DPL/present combo), base = our segment, 16-bit (so a valid code
 * target executes our trampoline correctly).  A bad target -> #GP/#NP captured
 * by the IDT handler (marker stays 0).  A valid code target transfers to a
 * trampoline that records the transfer (marker=1) and recovers control:
 *   - far CALL: trampoline RETF -> back after the call (the epilogue).
 *   - far JMP : trampoline JMP FAR [g_back] -> the epilogue.
 * fold = marker + CS-after + fault vector + error code.  D=1 (32-bit) targets
 * and call gates are a later sub-batch.
 *
 * Two run modes, host-selected at the BREAK (`chk-cmd testcpu-cfg`, same
 * protocol as tcpupm16): checksum (full case set, FNV fold per form) and
 * sweep (reduced set, each case bracketed by the verify markers for the
 * marker-bounded jit-vs-HV differential — chk-cmd jit-markverify on).
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables ------------------------------------------------- */
#define NTEST_DESC 256
#define TBASE      8
#define GDT_ENTS   (TBASE + NTEST_DESC)
#define LDT_GDT_IDX 4                      /* free GDT slot (1=code16,2=data16,3=data32) */
#define LDT_SEL    (LDT_GDT_IDX << 3)      /* selector LLDT'd into LDTR (=0x20)   */
static unsigned char  g_gdt[GDT_ENTS * 8];
/* A bounded LDT, LLDT'd before the suite runs.  Without it the LDTR keeps its
 * real-mode reset state (base=0, limit=0xFFFF), so a random TI=1 selector from
 * rand_operand() reads VOLATILE low memory (IVT / BDA / live stack) as a
 * descriptor — under a backend that presents the architectural LDTR reset
 * (limit 0xFFFF, e.g. KVM) those bytes can form a "present code segment", so a
 * far JMP/CALL loads a garbage CS and then triple-faults.  Mirroring the GDT
 * into a bounded LDT makes every TI=1 query deterministic (defined descriptor
 * within limit, #GP beyond) instead of reading undefined memory. */
static unsigned char  g_ldt[GDT_ENTS * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

/* ---- SMC inputs / outputs ---------------------------------------------- */
static unsigned short g_sel;
static unsigned char  g_farptr[8];        /* [offset16][selector16] target; the
                                           * 'l..._32' (m16:32) forms use
                                           * [offset32][selector16] instead     */
static unsigned char  g_back[4];          /* [epilogue_off][code16] jmp recovery */
static unsigned short g_cur_tramp;        /* this form's trampoline offset       */
static unsigned short g_marker;           /* 1 if the transfer happened          */
static unsigned short g_out_cs;
static unsigned short g_out_ss;           /* SS after the case (LSS observable)  */
static unsigned short g_out_ax;           /* AX after the case (CLTS observable) */
static unsigned short g_pmfvec;           /* fault vector (0xFFFF = none)        */
static unsigned short g_pmferr;
static unsigned short g_pmresume;         /* epilogue offset (fault resume IP)   */
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;         /* run mode + per-form random count (set in main before
                                           * build_handlers, which sweep-gates a fault-entry marker) */

static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0] = (unsigned char)(limit & 0xFF);       d[1] = (unsigned char)((limit >> 8) & 0xFF);
    d[2] = (unsigned char)(base & 0xFF);        d[3] = (unsigned char)((base >> 8) & 0xFF);
    d[4] = (unsigned char)((base >> 16) & 0xFF); d[5] = access;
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
    p[0] = (unsigned char)(limit & 0xFF);          p[1] = (unsigned char)(limit >> 8);
    p[2] = (unsigned char)(linbase & 0xFF);        p[3] = (unsigned char)((linbase >> 8) & 0xFF);
    p[4] = (unsigned char)((linbase >> 16) & 0xFF); p[5] = (unsigned char)((linbase >> 24) & 0xFF);
}

/* ---- PM IDT fault-capture handlers (SMC) — same as 6b ------------------ */
static unsigned char  g_pmhandler[1280];
static unsigned short g_gate_off[32];

static int has_errcode(int v)
{
    return (v == 8 || v == 10 || v == 11 || v == 12 || v == 13 || v == 14 || v == 17);
}
static void build_handlers(void)
{
    int v, n = 0;
    unsigned base = (unsigned)(void *)g_pmhandler;
    for (v = 0; v < 32; v++) {
        g_gate_off[v] = (unsigned short)(base + n);
        /* sweep: END marker (E6 E9) at the fault-handler entry — a faulting far
         * transfer never reaches the post-template END, so it closes its
         * marker-bounded region here, exception frame live (see tcpupmf). */
        if (g_sweep) { g_pmhandler[n++] = 0xE6; g_pmhandler[n++] = 0xE9; }
        g_pmhandler[n++] = 0x55; g_pmhandler[n++] = 0x50;
        g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0xE5;
        g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;
        w16(&g_pmhandler[n], (unsigned)(void *)&g_pmfvec); n += 2;
        w16(&g_pmhandler[n], (unsigned)v); n += 2;
        if (has_errcode(v)) {
            g_pmhandler[n++] = 0x8B; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;
            g_pmhandler[n++] = 0xA3; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x06;
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D;
            g_pmhandler[n++] = 0x83; g_pmhandler[n++] = 0xC4; g_pmhandler[n++] = 0x02;
            g_pmhandler[n++] = 0xCF;
        } else {
            g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;
            w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2; w16(&g_pmhandler[n], 0u); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D; g_pmhandler[n++] = 0xCF;
        }
    }
}

/* ---- transfer trampolines (reached via a valid code target) ------------ */
static unsigned char  g_tramp[32];
static unsigned short g_tramp_call, g_tramp_jmp, g_tramp_call32;

static void build_tramp(void)
{
    int n = 0;
    g_tramp_call = (unsigned short)((unsigned)(void *)g_tramp + n);
    g_tramp[n++] = 0xC7; g_tramp[n++] = 0x06;              /* mov word [g_marker],1 */
    w16(&g_tramp[n], (unsigned)(void *)&g_marker); n += 2; w16(&g_tramp[n], 1u); n += 2;
    g_tramp[n++] = 0xCB;                                   /* retf -> after the call */

    g_tramp_jmp = (unsigned short)((unsigned)(void *)g_tramp + n);
    g_tramp[n++] = 0xC7; g_tramp[n++] = 0x06;              /* mov word [g_marker],1 */
    w16(&g_tramp[n], (unsigned)(void *)&g_marker); n += 2; w16(&g_tramp[n], 1u); n += 2;
    g_tramp[n++] = 0xFF; g_tramp[n++] = 0x2E;              /* jmp far [g_back] -> epilogue */
    w16(&g_tramp[n], (unsigned)(void *)g_back); n += 2;

    /* 32-bit far CALL recovery: a 32-bit far call pushed CS:EIP as dwords, so
     * the matching return is a 32-bit RETF (66 CB) to pop the dword frame. */
    g_tramp_call32 = (unsigned short)((unsigned)(void *)g_tramp + n);
    g_tramp[n++] = 0xC7; g_tramp[n++] = 0x06;              /* mov word [g_marker],1 */
    w16(&g_tramp[n], (unsigned)(void *)&g_marker); n += 2; w16(&g_tramp[n], 1u); n += 2;
    g_tramp[n++] = 0x66; g_tramp[n++] = 0xCB;              /* o32 retf -> after the call */
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real ------------ */
/* ★실모드 IDTR 복원.  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리키면 첫 IRQ 가 PM 게이트 바이트를 IVT 로 읽는다 (HV 골든 레그 DELIVERY_EV/EMULATION 내부 오류 —
 *   타이밍에 따라 간헐적).  tcpupmi 와 같은 복원 — limit 0x3FF, base 0. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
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
    0x0F, 0x01, 0x1E, 0x44, 0x44,       /* 59: lidt [g_idtr_real] patch @62 */
    0xFB, 0xC3,
};
static unsigned char g_stub[96];

/* ---- SMC test executor (runs in PM16) ---------------------------------- */
static unsigned char g_codebuf[64];
static unsigned char g_pro[16];   static int g_pro_len;
static unsigned char g_epi[24];   static int g_epi_len;

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }

static unsigned short g_spsave;   /* case-entry SP — fault recovery rebalance */

static void build_engine(void)
{
    int n = 0;
    /* Normalize SS to data16 (the retfd_ss32 form leaves a B=1 SS behind on
     * its success path) and save SP: a faulting RETF form leaves its pushed
     * frame on the stack (restart semantics), so the epilogue restores SP
     * instead of trusting balance. */
    emit(g_pro, &n, 0xB8); w16(&g_pro[n], 0x0010u); n += 2;  /* mov ax,0x10 */
    emit(g_pro, &n, 0x8E); emit(g_pro, &n, 0xD0);            /* mov ss,ax */
    emit(g_pro, &n, 0x89); emit(g_pro, &n, 0x26);            /* mov [g_spsave],sp */
    w16(&g_pro[n], (unsigned)(void *)&g_spsave); n += 2;
    emit(g_pro, &n, 0xBE);                                /* mov si,&g_farptr */
    w16(&g_pro[n], (unsigned)(void *)g_farptr); n += 2;
    g_pro_len = n;

    n = 0;
    /* Record AX (template return value, CLTS) FIRST — everything below
     * clobbers it — then CS and SS.  Restore SS *before* any stack use: a
     * successful LSS may have left an expand-down or short-limit SS where
     * every push/pop #SSes (the mov ss arms the 1-insn shadow over mov sp). */
    emit(g_epi, &n, 0xA3); w16(&g_epi[n], (unsigned)(void *)&g_out_ax); n += 2;
    emit(g_epi, &n, 0x8C); emit(g_epi, &n, 0xC8);         /* mov ax,cs */
    emit(g_epi, &n, 0xA3); w16(&g_epi[n], (unsigned)(void *)&g_out_cs); n += 2;
    emit(g_epi, &n, 0x8C); emit(g_epi, &n, 0xD0);         /* mov ax,ss */
    emit(g_epi, &n, 0xA3); w16(&g_epi[n], (unsigned)(void *)&g_out_ss); n += 2;
    emit(g_epi, &n, 0xB8); w16(&g_epi[n], 0x0010u); n += 2;  /* mov ax,0x10 */
    emit(g_epi, &n, 0x8E); emit(g_epi, &n, 0xD0);         /* mov ss,ax */
    emit(g_epi, &n, 0x8B); emit(g_epi, &n, 0x26);         /* mov sp,[g_spsave] */
    w16(&g_epi[n], (unsigned)(void *)&g_spsave); n += 2;
    emit(g_epi, &n, 0xC3);                                /* ret */
    g_epi_len = n;
}

static void run_one(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    for (i = 0; i < tlen;      i++) g_codebuf[n++] = tmpl[i];
    g_pmresume = (unsigned short)((unsigned)(void *)g_codebuf + n);   /* epilogue offset */
    w16(&g_back[0], g_pmresume); w16(&g_back[2], 0x0008);             /* jmp-far recovery target */
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    g_pmfvec = 0xFFFF; g_pmferr = 0; g_marker = 0; g_out_cs = 0;
    g_out_ss = 0; g_out_ax = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

/* ---- per-instruction test (executed in PM16) --------------------------- */
#define NPRNG 2000


static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_marker);
    h = fold(h, (unsigned long)g_out_cs);
    h = fold(h, ((unsigned long)g_out_ss << 16) | g_out_ax);
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    return h;
}

static unsigned short g_rplmask;               /* AND'd into the swept selector */
static int            g_wide;                   /* m16:32 far-ptr layout (call_far32) */

static void set_sel(unsigned short s)
{
    s &= g_rplmask;                            /* retf forms: force RPL==CPL==0
                                                * (same-privilege far RET, the
                                                * DOS4GW/Doom path).  An outer
                                                * RETF needs an SS:SP frame the
                                                * 2-element template doesn't push
                                                * and SS-fault classification the
                                                * jit defers to the VM. */
    g_sel = s;
    if (g_wide) {                              /* m16:32 far ptr (call_far32) */
        w16(&g_farptr[0], g_cur_tramp);        /* 32-bit offset = tramp (zero-extended) */
        w16(&g_farptr[2], 0);
        w16(&g_farptr[4], s);                  /* selector after the 32-bit offset */
        return;
    }
    w16(&g_farptr[0], g_cur_tramp);            /* target offset = this form's trampoline */
    w16(&g_farptr[2], s);                      /* target selector (swept) */
    w16(&g_farptr[4], 0);
}

static unsigned long compute_cksum(const test_t *t)
{
    unsigned long h = 0x811c9dc5UL;
    int k, rpl, i;
    /* 'call_*' -> call tramp; everything else (jmp/retf/lss/clts) -> jmp
     * tramp (stack-independent recovery; lss/clts never transfer).  Wide
     * (m16:32) farptr layout for the 'l..._32' form. */
    /* call_far32 = 32-bit far CALL (66 FF 1C): m16:32 ptr + 32-bit RETF tramp.
     * Plain call_far/retf use the 16-bit tramps; jmp/lss/clts use the jmp tramp. */
    g_wide = (t->tag[0] == 'c' && t->tag[1] == 'a' && t->tag[8] == '3');  /* "call_far32" */
    g_cur_tramp = g_wide ? g_tramp_call32
                : (t->tag[0] == 'c' && t->tag[1] == 'a') ? g_tramp_call : g_tramp_jmp;
    /* retf forms: same-privilege only (RPL masked to 0). */
    g_rplmask = (t->tag[0] == 'r') ? 0xFFFCu : 0xFFFFu;
    for (k = 0; k < NTEST_DESC; k++)
        for (rpl = 0; rpl < 4; rpl++) {
            set_sel((unsigned short)(((TBASE + k) << 3) | rpl));
            run_one(t->tmpl, t->tlen);
            h = fold_out(h);
        }
    {
        static const unsigned short sp[] = { 0x0000, 0x0008, 0x0010, 0xFFF8, 0x0007, 0x0004 };
        for (i = 0; i < 6; i++) { set_sel(sp[i]); run_one(t->tmpl, t->tlen); h = fold_out(h); }
    }
    for (i = 0; i < NPRNG; i++) {
        set_sel((unsigned short)rand_operand());
        run_one(t->tmpl, t->tlen);
        h = fold_out(h);
    }
    return h;
}

/* SWEEP: the codebuf carries E6 E9 (OUT 0xE9,AL) START/END markers around JUST the
 * template (body-bounding — see testcpu_engine.h / tcpupmf).  All recovery paths
 * converge on the post-template END marker: a valid far CALL's trampoline RETFs to
 * the byte after the CALL (= the END marker), and a valid far JMP's trampoline
 * JMP-FARs through g_back, which run_one_diff points at the END marker (NOT the
 * epilogue, as the checksum run_one does).  A faulting transfer never reaches it —
 * build_handlers placed an END marker at each fault-handler entry instead, closing
 * the region at the delivery point (exception frame live).  Register/flag-transparent,
 * so undef mask = 0 and no DBG_VERIFY_UNDEF_PORT write.  Reduced case set. */

static void run_one_diff(const test_t *t)
{
    int i, n = 0;
    unsigned end_off;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* START marker */
    for (i = 0; i < t->tlen;  i++) g_codebuf[n++] = t->tmpl[i];
    end_off = (unsigned)(void *)g_codebuf + n;       /* END marker = valid-transfer recovery target */
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* END marker (non-fault / valid-transfer path) */
    g_pmresume = (unsigned short)((unsigned)(void *)g_codebuf + n);   /* fault resume = epilogue (after END) */
    w16(&g_back[0], end_off); w16(&g_back[2], 0x0008);               /* far-JMP recovery -> END marker */
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    g_pmfvec = 0xFFFF; g_pmferr = 0; g_marker = 0; g_out_cs = 0;
    g_out_ss = 0; g_out_ax = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

static void compute_sweep(const test_t *t)
{
    int k, rpl, i;
    unsigned n = g_count ? g_count : 8;
    /* 'call_*' -> call tramp; everything else (jmp/retf/lss/clts) -> jmp
     * tramp (stack-independent recovery; lss/clts never transfer).  Wide
     * (m16:32) farptr layout for the 'l..._32' form. */
    /* call_far32 = 32-bit far CALL (66 FF 1C): m16:32 ptr + 32-bit RETF tramp.
     * Plain call_far/retf use the 16-bit tramps; jmp/lss/clts use the jmp tramp. */
    g_wide = (t->tag[0] == 'c' && t->tag[1] == 'a' && t->tag[8] == '3');  /* "call_far32" */
    g_cur_tramp = g_wide ? g_tramp_call32
                : (t->tag[0] == 'c' && t->tag[1] == 'a') ? g_tramp_call : g_tramp_jmp;
    /* retf forms: same-privilege only (RPL masked to 0). */
    g_rplmask = (t->tag[0] == 'r') ? 0xFFFCu : 0xFFFFu;
    /* every 16th access byte x 4 RPLs (the full 256 set is the checksum's) */
    for (k = 0; k < NTEST_DESC; k += 16)
        for (rpl = 0; rpl < 4; rpl++) {
            set_sel((unsigned short)(((TBASE + k) << 3) | rpl));
            run_one_diff(t);
        }
    {
        static const unsigned short sp[] = { 0x0000, 0x0008, 0x0010, 0xFFF8, 0x0007, 0x0004 };
        for (i = 0; i < 6; i++) { set_sel(sp[i]); run_one_diff(t); }
    }
    for (i = 0; i < (int)n; i++) {
        set_sel((unsigned short)rand_operand());
        run_one_diff(t);
    }
}

#include "testcpu_table_pmc.inc"

/* LLDT LDT_SEL — load the LDTR from a self-modifying blob (PM16, CPL0). */
static const unsigned char g_lldt_tmpl[] = {
    0xB8, (unsigned char)(LDT_SEL & 0xFF), (unsigned char)(LDT_SEL >> 8), /* mov ax,LDT_SEL */
    0x0F, 0x00, 0xD0,                                                     /* lldt ax        */
    0xC3,                                                                 /* ret            */
};
static unsigned char g_lldt_buf[16];
static void load_ldt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_lldt_tmpl); i++) g_lldt_buf[i] = g_lldt_tmpl[i];
    ((void (*)(void))(void *)g_lldt_buf)();
}

void run_suite(void)
{
    int i;
    load_ldt();                    /* LDTR <- bounded LDT (deterministic TI=1 queries) */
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
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 */
    set_desc(&g_gdt[24], g_linbase, 0xFFFFul, 0x92, 0x40);   /* data32 (B=1) — retfd_ss32 stack */
    /* test descriptors: base = our segment, 16-bit, limit max — so a VALID
     * code target executes our (16-bit) trampoline.  Access byte swept but with
     * S forced to 1 (bit4): system types (TSS/task-gate/call-gate) make a far
     * CALL/JMP perform a task switch / gate call into the descriptor's contents,
     * which here is garbage — out of scope (separate mechanism).  The remaining
     * 7 bits still vary present/code-vs-data/DPL/conforming/readable fully. */
    for (i = 0; i < NTEST_DESC; i++)
        set_desc(&g_gdt[(TBASE + i) * 8], g_linbase, 0xFFFFul,
                 (unsigned char)(i | 0x10), 0x00);
    /* GDT[LDT_GDT_IDX] = LDT descriptor (P=1, S=0, type=2), bounded to g_ldt;
     * mirror the GDT contents into the LDT so TI=1 selectors are deterministic
     * (defined within limit, #GP beyond) instead of reading undefined memory. */
    set_desc(&g_gdt[LDT_GDT_IDX * 8], g_linbase + (unsigned)(void *)g_ldt,
             (unsigned long)(sizeof(g_ldt) - 1), 0x82, 0x00);
    for (i = 0; i < (int)sizeof(g_ldt); i++) g_ldt[i] = g_gdt[i];
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

extern void run_suite(void);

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
    w16(&g_stub[62], (unsigned)(const void *)g_idtr_real);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_gate_off[i], 0x08, 0x86);
}

void main(void)
{
    int i;
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);   /* snapshot point (real mode) */

    /* Run mode + count, set by the host (`chk-cmd testcpu-cfg`) while halted at
     * the BREAK: bit15 sweep/checksum, bits14..0 per-form random count. */
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_tramp();
    build_engine();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(g_sweep ? " sweep" : " prng="); if (!g_sweep) e9hex(NPRNG, 4); e9c('\n');

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);   /* freeze virtual time (no IRQ backlog) */
    ((void (*)(void))(void *)g_stub)();          /* real -> PM16 -> run_suite -> real */
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        for (i = 0; i < NTESTS; i++) {
            e9s("[testcpu] "); e9s(g_tests[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
}
