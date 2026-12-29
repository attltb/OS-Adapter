/*
 * tools/tests/tcpuvme.c
 *
 * CR4.VME software-INT-n redirection exerciser — the CLS_VME arm of the TESTCPU
 * oracle.  When CR4.VME is set, an `INT n` executed in virtual-8086 mode consults
 * the 32-byte interrupt-redirection bitmap in the TSS (the 32 bytes just below the
 * I/O-permission-map base):
 *   - redirection bit CLEAR  -> the interrupt is redirected transparently to the
 *     8086 program's OWN handler: CS:IP come from the real-mode IVT at linear
 *     vector*4, a 16-bit FLAGS/CS/IP frame is pushed on the V86 stack, and control
 *     stays in V86.  At IOPL<3 the pushed FLAGS carry VIF in the IF slot (IOPL
 *     forced to 3) and the live VIF (not IF) is cleared.
 *   - redirection bit SET    -> not redirected: IOPL==3 -> ordinary IDT delivery to
 *     the ring-0 monitor; IOPL<3 -> #GP(0).
 * This is exactly the jit path jit_v86_redirect_intr() models (jit/run.c);
 * the JIT-vs-HV markverify sweep compares our software delivery byte-for-byte
 * against the silicon's real VME redirection.
 *
 * Structure mirrors tcpuv86.c (real -> PM16 monitor + TSS + IDT -> per-case V86
 * IRET entry -> INT n -> bounce back), with three additions:
 *   1. CR4.VME is enabled (enable_vme) at monitor entry.
 *   2. The TSS carries an interrupt-redirection bitmap; io_base=136 puts it at
 *      TSS+[104..135] (clear of the 104-byte core TSS + the io_base word @102).
 *   3. The real-mode IVT slot for the test vector points at a tiny V86 stub that
 *      captures the redirect-pushed FLAGS and INT3s back to the monitor, so a
 *      redirected INT lands there instead of at the IDT.
 *
 * Outcome per case (folded / diffed): the terminal bounce vector (3 = redirected
 * via the V86 IVT stub's INT3, VEC = monitor IDT delivery, 13 = #GP) plus, for the
 * redirect path, the pushed FLAGS image (VIF-as-IF at IOPL<3).
 *
 * Two run modes selected at the entry BREAK (`chk-cmd testcpu-cfg`, same protocol
 * as tcpuv86): checksum (FNV fold per form) and sweep (each monitor->V86->bounce
 * round trip bracketed by the verify markers for the marker-bounded JIT-vs-HV
 * differential).
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* CR4.VME enable / disable (raw bytes: mov eax,cr4 / or al,1 / mov cr4,eax).
 * Real/PM ring-0 only — the monitor is CPL0 when these run. */
extern void enable_vme(void);
#pragma aux enable_vme = 0x0F 0x20 0xE0  0x0C 0x01  0x0F 0x22 0xE0  modify [ax];
extern void disable_vme(void);
#pragma aux disable_vme = 0x0F 0x20 0xE0  0x24 0xFE  0x0F 0x22 0xE0  modify [ax];

/* Test vector: <32 (within the 32-gate monitor IDT so the not-redirected IOPL=3
 * case can vector to a bounce handler) and not 3/13 (the redirect-terminal INT3
 * and #GP outcomes).  0x1C is reserved. */
#define VME_VEC 0x1C
/* Second vector whose IDT gate is left EMPTY (all-zero) — an INT n through it is
 * NOT a valid gate type (0), so Bochs protected_mode_int raises #GP(vec*8+2)
 * BEFORE the present check (the EMM386 IVT-shadow case: empty gates reflect INT n
 * via #GP).  Redirection bit SET so it is not redirected → hits the IDT. */
#define VME_VEC_EMPTY 0x1D

/* ---- descriptor tables ------------------------------------------------- */
#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
#define SEL_TSS    0x18
static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_tss[256];          /* room for the redirection bitmap (104..135) */
static unsigned char  g_ring0_stack[256];
static unsigned long  g_linbase;
static unsigned short g_comseg;            /* real-mode segment value (V86 segs)  */

/* io_base=136: the redirection bitmap occupies TSS+[136-32 .. 135] = [104..135],
 * clear of the 104-byte core TSS and the io_base word at offset 102. */
#define TSS_IO_BASE   136
#define REDIR_BASE    (TSS_IO_BASE - 32)   /* = 104: first redirection-bitmap byte */

/* ---- monitor <-> V86 hand-off state ------------------------------------ */
static unsigned short g_save_ss, g_save_sp;
static unsigned char  g_cont[4];
static unsigned short g_v86vec;            /* terminal bounce: 3=redirected, VEC=monitor, 13=#GP */
static unsigned short g_v86out;            /* redirect: pushed FLAGS image (VIF-as-IF at IOPL<3) */
static unsigned char  g_v86buf[16];        /* the V86 test code (just INT n)       */
static unsigned char  g_redirtgt[16];      /* V86 IVT redirect target stub         */
static unsigned long  g_results[8];
static unsigned g_sweep, g_count;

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

/* Set (redir=0 clears the bit => redirect) / set the redirection-bitmap bit for a
 * vector.  bit CLEAR = redirect to the 8086 handler; bit SET = not redirected. */
static void set_redir_bit(unsigned vec, int redirect)
{
    unsigned char *b = &g_tss[REDIR_BASE + (vec >> 3)];
    unsigned char  m = (unsigned char)(1u << (vec & 7));
    if (redirect) *b &= (unsigned char)~m;   /* clear -> redirect */
    else          *b |= m;                    /* set   -> not redirected */
}

/* ---- per-case V86 entry stub (SMC) ------------------------------------- */
static unsigned char  g_case[128];
static unsigned short g_back_off;

static void build_case(unsigned long eflags)
{
    int n = 0;
    unsigned long seg = g_comseg, v86_ip = (unsigned)(void *)g_v86buf;
    g_case[n++]=0x8C; g_case[n++]=0x16; w16(&g_case[n],(unsigned)(void*)&g_save_ss); n+=2;  /* mov [g_save_ss],ss */
    g_case[n++]=0x89; g_case[n++]=0x26; w16(&g_case[n],(unsigned)(void*)&g_save_sp); n+=2;  /* mov [g_save_sp],sp */
    {
        unsigned long frame[9]; int i;
        frame[0]=seg; frame[1]=seg; frame[2]=seg; frame[3]=seg; frame[4]=seg;   /* GS FS DS ES SS */
        frame[5]=0xFF00ul; frame[6]=eflags; frame[7]=seg; frame[8]=v86_ip;      /* ESP EFLAGS CS EIP */
        for (i = 0; i < 9; i++) { g_case[n++]=0x66; g_case[n++]=0x68; w32(&g_case[n], frame[i]); n+=4; }
    }
    /* sweep START marker (E6 E9 = OUT 0xE9,AL) in the CPL0 monitor right before the
     * V86 entry — the V86 INT can't carry one, so the region opens here and closes
     * at the terminal bounce-handler entry. */
    if (g_sweep) { g_case[n++]=0xE6; g_case[n++]=0xE9; }
    g_case[n++]=0x66; g_case[n++]=0xCF;          /* o32 iret -> V86 */
    g_back_off = (unsigned short)((unsigned)(void*)g_case + n);
    g_case[n++]=0xC3;                            /* back: ret */
}

/* ---- bounce handlers (monitor, CPL0) ----------------------------------- */
static unsigned char  g_hbuf[1024];
static unsigned short g_hoff[32];

static void build_handlers(void)
{
    int v, n = 0;
    unsigned base = (unsigned)(void*)g_hbuf;
    for (v = 0; v < 32; v++) {
        g_hoff[v] = (unsigned short)(base + n);
        /* sweep END marker at the bounce-handler entry closes the region at the
         * delivery point (ring switch done, the V86/exception frame live on the
         * ring-0 stack).  CPL0 here, so OUT is unconditional.  Checksum omits it. */
        if (g_sweep) { g_hbuf[n++]=0xE6; g_hbuf[n++]=0xE9; }
        g_hbuf[n++]=0xB8; g_hbuf[n++]=0x10; g_hbuf[n++]=0x00;    /* mov ax,0x10 */
        g_hbuf[n++]=0x8E; g_hbuf[n++]=0xD8;                      /* mov ds,ax   */
        g_hbuf[n++]=0xC7; g_hbuf[n++]=0x06;                      /* mov word [g_v86vec],v */
        w16(&g_hbuf[n],(unsigned)(void*)&g_v86vec); n+=2; w16(&g_hbuf[n],(unsigned)v); n+=2;
        g_hbuf[n++]=0xA1; w16(&g_hbuf[n],(unsigned)(void*)&g_save_ss); n+=2;  /* mov ax,[g_save_ss] */
        g_hbuf[n++]=0x8E; g_hbuf[n++]=0xD0;                      /* mov ss,ax */
        g_hbuf[n++]=0x8B; g_hbuf[n++]=0x26; w16(&g_hbuf[n],(unsigned)(void*)&g_save_sp); n+=2; /* mov sp,[..] */
        g_hbuf[n++]=0xFF; g_hbuf[n++]=0x2E; w16(&g_hbuf[n],(unsigned)(void*)g_cont); n+=2;     /* jmp far [g_cont] */
    }
}

/* ---- V86 redirect target stub (real-mode-style, runs in V86 on a redirect) --- *
 * The redirect pushed FLAGS/CS/IP on the V86 stack and vectored here.  Capture the
 * pushed FLAGS (SS:[SP+4] — IP@SP, CS@SP+2, FLAGS@SP+4) so the checksum reflects
 * the VIF-as-IF substitution, then INT3 -> IDT[3] -> monitor bounce (g_v86vec=3).
 * DS = g_comseg in V86 (the entry frame loaded it), so [g_v86out] resolves. */
static void build_redirtgt(void)
{
    int n = 0;
    /* BP is callee-saved in Watcom's convention (the monitor's `call g_case`
     * assumes it survives), so preserve it — a bare `mov bp,sp` here corrupts the
     * monitor's frame and derails its function epilogue.  SS==DS==g_comseg in this
     * V86 setup, so [bp+6] (SS-relative) reads the pushed FLAGS correctly. */
    g_redirtgt[n++]=0x55;                                          /* push bp          */
    g_redirtgt[n++]=0x8B; g_redirtgt[n++]=0xEC;                    /* mov bp,sp        */
    g_redirtgt[n++]=0x8B; g_redirtgt[n++]=0x46; g_redirtgt[n++]=0x06; /* mov ax,[bp+6] (pushed FLAGS) */
    g_redirtgt[n++]=0xA3; w16(&g_redirtgt[n],(unsigned)(void*)&g_v86out); n+=2; /* mov [g_v86out],ax */
    g_redirtgt[n++]=0x5D;                                          /* pop bp           */
    /* 0xCC (the real INT3 opcode), NOT `CD 03`: INT3 is a software EXCEPTION, so it
     * is never redirected — it vectors straight to IDT[3] (the monitor bounce) at any
     * IOPL, giving the redirect form a clean terminal outcome (g_v86vec=3).  `CD 03`
     * would instead be a redirectable INT n whose own bit/IOPL muddies the outcome. */
    g_redirtgt[n++]=0xCC;                                          /* int3 -> monitor  */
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

/* ---- V86 test code ----------------------------------------------------- */
static void build_v86code(unsigned vec)
{
    int n = 0;
    g_v86buf[n++] = 0xCD; g_v86buf[n++] = (unsigned char)vec;   /* INT vec — vectors away (never returns) */
}

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_v86vec);
    h = fold(h, (unsigned long)g_v86out);
    return h;
}

/* One case = enter V86, run INT n (redirected or not per the bitmap), bounce back. */
static void run_case(unsigned long eflags)
{
    g_v86vec = 0xFFFF; g_v86out = 0;
    w16(&g_cont[0], 0); w16(&g_cont[2], SEL_CODE16);
    build_case(eflags);
    w16(&g_cont[0], g_back_off);
    ((void (*)(void))(void *)g_case)();          /* enter V86, run insn, bounce */
}

/* Per form: bit clear (redirect) or set (not redirected), swept over IOPL(0-3) x
 * VIF(0/1).  IF is held set (0x200) so the V86 guest's own IF is a constant; the
 * VIF axis is what the redirect substitutes at IOPL<3.  PIC masked (main) so IF=1
 * takes no async IRQ. */
#define CASE_EFLAGS(iopl, vif) \
    (0x00020002ul | ((unsigned long)(iopl) << 12) | 0x0200ul | ((vif) ? 0x00080000ul : 0))

static unsigned long compute_cksum(unsigned vec, int redirect)
{
    unsigned long h = 0x811c9dc5UL;
    int c;
    build_v86code(vec);
    set_redir_bit(vec, redirect);
    for (c = 0; c < 8; c++) {                     /* IOPL(0-3) x VIF(0/1) */
        run_case(CASE_EFLAGS(c & 3, c & 4));
        h = fold_out(h);
    }
    return h;
}

static void compute_sweep(unsigned vec, int redirect)
{
    int c;
    build_v86code(vec);
    set_redir_bit(vec, redirect);
    for (c = 0; c < 8; c++)
        run_case(CASE_EFLAGS(c & 3, c & 4));
}

/* ---- form table -------------------------------------------------------- */
/* vme_redir: redirect (bit clear) → V86 IVT stub.  vme_nored: not redirected
 * (bit set), IOPL=3 → monitor IDT; IOPL<3 → #GP.  vme_empty: not redirected into
 * an EMPTY IDT gate → #GP(vec*8+2) delivered to the ring-0 monitor. */
static const char *const g_form_tag[3]   = { "vme_redir", "vme_nored", "vme_empty" };
static const unsigned    g_form_vec[3]   = { VME_VEC, VME_VEC, VME_VEC_EMPTY };
static const int         g_form_redir[3] = { 1, 0, 0 };
#define NTESTS 3

void run_suite(void)
{
    int i;
    enable_vme();
    for (i = 0; i < NTESTS; i++) {
        if (g_sweep) compute_sweep(g_form_vec[i], g_form_redir[i]);
        else         g_results[i] = compute_cksum(g_form_vec[i], g_form_redir[i]);
    }
    disable_vme();
}

/* ---- table / stub builders (real mode) --------------------------------- */
extern void run_suite(void);

static unsigned short g_vme_ivt_save[2];

static void build_tables(void)
{
    int i;
    unsigned long tss_lin, r0, tgt_lin;
    unsigned short __far *ivt = (unsigned short __far *)0;   /* 0000:0000 */

    g_comseg = read_cs();
    g_linbase = ((unsigned long)g_comseg) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    r0 = (unsigned long)(unsigned)(void *)g_ring0_stack + sizeof(g_ring0_stack);
    w32(&g_tss[4], r0);                  /* ESP0 */
    w16(&g_tss[8], SEL_DATA16);          /* SS0  */
    w16(&g_tss[102], TSS_IO_BASE);       /* I/O map base -> redirection bitmap @ [104..135] */
    /* redirection bitmap (104..135) starts all-SET (no redirect); each form flips
     * VME_VEC's bit.  Non-tested vectors stay set so a stray INT can't redirect. */
    for (i = REDIR_BASE; i < REDIR_BASE + 32; i++) g_tss[i] = 0xFF;
    tss_lin = g_linbase + (unsigned)(void *)g_tss;
    set_desc(&g_gdt[SEL_TSS], tss_lin, (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);
    /* gate DPL=3 (0xEE): a software INT n / INT3 from V86 is CPL 3 and needs
     * gate.DPL >= CPL, so DPL 3 lets the not-redirected INT vector to the monitor
     * (IOPL=3) or #GP (IOPL<3) as the redirection semantics require. */
    for (i = 0; i < 32; i++)
        set_gate32(&g_idt[i * 8], (unsigned long)g_hoff[i], SEL_CODE16, 0xEE);
    /* vme_empty form: leave IDT[VME_VEC_EMPTY] all-zero (invalid gate, type 0) so an
     * INT through it raises #GP(vec*8+2) — the empty-IVT-shadow reflection path.  The
     * #GP still vectors to the present IDT[13] handler (not zeroed). */
    { int k; for (k = 0; k < 8; k++) g_idt[VME_VEC_EMPTY * 8 + k] = 0; }
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);

    /* Point the real-mode IVT slot for VME_VEC at the V86 redirect stub (linear
     * vector*4 is where VME reads CS:IP on a redirect; no paging => linear=phys).
     * Saved/restored for DOS. */
    g_vme_ivt_save[0] = ivt[VME_VEC * 2 + 0];
    g_vme_ivt_save[1] = ivt[VME_VEC * 2 + 1];
    tgt_lin = (unsigned)(void *)g_redirtgt;
    ivt[VME_VEC * 2 + 0] = (unsigned short)tgt_lin;   /* offset */
    ivt[VME_VEC * 2 + 1] = g_comseg;                  /* segment */
}

static void restore_ivt(void)
{
    unsigned short __far *ivt = (unsigned short __far *)0;
    ivt[VME_VEC * 2 + 0] = g_vme_ivt_save[0];
    ivt[VME_VEC * 2 + 1] = g_vme_ivt_save[1];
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

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    (void)g_count;
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);   /* hold any latched IRQ */

    build_handlers();
    build_redirtgt();
    build_tables();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    if (g_sweep) e9s(" sweep");
    e9c('\n');

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    /* ★IVT 복원이 PIC 마스크 복원보다 **먼저** 다.  PM 구간 동안 래치된
     *   IRQ0 가 마스크를 푸는 순간 들어오고, BIOS INT 08 은 INT 1C(=VME_VEC) 를 부른다 — 그때 IVT[1C]
     *   가 아직 V86 스텁이면 스텁이 실모드에서 돌고 그 `int3` 뒤의 바이트로 탈선한다
     *   (골든 레그: BIOS EOI 루프 웨지 · JIT 레그: `[ideliver] real-mode EXC vec=3`).  둘 다 하니스 몰. */
    restore_ivt();

    if (!g_sweep) {
        for (i = 0; i < NTESTS; i++) {
            e9s("[testcpu] "); e9s(g_form_tag[i]); e9s(" cksum=");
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
