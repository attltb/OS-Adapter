/*
 * tools/tests/cpu/pm/tcpupm32.c
 *
 * Protected-mode INT/IRET delivery on a 32-bit STACK (SS.B=1) — the SS.B=1 arm
 * of the CLS_PMI oracle (PM track, DESIGN-TESTCPU-MODES §7 3a "32-bit stack").
 * tcpupmi.c covers the SAME gate/ring matrix on a 16-bit stack (SS.B=0); this
 * sibling re-runs the delivery ENGINE with the stack pointer 32-bit wide, the
 * frame element addressing that Win3.1 / DOS4GW 386-enhanced code actually runs
 * on.  It exercises the jit path that reads SS.B and pushes with ESP:
 *   - same-ring INT n at CPL0 with SS.B=1, through 16/32-bit gates → the
 *     3-element frame at ESP-relative linear addresses (run.c:1074, ss32=TRUE).
 *   - ring3 -> ring0 INT n / fault via a 32-bit TSS: SS0 loaded from the TSS is
 *     a 32-bit stack (SS.B=1) → the 5-element (INT) / 6-element (errcode) frame
 *     is pushed at ESP0-relative linear addresses (run.c:1121, ss32=TRUE).
 *
 * SS.B=1 technique (from tcpus32.c): real mode can't set SS.B=1, so the COM
 * enters PM16 (16-bit code) but runs each scenario on SS = a FLAT base-0, 4 GB,
 * B=1 data32 segment (SEL_STK32 at CPL0, SEL_STK3 at CPL3, TSS SS0 = SEL_STK32).
 * ESP/ESP0/ESP3 are loaded with the LINEAR address of the scratch-stack top, so
 * they carry real upper bits (linbase = COMseg<<4) — the 32-bit-ness the delivery
 * must honor; a base=COMseg stack would keep ESP<64K and make ss32=1 indistinct
 * from ss32=0.  The flat SS:ESP linear and the C-side DS:&g_stk* (data16, same
 * linear) hit the same bytes, so the sweep/checksum dirtied-RAM compare covers
 * every frame byte the deliveries write.
 *
 * NOTE (harness duplication): the GDT/IDT/TSS + real->PM16->real entry stub here
 * is the 8th hand-rolled copy of that scaffold (7 in tcpupmi/pmc/pmf/pm16/s32/
 * span/pf).  DESIGN §8 flags a shared one-time PM-entry harness as the extraction
 * to pull forward once PM16/PM32 stubs sit side by side — recorded, not done here.
 */
#include "testcpu_common.h"   /* e9 logging, PRNG, fold */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* LTR ax — load the task register (PM, CPL0).  0F 00 /3. */
extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

/* ---- descriptor tables / TSS -------------------------------------------- */
#define SEL_CODE0  0x08
#define SEL_DATA0  0x10    /* data16 CPL0 — C stack / DS / record space          */
#define SEL_STK32  0x18    /* data32 FLAT base-0 4GB B=1 DPL0 — CPL0/ring0 stack  */
#define SEL_CODE3  0x23    /* GDT[4] | RPL3 — code16 DPL3 (ring-3 code)           */
#define SEL_STK3   0x2B    /* GDT[5] | RPL3 — data32 FLAT B=1 DPL3 (ring-3 stack) */
#define SEL_TSS    0x30    /* GDT[6] — 32-bit TSS (type 9)                        */
#define SEL_NP     0x3B    /* GDT[7] | RPL3 — a NOT-present data desc (→ #NP)      */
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

/* ---- per-case inputs (seeded in C before each scenario) ----------------- */
static unsigned long  g_espA;             /* CPL0 scratch stack top (LINEAR) w/ jitter */
static unsigned long  g_esp3;             /* ring-3 ESP (LINEAR) w/ jitter             */
static unsigned long  g_seed_fld;         /* EFLAGS image (popfd + IRETD frame)        */
static unsigned short g_in_bx, g_in_cx, g_in_si, g_in_di;

/* ---- recordings ---------------------------------------------------------- */
static unsigned short g_saved_sp;         /* C-stack SP (restored in recover) */
static unsigned short g_h_n;              /* handler-entry sequence counter   */
static unsigned short g_h_sp[8];          /* per-entry SP (low16 of ESP)      */
static unsigned short g_h_ss[8];          /* per-entry SS selector (proof=SEL_STK32) */
static unsigned short g_out_fl, g_out_bx, g_out_cx, g_out_si, g_out_di;
static unsigned short g_pmfvec;           /* fault vector (0xFFFF = none)     */
static unsigned long  g_results[16];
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

/* ---- handlers + recover stub (SMC, runs in PM16 on a 32-bit stack) ------- */
static unsigned char  g_hbuf[768];
static int            g_hn;
static unsigned short g_recover;                 /* near offset (tiny model)  */
static unsigned short g_h_i32;
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v & 0xFF)); hb((unsigned char)(v >> 8)); }

/* record body: push ds/ax/bx (ESP-relative on the flat 32-bit stack), DS=data16,
 * g_h_sp[n&7]=low16(entry ESP), g_h_ss[n&7]=SS.  The records live in data16 space
 * (base=linbase); only the STACK is flat 32-bit, so the stores are unchanged from
 * the SS.B=0 harness.  Reloading DS also un-NULLs it: a ring-3 delivery arrives
 * with DS NULLed (the outer IRETD to ring 3 dropped SEL_DATA0, DPL0<CPL3). */
static void emit_record(void)
{
    hb(0x1E); hb(0x50); hb(0x53);                 /* push ds; push ax; push bx */
    hb(0xB8); hw(SEL_DATA0);                      /* mov ax,SEL_DATA0          */
    hb(0x8E); hb(0xD8);                           /* mov ds,ax                 */
    hb(0x8B); hb(0x1E); hw((unsigned)(void *)&g_h_n);   /* mov bx,[g_h_n]      */
    hb(0x83); hb(0xE3); hb(0x07);                 /* and bx,7                  */
    hb(0xD1); hb(0xE3);                           /* shl bx,1                  */
    hb(0x8B); hb(0xC4);                           /* mov ax,sp                 */
    hb(0x05); hw(6);                              /* add ax,6 (undo 3 pushes)  */
    hb(0x89); hb(0x87); hw((unsigned)(void *)g_h_sp);   /* mov [bx+g_h_sp],ax  */
    hb(0x8C); hb(0xD0);                           /* mov ax,ss                 */
    hb(0x89); hb(0x87); hw((unsigned)(void *)g_h_ss);   /* mov [bx+g_h_ss],ax  */
    hb(0xFF); hb(0x06); hw((unsigned)(void *)&g_h_n);   /* inc word [g_h_n]    */
}
static void emit_tail_iretd(void)
{
    hb(0x5B); hb(0x58); hb(0x1F);                 /* pop bx; pop ax; pop ds    */
    hb(0x66); hb(0xCF);                           /* iretd (pop the 32-bit frame) */
}

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;

    /* recover: universal re-convergence point.  Same-ring forms jmp here; the
     * ring-3 exit INT 0x45 and every fault stub gate/jump here.  Reload DS/ES,
     * capture the live flags + flowed registers, restore the C data16 stack
     * (SS:SP), pop callee-saved, ret to C.  sweep END marker at entry closes the
     * marker-bounded region for whichever path the scenario took. */
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }
    hb(0xB8); hw(SEL_DATA0);                      /* mov ax,SEL_DATA0          */
    hb(0x8E); hb(0xD8);                           /* mov ds,ax                 */
    hb(0x8E); hb(0xC0);                           /* mov es,ax                 */
    hb(0x8E); hb(0xE0);                           /* mov fs,ax (oseg32 leaves a */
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
    hb(0x8E); hb(0xD0);                           /* mov ss,ax (shadow covers next) */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);  /* mov sp,[g_saved_sp] */
    hb(0x5F); hb(0x5E); hb(0x5D);                 /* pop di; pop si; pop bp    */
    hb(0xFC); hb(0xC3);                           /* cld; ret                  */

    /* same-ring + inter-ring test handler: record, IRETD back.  One handler serves
     * both — a CPL0 INT keeps CPL (same-ring), a ring-3 INT switches to SS0:ESP0
     * (inter-ring); the IRETD unwinds either. */
    g_h_i32 = (unsigned short)(base + g_hn);
    emit_record(); emit_tail_iretd();

    /* fault stubs: record the vector, longjmp to recover (frame abandoned).  A
     * ring-3 fault arrives with DS NULLed (outer IRETD dropped DPL0<CPL3), so the
     * DS-relative [g_pmfvec] store would #GP → #DF → triple fault on real hardware
     * — reload DS first (AX is dead, recover recaptures nothing from it). */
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
 * kind 0 (same-ring): CPL0, switch SS -> SEL_STK32 + ESP = linear top, seed
 *                     regs+eflags, INT vec, jmp recover.  Handler IRETDs back.
 * kind 1 (ring3):     CPL0 builds the 5-dword outer-IRETD frame on g_stkA, drops
 *                     to ring 3 (SS = SEL_STK3, 32-bit stack), ring-3 INTs the
 *                     test gate `reps`x (each = 32-bit-TSS SS0:ESP0 switch in,
 *                     IRETD back), then INT 0x45 exits into recover.
 * kind 9 (ring3 #NP): outer IRETD to ring 3, then ring 3 loads a not-present seg
 *                     → #NP through a 386 gate: INTER-ring errcode delivery, the
 *                     6-dword frame on the TSS ring-0 32-bit stack.
 * kind 2 (oseg32):    §7 3b increment 4 — the OUTER-IRETD return classification on
 *                     a real 32-bit stack.  r3i32s/r3np32s already traverse the
 *                     32-bit outer return (emit_outer_iretd, do_iret rpl>cpl with
 *                     w=4/ssz32/nss32, handlers.c:2491-2530) on every delivery, but
 *                     fold_case never captured the DS/ES/FS/GS null-out (the SDM
 *                     validate_seg_regs step on a return to LESS privilege,
 *                     handlers.c:2518-2526) — the null DECISION ran but was
 *                     UNVERIFIED (a checksum blind spot, exactly as pmi's 16-bit
 *                     oseg16).  CPL0 seeds a DPL-varied seg mix, outer-IRETDs to
 *                     ring 3, and the ring-3 stub pushes DS/ES/FS/GS onto g_stk3
 *                     (folded window) so the post-return selectors ARE folded:
 *                     DS/GS = DPL0 data → nulled, ES/FS = DPL3 data → kept.  The
 *                     32-bit-specific coverage the 16-bit pmi sibling can't give:
 *                     the frame is read at ESP-relative linear addresses (w=4) and
 *                     nss32=TRUE restores the FULL 32-bit ESP — if the jit
 *                     truncated ESP to 16 bits the ring-3 pushes would miss g_stk3's
 *                     linear window entirely and the checksum would diverge.
 * kind 12 (irl32):    §7 3b increment 5 — a crafted same-level (RPL=CPL=0) IRETD frame
 *                     [EIP][CS][EFLAGS] on the 32-bit stack with return CS = SEL_CODE0
 *                     and EIP = 0x10000, IRETD → (newip & ipmask 0xFFFFFFFF) > limit
 *                     0xFFFF → #GP(0) (handlers.c:2471-2478).  The EIP>64K limit edge a
 *                     16-bit IRET can't reach (IP word read <=0xFFFF); pmi's ir_lim uses
 *                     a small-limit descriptor for the 16-bit branch instead.
 * kind 15 (rfl32):    §7 3b inc 5 — a crafted same-level o32 far-RET frame [EIP][CS],
 *                     return CS = SEL_CODE0, EIP = 0x10000: ih_retf reads a full dword
 *                     EIP (w=4, handlers.c:709) → EIP > limit 0xFFFF → #GP(0) (:728).
 * kind 14 (r3rpl32):  §7 3b inc 5 — outer IRETD to ring 3, then an IRETD executed AT
 *                     ring 3 whose crafted frame's return CS has RPL(0) < CPL(3) →
 *                     #GP(sel) (handlers.c:2446).  pmi's r3rplc reaches the same reject
 *                     on a 16-bit frame; this reads newcs off the 32-bit ring-3 stack
 *                     (SEL_STK3, w=4/ssz32) before the RPL check. */
typedef struct {
    const char   *tag;
    unsigned char vec;     /* test gate vector */
    unsigned char kind;    /* 0 same-ring / 1 ring3 / 9 ring3-#NP / 2 oseg32 /
                            * 12 crafted IRETD / 14 ring3-IRETD RPL<CPL / 15 crafted RETF */
    unsigned char reps;    /* ring-3 INT repetitions */
    unsigned short cs;     /* kind 12/15: crafted frame return-CS selector */
    unsigned long  ip;     /* kind 12/15: crafted frame return (E)IP (32-bit wide) */
} form_t;

static const form_t g_forms[] = {
    { "i32s",   0x42, 0, 1 },  /* same-ring, 32-bit interrupt gate on a 32-bit stack */
    { "t32s",   0x43, 0, 1 },  /* same-ring, 32-bit trap gate on a 32-bit stack      */
    { "r3i32s", 0x42, 1, 2 },  /* ring3->ring0 via 32-bit TSS: 5-dword ESP0 frame on a
                                * 32-bit ring-0 stack (run.c:1121, ss32=TRUE) x2      */
    { "r3np32s", 11,  9, 0 },  /* ring3 #NP through a 386 gate: INTER-ring errcode, the
                                * 6-dword frame on the 32-bit ring-0 stack.           */
    { "oseg32",  0,   2, 0 },  /* §7 3b inc 4: outer IRETD → ring3, fold DS/ES/FS/GS
                                * null-out on the 32-bit return (w=4, nss32 full-ESP) */

    /* §7 3b increment 5 — the return-CS classification edges the 16-bit pmi siblings
     * CANNOT reach, ported to the 32-bit-frame delivery path.  The reject edges shared
     * with 16 bits (null CS, non-code, DPL-mismatch, not-present return CS) are width-
     * INDEPENDENT — do_iret/ih_retf classify the popped CS selector the same regardless
     * of frame width — so pmi's ir_ and rf_ families already fold them; re-testing here
     * would be pure checksum redundancy.  Only two things are genuinely 32-bit-new:
     *
     *   irl32 / rfl32 — the (E)IP>limit edge with (E)IP ABOVE 64 KiB.  For a 16-bit
     *     IRET/RETF the popped offset is a word read (<=0xFFFF), so against SEL_CODE0's
     *     0xFFFF limit the branch_far reject (handlers.c:2474 / :728) is UNREACHABLE —
     *     pmi's ir_lim/rf_lim have to use a small-limit descriptor.  IRETD/o32-RETF read
     *     a full dword offset, so EIP=0x10000 > limit 0xFFFF → #GP(0) via the
     *     ipmask=0xFFFFFFFF path (handlers.c:2471): the exact case a bug that truncated
     *     EIP to 16 bits for w=4 would silently PASS (0x10000 & 0xFFFF = 0 <= limit).
     *
     *   r3rpl32 — the ring3 IRETD whose return CS has RPL(0) < CPL(3) → #GP(sel)
     *     (handlers.c:2446).  pmi's r3rplc reaches the same reject on a 16-bit frame;
     *     this sibling reaches it after do_iret reads newcs off the 32-bit ring-3 stack
     *     (SEL_STK3, SS.B=1) with w=4/ssz32 — a wrong 32-bit frame read would mis-form
     *     newcs before the RPL check ever runs. */
    { "irl32", 0, 12, 0, SEL_CODE0, 0x00010000UL }, /* IRETD same-level, EIP 0x10000 > limit 0xFFFF → #GP(0) */
    { "rfl32", 0, 15, 0, SEL_CODE0, 0x00010000UL }, /* o32 RETF same-level, EIP 0x10000 > limit → #GP(0)     */
    { "r3rpl32", 0, 14, 0 },                        /* ring3 IRETD, return CS RPL0<CPL3 → #GP(sel)           */
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

static unsigned char g_scn[NFORMS][128];
static unsigned char *g_sb;
static int            g_sn;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v & 0xFF)); se((unsigned char)(v >> 8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v >> 8)); se((unsigned char)(v >> 16)); se((unsigned char)(v >> 24)); }

static void emit_prologue(void)
{
    se(0x55); se(0x56); se(0x57);                 /* push bp; push si; push di (C stack) */
    se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);  /* mov [g_saved_sp],sp */
    se(0x8B); se(0x1E); sw((unsigned)(void *)&g_in_bx);     /* mov bx,[g_in_bx]    */
    se(0x8B); se(0x0E); sw((unsigned)(void *)&g_in_cx);     /* mov cx,[g_in_cx]    */
    se(0x8B); se(0x36); sw((unsigned)(void *)&g_in_si);     /* mov si,[g_in_si]    */
    se(0x8B); se(0x3E); sw((unsigned)(void *)&g_in_di);     /* mov di,[g_in_di]    */
    se(0xB8); sw(SEL_STK32);                      /* mov ax,SEL_STK32          */
    se(0x8E); se(0xD0);                           /* mov ss,ax (flat B=1; shadow) */
    se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);  /* mov esp,[g_espA] */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld); /* push dword [g_seed_fld] */
    se(0x66); se(0x9D);                           /* popfd                     */
    /* sweep START marker after the seeding — brackets JUST the delivery round trip */
    if (g_sweep) { se(0xE6); se(0xE9); }
}

/* CPL0 builds the 5-dword outer IRETD frame (SS3,ESP3,EFLAGS,CS3,EIP3) and IRETDs
 * to ring 3; returns the backpatch index of the pushed EIP3. */
static int emit_outer_iretd(void)
{
    int patch;
    se(0x66); se(0x68); sd(SEL_STK3);             /* push dword SS3            */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);     /* push dword [esp3]   */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld); /* push dword [eflags] */
    se(0x66); se(0x68); sd(SEL_CODE3);            /* push dword CS3            */
    se(0x66); se(0x68); patch = g_sn; sd(0);      /* push dword EIP3 (backpatch)*/
    se(0x66); se(0xCF);                           /* iretd -> ring 3           */
    return patch;
}

static void build_scenarios(void)
{
    int f, r;
    for (f = 0; f < NFORMS; f++) {
        const form_t *t = &g_forms[f];
        unsigned base = (unsigned)(void *)g_scn[f];
        int patch;
        g_sb = g_scn[f]; g_sn = 0;
        emit_prologue();
        if (t->kind == 0) {                       /* same-ring INT + jmp recover */
            int rel;
            se(0xCD); se(t->vec);                 /* int vec                   */
            rel = (int)g_recover - (int)(base + g_sn + 3);
            se(0xE9); sw((unsigned)rel);          /* jmp near recover          */
        } else if (t->kind == 2) {                /* oseg32: outer-IRETD seg-null capture */
            /* seed the DPL-varied seg mix the outer IRETD must null-validate; DS is
             * already SEL_DATA0 (DPL0 → nulled).  ES/FS = SEL_STK3 (DPL3 data → kept),
             * GS = SEL_DATA0 (DPL0 → nulled). */
            se(0xB8); sw(SEL_STK3);  se(0x8E); se(0xC0);  /* mov es, SEL_STK3  (DPL3 → keep) */
            se(0xB8); sw(SEL_STK3);  se(0x8E); se(0xE0);  /* mov fs, SEL_STK3  (DPL3 → keep) */
            se(0xB8); sw(SEL_DATA0); se(0x8E); se(0xE8);  /* mov gs, SEL_DATA0 (DPL0 → null) */
            patch = emit_outer_iretd();
            w32(&g_scn[f][patch], (unsigned long)(base + g_sn));   /* backpatch EIP3 → ring-3 */
            /* ring 3: the outer IRETD has nulled DS/GS (DPL0) and kept ES/FS (DPL3);
             * push all four onto g_stk3 (SS=SEL_STK3, 32-bit) so the folded stack
             * window carries the post-null selectors, then exit via INT 0x45. */
            se(0x0F); se(0xA8);                   /* push gs                   */
            se(0x0F); se(0xA0);                   /* push fs                   */
            se(0x06);                             /* push es                   */
            se(0x1E);                             /* push ds                   */
            se(0xCD); se(0x45);                   /* int 0x45 -> recover (exit)*/
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 1 || t->kind == 9) { /* outer IRETD to ring 3     */
            patch = emit_outer_iretd();
            w32(&g_scn[f][patch], (unsigned long)(base + g_sn));   /* backpatch EIP3 */
            if (t->kind == 1) {                   /* ring-3 INT round trips + exit */
                for (r = 0; r < (int)t->reps; r++) { se(0xCD); se(t->vec); }
                se(0xCD); se(0x45);               /* int 0x45 -> recover (exit) */
                se(0xF4);                         /* hlt (never reached)       */
            } else {                              /* ring-3 #NP -> fault stub   */
                se(0xB8); sw(SEL_NP);             /* mov ax, SEL_NP            */
                se(0x8E); se(0xC0);               /* mov es, ax → #NP          */
                se(0xF4);                         /* hlt (never reached)       */
            }
        } else if (t->kind == 12) {               /* crafted same-level IRETD (3b return-CS) */
            /* CPL0, DS = SEL_DATA0 (valid): build a dword IRETD frame [EIP][CS][EFLAGS]
             * on the flat 32-bit stack, return CS = t->cs, EIP = t->ip (0x10000).  IRETD
             * pops it; do_iret same-level (rpl==cpl==0) hits (newip & 0xFFFFFFFF) > limit
             * → #GP(0) (handlers.c:2474) — the EIP>64K edge no 16-bit IRET can craft. */
            se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld); /* push dword [EFLAGS] */
            se(0x66); se(0x68); sd((unsigned long)t->cs);   /* push dword return CS */
            se(0x66); se(0x68); sd(t->ip);                  /* push dword return EIP */
            se(0x66); se(0xCF);                   /* iretd → #GP(0) in-jit  */
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 15) {               /* crafted same-level o32 far RET (3b RETF) */
            /* CPL0: build a dword far-RET frame [EIP][CS], return CS = t->cs, EIP = t->ip.
             * o32 RETF reads a full dword EIP (ih_retf w=4, handlers.c:709), so EIP=0x10000
             * > limit 0xFFFF → #GP(0) (handlers.c:728) — the 32-bit-only limit edge. */
            se(0x66); se(0x68); sd((unsigned long)t->cs);   /* push dword return CS */
            se(0x66); se(0x68); sd(t->ip);                  /* push dword return EIP */
            se(0x66); se(0xCB);                   /* retf (o32) → #GP(0) in-jit */
            se(0xF4);                             /* hlt (never reached)       */
        } else if (t->kind == 14) {               /* outer IRETD → ring3, then ring3 IRETD RPL<CPL */
            patch = emit_outer_iretd();
            w32(&g_scn[f][patch], (unsigned long)(base + g_sn));   /* backpatch EIP3 → ring-3 */
            /* ring 3 (CPL3, SS=SEL_STK3 32-bit, DS nulled by the outer return): craft a
             * dword IRETD frame with return CS = SEL_CODE0 (RPL0 < CPL3) using IMMEDIATE
             * pushes only (a memory push would touch the nulled DS → spurious #GP), then
             * IRETD → do_iret reads newcs off the 32-bit ring-3 stack (w=4/ssz32) and
             * rejects RPL<CPL with #GP(sel) (handlers.c:2446); the #GP gates ring3→ring0. */
            se(0x66); se(0x68); sd(0x00000002UL); /* push dword EFLAGS image (fixed bit1) */
            se(0x66); se(0x68); sd((unsigned long)SEL_CODE0); /* push dword CS = SEL_CODE0 (RPL0) */
            se(0x66); se(0x68); sd(0x00000000UL); /* push dword EIP (unused; fault first) */
            se(0x66); se(0xCF);                   /* iretd → #GP(sel) in-jit */
            se(0xF4);                             /* hlt (never reached)       */
        }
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

/* ---- per-case seeding / checksum fold (run in PM16) ---------------------- */
#define NPRNG 600

static void set_case(void)
{
    unsigned short fl = (unsigned short)
        ((rand_operand() & 0x0CD5u)               /* CF PF AF ZF SF DF OF      */
         | ((prng16() & 1u) ? 0x3000u : 0u)       /* IOPL 0 or 3               */
         | ((prng16() & 1u) ? 0x0200u : 0u)       /* IF random (PIC masked)    */
         | 0x0002u);                              /* fixed bit 1; TF=NT=VM=0   */
    g_seed_fld = (unsigned long)fl
               | (((unsigned long)(prng16() & 1u)) << 18)   /* AC             */
               | (((unsigned long)(prng16() & 1u)) << 21);  /* ID             */
    /* flat SS:ESP => ESP is the LINEAR address of the scratch top (carries the
     * linbase upper bits that make SS.B=1 observable). */
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 1);
    g_esp3 = g_linbase + (unsigned long)(unsigned)(void *)g_stk3
             + sizeof(g_stk3) - ((prng16() & 7u) << 1);
    w32(&g_tss[4], g_linbase + (unsigned long)(unsigned)(void *)g_stk0
                   + sizeof(g_stk0) - ((prng16() & 7u) << 1));    /* TSS.ESP0 */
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
    h = fold(h, (unsigned long)g_tss[4] | ((unsigned long)g_tss[5] << 8));   /* ESP0 low16 */
    /* frame dirt: the touched tops of the static stacks (data16 view = same linear
     * bytes the flat SS:ESP deliveries wrote). */
    for (i = (int)sizeof(g_stk0) - 0x60; i < (int)sizeof(g_stk0); i += 2)
        h = fold(h, *(unsigned short *)&g_stk0[i]);
    for (i = (int)sizeof(g_stkA) - 0x40; i < (int)sizeof(g_stkA); i += 2)
        h = fold(h, *(unsigned short *)&g_stkA[i]);
    /* g_stk3: oseg32 pushes the post-null DS/ES/FS/GS selectors HERE (SS=SEL_STK3),
     * so folding this window is what makes the outer-IRETD seg-null decision — and
     * the nss32 full-ESP restore that lands the pushes in range — observable; every
     * other form leaves it a constant. */
    for (i = (int)sizeof(g_stk3) - 0x20; i < (int)sizeof(g_stk3); i += 2)
        h = fold(h, *(unsigned short *)&g_stk3[i]);
    return h;
}

static void run_one(int f)
{
    ((void (*)(void))(void *)g_scn[f])();
}
static void run_one_diff(int f) { run_one(f); }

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
    set_desc(&g_gdt[3 * 8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* data32 FLAT DPL0 B=1 */
    set_desc(&g_gdt[4 * 8], g_linbase, 0xFFFFul, 0xFA, 0x00);   /* code16 DPL3 */
    set_desc(&g_gdt[5 * 8], 0ul, 0xFFFFFul, 0xF2, 0xC0);        /* data32 FLAT DPL3 B=1 */
    set_desc(&g_gdt[6 * 8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);   /* 32-bit TSS (type 9) */
    set_desc(&g_gdt[7 * 8], g_linbase, 0xFFFFul, 0x72, 0x00);   /* data16 DPL3 P=0 → #NP */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                  /* SS0 (32-bit TSS @ +8) */
    /* ESP0 (+4) is per-case seeded in set_case() */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

extern void run_suite(void);

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)                                    /* fault capture (386 gates) */
        set_gate(&g_idt[i * 8], g_fault_off[i], SEL_CODE0, 0x8E);
    set_gate(&g_idt[0x42 * 8], g_h_i32,   SEL_CODE0, 0xEE);    /* int32, DPL3  */
    set_gate(&g_idt[0x43 * 8], g_h_i32,   SEL_CODE0, 0xEF);    /* trap32, DPL3 */
    set_gate(&g_idt[0x45 * 8], g_recover, SEL_CODE0, 0xEE);    /* ring-3 exit  */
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
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);       /* entry BREAK (qrun --bp)     */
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
