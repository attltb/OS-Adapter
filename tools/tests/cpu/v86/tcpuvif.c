/*
 * tools/tests/cpu/v86/tcpuvif.c
 *
 * CR4.VME virtual-interrupt-flag exerciser (§vme-vif, 2026-12-15).  In virtual-8086 mode at IOPL<3 with
 * CR4.VME set, the 16-bit CLI · STI · PUSHF · POPF · IRET do not #GP: they read and write VIF in place of IF
 * (Bochs cpu/flag_ctrl.cc CLI/STI/PUSHF_Fw/POPF_Fw · cpu/vm8086.cc iret16_stack_return_from_v86):
 *   CLI   VIF <- 0                     STI   VIP ? #GP(0) : VIF <- 1
 *   PUSHF image with IF <- VIF and IOPL <- 3
 *   POPF  popped TF, or popped IF with VIP -> #GP(0) · else IF/IOPL kept, VIF <- popped IF
 *   IRET  same rule as POPF on the popped FLAGS, CS:IP loaded
 *   PUSHFD / POPFD (32-bit forms) -> #GP(0)
 * At IOPL 3 they are the ordinary IF forms whatever CR4.VME says.  XP's NTVDM runs exactly here; the JIT used
 * to hand every one of these to the HV engine as a one-step «leaf» ([jit-gap]).
 *
 * Split from tcpuvme (INT-n redirection) on purpose: that class's HV golden leg dies on this host's AMD Zen VME
 * erratum (INT-n redirection), which would hide this class's result.  No INT n here — the V86 code ends in INT3
 * (a software exception, never redirected) and #GP vectors straight to the monitor.
 *
 * Outcome per case (folded / diffed): the terminal bounce vector (3 = ran to the end, 13 = #GP, 1 = TF trap),
 * the FLAGS image the V86 code stored with PUSHF, and the live EFLAGS the monitor sees in the V86 frame
 * (low word without TF · high word VIF/VIP).  Cases sweep IOPL(0-3) x VIF(0/1) x VIP(0/1).
 *
 * Two run modes selected at the entry BREAK (same protocol as tcpuvme): checksum and sweep.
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
static unsigned short g_v86vec;            /* terminal bounce: 3=ran to INT3, 13=#GP, 1=TF trap */
static unsigned short g_v86out;            /* the FLAGS image the V86 code stored with PUSHF */
static unsigned short g_efl, g_efh;        /* live EFLAGS from the V86 frame the monitor got */
static unsigned char  g_v86buf[48];        /* the V86 test code */
static unsigned long  g_results[16];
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
static unsigned char  g_hbuf[1536];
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
        {   /* the V86 frame's EFLAGS: EIP · CS · EFLAGS (32-bit gate) — past the error code for 8 · 10-14 · 17 */
            unsigned off = (v == 8 || (v >= 10 && v <= 14) || v == 17) ? 12u : 8u;
            g_hbuf[n++]=0x55;                                    /* push bp */
            g_hbuf[n++]=0x8B; g_hbuf[n++]=0xEC;                  /* mov bp,sp */
            g_hbuf[n++]=0x8B; g_hbuf[n++]=0x46; g_hbuf[n++]=(unsigned char)(2u + off);       /* mov ax,[bp+2+off] */
            g_hbuf[n++]=0xA3; w16(&g_hbuf[n],(unsigned)(void*)&g_efl); n+=2;                  /* mov [g_efl],ax */
            g_hbuf[n++]=0x8B; g_hbuf[n++]=0x46; g_hbuf[n++]=(unsigned char)(2u + off + 2u);  /* mov ax,[bp+4+off] */
            g_hbuf[n++]=0xA3; w16(&g_hbuf[n],(unsigned)(void*)&g_efh); n+=2;                  /* mov [g_efh],ax */
            g_hbuf[n++]=0x5D;                                    /* pop bp */
        }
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

/* ---- V86 test code ----------------------------------------------------- */
/* Every form ends with «pushf · pop ax · mov [g_v86out],ax · int3» (the tail) unless it faulted first. */
#define F_CLI     0
#define F_STI     1
#define F_PUSHF   2
#define F_POPF_IF 3   /* push 0x0A81 (IF OF SF CF) · popf */
#define F_POPF_NI 4   /* push 0x00C4 (ZF SF PF, IF 0) · popf */
#define F_POPF_TF 5   /* push 0x0300 (TF IF) · popf */
#define F_IRET_IF 6   /* iret to the tail with FLAGS 0x0A81 */
#define F_IRET_NI 7   /* iret to the tail with FLAGS 0x0044 */
#define F_PUSHFD  8   /* o32 pushf */
#define F_POPFD   9   /* o32 push 0x00000201 · o32 popf */
#define NTESTS    10
static const char *const g_form_tag[NTESTS] = {
    "vif_cli", "vif_sti", "vif_pushf", "vif_popf_if", "vif_popf_ni", "vif_popf_tf",
    "vif_iret_if", "vif_iret_ni", "vif_pushfd", "vif_popfd" };

static int tail(int n)
{
    g_v86buf[n++] = 0x9C;                                                   /* pushf */
    g_v86buf[n++] = 0x58;                                                   /* pop ax */
    g_v86buf[n++] = 0xA3; w16(&g_v86buf[n], (unsigned)(void *)&g_v86out); n += 2;   /* mov [g_v86out],ax */
    g_v86buf[n++] = 0xCC;                                                   /* int3 -> monitor */
    return n;
}
static int push16(int n, unsigned v) { g_v86buf[n++] = 0x68; w16(&g_v86buf[n], v); return n + 2; }
static int iret_to_tail(int n, unsigned fl)
{
    unsigned ret;
    n = push16(n, fl);
    g_v86buf[n++] = 0x0E;                                                   /* push cs */
    ret = (unsigned)(void *)g_v86buf + (unsigned)n + 4u;                    /* past push imm16 (3) + iret (1) */
    n = push16(n, ret);
    g_v86buf[n++] = 0xCF;                                                   /* iret */
    return tail(n);
}
static void build_v86code(int f)
{
    int n = 0;
    switch (f) {
    case F_CLI:     g_v86buf[n++] = 0xFA; n = tail(n); break;
    case F_STI:     g_v86buf[n++] = 0xFB; n = tail(n); break;
    case F_PUSHF:   n = tail(n); break;
    case F_POPF_IF: n = push16(n, 0x0A81); g_v86buf[n++] = 0x9D; n = tail(n); break;
    case F_POPF_NI: n = push16(n, 0x00C4); g_v86buf[n++] = 0x9D; n = tail(n); break;
    case F_POPF_TF: n = push16(n, 0x0300); g_v86buf[n++] = 0x9D; n = tail(n); break;
    case F_IRET_IF: n = iret_to_tail(n, 0x0A81); break;
    case F_IRET_NI: n = iret_to_tail(n, 0x0044); break;
    case F_PUSHFD:  g_v86buf[n++] = 0x66; g_v86buf[n++] = 0x9C; g_v86buf[n++] = 0x66; g_v86buf[n++] = 0x58; n = tail(n); break;
    case F_POPFD:   g_v86buf[n++] = 0x66; g_v86buf[n++] = 0x68; w32(&g_v86buf[n], 0x00000201ul); n += 4;
                    g_v86buf[n++] = 0x66; g_v86buf[n++] = 0x9D; n = tail(n); break;
    }
}

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_v86vec);
    h = fold(h, (unsigned long)g_v86out);
    h = fold(h, (unsigned long)(g_efl & ~0x0100u));      /* TF: the post-POPF trap shapes it per engine */
    h = fold(h, (unsigned long)(g_efh & 0x0018u));       /* VIF · VIP */
    return h;
}

static void run_case(unsigned long eflags)
{
    g_v86vec = 0xFFFF; g_v86out = 0; g_efl = 0; g_efh = 0;
    w16(&g_cont[0], 0); w16(&g_cont[2], SEL_CODE16);
    build_case(eflags);
    w16(&g_cont[0], g_back_off);
    ((void (*)(void))(void *)g_case)();          /* enter V86, run the form, bounce */
}

/* IOPL(0-3) x VIF(0/1) x VIP(0/1).  IF is held set (0x200); the PIC is masked (main) so IF=1 takes no IRQ. */
#define CASE_EFLAGS(iopl, vif, vip) \
    (0x00020002ul | ((unsigned long)(iopl) << 12) | 0x0200ul | ((vif) ? 0x00080000ul : 0) | ((vip) ? 0x00100000ul : 0))

static unsigned long compute_cksum(int f)
{
    unsigned long h = 0x811c9dc5UL;
    int c;
    build_v86code(f);
    for (c = 0; c < 16; c++) {
        run_case(CASE_EFLAGS(c & 3, c & 4, c & 8));
        h = fold_out(h);
    }
    return h;
}

static void compute_sweep(int f)
{
    int c;
    build_v86code(f);
    for (c = 0; c < 16; c++)
        run_case(CASE_EFLAGS(c & 3, c & 4, c & 8));
}

void run_suite(void)
{
    int i;
    enable_vme();
    for (i = 0; i < NTESTS; i++) {
        if (g_sweep) compute_sweep(i);
        else         g_results[i] = compute_cksum(i);
    }
    disable_vme();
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
    w32(&g_tss[4], r0);                  /* ESP0 */
    w16(&g_tss[8], SEL_DATA16);          /* SS0  */
    w16(&g_tss[102], TSS_IO_BASE);       /* I/O map base -> redirection bitmap @ [104..135] */
    /* redirection bitmap all SET — no INT n is redirected (none is run). */
    for (i = REDIR_BASE; i < REDIR_BASE + 32; i++) g_tss[i] = 0xFF;
    tss_lin = g_linbase + (unsigned)(void *)g_tss;
    set_desc(&g_gdt[SEL_TSS], tss_lin, (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);
    /* gate DPL=3 (0xEE): a software INT n / INT3 from V86 is CPL 3 and needs
     * gate.DPL >= CPL, so DPL 3 lets the not-redirected INT vector to the monitor
     * (IOPL=3) or #GP (IOPL<3) as the redirection semantics require. */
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
