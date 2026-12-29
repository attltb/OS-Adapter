/*
 * tools/tests/tcpuv86.c
 *
 * Virtual-8086-mode correctness exerciser — the CLS_V86 arm of the TESTCPU
 * oracle (Stage 6d).  The IOPL-sensitive instructions (CLI/STI/PUSHF/POPF)
 * behave differently in V86 than in real mode: at IOPL<3 they #GP (trapping to
 * the monitor), at IOPL=3 they execute (with V86 restrictions).  This can only
 * be exercised from a V86 guest.
 *
 * "V86 mirrors real mode": V86 segmentation is sel<<4 just like real mode, so
 * the V86 test code is our ordinary 16-bit code.  The monitor stays in PM16
 * (the 6a-6c entry) plus a TSS (for the ring-0 stack the CPU switches to on a
 * V86 fault).  Per case the monitor saves its SS:SP, builds a V86 IRET frame
 * (VM=1 + chosen IOPL) and `o32 iret`s into V86; the V86 code is
 *   <test insn> ; pushf ; pop ax ; mov [g_v86out],ax ; int3
 * so when the test insn executes (IOPL=3) it falls through, captures the
 * resulting flags, and INT3s (-> IDT[3]); when it #GPs (IOPL<3) it traps to
 * IDT[13].  Either handler records the outcome vector, restores the saved
 * monitor SS:SP and JMP FARs back to the monitor loop — no V86 recovery or PM
 * teardown.  fold = outcome vector + captured flags, per IOPL level (0..3,
 * exhaustive over the IOPL axis).
 *
 * Two run modes, host-selected at the BREAK (`chk-cmd testcpu-cfg`, same
 * protocol as tcpupm16): checksum (FNV fold per form) and sweep (each case —
 * the whole monitor->V86->bounce->monitor round trip — bracketed by the verify
 * markers for the marker-bounded jit-vs-HV differential).  The IOPL axis is
 * exhaustive at 4 cases/form in BOTH modes (no random sweep), so the modes run
 * the identical case set.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables ------------------------------------------------- */
#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
#define SEL_TSS    0x18
static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_tss[128];
static unsigned char  g_ring0_stack[256];
static unsigned long  g_linbase;
static unsigned short g_comseg;            /* real-mode segment value (V86 segs)  */

/* ---- monitor <-> V86 hand-off state ------------------------------------ */
static unsigned short g_save_ss, g_save_sp;
static unsigned char  g_cont[4];
static unsigned short g_v86vec;            /* outcome: 3=executed, 13=#GP(faulted) */
static unsigned short g_v86out;            /* captured flags (executed case)       */
static unsigned char  g_v86buf[64];        /* the V86 test code                    */
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;          /* run mode (set in main before build_case/
                                            * build_handlers, which sweep-gate the markers) */

static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }
static void w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0]=(unsigned char)(limit&0xFF); d[1]=(unsigned char)((limit>>8)&0xFF);
    d[2]=(unsigned char)(base&0xFF);  d[3]=(unsigned char)((base>>8)&0xFF);
    d[4]=(unsigned char)((base>>16)&0xFF); d[5]=access;
    d[6]=(unsigned char)((flags&0xF0)|((limit>>16)&0x0F)); d[7]=(unsigned char)((base>>24)&0xFF);
}
static void set_gate32(unsigned char *g, unsigned long off, unsigned short sel, unsigned char type)
{
    g[0]=(unsigned char)(off&0xFF); g[1]=(unsigned char)((off>>8)&0xFF);
    g[2]=(unsigned char)(sel&0xFF); g[3]=(unsigned char)(sel>>8);
    g[4]=0; g[5]=type;
    g[6]=(unsigned char)((off>>16)&0xFF); g[7]=(unsigned char)((off>>24)&0xFF);
}
static void put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{ p[0]=(unsigned char)(limit&0xFF); p[1]=(unsigned char)(limit>>8); w32(&p[2], linbase); }

/* ---- per-case V86 entry stub (SMC) ------------------------------------- */
static unsigned char  g_case[96];
static unsigned short g_back_off;

static void build_case(unsigned long eflags)
{
    int n = 0;
    unsigned long seg = g_comseg, v86_ip = (unsigned)(void *)g_v86buf;
    g_case[n++]=0x8C; g_case[n++]=0x16; w16(&g_case[n],(unsigned)(void*)&g_save_ss); n+=2;
    g_case[n++]=0x89; g_case[n++]=0x26; w16(&g_case[n],(unsigned)(void*)&g_save_sp); n+=2;
    {
        unsigned long frame[9]; int i;
        frame[0]=seg; frame[1]=seg; frame[2]=seg; frame[3]=seg; frame[4]=seg;
        frame[5]=0xFF00ul; frame[6]=eflags; frame[7]=seg; frame[8]=v86_ip;
        for (i = 0; i < 9; i++) { g_case[n++]=0x66; g_case[n++]=0x68; w32(&g_case[n], frame[i]); n+=4; }
    }
    /* sweep: START marker (E6 E9 = OUT 0xE9,AL) right before the V86 entry — the V86
     * code itself can't carry one (OUT is IOPL-gated and #GPs at IOPL<3), so the region
     * opens here in the CPL0 monitor and closes at the bounce-handler entry. */
    if (g_sweep) { g_case[n++]=0xE6; g_case[n++]=0xE9; }
    /* NOTE: this form NO LONGER injects an async IRQ.  The tf forms used to spark
     * IRQ3 here to exercise the nested single-step(#DB)+IRQ delivery that derails PoP,
     * but async hardware-IRQ delivery is not a deterministic function of the
     * instruction stream and has no faithful HV golden (KVM raises #GP on V86 async
     * injection), so it cannot be verified by the jit-vs-HV differential oracle
     * (feedback_interp_irq_oracle_blindspot).  tf_pushpop is now a PURE deterministic
     * V86 TF single-step test: the #DB deliver/return SS:ESP cycle, with no async
     * event.  (V86 async-IRQ delivery needs a purpose-built check, not this oracle.) */
    g_case[n++]=0x66; g_case[n++]=0xCF;          /* o32 iret -> V86 */
    g_back_off = (unsigned short)((unsigned)(void*)g_case + n);
    g_case[n++]=0xC3;                            /* back: ret */
}

/* ---- bounce handlers --------------------------------------------------- */
static unsigned char  g_hbuf[1024];
static unsigned short g_hoff[32];

static void build_handlers(void)
{
    int v, n = 0;
    unsigned base = (unsigned)(void*)g_hbuf;
    for (v = 0; v < 32; v++) {
        g_hoff[v] = (unsigned short)(base + n);
        /* #DB (vec 1, single-step trap): RE-ENTER V86 to keep stepping — NOT a
         * bounce, and NO end marker (this is MID-region; the region closes at the
         * terminal INT3/#GP bounce of the tf form).  The `o32 iret` pops the
         * 9-dword V86 frame jit_deliver_intr_v86 pushed, restoring V86 SS:ESP —
         * the exact deliver/return cycle under test.  (Non-tf forms never set TF,
         * so they never reach here — no regression.) */
        if (v == 1) { g_hbuf[n++] = 0x66; g_hbuf[n++] = 0xCF; continue; }
        /* sweep: END marker (E6 E9) at the bounce-handler entry closes the region at
         * the V86 fault/INT3 delivery point — the ring switch (TSS SS0:ESP0) done and
         * the V86 frame (segs + EFLAGS.VM + faulting CS:EIP [+ errcode]) live on the
         * ring-0 stack — so the host snapshots jit-vs-HV V86 delivery.  CPL0 here, so
         * OUT is unconditional.  Checksum mode omits it. */
        if (g_sweep) { g_hbuf[n++]=0xE6; g_hbuf[n++]=0xE9; }
        /* All non-#DB vectors bounce identically (record vec, restore monitor SS:SP,
         * JMP FAR back).  The forms deliver only synchronous faults/INT n (vec 3/5/13),
         * never a hardware IRQ (vec 8..15) — the suite injects no async IRQ — so the
         * master-IRQ EOI specialization was removed with the async forms. */
        g_hbuf[n++]=0xB8; g_hbuf[n++]=0x10; g_hbuf[n++]=0x00;    /* mov ax,0x10 */
        g_hbuf[n++]=0x8E; g_hbuf[n++]=0xD8;                      /* mov ds,ax (was nulled) */
        g_hbuf[n++]=0xC7; g_hbuf[n++]=0x06;                      /* mov word [g_v86vec],v */
        w16(&g_hbuf[n],(unsigned)(void*)&g_v86vec); n+=2; w16(&g_hbuf[n],(unsigned)v); n+=2;
        g_hbuf[n++]=0xA1; w16(&g_hbuf[n],(unsigned)(void*)&g_save_ss); n+=2;  /* mov ax,[g_save_ss] */
        g_hbuf[n++]=0x8E; g_hbuf[n++]=0xD0;                      /* mov ss,ax */
        g_hbuf[n++]=0x8B; g_hbuf[n++]=0x26; w16(&g_hbuf[n],(unsigned)(void*)&g_save_sp); n+=2; /* mov sp,[..] */
        g_hbuf[n++]=0xFF; g_hbuf[n++]=0x2E; w16(&g_hbuf[n],(unsigned)(void*)g_cont); n+=2;     /* jmp far [g_cont] */
    }
}

/* ---- PM16 entry stub: real -> PM16 -> ltr -> run_suite() -> real ------- */
/* ★실모드 IDTR 복원 — PM 을 나온 뒤 `sti` 앞에 IVT 로 되돌린다 (실리콘은
 *   실모드 IRQ 도 IDTR.base 로 벡터한다 — HV 골든 트리플 폴트, 타이밍에 따라 간헐적).  v86_entry.h 와 같다. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
static const unsigned char g_stub_tmpl[] = {
    0xFA,
    0x0F, 0x01, 0x16, 0x11, 0x11,
    0x0F, 0x01, 0x1E, 0x22, 0x22,
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,
    0xEA, 0x33, 0x33, 0x08, 0x00,                       /* jmp 0x08:pm_entry  off@20 */
    /* pm_entry @24: */
    0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,   /* mov ax,10; ds/es/ss  [24..32] */
    0xB8, 0x18, 0x00, 0x0F, 0x00, 0xD8,                     /* mov ax,18; ltr ax    [33..38] */
    0xB8, 0x55, 0x55, 0xFF, 0xD0,                           /* mov ax,&run; call ax [39..43] imm@40 */
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0,         /* clear PE             [44..51] */
    0xEA, 0x66, 0x66, 0x77, 0x77,                           /* jmp seg:real off@53 seg@55 [52..56] */
    /* real_entry @57: */
    0x8C, 0xC8, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,               /* [57..64] */
    0x0F, 0x01, 0x1E, 0x44, 0x44,                           /* lidt [g_idtr_real] @68 */
    0xFB, 0xC3,                                             /* [70..71] sti; ret */
};
static unsigned char g_stub[112];

/* ---- per-instruction test (executed in PM16) --------------------------- */

/* Build the V86 test code.  Three shapes:
 *  - IRET: push flags;push cs;push ip(int3);iret;int3 — IOPL=3 returns to the
 *    int3 trampoline (vec 3), IOPL<3 #GPs (vec 13).
 *  - INT n (tmpl = CD n): the int traps to IDT[n] (vec n) / #GP (vec 13); the
 *    trailing wrapper is never reached.
 *  - CLI/STI/PUSHF/POPF: <insn>;pushf;pop;store;int3 — executed case captures
 *    the resulting flags. */
static void build_v86code(const test_t *t)
{
    int i, n = 0;
    if (t->tag[0] == 'i' && t->tag[1] == 'r') {            /* iret */
        g_v86buf[n++] = 0x68; w16(&g_v86buf[n], 0x0002u); n += 2;   /* push word 0x0002 (flags) */
        g_v86buf[n++] = 0x0E;                                       /* push cs */
        g_v86buf[n++] = 0x68;                                       /* push imm16 (ip = int3) */
        w16(&g_v86buf[n], (unsigned short)((unsigned)(void*)g_v86buf + (n + 3))); n += 2;
        g_v86buf[n++] = 0xCF;                                       /* iret */
        g_v86buf[n++] = 0xCD; g_v86buf[n++] = 0x03;                 /* int3 (iret target) */
        return;
    }
    for (i = 0; i < t->tlen; i++) g_v86buf[n++] = t->tmpl[i];
    g_v86buf[n++] = 0x9C;                                   /* pushf */
    g_v86buf[n++] = 0x58;                                   /* pop ax */
    g_v86buf[n++] = 0xA3; w16(&g_v86buf[n], (unsigned)(void*)&g_v86out); n += 2;  /* mov [g_v86out],ax */
    g_v86buf[n++] = 0xCD; g_v86buf[n++] = 0x03;             /* int3 */
}

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_v86vec);
    h = fold(h, (unsigned long)g_v86out);
    return h;
}

/* tf_* forms run a single single-step case (TF=1, IOPL=3, IF=1) — every V86
 * instruction traps #DB (vec 1) to the re-entrant handler, which o32-irets back,
 * so the body single-steps to its terminal INT3.  Exercises the V86 #DB
 * deliver/return SS:ESP cycle repeatedly.  (No async IRQ: async delivery is not a
 * deterministic function of the instruction stream and has no faithful HV golden,
 * so it is out of scope for this jit-vs-HV differential oracle.) */
#define IS_TF(t) ((t)->tag[0] == 't' && (t)->tag[1] == 'f')

static unsigned long compute_cksum(const test_t *t)
{
    unsigned long h = 0x811c9dc5UL;
    int c;
    build_v86code(t);
    if (IS_TF(t)) {                               /* single case: IOPL3|IF|TF */
        g_v86vec = 0xFFFF; g_v86out = 0;
        w16(&g_cont[0], 0); w16(&g_cont[2], SEL_CODE16);
        build_case(0x00020002ul | 0x3000ul | 0x0200ul | 0x0100ul);   /* IOPL3|IF|TF */
        w16(&g_cont[0], g_back_off);
        ((void (*)(void))(void *)g_case)();
        return fold_out(h);
    }
    for (c = 0; c < 8; c++) {                     /* exhaustive over IOPL(0-3) x entry IF(0/1) */
        int iopl = c & 3;
        g_v86vec = 0xFFFF; g_v86out = 0;
        w16(&g_cont[0], 0); w16(&g_cont[2], SEL_CODE16);    /* set below per case */
        build_case(0x00020002ul | ((unsigned long)iopl << 12) | ((c & 4) ? 0x0200ul : 0));
        w16(&g_cont[0], g_back_off);
        ((void (*)(void))(void *)g_case)();      /* enter V86, run insn, bounce */
        h = fold_out(h);
    }
    return h;
}

/* SWEEP: exhaustive over IOPL(0-3) x entry IF(0/1).  Body-bounding markers (E6 E9) live
 * in the codebuf — START at the monitor's o32-iret (build_case), END at the bounce-handler
 * entry (build_handlers) — so the region spans the V86 entry, the IOPL-gated insn (executed
 * or #GP), and the fault/INT3 delivery back to ring 0, closing with the V86 frame live
 * (see testcpu_engine.h / tcpupmf).  The entry-IF axis (formerly forced 0 by the TF/DR
 * oracle) covers CLI clearing IF from 1, PUSHF saving IF=1, and the V86 IF-load on entry;
 * the PIC is masked (main) so the V86 guest's IF=1 can't take an async IRQ.  undef mask = 0
 * (deterministic under tsc_pause), so no DBG_VERIFY_UNDEF_PORT write. */

static void compute_sweep(const test_t *t)
{
    int c;
    build_v86code(t);
    if (IS_TF(t)) {                              /* single case: IOPL3|IF|TF */
        g_v86vec = 0xFFFF; g_v86out = 0;
        w16(&g_cont[0], 0); w16(&g_cont[2], SEL_CODE16);
        build_case(0x00020002ul | 0x3000ul | 0x0200ul | 0x0100ul);   /* IOPL3|IF|TF */
        w16(&g_cont[0], g_back_off);
        ((void (*)(void))(void *)g_case)();
        return;
    }
    for (c = 0; c < 8; c++) {
        int iopl = c & 3;
        g_v86vec = 0xFFFF; g_v86out = 0;
        w16(&g_cont[0], 0); w16(&g_cont[2], SEL_CODE16);
        build_case(0x00020002ul | ((unsigned long)iopl << 12) | ((c & 4) ? 0x0200ul : 0));
        w16(&g_cont[0], g_back_off);
        ((void (*)(void))(void *)g_case)();      /* enter V86, run insn, bounce (markers in codebuf) */
    }
}

#include "testcpu_table_v86.inc"

void run_suite(void)
{
    int i;
    for (i = 0; i < NTESTS; i++) {
        if (g_sweep) compute_sweep(&g_tests[i]);
        else         g_results[i] = compute_cksum(&g_tests[i]);
    }
}

/* ---- table / stub builders (real mode) --------------------------------- */
extern void run_suite(void);

static void build_tables(void)
{
    int i;
    unsigned long tss_lin, r0;
    g_comseg = read_cs();
    g_linbase = ((unsigned long)g_comseg) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    r0 = (unsigned long)(unsigned)(void *)g_ring0_stack + sizeof(g_ring0_stack);
    w32(&g_tss[4], r0);              /* ESP0 */
    w16(&g_tss[8], SEL_DATA16);      /* SS0  */
    g_tss[102] = 104; g_tss[103] = 0;
    tss_lin = g_linbase + (unsigned)(void *)g_tss;
    set_desc(&g_gdt[SEL_TSS], tss_lin, 103ul, 0x89, 0x00);
    /* gate DPL=3 (0xEE): a software INT n from V86 is CPL 3, and the CPU
     * requires gate.DPL >= CPL — with DPL 0 every V86 INT n / IRET-trampoline
     * #GPs on the gate check regardless of IOPL (the "#GP-reflection" path a
     * real V86 monitor relies on).  DPL 3 lets the IOPL gating show through:
     * IOPL<3 -> #GP, IOPL=3 -> the INT vectors / IRET returns. */
    for (i = 0; i < 32; i++)
        set_gate32(&g_idt[i * 8], (unsigned long)g_hoff[i], SEL_CODE16, 0xEE);
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)g_stub;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  (unsigned)(void *)g_gdtr);
    w16(&g_stub[9],  (unsigned)(void *)g_idtr);
    w16(&g_stub[20], base + 24);
    w16(&g_stub[40], (unsigned)(void *)run_suite);
    w16(&g_stub[53], base + 57);
    w16(&g_stub[55], read_cs());
    w16(&g_stub[68], (unsigned)(const void *)g_idtr_real);
}

/* PIC IMR mask: the V86 entry frame now varies IF (compute_*), so the V86 guest can run
 * with IF=1; masking the PIC holds any IRQ latched in the IRR so it can't deliver into the
 * V86 guest and derail the IOPL-gated test.  Saved/restored for DOS. */
extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

void main(void)
{
    int i;
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);   /* snapshot point (real mode) */

    /* Run mode, set by the host (`chk-cmd testcpu-cfg`) while halted at the
     * BREAK: bit15 sweep/checksum (count bits unused — the IOPL x IF axis is
     * exhaustive). */
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    (void)g_count;
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);   /* hold any latched IRQ */

    build_handlers();
    build_tables();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    if (g_sweep) e9s(" sweep");
    e9c('\n');

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        for (i = 0; i < NTESTS; i++) {
            e9s("[testcpu] "); e9s(g_tests[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    /* ★PIC 마스크를 cksum 출력·end 까지 유지하고 여기서 복원한다.
     *   출력 앞에서 복원하면 V86 구간 동안 래치된 IRQ0 가 마스크 해제 시 BIOS INT08(f000:e3fa
     *   EOI 스텁)로 배달되고 게스트가 IF=0 으로 돌아 서비스 못 해 웨지(wedge)된다 — 골든 레그가
     *   cksum 찍다가 멈추어 판정이 플래키해진다.  프로세스는 end 직후 죽으므로 DOS 복원은 무의미. */
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
}
