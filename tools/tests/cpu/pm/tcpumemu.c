/*
 * tools/tests/cpu/pm/tcpumemu.c
 *
 * CPL3 (user) memory-access privilege arm of the axis-1 memory-access oracle —
 * the sibling of tcpumemp.c (which runs the whole PM trip at CPL0).  tcpumemp
 * covers every fault CPL0 can reach (segment limit/type #GP·#SS, paging #PF
 * P/RW, A/D, page-span); the ONE thing it structurally cannot reach is the
 * privilege-sensitive paging faults that only fire when the ACCESSOR is a user
 * (CPL3): a User accessing a SUPERVISOR page (U/S=0) → #PF(US=1), and a User
 * WRITE to a read-only USER page → #PF(RW,US) regardless of CR0.WP.  Plus #AC
 * (alignment check), which the SDM raises ONLY at CPL3 (CR0.AM=1 & EFLAGS.AC=1).
 * These are the exact jit legs tcpumemp never exercises: lmem_get's
 * `!((c->cpl==3)&&!h->us)` (handlers.c:116) and lmem_put's `uacc=(c->cpl==3)`
 * (handlers.c:158) — the paths real Windows / DOS-extender user code depends on.
 *
 * Technique (ported from tcpupm32.c's ring3 scaffold + tcpupf/tcpumemp paging):
 * the loop stays at CPL0 (so it can drive I/O logging without an IOPL #GP); each
 * case builds a 5-dword outer-IRETD frame and drops to ring 3, where a single
 * memory-access payload touches the test page and either RESOLVES or FAULTS.  A
 * fault switches back to ring 0 through the 32-bit TSS (SS0:ESP0), a per-vector
 * handler records the vector (+ #PF error code + CR2), and `recover` re-converges
 * to CPL0 and returns to C.  A resolve exits ring 3 via INT 0x45 → recover.  The
 * whole low 4 MB is identity-mapped USER (0x67) so ring-3 code/stack/data pages
 * are reachable at CPL3; only the swept TEST page's U/S·R/W decides the fault.
 *
 * Fold = fault vector (0xFFFF = resolve / 14 = #PF / 17 = #AC) + #PF error code +
 * CR2.  That is the oracle signal: golden(HV/KVM) and pure-jit must agree on
 * the CPL3 fault DECISION and its error code / CR2 byte-for-byte.  (The general
 * mem-operand data path is tcpumemp's job at CPL0; this arm isolates privilege.)
 *
 * STATUS: supervisor-page #PF (us_), user-RO-write #PF (uro_), and #AC across THREE
 * distinct memory-access choke points — mem-operand (ac_rw/rd/wd → lmem_get/put),
 * stack (ac_pshw/d,popw/d → stack_write/read via ih_push/pop + jit_helper_push/pop), and
 * string (ac_movs/stos/lods/scas/cmps → str_load_ref/store_ref via do_string).  Each
 * choke point had NO alignment check before this arm; the stack/string ones were the
 * follow-on the mem-operand #AC (commit 15c32af) explicitly deferred.  #NP/segment-load
 * privilege is a separate axis, not here.
 */
#include "testcpu_common.h"   /* e9 logging, PRNG, fold */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* LTR ax — load the task register (PM, CPL0).  0F 00 /3. */
extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

/* ---- descriptor tables / TSS -------------------------------------------- */
#define SEL_CODE0  0x08    /* code16 CPL0                                        */
#define SEL_DATA0  0x10    /* data16 CPL0 — C stack / DS / record space          */
#define SEL_STK32  0x18    /* data32 FLAT base-0 4GB B=1 DPL0 — CPL0/ring0 stack  */
#define SEL_CODE3  0x23    /* GDT[4] | RPL3 — code16 DPL3 (ring-3 code)           */
#define SEL_STK3   0x2B    /* GDT[5] | RPL3 — data32 FLAT B=1 DPL3 (ring-3 stack
                            *                 AND ring-3 flat data view)          */
#define SEL_TSS    0x30    /* GDT[6] — 32-bit TSS (type 9)                        */
#define NIDT       0x48    /* vectors 0..0x47 */

static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];     /* lidt back to the real-mode IVT */
static unsigned char  g_tss[104];         /* 32-bit TSS: ESP0 @ +4, SS0 @ +8 */
static unsigned long  g_linbase;          /* COMseg<<4 */

/* ---- scenario stacks (static => sweep-compared dirt) -------------------- */
static unsigned char  g_stkA[256];        /* CPL0 scenario scratch stack (flat SS:ESP) */
static unsigned char  g_stk0[256];        /* ring-0 stack via TSS SS0:ESP0             */
static unsigned char  g_stk3[256];        /* ring-3 stack (flat SS:ESP3)               */
static unsigned char  g_acbuf[256];       /* ring-3 user-RW scratch for stack/string #AC */
static unsigned long  g_ac_stk, g_ac_src, g_ac_dst;  /* misaligned LINEAR targets (baked) */

/* ---- paging (identity low-4MB USER + a swept test page) ----------------- */
static unsigned char  g_pdblock[8192];    /* over-alloc → 4 KB-aligned PD window */
static unsigned char  g_ptblock[8192];    /* over-alloc → 4 KB-aligned PT window */
static unsigned char  g_testblock[8192];  /* over-alloc → 4 KB-aligned test page */
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin;
static unsigned short g_test_idx;
static unsigned char *g_pt;               /* aligned PT host pointer (per-case PTE) */
static unsigned char  g_pgon[48], g_pgoff[24];  /* enable(PG+WP+AM)/disable paging SMC */

/* ---- per-case inputs (seeded in C before each scenario) ----------------- */
static unsigned long  g_espA;             /* CPL0 scratch stack top (LINEAR) w/ jitter */
static unsigned long  g_esp3;             /* ring-3 ESP (LINEAR) w/ jitter             */
static unsigned long  g_seed_fld;         /* EFLAGS image for the ring-3 IRETD frame   */

/* ---- recordings ---------------------------------------------------------- */
static unsigned short g_saved_sp;         /* C-stack SP (restored in recover)  */
static unsigned short g_pmfvec;           /* fault vector (0xFFFF = resolve)    */
static unsigned short g_pmferr;           /* #PF error code (P/RW/US low word)  */
static unsigned long  g_pmfcr2;           /* faulting linear address (CR2)      */
static unsigned long  g_results[32];   /* indexed by form (g_results[f]); NFORMS has grown past 16 */
static unsigned g_sweep, g_count;         /* run mode + per-form count */

static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }
static void w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0] = (unsigned char)(limit & 0xFF);        d[1] = (unsigned char)((limit >> 8) & 0xFF);
    d[2] = (unsigned char)(base & 0xFF);         d[3] = (unsigned char)((base >> 8) & 0xFF);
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
    p[0] = (unsigned char)(limit & 0xFF);           p[1] = (unsigned char)(limit >> 8);
    p[2] = (unsigned char)(linbase & 0xFF);         p[3] = (unsigned char)((linbase >> 8) & 0xFF);
    p[4] = (unsigned char)((linbase >> 16) & 0xFF); p[5] = (unsigned char)((linbase >> 24) & 0xFF);
}

/* ---- handlers + recover stub (SMC, runs in PM16 on a 32-bit ring-0 stack) - */
static unsigned char  g_hbuf[1024];
static int            g_hn;
static unsigned short g_recover;                 /* near offset (tiny model)  */
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v & 0xFF)); hb((unsigned char)(v >> 8)); }

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;

    /* recover: universal re-convergence point.  Reached by the ring-3 resolve exit
     * (INT 0x45, inter-ring → SS0:ESP0) and by every fault stub (jmp).  Reload the
     * data segs (a ring-3 delivery leaves DS = ring-3 flat or NULL), restore the C
     * data16 stack (SS:SP), pop callee-saved, ret to C.  sweep END marker at entry
     * closes the marker-bounded region for whichever path the scenario took. */
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }             /* out 0xE9,al  END marker   */
    /* clear CR0.TS|EM (kind 'N' set one before the ring-3 drop) so it never leaks
     * past a form.  OUTSIDE the marker region → not part of the compared state
     * (the #NM frame pushed INSIDE the region is).  No memory operand, so it is
     * safe before the DS reload.  CPL0 here (every path into recover is ring 0). */
    hb(0x0F); hb(0x20); hb(0xC0);                    /* mov eax,cr0               */
    hb(0x66); hb(0x25); hw(0xFFF3); hw(0xFFFF);      /* and eax,0xFFFFFFF3 (~TS|EM) */
    hb(0x0F); hb(0x22); hb(0xC0);                    /* mov cr0,eax               */
    hb(0xB8); hw(SEL_DATA0);                         /* mov ax,SEL_DATA0          */
    hb(0x8E); hb(0xD8);                              /* mov ds,ax                 */
    hb(0x8E); hb(0xC0);                              /* mov es,ax                 */
    hb(0x8E); hb(0xE0);                              /* mov fs,ax                 */
    hb(0x8E); hb(0xE8);                              /* mov gs,ax  (no PM sel leaks) */
    hb(0x8E); hb(0xD0);                              /* mov ss,ax (data16; shadow) */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);  /* mov sp,[g_saved_sp] */
    hb(0x5B); hb(0x5F); hb(0x5E); hb(0x5D);          /* pop bx; pop di; pop si; pop bp */
    hb(0xFC); hb(0xC3);                              /* cld; ret                  */

    /* per-vector fault stubs: reload DS, record the vector (+ err/CR2 for #PF),
     * jmp recover (frame abandoned — the CPU already switched to SS0:ESP0 on the
     * ring3→ring0 gate).  A generic "record vec + jmp recover" is errcode-agnostic
     * (it never pops the frame), so it is safe for every vector; vec 14 (#PF) alone
     * also captures the error-code low word (P/RW/US) off the 32-bit stack and CR2. */
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0);                     /* mov ax,SEL_DATA0          */
        hb(0x8E); hb(0xD8);                          /* mov ds,ax                 */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);  /* mov word[g_pmfvec],v */
        if (v == 14) {                               /* #PF: capture err (low word) + CR2 */
            hb(0x67); hb(0x8B); hb(0x04); hb(0x24);  /* mov ax,[esp] (addr32 → 32-bit stack top = errcode) */
            hb(0xA3); hw((unsigned)(void *)&g_pmferr); /* mov [g_pmferr],ax        */
            hb(0x0F); hb(0x20); hb(0xD0);            /* mov eax,cr2               */
            hb(0x66); hb(0xA3); hw((unsigned)(void *)&g_pmfcr2);  /* mov [g_pmfcr2],eax */
        }
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                 /* jmp near recover          */
    }
}

/* ---- ring-3 memory-access scenarios ------------------------------------- *
 * kind 'P' supervisor-page #PF : test PTE RW=1, US swept (0→#PF US=1, 1→resolve)
 * kind 'W' user-RO-write   #PF : test PTE US=1, RW swept (0→write #PF, 1→resolve)
 * kind 'A' alignment check #AC : test PTE present user RW; EFLAGS.AC swept, the
 *                                access is MISALIGNED (offset+1) → #AC(17) iff AC=1
 *   op: 0 read8 / 1 write8 / 2 read16 / 3 write16 / 4 read32 / 5 write32
 * kind 'S' stack   #AC (push/pop) : ESP set to a fixed-misaligned user-RW linear,
 *                                the stack access → #AC(17) iff AC=1.  This is the
 *                                stack_write/stack_read path (ih_push/ih_pop +
 *                                jit_helper_push/pop) — a DIFFERENT choke point from
 *                                'A' (lmem_get/put), so it exercises a separate fix.
 *   op: 0 push16 / 1 push32 / 2 pop16 / 3 pop32
 *       4 pusha / 5 pushad / 6 popa / 7 popad / 8 leave16 / 9 leave32
 *   ★4..9 는 §ac-stack (2026-08-27) 이 더한 것이다.  0..3 만 있던 동안 #AC 규칙이
 *   ih_push/ih_pop + jit_helper_push/pop 네 곳에만 손으로 들어갔고, 같은 stack_write/
 *   stack_read 를 지나는 형제들(PUSHA/POPA/LEAVE/RET/far CALL)엔 없다 — §ss-limit 과
 *   같은 배치다.  ★규칙이 «오라클이 태운 자리에만» 있었다.
 * kind 'T' string  #AC          : (E)SI/(E)DI set to a fixed-misaligned user-RW
 *                                linear, one non-REP element → #AC(17) iff AC=1.
 *                                This is the str_load_ref/str_store_ref path
 *                                (do_string) — a third distinct choke point.
 *   op: 0 movsw / 1 stosw / 2 lodsw / 3 scasw / 4 cmpsw (all esz=2, addr32)
 * kind 'U' string  #PF          : (E)SI/(E)DI at an ALIGNED linear whose test
 *                                PTE is NOT PRESENT (set_case leaves P=0), one
 *                                addr32 word element → #PF(vec 14, err P=0 + W
 *                                (STOSW write) + US (CPL3), CR2 = the linear).
 *                                Exercises do_string's str_probe → xlate_data
 *                                #PF classification — the in-jit delivery
 *                                that replaced the bare-xlate VM fallback (the
 *                                REP MOVSW/STOSW demand-paging storm).
 *   op: 1 stosw (ES:DI write) / 2 lodsw (DS:SI read)                             */
typedef struct { const char *tag; unsigned char kind, op, misalign; } form_t;
static const form_t g_forms[] = {
    { "us_rb",  'P', 0, 0 },   /* read8  through a (swept-supervisor) page */
    { "us_wb",  'P', 1, 0 },   /* write8                                   */
    { "us_rw",  'P', 2, 0 },   /* read16                                   */
    { "us_wd",  'P', 5, 0 },   /* write32                                  */
    { "uro_wb", 'W', 1, 0 },   /* write8  to a (swept-RO) user page         */
    { "uro_ww", 'W', 3, 0 },   /* write16                                  */
    { "ac_rw",  'A', 2, 1 },   /* misaligned read16  → #AC iff AC=1        */
    { "ac_rd",  'A', 4, 1 },   /* misaligned read32                        */
    { "ac_wd",  'A', 5, 1 },   /* misaligned write32                       */
    { "ac_pshw",'S', 0, 0 },   /* misaligned PUSH  (16-bit) → #AC iff AC=1  */
    { "ac_pshd",'S', 1, 0 },   /* misaligned PUSH  (32-bit)                */
    { "ac_popw",'S', 2, 0 },   /* misaligned POP   (16-bit)                */
    { "ac_popd",'S', 3, 0 },   /* misaligned POP   (32-bit)                */
    { "ac_psha",'S', 4, 0 },   /* misaligned PUSHA  (16-bit, 16B down)     */
    { "ac_pshad",'S',5, 0 },   /* misaligned PUSHAD (32-bit, 32B down)     */
    { "ac_popa",'S', 6, 0 },   /* misaligned POPA   (16-bit, 16B up)       */
    { "ac_popad",'S',7, 0 },   /* misaligned POPAD  (32-bit, 32B up)       */
    { "ac_leavw",'S',8, 0 },   /* misaligned LEAVE  (16-bit: SP=BP; pop bp)*/
    { "ac_leavd",'S',9, 0 },   /* misaligned LEAVE  (32-bit)               */
    { "ac_movs",'T', 0, 0 },   /* misaligned MOVSW → #AC iff AC=1          */
    { "ac_stos",'T', 1, 0 },   /* misaligned STOSW                         */
    { "ac_lods",'T', 2, 0 },   /* misaligned LODSW                         */
    { "ac_scas",'T', 3, 0 },   /* misaligned SCASW                         */
    { "ac_cmps",'T', 4, 0 },   /* misaligned CMPSW                         */
    { "pf_stos",'U', 1, 0 },   /* STOSW → not-present page  → #PF(P0,W1,US1) */
    { "pf_lods",'U', 2, 0 },   /* LODSW ← not-present page  → #PF(P0,W0,US1) */
    { "ud_ud0", 'D', 0, 0 },   /* UD0 (0F FF) at CPL3       → #UD(vec6,no err) */
    { "ud_ud1", 'D', 1, 0 },   /* UD1 (0F B9)               → #UD              */
    { "ud_ud2", 'D', 2, 0 },   /* UD2 (0F 0B)               → #UD              */
    { "nm_fnits",'N', 0, 0 },  /* FNINIT (db e3) w/ CR0.TS  → #NM(vec7,no err) */
    { "nm_fniem",'N', 1, 0 },  /* FNINIT         w/ CR0.EM  → #NM(vec7)        */
    { "nm_fnclx",'N', 2, 0 },  /* FNCLEX (db e2) w/ CR0.TS  → #NM(vec7)        */
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

static unsigned char g_scn[NFORMS][128];   /* string payloads are longer; [128] margin (see ⑨) */
static unsigned char *g_sb;
static int            g_sn;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v & 0xFF)); se((unsigned char)(v >> 8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v >> 8)); se((unsigned char)(v >> 16)); se((unsigned char)(v >> 24)); }

/* one ring-3 memory access at flat linear `lin` (SEL_STK3 base 0 → offset = lin,
 * addr32 moffs).  Accumulator moffs forms (A0-A3) keep the payload tiny. */
static void emit_access(unsigned char op, unsigned long lin)
{
    switch (op) {
        case 0: se(0x67); se(0xA0); sd(lin); break;              /* mov al,[lin]  */
        case 1: se(0x67); se(0xA2); sd(lin); break;              /* mov [lin],al  */
        case 2: se(0x67); se(0xA1); sd(lin); break;              /* mov ax,[lin]  */
        case 3: se(0x67); se(0xA3); sd(lin); break;              /* mov [lin],ax  */
        case 4: se(0x67); se(0x66); se(0xA1); sd(lin); break;    /* mov eax,[lin] */
        case 5: se(0x67); se(0x66); se(0xA3); sd(lin); break;    /* mov [lin],eax */
    }
}

/* kind 'D' — emit a UD-raising opcode at ring 3 (always #UD: vec 6, NO error
 * code; decode-time, touches no memory → no PTE/TLB dependence).  op 0=UD0(0F FF)
 * 1=UD1(0F B9) 2=UD2(0F 0B).  A ModRM (C0) follows UD0/UD1 — some decoders take
 * one; harmless for UD2, and the #UD fires on the opcode either way. */
static void emit_ud(unsigned char op)
{
    se(0x0F);
    switch (op) {
        case 0: se(0xFF); se(0xC0); break;   /* UD0 */
        case 1: se(0xB9); se(0xC0); break;   /* UD1 */
        case 2: se(0x0B);           break;   /* UD2 */
    }
}

/* kind 'N' — an x87 CONTROL op at ring 3 with CR0.TS (op 0/2) or CR0.EM (op 1)
 * pre-set by build_scenarios in the CPL0 prologue.  Control (no-wait) ops stay on
 * the ih_x87 delegation path (jit.c x87_reg_class → X87RC_NONE), which is where
 * this close's x87_nm_fault lives — so the #NM (vec 7, NO error code) is delivered
 * in-jit (Bochs prepareFPU: EM||TS → #NM).  op 0/1 = FNINIT (db e3), op 2 =
 * FNCLEX (db e2).  (A REG x87 op like FLD1/D9 E8 would instead compile to a NATIVE
 * x87 block — a separate mechanism with its own CR0.EM|TS guard — so it is NOT used
 * here: this form verifies the delegation #NM path this close touches.) */
static void emit_nm(unsigned char op)
{
    if (op == 2) { se(0xDB); se(0xE2); }     /* fnclex (delegation control op) */
    else         { se(0xDB); se(0xE3); }     /* fninit                         */
}

/* kind 'S' — point ESP at a fixed-misaligned user-RW linear (SS = SEL_STK3 flat
 * B=1), then a single PUSH/POP.  ESP is clobbered but the exit (INT 0x45) and any
 * #AC both switch to SS0:ESP0 via the TSS, so ring-3 ESP need not survive. */
static void emit_stack(unsigned char op)
{
    /* LEAVE 는 주소를 ESP 가 아니라 EBP 에서 가져온다 (ESP<-EBP; POP BP). */
    if (op >= 8) { se(0x66); se(0xBD); sd(g_ac_stk); }   /* mov ebp, g_ac_stk (odd) */
    else         { se(0x66); se(0xBC); sd(g_ac_stk); }   /* mov esp, g_ac_stk (odd) */
    switch (op) {
        case 0: se(0x50);            break;  /* push ax  (16-bit, [esp-2]) */
        case 1: se(0x66); se(0x50);  break;  /* push eax (32-bit, [esp-4]) */
        case 2: se(0x58);            break;  /* pop ax   (16-bit, [esp])   */
        case 3: se(0x66); se(0x58);  break;  /* pop eax  (32-bit, [esp])   */
        /* g_acbuf[256] 안에 다 들어간다: g_ac_stk = &g_acbuf[128]|1 이므로
         * PUSHAD 는 [97,129), POPAD 는 [129,161) 를 건드린다. */
        case 4: se(0x60);            break;  /* pusha    (16-bit, 8x2 down) */
        case 5: se(0x66); se(0x60);  break;  /* pushad   (32-bit, 8x4 down) */
        case 6: se(0x61);            break;  /* popa     (16-bit, 8x2 up)   */
        case 7: se(0x66); se(0x61);  break;  /* popad    (32-bit, 8x4 up)   */
        case 8: se(0xC9);            break;  /* leave    (16-bit)           */
        case 9: se(0x66); se(0xC9);  break;  /* leave    (32-bit)           */
    }
}

/* kind 'T' — ES = SEL_STK3 (flat user), (E)SI/(E)DI at fixed-misaligned user-RW
 * linears, one addr32 word-element string op (no REP → single element). */
static void emit_string(unsigned char op)
{
    se(0x8E); se(0xC0);                      /* mov es,ax  (ax=SEL_STK3)  */
    se(0x66); se(0xBE); sd(g_ac_src);        /* mov esi, g_ac_src (odd)   */
    se(0x66); se(0xBF); sd(g_ac_dst);        /* mov edi, g_ac_dst (odd)   */
    se(0x67);                                /* addr32 (use ESI/EDI)      */
    switch (op) {
        case 0: se(0xA5); break;             /* movsw  [es:edi],[ds:esi]  */
        case 1: se(0xAB); break;             /* stosw  [es:edi]  (AB word, not AA=byte) */
        case 2: se(0xAD); break;             /* lodsw  [ds:esi]  (AD word, not AC=byte) */
        case 3: se(0xAF); break;             /* scasw  [es:edi]  (AF word, not AE=byte) */
        case 4: se(0xA7); break;             /* cmpsw  [ds:esi],[es:edi]  */
    }
}

/* kind 'U' — string #PF: point (E)SI/(E)DI at an aligned linear whose PTE is
 * NOT PRESENT (set_case leaves P=0), one addr32 word element → #PF(P=0) on the
 * DS:SI read (LODSW) or ES:DI write (STOSW).  Exercises do_string's str_probe →
 * xlate_data #PF classification — the IN-JIT delivery that replaced the bare
 * VM fallback (the KRNL386 / VGA-BIOS REP MOVSW/STOSW demand-paging storm). */
static void emit_string_pf(unsigned char op, unsigned long lin)
{
    se(0x8E); se(0xC0);                      /* mov es,ax  (ax=SEL_STK3)  */
    se(0x66); se(0xBE); sd(lin);             /* mov esi, lin  (aligned)   */
    se(0x66); se(0xBF); sd(lin);             /* mov edi, lin  (aligned)   */
    se(0x67);                                /* addr32 (use ESI/EDI)      */
    switch (op) {
        case 1: se(0xAB); break;             /* stosw [es:edi] → #PF write (err P0|W|US) */
        case 2: se(0xAD); break;             /* lodsw [ds:esi] → #PF read  (err P0|US)   */
    }
}

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        const form_t *t = &g_forms[f];
        unsigned base = (unsigned)(void *)g_scn[f];
        int patch;
        g_sb = g_scn[f]; g_sn = 0;

        /* prologue (CPL0): save C stack, switch to the flat 32-bit CPL0 stack, seed
         * EFLAGS, flush the TLB (ring 3 cannot invlpg — the per-case PTE rewrite must
         * take effect), then drop to ring 3 via the outer IRETD. */
        /* ★BX 도 지킨다 (§ac-stack, 2026-08-27).  원래 bp/si/di 셋만 저장했는데,
         * POPA/POPAD 폼은 BX 까지 게스트 스택 쓰레기로 덮는다 — 16비트 C 가 BX 를
         * 살아남는다고 가정하면 run_suite 루프가 길을 잃고 스위트가 «begin 만 찍고
         * 멈춘다».  마커 영역 밖(CPL0 C 스택)이라 비교 상태에 안 들어간다. */
        se(0x55); se(0x56); se(0x57); se(0x53);       /* push bp; si; di; bx       */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);  /* mov [g_saved_sp],sp */
        se(0xB8); sw(SEL_STK32);                      /* mov ax,SEL_STK32          */
        se(0x8E); se(0xD0);                           /* mov ss,ax (flat B=1)      */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);    /* mov esp,[g_espA] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);/* push dword [eflags] */
        se(0x66); se(0x9D);                           /* popfd                     */
        if (g_sweep) { se(0xE6); se(0xE9); }          /* START marker — BEFORE the flush, so the replayed
                                                       * region RE-EXECUTES the mov cr3 and each engine flushes
                                                       * its own TLB (JIT SW vs CPU HW), then walks the restored
                                                       * PTEs fresh.  Placed AFTER the flush (its former spot) the
                                                       * region could not reproduce its TLB precondition — the TLB
                                                       * is not in the snapshot and the two engines hold separate,
                                                       * un-migratable TLBs — so a replay/transition leg saw a
                                                       * stale-vs-fresh split → flaky #PF-vs-resolve. */
        se(0x0F); se(0x20); se(0xD8);                 /* mov eax,cr3               */
        se(0x0F); se(0x22); se(0xD8);                 /* mov cr3,eax  (TLB flush)  */

        /* kind 'N': set CR0.TS (op 0/2) or CR0.EM (op 1) at CPL0 so the ring-3 x87
         * op takes the #NM availability fault.  Inside the sweep-marked region so
         * each engine re-applies it on replay (like the mov cr3 above).  recover
         * clears TS|EM afterwards (outside the region) so it never leaks. */
        if (t->kind == 'N') {
            se(0x0F); se(0x20); se(0xC0);             /* mov eax,cr0               */
            se(0x66); se(0x0D); sd(t->op == 1 ? 0x4ul : 0x8ul); /* or eax,EM:TS    */
            se(0x0F); se(0x22); se(0xC0);             /* mov cr0,eax               */
        }

        /* outer IRETD frame → ring 3 (SS3,ESP3,EFLAGS,CS3,EIP3) */
        se(0x66); se(0x68); sd(SEL_STK3);             /* push dword SS3            */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);    /* push dword [esp3] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);/* push dword [eflags] */
        se(0x66); se(0x68); sd(SEL_CODE3);            /* push dword CS3            */
        se(0x66); se(0x68); patch = g_sn; sd(0);      /* push dword EIP3 (backpatch)*/
        se(0x66); se(0xCF);                           /* iretd → ring 3            */
        w32(&g_scn[f][patch], (unsigned long)(base + g_sn));   /* EIP3 → ring-3 payload */

        /* ring 3 (CPL3): reload DS = SEL_STK3 (flat DPL3; the outer IRETD dropped
         * SEL_DATA0, DPL0<CPL3 → NULL), do the access, exit via INT 0x45.  A fault
         * instead vectors to ring 0 and never returns here. */
        se(0xB8); sw(SEL_STK3);                       /* mov ax,SEL_STK3           */
        se(0x8E); se(0xD8);                           /* mov ds,ax                 */
        if (t->kind == 'S')      emit_stack(t->op);   /* push/pop via stack path   */
        else if (t->kind == 'T') emit_string(t->op);  /* movs/stos/... via str path*/
        else if (t->kind == 'U') emit_string_pf(t->op, g_test_lin);  /* string #PF (not-present page) */
        else if (t->kind == 'D') emit_ud(t->op);      /* UD0/1/2 → #UD (vec6)      */
        else if (t->kind == 'N') emit_nm(t->op);      /* FNINIT/FLD1 → #NM (vec7)  */
        else                     emit_access(t->op, g_test_lin + t->misalign);
        se(0xCD); se(0x45);                           /* int 0x45 → recover (exit) */
        se(0xF4);                                     /* hlt (never reached)       */
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real -------------- */
static const unsigned char g_stub_tmpl[] = {
    0xFA,                               /*  0: cli                            */
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [g_gdtr]      patch @4    */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [g_idtr]      patch @9    */
    0x0F, 0x20, 0xC0,                   /* 11: mov eax,cr0                    */
    0x0C, 0x01,                         /* 14: or al,1                        */
    0x0F, 0x22, 0xC0,                   /* 16: mov cr0,eax                    */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20     */
    /* pm_entry @24: */
    0xB8, 0x10, 0x00,                   /* 24: mov ax,0x10  (data16 sel)      */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 27: mov ds/es/ss,ax                */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34   */
    0xFF, 0xD0,                         /* 36: call ax                        */
    0x0F, 0x20, 0xC0,                   /* 38: mov eax,cr0                    */
    0x24, 0xFE,                         /* 41: and al,0xFE                    */
    0x0F, 0x22, 0xC0,                   /* 43: mov cr0,eax                    */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 46: jmp seg:real  off@47 seg@49    */
    /* real_entry @51: */
    0x8C, 0xC8,                         /* 51: mov ax,cs                      */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 53: mov ds/es/ss,ax                */
    0x0F, 0x01, 0x1E, 0x88, 0x88,       /* 59: lidt [g_idtr_real] patch @62   */
    0xFB,                               /* 64: sti                            */
    0xC3,                               /* 65: ret                            */
};
static unsigned char g_stub[96];

/* ---- paging enable/disable SMC (CPL0, in PM16) --------------------------- *
 * pgon: load CR3 = PD phys, set CR0.PG|WP|AM (AM = 0x40000: alignment-check
 * enable, required for #AC to fire at CPL3).  pgoff: clear the three bits. */
static void build_pg(void)
{
    int n = 0;
    g_pgon[n++]=0x66; g_pgon[n++]=0xB8; w32(&g_pgon[n], g_pd_lin); n+=4;   /* mov eax,pd_phys */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xD8;                  /* mov cr3,eax     */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xC0;                  /* mov eax,cr0     */
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], 0x80050000UL); n+=4; /* or eax,PG|WP|AM */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xC0;                  /* mov cr0,eax     */
    g_pgon[n++]=0xC3;                                                      /* ret             */
    n = 0;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xC0;               /* mov eax,cr0     */
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], 0x7FFAFFFFUL); n+=4; /* and eax,~(PG|WP|AM) */
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xC0;               /* mov cr0,eax     */
    g_pgoff[n++]=0xC3;                                                     /* ret             */
}

/* ---- per-case seeding / checksum fold (run in PM16) ---------------------- */
#define NPRNG 600

static void set_case(const form_t *t)
{
    unsigned long fl = 0x00000002UL;                          /* fixed bit 1     */
    /* EFLAGS.AC swept for every #AC kind ('A' mem-operand / 'S' stack / 'T' string) */
    if ((t->kind == 'A' || t->kind == 'S' || t->kind == 'T') && (prng16() & 1u))
        fl |= (1UL << 18);                                    /* EFLAGS.AC (swept) */
    g_seed_fld = fl;
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_esp3 = g_linbase + (unsigned long)(unsigned)(void *)g_stk3
             + sizeof(g_stk3) - ((prng16() & 7u) << 2);
    w32(&g_tss[4], g_linbase + (unsigned long)(unsigned)(void *)g_stk0
                   + sizeof(g_stk0) - ((prng16() & 7u) << 2));    /* TSS.ESP0 */

    /* test-page PTE (remaps to its own identity frame; only U/S·R/W vary).  A+D
     * pre-set (0x60) so a resolve leg owes no A/D writeback (no sweep dirt). */
    {
        unsigned long f = (g_test_lin & ~0xFFFul) | 0x60ul;   /* frame + A + D    */
        if (t->kind == 'P')      f |= 0x03ul | ((prng16() & 1u) ? 0x04ul : 0ul);  /* RW; US swept */
        else if (t->kind == 'W') f |= 0x05ul | ((prng16() & 1u) ? 0x02ul : 0ul);  /* US; RW swept */
        else if (t->kind == 'U') { /* leave P=0 (frame+A+D, not present) → string access #PFs */ }
        else                     f |= 0x07ul;                                     /* present user RW */
        w32(&g_pt[(unsigned)g_test_idx * 4], f);
    }
    g_pmfvec = 0xFFFF; g_pmferr = 0; g_pmfcr2 = 0;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, g_pmfcr2);
    return h;
}

static void run_one(int f) { ((void (*)(void))(void *)g_scn[f])(); }

void run_suite(void)
{
    int f, i;
    unsigned long *pt;
    g_rng = 0x12345678UL;

    /* build the page tables (PG still off): identity-map the low 4 MB as USER
     * (0x67 = present, RW, U/S=1, A, D) so ring-3 code/stack/data pages are all
     * reachable at CPL3; PD[0] = PT | present,RW,US,A (0x27) — the PDE U/S must be
     * 1 or the effective U/S ANDs to supervisor and every CPL3 access would #PF. */
    pt = (unsigned long *)(g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock));
    g_pt = (unsigned char *)pt;
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x67);
    {
        unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
        for (i = 0; i < 1024; i++) w32(&pd[i * 4], 0);
        w32(&pd[0], g_pt_lin | 0x27);
    }

    load_tr(SEL_TSS);                           /* ring-change deliveries need TR */
    ((void (*)(void))(void *)g_pgon)();          /* enable paging + WP + AM       */
    for (f = 0; f < NFORMS; f++) {
        if (g_sweep) {
            unsigned n = g_count ? g_count : 8, k;
            for (k = 0; k < n; k++) { set_case(&g_forms[f]); run_one(f); }
        } else {
            unsigned long h = 0x811c9dc5UL;
            unsigned n = g_count ? g_count : NPRNG, k;
            for (k = 0; k < n; k++) { set_case(&g_forms[f]); run_one(f); h = fold_case(h); }
            g_results[f] = h;
        }
    }
    ((void (*)(void))(void *)g_pgoff)();          /* disable paging (back to flat PM16) */
}

/* ---- table / stub builders (real mode) ----------------------------------- */
extern void run_suite(void);

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1 * 8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0          */
    set_desc(&g_gdt[2 * 8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0          */
    set_desc(&g_gdt[3 * 8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* data32 FLAT DPL0 B=1 */
    set_desc(&g_gdt[4 * 8], g_linbase, 0xFFFFul, 0xFA, 0x00);   /* code16 DPL3          */
    set_desc(&g_gdt[5 * 8], 0ul, 0xFFFFFul, 0xF2, 0xC0);        /* data32 FLAT DPL3 B=1 */
    set_desc(&g_gdt[6 * 8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);   /* 32-bit TSS (type 9)  */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                  /* SS0 (32-bit TSS @ +8) */
    /* ESP0 (+4) per-case seeded in set_case() */

    /* 4 KB-aligned linear addrs for PD / PT / test page (identity => phys) */
    g_pd_lin   = (g_linbase + (unsigned)(void *)g_pdblock   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void *)g_ptblock   + 0xFFFul) & ~0xFFFul;
    g_test_lin = (g_linbase + (unsigned)(void *)g_testblock + 0xFFFul) & ~0xFFFul;
    g_test_idx = (unsigned short)(g_test_lin >> 12);

    /* Fixed-misaligned (odd) user-RW linears for the stack/string #AC forms.  All in
     * the identity-mapped low-4MB USER window (g_acbuf is a COM static).  Odd offset
     * makes every word/dword access straddle a natural boundary → #AC iff EFLAGS.AC. */
    g_ac_stk = (g_linbase + (unsigned long)(unsigned)(void *)g_acbuf + 128) | 1ul;  /* push/pop target */
    g_ac_src = (g_linbase + (unsigned long)(unsigned)(void *)g_acbuf +  16) | 1ul;  /* DS:SI          */
    g_ac_dst = (g_linbase + (unsigned long)(unsigned)(void *)g_acbuf +  48) | 1ul;  /* ES:DI          */

    build_pg();

    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)                                    /* fault capture (386 gates, DPL0) */
        set_gate(&g_idt[i * 8], g_fault_off[i], SEL_CODE0, 0x8E);
    set_gate(&g_idt[0x45 * 8], g_recover, SEL_CODE0, 0xEE);     /* ring-3 resolve exit (DPL3) */
}

static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)g_stub;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  (unsigned)(void *)g_gdtr);
    w16(&g_stub[9],  (unsigned)(void *)g_idtr);
    w16(&g_stub[20], base + 24);                    /* far jmp -> pm_entry     */
    w16(&g_stub[34], (unsigned)(void *)run_suite);
    w16(&g_stub[47], base + 51);                    /* far jmp -> real_entry   */
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], (unsigned)(void *)g_idtr_real);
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
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);   /* hold any latched IRQ */
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);       /* entry BREAK                 */
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);   /* freeze guest time           */

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_scenarios();
    build_idt();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    e9s(g_sweep ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (g_sweep ? 8u : (unsigned)NPRNG), 4); e9c('\n');

    ((void (*)(void))(void *)g_stub)();         /* real -> PM16 -> suite -> real */

    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);   /* restore PIC for DOS */
    irq_on();
}
