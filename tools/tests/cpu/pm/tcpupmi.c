/*
 * tools/tests/tcpupmi.c
 *
 * Protected-mode INT/IRET ring-transition exerciser — the CLS_PMI arm of the
 * TESTCPU oracle (PM track Phase 2-②).  Targets the paths implicated in the
 * Tyrian/RTM ring-0 stack derail that forced the do_iret TEMP GATE (ee9c0ba):
 *   - same-ring INT n + IRET through 16-bit (0x86/0x87) and 32-bit (0x8E/0x8F)
 *     interrupt/trap gates,
 *   - IRET to outer privilege (ring 0 -> 3), 16-bit and IRETD variants,
 *   - ring 3 -> 0 INT n through a DPL=3 gate (TSS SS0:SP0 stack switch),
 *   - ring 3 INT n through a gate whose target is a CONFORMING code segment:
 *     CPL stays 3, no stack switch, frame pushed on the ring-3 stack (the
 *     same-privilege delivery path with cpl=3, distinct from the cpl=0 forms),
 *   - the RTM re-arm protocol: the handler rewrites TSS.SP0 mid-cycle so each
 *     successive delivery lands on a drifted ring-0 stack,
 *   - a handler that mutates the stacked FLAGS image before IRET (image wins
 *     over live flags),
 *   - outer-privilege IRET return (ring 0 -> 3) that folds the DS/ES/FS/GS
 *     null-out (do_iret validate_seg_regs): DPL0 data nulled, DPL3 data kept,
 *     conforming code kept — the null decision no earlier form folds,
 *   - a ring-3 IRET whose return CS has RPL < CPL -> #GP(sel), the reject edge
 *     no CPL0-executed IRET can reach,
 *   - far RET return-CS classification (ih_retf): the same reject edges as the
 *     IRET forms above, reached on the RETF path the pmc forms only hit on
 *     success.
 *
 * Built on the 6a/6c PM16 machinery (GDT + real->PM16->real stub + the
 * DBG_TSC_PAUSE virtual-time freeze).  Adds: a 16-bit TSS (type 1) + LTR,
 * DPL=3 code/data descriptors, and DPL=3 IDT gates.  Each form is a whole
 * SCENARIO (multi-instruction, possibly multi-ring round trip), not a single
 * SMC template — the sweep markers bracket the entire round trip, which the
 * marker-bounded region differential handles (proven by pm16).
 *
 * All scenario stack traffic happens on STATIC buffers (g_stkA scratch ring-0
 * stack, g_stk0 TSS ring-0 stack), never the C runtime stack, so the sweep's
 * dirtied-RAM compare covers every frame byte the deliveries write (the
 * markverify dead-band exclusion only shadows the runtime stack).  Faults and
 * the ring-3 exit INT recover via a longjmp-style stub that restores the saved
 * CPL0 SS:SP and returns to C — abandoned frames stay on the static buffers as
 * compared dirt.
 */
#include "testcpu_common.h"   /* e9 logging, PRNG, fold */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* LTR ax — load the task register (PM, CPL0).  0F 00 /3. */
extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

/* ---- descriptor tables / TSS -------------------------------------------- */
#define SEL_CODE0  0x08
#define SEL_DATA0  0x10
#define SEL_CODE3  0x1B    /* GDT[3] | RPL 3 */
#define SEL_DATA3  0x23    /* GDT[4] | RPL 3 */
#define SEL_TSS    0x28
#define SEL_NP     0x30    /* GDT[6] | RPL 0 — a NOT-present data desc (→ #NP on load) */
#define SEL_CONF   0x38    /* GDT[7] | RPL 0 — a CONFORMING code desc (gate target that
                            * keeps CPL unchanged → CPL3 delivery, no stack switch) */
#define SEL_NPC    0x40    /* GDT[8] | RPL 0 — a NOT-present CODE desc (IRET return-CS → #NP) */
#define SEL_LIMc   0x48    /* GDT[9] | RPL 0 — a code desc w/ a SMALL limit (IRET EIP>limit → #GP(0)) */
#define VEC_GPDPL  0x48    /* a present, valid-type, DPL=0 int gate — a ring-3 (CPL3) software
                            * INT through it faults #GP(vec*8+2) (gate DPL<CPL, the sole reason) */
#define NIDT       0x49    /* vectors 0..0x48 (0x48 = the DPL0 gate-DPL #GP test gate) */

static unsigned char  g_gdt[10 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];     /* lidt back to the real-mode IVT */
static unsigned char  g_tss[44];          /* 16-bit TSS: SP0 @ +2, SS0 @ +4 */
static unsigned long  g_linbase;

/* ---- scenario stacks (static => sweep-compared dirt) -------------------- */
static unsigned char  g_stkA[256];        /* CPL0 scenario scratch stack      */
static unsigned char  g_stk0[256];        /* ring-0 stack via TSS SS0:SP0     */
static unsigned char  g_stk3[256];        /* ring-3 stack (SP source only)    */

/* ---- per-case inputs (seeded in C before each scenario) ----------------- */
static unsigned short g_spA;              /* scratch stack top w/ jitter      */
static unsigned short g_sp3;              /* ring-3 SP w/ jitter              */
static unsigned long  g_sp3d;             /* dword copy (IRETD entry frame)   */
static unsigned short g_seed_fl;          /* FLAGS image (16-bit frames+popf) */
static unsigned long  g_seed_fld;         /* EFLAGS image (32-bit entry)      */
static unsigned short g_in_bx, g_in_cx, g_in_si, g_in_di;

/* ---- recordings ---------------------------------------------------------- */
static unsigned short g_saved_sp;         /* longjmp target (runtime stack)   */
static unsigned short g_h_n;              /* handler-entry sequence counter   */
static unsigned short g_h_sp[8];          /* per-entry SP (TSS switch proof)  */
static unsigned short g_h_ss[8];          /* per-entry SS selector            */
static unsigned short g_out_fl, g_out_bx, g_out_cx, g_out_si, g_out_di;
static unsigned short g_pmfvec;           /* fault vector (0xFFFF = none)     */
static unsigned long  g_results[48];      /* >= NFORMS (indexed by form in cksum mode) */
static unsigned g_sweep, g_count;         /* run mode + per-form count (set in main before
                                           * build_handlers/build_scenarios, which sweep-gate
                                           * the body-bounding markers) */

static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }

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

/* ---- handlers + recover stub (SMC, runs in PM16) ------------------------ *
 * recover = longjmp to the saved CPL0 context: reload DS/ES, capture the live
 * flags + flowed registers, restore SS:SP, pop callee-saved, ret to C.  Every
 * path out of a scenario ends here: the same-ring tail jmps to it, the ring-3
 * exit INT (0x45) gates straight into it (its frame is abandoned on g_stk0),
 * and the 32 fault stubs jump to it after recording the vector. */
static unsigned char  g_hbuf[768];
static int            g_hn;
static unsigned short g_recover;                 /* near offsets (tiny model) */
static unsigned short g_h_i16, g_h_i32, g_h_rearm, g_h_flip, g_h_conf;
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v & 0xFF)); hb((unsigned char)(v >> 8)); }

/* shared record body: push ds/ax/bx, DS=dsel, g_h_sp[n&7]=entry SP,
 * g_h_ss[n&7]=SS, n++.  Entry SP = sp+6 (the three 16-bit pushes).  dsel picks
 * the data selector: SEL_DATA0 for CPL0 handlers, SEL_DATA3 for the conforming
 * handler (which runs at the caller's CPL3 — a CPL0 data load would #GP). */
static void emit_record(unsigned dsel)
{
    hb(0x1E); hb(0x50); hb(0x53);                 /* push ds; push ax; push bx */
    hb(0xB8); hw(dsel);                           /* mov ax,dsel               */
    hb(0x8E); hb(0xD8);                           /* mov ds,ax                 */
    hb(0x8B); hb(0x1E); hw((unsigned)(void *)&g_h_n);   /* mov bx,[g_h_n]      */
    hb(0x83); hb(0xE3); hb(0x07);                 /* and bx,7                  */
    hb(0xD1); hb(0xE3);                           /* shl bx,1                  */
    hb(0x8B); hb(0xC4);                           /* mov ax,sp                 */
    hb(0x05); hw(6);                              /* add ax,6                  */
    hb(0x89); hb(0x87); hw((unsigned)(void *)g_h_sp);   /* mov [bx+g_h_sp],ax  */
    hb(0x8C); hb(0xD0);                           /* mov ax,ss                 */
    hb(0x89); hb(0x87); hw((unsigned)(void *)g_h_ss);   /* mov [bx+g_h_ss],ax  */
    hb(0xFF); hb(0x06); hw((unsigned)(void *)&g_h_n);   /* inc word [g_h_n]    */
}
static void emit_tail(int is32)
{
    hb(0x5B); hb(0x58); hb(0x1F);                 /* pop bx; pop ax; pop ds    */
    if (is32) hb(0x66);
    hb(0xCF);                                     /* iret / iretd              */
}

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;

    /* recover stub (emitted first so stubs/scenarios can reference it) — the
     * universal re-convergence point: same-ring tail, ring-3 exit INT 0x45, and
     * every fault stub all land here.  sweep: an END marker (E6 E9) at its entry
     * closes the marker-bounded region for whichever path the scenario took
     * (delivery/round-trip complete, abandoned frames live on the static stacks). */
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }
    hb(0xB8); hw(SEL_DATA0);                      /* mov ax,SEL_DATA0          */
    hb(0x8E); hb(0xD8);                           /* mov ds,ax                 */
    hb(0x8E); hb(0xC0);                           /* mov es,ax                 */
    hb(0x8E); hb(0xE0);                           /* mov fs,ax (oseg16 leaves a */
    hb(0x8E); hb(0xE8);                           /* mov gs,ax  PM sel here → reset
                                                   * so no PM selector leaks to
                                                   * real-mode DOS after the suite) */
    hb(0x9C); hb(0x58);                           /* pushf; pop ax             */
    hb(0xA3); hw((unsigned)(void *)&g_out_fl);    /* mov [g_out_fl],ax         */
    hb(0x89); hb(0x1E); hw((unsigned)(void *)&g_out_bx);
    hb(0x89); hb(0x0E); hw((unsigned)(void *)&g_out_cx);
    hb(0x89); hb(0x36); hw((unsigned)(void *)&g_out_si);
    hb(0x89); hb(0x3E); hw((unsigned)(void *)&g_out_di);
    hb(0xB8); hw(SEL_DATA0);                      /* mov ax,SEL_DATA0          */
    hb(0x8E); hb(0xD0);                           /* mov ss,ax (shadow: mov sp)*/
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);  /* mov sp,[...]    */
    hb(0x5F); hb(0x5E); hb(0x5D);                 /* pop di; pop si; pop bp    */
    hb(0xFC); hb(0xC3);                           /* cld; ret                  */

    /* test handlers */
    g_h_i16 = (unsigned short)(base + g_hn);
    emit_record(SEL_DATA0); emit_tail(0);

    g_h_i32 = (unsigned short)(base + g_hn);
    emit_record(SEL_DATA0); emit_tail(1);

    g_h_rearm = (unsigned short)(base + g_hn);    /* + TSS.SP0 -= 0x18 (RTM re-arm) */
    emit_record(SEL_DATA0);
    hb(0x83); hb(0x2E); hw((unsigned)(void *)&g_tss[2]); hb(0x18);  /* sub word [g_tss+2],0x18 */
    emit_tail(0);

    g_h_flip = (unsigned short)(base + g_hn);     /* + flip stacked FLAGS image */
    emit_record(SEL_DATA0);
    hb(0x8B); hb(0xDC);                           /* mov bx,sp                 */
    hb(0x81); hb(0x77); hb(0x0A); hw(0x0CD5);     /* xor word [bx+10],0x0CD5   */
    emit_tail(0);

    /* conforming handler: reached by INT from ring 3 through a gate whose target
     * is a CONFORMING code segment (SEL_CONF).  A conforming target leaves CPL
     * unchanged → this body runs at CPL3 with NO stack switch (frame + the three
     * pushes land on the ring-3 stack g_stk3).  It must be CPL3-safe: DS is loaded
     * from SEL_DATA3 (a CPL0 data selector would #GP at CPL3).  Records like the
     * others, then a same-ring IRET back to ring 3. */
    g_h_conf = (unsigned short)(base + g_hn);
    emit_record(SEL_DATA3); emit_tail(0);

    /* fault stubs: record the vector, longjmp to recover (frame abandoned).
     * Reload DS first: a fault delivered FROM ring 3 (e.g. r3gp16) arrives with
     * DS still holding the ring-0 selector the privilege-lowering IRET NULLed
     * (DPL0 < CPL3), so the DS-relative [g_pmfvec] store would #GP → #DF → triple
     * fault on real hardware.  AX is dead here (recover recaptures nothing from
     * it), so clobbering it to reload DS is free. */
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0);                   /* mov ax, SEL_DATA0          */
        hb(0x8E); hb(0xD8);                        /* mov ds, ax                 */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);              /* jmp near recover          */
    }
}

/* ---- scenarios (SMC, one buffer per form) -------------------------------- *
 * kind 0 (same-ring):  CPL0, switch to g_stkA, seed regs+flags, INT vec, jmp
 *                      recover.  The handler IRET(D)s back same-ring.
 * kind 1/2 (ring 3):   CPL0 builds the 5-element outer-IRET frame on g_stkA
 *                      (kind 1 = word frame + IRET, kind 2 = dword + IRETD),
 *                      drops to ring 3, ring-3 code INTs the test gate `reps`
 *                      times (each = TSS SP0 switch in, IRET-outer back), then
 *                      INT 0x45 exits into recover.
 * kind 7 (ring3 #GP):  word outer-IRET to ring 3, then ring 3 loads a CPL0 data
 *                      selector (CPL>DPL) → #GP(sel).  The fault gates ring3→ring0
 *                      (inter-privilege delivery with an error code = the 6-element
 *                      frame push no other form exercises); the fault stub records
 *                      the vector and jmps recover. */
typedef struct {
    const char    *tag;
    unsigned char  vec;    /* test gate vector                    */
    unsigned char  kind;   /* 0 same-ring / 1 ring3-16 / 2 ring3-32 */
    unsigned char  reps;   /* ring-3 INT repetitions               */
    unsigned short cs;     /* kind 12: crafted IRET frame return-CS selector */
    unsigned short ip;     /* kind 12: crafted IRET frame return IP (0 for the
                            * fault forms; ir_ok lands at g_recover, patched in) */
} form_t;

static const form_t g_forms[] = {
    { "i16r0", 0x40, 0, 1 },   /* same-ring, 16-bit interrupt gate          */
    { "t16r0", 0x41, 0, 1 },   /* same-ring, 16-bit trap gate               */
    { "i32r0", 0x42, 0, 1 },   /* same-ring, 32-bit interrupt gate (IRETD)  */
    { "t32r0", 0x43, 0, 1 },   /* same-ring, 32-bit trap gate (IRETD)       */
    { "f16r0", 0x46, 0, 1 },   /* same-ring, handler flips stacked FLAGS    */
    { "r3i16", 0x40, 1, 2 },   /* ring3 round trip, 16-bit gate ×2          */
    { "r3t16", 0x41, 1, 1 },   /* ring3, 16-bit trap gate                   */
    { "r3i32", 0x42, 2, 2 },   /* IRETD entry + 32-bit gate ×2              */
    { "r3t32", 0x43, 2, 1 },   /* IRETD entry + 32-bit trap gate            */
    { "rearm", 0x44, 1, 4 },   /* handler re-arms TSS.SP0 each cycle (RTM)  */
    { "r3flp", 0x46, 1, 2 },   /* ring3, handler flips stacked FLAGS image  */
    { "inul16", 13, 3, 0 },    /* IRET  to a null return CS → #GP(0)        */
    { "inul32", 13, 4, 0 },    /* IRETD to null CS → #GP(0) (DOS4GW's IRET
                                * virtualization plants exactly this frame)  */
    { "r3rf16", 0x40, 5, 2 },  /* ring3 entry via far RET outer (16-bit RETF,
                                * RPL>CPL → SS:SP pop + CPL descent), INT-back ×2 */
    { "r3rf32", 0x42, 6, 2 },  /* ring3 entry via far RET outer (o32 RETF),
                                * 32-bit SS:ESP frame, INT-back ×2            */
    { "r3gp16", 13,   7, 0 },  /* ring3 faults #GP(sel) → inter-ring errcode
                                * delivery (6-element frame: SS,SP,FLAGS,CS,IP,
                                * ERR on the TSS ring-0 stack).  The nfr=6 push
                                * path no other form reaches — inul is same-ring
                                * (nfr=4), the r3i* forms carry no error code. */
    { "r3gpdpl", VEC_GPDPL, 16, 0 }, /* ring3 software INT n through a present, valid,
                                * DPL=0 gate → #GP(vec*8+2) (gate DPL<CPL — the sole fault
                                * reason).  jit_deliver_intr_pm records the gate #GP
                                * (g_pm_gate_fault_*) so ih_int_vec reflects it in-jit
                                * instead of VM — the Win31-enhanced DPMI/KRNL386 INT
                                * 0x11/0x28/0x41 reflection path.  Errcode = vec*8+2 (0x242,
                                * IDT-selector form), distinct from r3gp16's sel errcode. */
    { "np32",   11,   8, 0 },  /* CPL0 loads a not-present seg → #NP through the
                                * 386 gate: SAME-ring errcode delivery with a 32-bit
                                * (es=4) frame on a 16-bit stack — exercises gate32 +
                                * !ss32 + nfr=4 (inul is a 286 gate, es=2).          */
    { "r3np32", 11,   9, 0 },  /* ring3 loads a not-present seg → #NP through the 386
                                * gate: INTER-ring errcode with a 32-bit (es=4) 6-elt
                                * frame — the errcode×inter-ring×32-bit matrix cell.  */
    { "r3conf", 0x47, 1, 2 },  /* ring3 INTs a gate whose target is a CONFORMING code
                                * seg → CPL STAYS 3 (no stack switch, frame on g_stk3):
                                * the same-privilege push with cpl=3 + the conforming
                                * branch (run.c:1062/1070/1098) no other form reaches —
                                * every other same-ring form delivers at CPL0.          */

    /* §7 3b — IRET RETURN-CS classification (do_iret, handlers.c:2437-2506).  kind 12
     * crafts a same-level (RPL=CPL=0) IRET frame with a chosen return CS and IP and
     * executes IRET at CPL0, so the return goes through do_iret's own CS walk (args
     * check_cpl=RPL, check_rpl=0 — distinct from CALL/JMP in tcpupmc).  ir_ok lands
     * at recover (masked-FLAGS commit); the rest fault in-jit (vec in g_pmfvec,
     * errcode in the same-ring fault frame = g_stkA dirt).  The Win3.1 "IRET far-
     * target" divergence surface — every return-CS reject edge do_iret classifies. */
    { "ir_ok",  0, 12, 0, SEL_CODE0, 0 },  /* valid code, EIP in limit → same-level return */
    { "ir_data",0, 12, 0, SEL_DATA0, 0 },  /* return CS is a DATA seg → #GP(sel)            */
    { "ir_npc", 0, 12, 0, SEL_NPC,   0 },  /* return CS not present → #NP(sel)              */
    { "ir_dpl", 0, 12, 0, 0x18,      0 },  /* GDT[3]=code16 DPL3 selected w/ RPL0: a CODE seg
                                            * whose DPL(3) != RPL/CPL(0) → #GP(sel) (distinct
                                            * from ir_data's non-code reject)               */
    { "ir_lim", 0, 12, 0, SEL_LIMc,  0x0200 }, /* valid code, EIP 0x200 > limit 0xFF → #GP(0) */

    /* §7 3b increment 2 — OUTER-privilege IRET return (do_iret rpl>cpl, handlers.c
     * :2491-2530).  The r3i16/r3i32/rearm/r3flp forms already traverse this path on
     * every delivery, but fold_case never captured the DS/ES/FS/GS null-out (the SDM
     * validate_seg_regs step on a return to LESS privilege, handlers.c:2518-2526) —
     * so the null DECISION ran but was UNVERIFIED (a checksum blind spot).  kind 13
     * loads a DPL-varied seg mix at CPL0, outer-IRETs to ring 3, and the ring-3 stub
     * pushes DS/ES/FS/GS onto g_stk3 (folded window) so the post-return selectors ARE
     * folded: DS/GS = DPL0 data → nulled to 0, ES = DPL3 data → kept, FS = conforming
     * code → kept (the `cc` exemption at :2524, the one branch no keep/null pair else
     * distinguishes).  kind 14 executes the IRET AT ring 3 with a return CS whose
     * RPL(0) < CPL(3) → #GP(sel) (do_iret:2446) — the RPL<CPL reject edge no CPL0 form
     * can reach (rpl>=cpl always holds when the IRET runs at CPL0). */
    { "oseg16", 0, 13, 0 },  /* outer IRET → ring3; fold DS/ES/FS/GS null-out         */
    { "r3rplc", 0, 14, 0 },  /* ring3 IRET, return CS RPL<CPL → #GP(sel) (do_iret:2446)*/

    /* §7 3b increment 3 — RETF RETURN-CS classification (ih_retf, handlers.c:713-731).
     * The kind-12 ir_* forms cover do_iret's return-CS reject edges; ih_retf carries the
     * SAME classification for far RET (null → #GP(0), RPL<CPL → #GP(sel), pm_check_cs →
     * #GP/#NP for non-code/DPL-mismatch/not-present, (E)IP>limit → #GP(0)), but the pmc
     * retf_16/retfd forms only reach it on SUCCESS.  kind 15 crafts a same-level
     * (RPL=CPL=0) 2-element far-RET frame with a chosen return CS/IP and executes RETF
     * at CPL0, so the return goes through ih_retf's own CS walk (check_cpl=RPL). */
    { "rf_ok",  0, 15, 0, SEL_CODE0, 0 },  /* valid code, IP in limit → same-level RETF   */
    { "rf_data",0, 15, 0, SEL_DATA0, 0 },  /* return CS is a DATA seg → #GP(sel)          */
    { "rf_npc", 0, 15, 0, SEL_NPC,   0 },  /* return CS not present → #NP(sel)            */
    { "rf_dpl", 0, 15, 0, 0x18,      0 },  /* code DPL3 selected w/ RPL0 → #GP(sel)       */
    { "rf_lim", 0, 15, 0, SEL_LIMc,  0x0200 }, /* valid code, IP 0x200 > limit 0xFF → #GP(0) */
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

static unsigned char g_scn[NFORMS][96];
static unsigned char *g_sb;
static int            g_sn;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v & 0xFF)); se((unsigned char)(v >> 8)); }

static void emit_prologue(void)
{
    se(0x55); se(0x56); se(0x57);                 /* push bp; push si; push di */
    se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);  /* mov [g_saved_sp],sp */
    se(0x8B); se(0x26); sw((unsigned)(void *)&g_spA);       /* mov sp,[g_spA]      */
    se(0x8B); se(0x1E); sw((unsigned)(void *)&g_in_bx);     /* mov bx,[g_in_bx]    */
    se(0x8B); se(0x0E); sw((unsigned)(void *)&g_in_cx);     /* mov cx,[g_in_cx]    */
    se(0x8B); se(0x36); sw((unsigned)(void *)&g_in_si);     /* mov si,[g_in_si]    */
    se(0x8B); se(0x3E); sw((unsigned)(void *)&g_in_di);     /* mov di,[g_in_di]    */
    se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fl);   /* push [g_seed_fl]    */
    se(0x9D);                                     /* popf                      */
    /* sweep: START marker (E6 E9 = OUT 0xE9,AL) after the input/flags load — the
     * region opens here so the differential brackets JUST the INT/IRET ring-transition
     * round trip, not the prologue's seeding.  Register/flag-transparent. */
    if (g_sweep) { se(0xE6); se(0xE9); }
}

static void build_scenarios(void)
{
    int f, r;
    for (f = 0; f < NFORMS; f++) {
        const form_t *t = &g_forms[f];
        unsigned base = (unsigned)(void *)g_scn[f];
        int patch = -1;
        g_sb = g_scn[f]; g_sn = 0;
        emit_prologue();
        if (t->kind == 0) {                       /* same-ring INT + jmp recover */
            int rel;
            se(0xCD); se(t->vec);                 /* int vec                   */
            rel = (int)g_recover - (int)(base + g_sn + 3);
            se(0xE9); sw((unsigned)rel);          /* jmp near recover          */
        } else if (t->kind == 1) {                /* word outer-IRET frame     */
            se(0x68); sw(SEL_DATA3);              /* push SEL_DATA3 (SS3)      */
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_sp3);     /* push [g_sp3]     */
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fl); /* push [g_seed_fl] */
            se(0x68); sw(SEL_CODE3);              /* push SEL_CODE3 (CS3)      */
            se(0x68); patch = g_sn; sw(0);        /* push r3 entry (backpatch) */
            se(0xCF);                             /* iret -> ring 3            */
        } else if (t->kind == 2) {                /* dword frame + IRETD       */
            se(0x66); se(0x68); sw(SEL_DATA3); sw(0);
            se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_sp3d);
            se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);
            se(0x66); se(0x68); sw(SEL_CODE3); sw(0);
            se(0x66); se(0x68); patch = g_sn; sw(0); sw(0);
            se(0x66); se(0xCF);                   /* iretd -> ring 3           */
        } else if (t->kind == 3) {                /* IRET, null return CS      */
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fl);  /* FLAGS image */
            se(0x6A); se(0x00);                   /* push 0 (null CS)          */
            se(0x6A); se(0x00);                   /* push 0 (IP, never reached)*/
            se(0xCF);                             /* iret → #GP(0) → fault stub*/
        } else if (t->kind == 4) {                /* IRETD, null CS            */
            se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);
            se(0x66); se(0x6A); se(0x00);         /* push dword 0 (null CS)    */
            se(0x66); se(0x6A); se(0x00);         /* push dword 0 (EIP)        */
            se(0x66); se(0xCF);                   /* iretd → #GP(0)            */
        } else if (t->kind == 5) {                /* far RET outer, word frame *
                                                   * RETF pops IP,CS,SP,SS when
                                                   * CS.RPL>CPL — NO FLAGS push */
            se(0x68); sw(SEL_DATA3);              /* push SS3                  */
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_sp3);    /* push sp3   */
            se(0x68); sw(SEL_CODE3);              /* push CS3                  */
            se(0x68); patch = g_sn; sw(0);        /* push r3 entry (backpatch) */
            se(0xCB);                             /* retf -> ring 3            */
        } else if (t->kind == 6) {                /* far RET outer, dword frame */
            se(0x66); se(0x68); sw(SEL_DATA3); sw(0);            /* push d SS3  */
            se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_sp3d); /* d esp3 */
            se(0x66); se(0x68); sw(SEL_CODE3); sw(0);            /* push d CS3  */
            se(0x66); se(0x68); patch = g_sn; sw(0); sw(0);      /* push d EIP  */
            se(0x66); se(0xCB);                   /* retf (o32) -> ring 3      */
        } else if (t->kind == 7 || t->kind == 9 || t->kind == 16) { /* word outer-IRET → ring 3,
                                                    * then ring 3 raises a fault */
            se(0x68); sw(SEL_DATA3);              /* push SEL_DATA3 (SS3)      */
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_sp3);     /* push [g_sp3]     */
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fl); /* push [g_seed_fl] */
            se(0x68); sw(SEL_CODE3);              /* push SEL_CODE3 (CS3)      */
            se(0x68); patch = g_sn; sw(0);        /* push r3 entry (backpatch) */
            se(0xCF);                             /* iret -> ring 3            */
        } else if (t->kind == 8) {                /* CPL0 loads not-present seg → #NP */
            se(0xB8); sw(SEL_NP);                 /* mov ax, SEL_NP            */
            se(0x8E); se(0xC0);                   /* mov es, ax → #NP (386 gate) */
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 12) {               /* crafted same-level IRET (3b return-CS) */
            unsigned ip = (t->cs == SEL_CODE0) ? g_recover : t->ip;
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fl); /* push [g_seed_fl] (frame FLAGS) */
            se(0x68); sw(t->cs);                  /* push imm16 return CS      */
            se(0x68); sw(ip);                     /* push imm16 return IP      */
            se(0xCF);                             /* iret → lands at recover / faults in-jit */
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 15) {               /* crafted same-level far RET (3b RETF) */
            unsigned ip = (t->cs == SEL_CODE0) ? g_recover : t->ip;
            se(0x68); sw(t->cs);                  /* push imm16 return CS      */
            se(0x68); sw(ip);                     /* push imm16 return IP      */
            se(0xCB);                             /* retf → recover / faults in-jit */
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 13 || t->kind == 14) { /* word outer-IRET frame → ring 3 */
            se(0x68); sw(SEL_DATA3);              /* push SEL_DATA3 (SS3)      */
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_sp3);     /* push [g_sp3]     */
            se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fl); /* push [g_seed_fl] */
            se(0x68); sw(SEL_CODE3);              /* push SEL_CODE3 (CS3)      */
            se(0x68); patch = g_sn; sw(0);        /* push r3 entry (backpatch) */
            if (t->kind == 13) {                  /* seed the DPL-varied seg mix that the
                                                   * outer IRET must null-validate; DS is
                                                   * already SEL_DATA0 (DPL0 → nulled). */
                se(0xB8); sw(SEL_DATA3); se(0x8E); se(0xC0);  /* mov es, SEL_DATA3 (DPL3 → keep) */
                se(0xB8); sw(SEL_CONF);  se(0x8E); se(0xE0);  /* mov fs, SEL_CONF  (conf → keep) */
                se(0xB8); sw(SEL_DATA0); se(0x8E); se(0xE8);  /* mov gs, SEL_DATA0 (DPL0 → null) */
            }
            se(0xCF);                             /* iret -> ring 3            */
        }
        if (t->kind == 1 || t->kind == 2 ||
            t->kind == 5 || t->kind == 6) {       /* ring-3 block              */
            w16(&g_scn[f][patch], (unsigned short)(base + g_sn));
            for (r = 0; r < (int)t->reps; r++) { se(0xCD); se(t->vec); }
            se(0xCD); se(0x45);                   /* int 0x45 -> recover (exit)*/
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 7 || t->kind == 9) { /* ring-3 fault block: load a
                                                   * CPL0 data (#GP, kind 7) or a
                                                   * not-present (#NP, kind 9) selector
                                                   * at CPL3 → the fault gates ring3→
                                                   * ring0 (stub records the vec, jmps
                                                   * recover), leaving the inter-ring
                                                   * errcode frame on the TSS ring-0
                                                   * stack as sweep dirt.  kind 9's #NP
                                                   * uses the 386 gate → 32-bit frame. */
            w16(&g_scn[f][patch], (unsigned short)(base + g_sn));
            se(0xB8); sw(t->kind == 7 ? SEL_DATA0 : SEL_NP);  /* mov ax, sel       */
            se(0x8E); se(0xC0);                   /* mov es, ax → #GP / #NP    */
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 16) {               /* ring-3 software INT n through a DPL0 gate:
                                                   * gate DPL(0) < CPL(3) → #GP(vec*8+2).  The
                                                   * #GP gates ring3→ring0 (inter-ring errcode
                                                   * delivery, like r3gp16), the fault stub
                                                   * records vec 13 and jmps recover — the
                                                   * gate-DPL #GP reflection the close adds. */
            w16(&g_scn[f][patch], (unsigned short)(base + g_sn));
            se(0xCD); se(t->vec);                 /* int VEC_GPDPL → #GP(vec*8+2) */
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 13) {               /* ring-3 seg-null capture: the outer
                                                   * IRET has nulled DS/GS (DPL0) and kept
                                                   * ES(DPL3)/FS(conforming) — push all four
                                                   * onto g_stk3 (SS=SEL_DATA3) so the folded
                                                   * stack window carries the post-null
                                                   * selectors, then exit via INT 0x45. */
            w16(&g_scn[f][patch], (unsigned short)(base + g_sn));
            se(0x0F); se(0xA8);                   /* push gs                   */
            se(0x0F); se(0xA0);                   /* push fs                   */
            se(0x06);                             /* push es                   */
            se(0x1E);                             /* push ds                   */
            se(0xCD); se(0x45);                   /* int 0x45 -> recover (exit)*/
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 14) {               /* ring-3 IRET whose crafted return frame
                                                   * has CS.RPL(0) < CPL(3): do_iret rejects
                                                   * with #GP(sel) BEFORE any commit
                                                   * (handlers.c:2446).  push FLAGS,CS,IP so
                                                   * the ring-3 IRET pops IP(top)/CS/FLAGS;
                                                   * the #GP gates ring3→ring0 (fault stub
                                                   * records vec 13, jmps recover). */
            w16(&g_scn[f][patch], (unsigned short)(base + g_sn));
            se(0x68); sw(0x0002);                 /* push FLAGS image (fixed bit1) */
            se(0x68); sw(SEL_CODE0);              /* push CS = SEL_CODE0 (RPL0)    */
            se(0x68); sw(0x0000);                 /* push IP (unused; fault first) */
            se(0xCF);                             /* iret → #GP(sel) in-jit     */
            se(0xF4);                             /* hlt (never reached)           */
        }
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real -------------- *
 * pm16's stub + a real-mode IDTR restore (lidt [g_idtr_real]) before STI —
 * the PM IDT must not leak into real-mode DOS (real mode honors IDTR too). */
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

/* ---- per-case seeding / checksum fold (run in PM16) ---------------------- */
#define NPRNG 600

static void set_case(void)
{
    unsigned short fl = (unsigned short)
        ((rand_operand() & 0x0CD5u)               /* CF PF AF ZF SF DF OF      */
         | ((prng16() & 1u) ? 0x3000u : 0u)       /* IOPL 0 or 3               */
         | ((prng16() & 1u) ? 0x0200u : 0u)       /* IF random — IRET's IF restore
                                                   * (PIC masked, so no async IRQ) */
         | 0x0002u);                              /* fixed bit 1; TF=NT=0      */
    g_seed_fl  = fl;
    g_seed_fld = (unsigned long)fl
               | (((unsigned long)(prng16() & 1u)) << 18)   /* AC             */
               | (((unsigned long)(prng16() & 1u)) << 21);  /* ID             */
    g_spA = (unsigned short)((unsigned)(void *)g_stkA + sizeof(g_stkA)
                             - ((prng16() & 7u) << 1));
    g_sp3 = (unsigned short)((unsigned)(void *)g_stk3 + sizeof(g_stk3)
                             - ((prng16() & 7u) << 1));
    g_sp3d = (unsigned long)g_sp3;
    w16(&g_tss[2], (unsigned)(void *)g_stk0 + sizeof(g_stk0)
                   - ((prng16() & 3u) << 1));     /* TSS.SP0 (re-armed -0x60 max) */
    g_in_bx = (unsigned short)rand_operand();
    g_in_cx = (unsigned short)rand_operand();
    g_in_si = (unsigned short)rand_operand();
    g_in_di = (unsigned short)rand_operand();
    g_h_n = 0; g_pmfvec = 0xFFFF;
}

static unsigned long fold_case(unsigned long h)
{
    int i;
    h = fold(h, (unsigned long)g_h_n);
    for (i = 0; i < 8; i++)
        h = fold(h, ((unsigned long)g_h_ss[i] << 16) | g_h_sp[i]);
    h = fold(h, (unsigned long)g_out_fl);
    h = fold(h, ((unsigned long)g_out_bx << 16) | g_out_cx);
    h = fold(h, ((unsigned long)g_out_si << 16) | g_out_di);
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_tss[2] | ((unsigned long)g_tss[3] << 8));
    /* frame dirt: the touched tops of the static stacks */
    for (i = (int)sizeof(g_stk0) - 0x80; i < (int)sizeof(g_stk0); i += 2)
        h = fold(h, *(unsigned short *)&g_stk0[i]);
    for (i = (int)sizeof(g_stkA) - 0x40; i < (int)sizeof(g_stkA); i += 2)
        h = fold(h, *(unsigned short *)&g_stkA[i]);
    /* g_stk3: r3conf pushes its (no-stack-switch) frame HERE, and oseg16 pushes the
     * post-null DS/ES/FS/GS selectors HERE — so folding this window is what makes the
     * outer-IRET seg-null decision observable; every other form leaves it a constant. */
    for (i = (int)sizeof(g_stk3) - 0x40; i < (int)sizeof(g_stk3); i += 2)
        h = fold(h, *(unsigned short *)&g_stk3[i]);
    return h;
}

static void run_one(int f)
{
    ((void (*)(void))(void *)g_scn[f])();
}

/* SWEEP: body-bounding markers (E6 E9) live in the codebuf — START at the end of the
 * scenario prologue (emit_prologue, after the popf), END at the recover-stub entry
 * (build_handlers) — so the region brackets the INT/IRET ring-transition round trip
 * and closes at the universal re-convergence point (see testcpu_engine.h / tcpupmf).
 * undef mask = 0 (every output flag bit is architecturally determined; seed IF=0), so
 * no DBG_VERIFY_UNDEF_PORT write. */
static void run_one_diff(int f)
{
    run_one(f);
}

/* run_suite — executed in PM16 (near-called from the stub).  No e9/INT here;
 * checksums are emitted after the return to real mode. */
void run_suite(void)
{
    int f; unsigned i, n;
    g_rng = 0x12345678UL;
    load_tr(SEL_TSS);                  /* ring-change deliveries need TR       */
    for (f = 0; f < NFORMS; f++) {
        if (g_sweep) {
            n = g_count ? g_count : 8;
            for (i = 0; i < n; i++) { set_case(); run_one_diff(f); }
        } else {
            unsigned long h = 0x811c9dc5UL;
            n = g_count ? g_count : NPRNG;
            for (i = 0; i < n; i++) { set_case(); run_one(f); h = fold_case(h); }
            g_results[f] = h;
        }
    }
}

/* ---- table / stub builders (real mode) ----------------------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1 * 8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0 */
    set_desc(&g_gdt[2 * 8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0 */
    set_desc(&g_gdt[3 * 8], g_linbase, 0xFFFFul, 0xFA, 0x00);   /* code16 DPL3 */
    set_desc(&g_gdt[4 * 8], g_linbase, 0xFFFFul, 0xF2, 0x00);   /* data16 DPL3 */
    set_desc(&g_gdt[5 * 8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x81, 0x00);   /* 16-bit TSS  */
    set_desc(&g_gdt[6 * 8], g_linbase, 0xFFFFul, 0x72, 0x00);   /* data16 DPL3, P=0 → #NP */
    set_desc(&g_gdt[8 * 8], g_linbase, 0xFFFFul, 0x1A, 0x00);   /* code16 DPL0, P=0 → #NP (IRET CS) */
    set_desc(&g_gdt[9 * 8], g_linbase, 0x00FFul, 0x9A, 0x00);   /* code16 DPL0, limit 0xFF (IRET EIP>limit) */
    set_desc(&g_gdt[7 * 8], g_linbase, 0xFFFFul, 0x9E, 0x00);   /* code16 DPL0 CONFORMING
                                                                 * (type=1110: code,C,R) — a
                                                                 * gate target CPL3 can enter
                                                                 * while STAYING at CPL3      */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[4], SEL_DATA0);                                  /* SS0          */
    /* SP0 (+2) is per-case seeded in set_case() */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

extern void run_suite(void);

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)                                    /* fault capture */
        set_gate(&g_idt[i * 8], g_fault_off[i], SEL_CODE0, 0x86);
    set_gate(&g_idt[11 * 8], g_fault_off[11], SEL_CODE0, 0xEE); /* #NP via 386 gate:
                                                                * errcode-32 delivery
                                                                * (dword frame, es=4) */
    set_gate(&g_idt[0x40 * 8], g_h_i16,   SEL_CODE0, 0xE6);    /* int16, DPL3  */
    set_gate(&g_idt[0x41 * 8], g_h_i16,   SEL_CODE0, 0xE7);    /* trap16, DPL3 */
    set_gate(&g_idt[0x42 * 8], g_h_i32,   SEL_CODE0, 0xEE);    /* int32, DPL3  */
    set_gate(&g_idt[0x43 * 8], g_h_i32,   SEL_CODE0, 0xEF);    /* trap32, DPL3 */
    set_gate(&g_idt[0x44 * 8], g_h_rearm, SEL_CODE0, 0xE6);    /* SP0 re-arm   */
    set_gate(&g_idt[0x45 * 8], g_recover, SEL_CODE0, 0xE6);    /* ring-3 exit  */
    set_gate(&g_idt[0x46 * 8], g_h_flip,  SEL_CODE0, 0xE6);    /* FLAGS flip   */
    set_gate(&g_idt[0x47 * 8], g_h_conf,  SEL_CONF,  0xE6);    /* CONFORMING target:
                                                               * 16-bit int gate DPL3, but
                                                               * selector = conforming code →
                                                               * CPL stays 3 (no ring change) */
    set_gate(&g_idt[VEC_GPDPL * 8], g_h_i16, SEL_CODE0, 0x86); /* present, valid 16-bit int gate,
                                                               * DPL=0: a ring-3 INT here faults
                                                               * #GP(vec*8+2) on gate DPL<CPL alone
                                                               * (target never entered) */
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

/* PIC IMR mask: the IRET-frame seed now varies IF (set_case), so a scenario can run
 * (and IRET into) IF=1; masking the PIC holds any IRQ latched in the IRR before irq_off
 * so it can't deliver mid-scenario and derail a ring transition.  Saved/restored. */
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
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);       /* entry BREAK (qrun --bp)     */
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);   /* freeze guest time           */

    /* Run mode + count, host-set at the BREAK (`chk-cmd testcpu-cfg`):
     * bit15 sweep/checksum, bits14..0 per-form case count (0 = default). */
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
