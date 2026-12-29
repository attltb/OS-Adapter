/*
 * tools/tests/device/lapic.c — the P4 local APIC (A2) and the I/O APIC → local APIC path (DESIGN-P4-CLASS §6).
 *
 * Machine i845 + pentium4, real mode, unreal-mode access to FEE0_0000 / FEC0_0000 (as ioapic.c).  A2 accepts
 * interrupts into IRR but does not hand them to the CPU (A3), so every delivery is seen as an IRR / TMR bit.
 *
 * Rows: IA32_APIC_BASE = FEE00900h · CPUID.1:EDX.APIC · VER 00050014h · DFR / LDR / TPR / PPR · LVT reset ·
 * timer one-shot (count falls · reaches 0 · masked = no IRR · unmasked = IRR) · periodic keeps counting ·
 * self IPI → IRR · I/O APIC edge (RTC IRQ8, pin 8) → IRR · I/O APIC level (COM1 THRE, pin 4) → IRR + TMR +
 * Remote IRR, EOI register re-sends while the line is high and clears once it is low · MSR global disable →
 * CPUID bit off, window gone · re-enable → power-up register state.
 *
 * Reports via 0xE9 LOG + 0x8A00 BREAK (test_lib).  TESTTAG "[LAPIC]".
 */
#include <i86.h>
#include <conio.h>
#include "test_lib.h"

unsigned long g_pv, g_lo, g_hi, g_eax, g_ebx, g_ecx, g_edx;
extern void out32(unsigned port);
#pragma aux out32 = "mov eax, g_pv" "out dx, eax" parm [dx] modify [ax];
extern void in32(unsigned port);
#pragma aux in32 = "in eax, dx" "mov g_pv, eax" parm [dx] modify [ax];
extern void rdmsr1b(void);
#pragma aux rdmsr1b = "mov ecx, 1Bh" 0x0F 0x32 "mov g_lo, eax" "mov g_hi, edx" modify [ax cx dx];
extern void wrmsr1b(void);
#pragma aux wrmsr1b = "mov ecx, 1Bh" "mov eax, g_lo" "mov edx, g_hi" 0x0F 0x30 modify [ax cx dx];
extern void cpuid1(void);
#pragma aux cpuid1 = "mov eax, 1" 0x0F 0xA2 "mov g_eax, eax" "mov g_ebx, ebx" "mov g_ecx, ecx" "mov g_edx, edx" \
    modify [ax bx cx dx];

unsigned char g_gdt[16];
unsigned char g_gdtr[6];
unsigned long g_phys, g_wval, g_rval;
extern void poke32(void);
#pragma aux poke32 = \
    "cli" "push ds" "lgdt fword ptr g_gdtr" "mov eax, cr0" "mov ebx, eax" "or al, 1" "mov cr0, eax" \
    "mov cx, 8" "mov gs, cx" "mov cr0, ebx" "mov edi, g_phys" "mov eax, g_wval" "mov gs:[edi], eax" \
    "pop ds" "sti" modify [ax bx cx di];
extern void peek32(void);
#pragma aux peek32 = \
    "cli" "push ds" "lgdt fword ptr g_gdtr" "mov eax, cr0" "mov ebx, eax" "or al, 1" "mov cr0, eax" \
    "mov cx, 8" "mov gs, cx" "mov cr0, ebx" "mov edi, g_phys" "mov eax, gs:[edi]" "mov g_rval, eax" \
    "pop ds" "sti" modify [ax bx cx di];

/* The same without the cli/sti (A4 — a loop that must stay at IF=0). */
extern void poke32ni(void);
#pragma aux poke32ni = \
    "push ds" "lgdt fword ptr g_gdtr" "mov eax, cr0" "mov ebx, eax" "or al, 1" "mov cr0, eax" \
    "mov cx, 8" "mov gs, cx" "mov cr0, ebx" "mov edi, g_phys" "mov eax, g_wval" "mov gs:[edi], eax" \
    "pop ds" modify [ax bx cx di];
extern void peek32ni(void);
#pragma aux peek32ni = \
    "push ds" "lgdt fword ptr g_gdtr" "mov eax, cr0" "mov ebx, eax" "or al, 1" "mov cr0, eax" \
    "mov cx, 8" "mov gs, cx" "mov cr0, ebx" "mov edi, g_phys" "mov eax, gs:[edi]" "mov g_rval, eax" \
    "pop ds" modify [ax bx cx di];

static void unreal_setup(void)
{
    unsigned long lin;
    int i;
    for (i = 0; i < 8; i++) g_gdt[i] = 0;
    g_gdt[8] = 0xFF; g_gdt[9] = 0xFF; g_gdt[10] = 0; g_gdt[11] = 0; g_gdt[12] = 0;
    g_gdt[13] = 0x92; g_gdt[14] = 0xCF; g_gdt[15] = 0;
    lin = ((unsigned long)read_ds() << 4) + (unsigned long)(unsigned)(&g_gdt[0]);
    g_gdtr[0] = 15; g_gdtr[1] = 0;
    g_gdtr[2] = (unsigned char)lin; g_gdtr[3] = (unsigned char)(lin >> 8);
    g_gdtr[4] = (unsigned char)(lin >> 16); g_gdtr[5] = (unsigned char)(lin >> 24);
}
static void wr(unsigned long a, unsigned long v) { g_phys = a; g_wval = v; poke32(); }
static unsigned long rd(unsigned long a) { g_phys = a; peek32(); return g_rval; }
static void wr_ni(unsigned long a, unsigned long v) { g_phys = a; g_wval = v; poke32ni(); }
static unsigned long rd_ni(unsigned long a) { g_phys = a; peek32ni(); return g_rval; }

#define LA  0xFEE00000UL
#define IOA 0xFEC00000UL
static unsigned long la(unsigned r) { return rd(LA + r); }
static void la_w(unsigned r, unsigned long v) { wr(LA + r, v); }
static unsigned long io_rd(unsigned char r) { wr(IOA, r); return rd(IOA + 0x10); }
static void io_wr(unsigned char r, unsigned long v) { wr(IOA, r); wr(IOA + 0x10, v); }
/* IRR / TMR bit of `vec` (0x200 / 0x180 + 0x10 per dword). */
static unsigned long irr_bit(unsigned char vec) { return (la(0x200 + ((vec >> 5) << 4)) >> (vec & 31)) & 1; }
static unsigned long tmr_bit(unsigned char vec) { return (la(0x180 + ((vec >> 5) << 4)) >> (vec & 31)) & 1; }

static void lpc_wr8(unsigned char reg, unsigned char v)
{
    g_pv = 0x8000F800UL | (reg & 0xFC); out32(0xCF8);
    outp(0xCFC + (reg & 3), v);
}
static unsigned char lpc_rd8(unsigned char reg)
{
    g_pv = 0x8000F800UL | (reg & 0xFC); out32(0xCF8);
    return (unsigned char)inp(0xCFC + (reg & 3));
}
static unsigned char cmos_rd(unsigned char r) { outp(0x70, r); return (unsigned char)inp(0x71); }
static void cmos_wr(unsigned char r, unsigned char v) { outp(0x70, r); outp(0x71, v); }

/* A3 handlers — count, no EOI (the test writes it, so it can look at ISR first).  Machine code in data: a .COM has
 * CS = DS, and an __interrupt function / _dos_setvect would need segment relocations a .COM cannot carry. */
static volatile unsigned g_cnt_f8, g_cnt_f9, g_cnt_fa;
static unsigned char h_f8[6], h_f9[6], h_fa[16];
static unsigned long old_vec[4];
/* A4 handler — count and EOI (GS keeps the 4 GB limit poke32 gave it):
 * push edi · mov edi,FEE000B0h · mov dword gs:[edi],0 · inc word cs:[cnt] · pop edi · iret */
static volatile unsigned g_cnt_fb;
static unsigned char h_fb[32];
static void make_eoi_counter(unsigned char *h, volatile unsigned *cnt)
{
    static const unsigned char pre[] = { 0x66, 0x57, 0x66, 0xBF, 0xB0, 0x00, 0xE0, 0xFE,
                                         0x65, 0x67, 0x66, 0xC7, 0x07, 0x00, 0x00, 0x00, 0x00 };
    int n;
    for (n = 0; n < (int)sizeof pre; n++) h[n] = pre[n];
    h[n++] = 0x2E; h[n++] = 0xFF; h[n++] = 0x06;
    h[n++] = (unsigned char)(unsigned)cnt; h[n++] = (unsigned char)((unsigned)cnt >> 8);
    h[n++] = 0x66; h[n++] = 0x5F; h[n++] = 0xCF;
}
static void make_counter(unsigned char *h, volatile unsigned *cnt, int quiet_com1)
{
    int n = 0;
    if (quiet_com1) {                            /* push ax · push dx · mov dx,3F9h · xor al,al · out dx,al · pop dx · pop ax */
        h[n++] = 0x50; h[n++] = 0x52; h[n++] = 0xBA; h[n++] = 0xF9; h[n++] = 0x03;
        h[n++] = 0x30; h[n++] = 0xC0; h[n++] = 0xEE; h[n++] = 0x5A; h[n++] = 0x58;
    }
    h[n++] = 0x2E; h[n++] = 0xFF; h[n++] = 0x06;   /* inc word cs:[cnt] */
    h[n++] = (unsigned char)(unsigned)cnt; h[n++] = (unsigned char)((unsigned)cnt >> 8);
    h[n++] = 0xCF;                                 /* iret */
}
static void set_vec(int i, unsigned char vec, unsigned char *h)
{
    volatile unsigned long far *ivt = (volatile unsigned long far *)MK_FP(0, 0);
    old_vec[i] = ivt[vec];
    ivt[vec] = ((unsigned long)read_ds() << 16) | (unsigned)h;
}
static void restore_vec(int i, unsigned char vec) { ((volatile unsigned long far *)MK_FP(0, 0))[vec] = old_vec[i]; }

/* Q1 (DESIGN-P4-CLASS §0.2) — the host cost of one TPR access: N accesses between two `out E9h,1` host marks
 * ([host-mark] lines; guest RDTSC is pacer time).  Machine code in data (a .COM: CS = DS), GS = the 4 GB selector
 * poke32 left behind.  push eax ecx edi · mark · mov ecx,N · mov edi,addr · L: (mov dword gs:[edi],0 | mov eax,
 * gs:[edi]) · a32 loop L · mark · pop · ret */
static unsigned char g_loop[64];
static void build_loop(int write, unsigned long addr, unsigned long n)
{
    int k = 0, L, i;
    static const unsigned char wr_op[] = { 0x65, 0x67, 0x66, 0xC7, 0x07, 0, 0, 0, 0 };
    static const unsigned char rd_op[] = { 0x65, 0x67, 0x66, 0x8B, 0x07 };
    g_loop[k++] = 0x66; g_loop[k++] = 0x50; g_loop[k++] = 0x66; g_loop[k++] = 0x51; g_loop[k++] = 0x66; g_loop[k++] = 0x57;
    g_loop[k++] = 0xB0; g_loop[k++] = 0x01; g_loop[k++] = 0xE6; g_loop[k++] = 0xE9;
    g_loop[k++] = 0x66; g_loop[k++] = 0xB9;
    for (i = 0; i < 4; i++) g_loop[k++] = (unsigned char)(n >> (8 * i));
    g_loop[k++] = 0x66; g_loop[k++] = 0xBF;
    for (i = 0; i < 4; i++) g_loop[k++] = (unsigned char)(addr >> (8 * i));
    L = k;
    if (write) for (i = 0; i < (int)sizeof wr_op; i++) g_loop[k++] = wr_op[i];
    else       for (i = 0; i < (int)sizeof rd_op; i++) g_loop[k++] = rd_op[i];
    g_loop[k++] = 0x67; g_loop[k++] = 0xE2; g_loop[k] = (unsigned char)(L - (k + 1)); k++;
    g_loop[k++] = 0xB0; g_loop[k++] = 0x01; g_loop[k++] = 0xE6; g_loop[k++] = 0xE9;
    g_loop[k++] = 0x66; g_loop[k++] = 0x5F; g_loop[k++] = 0x66; g_loop[k++] = 0x59; g_loop[k++] = 0x66; g_loop[k++] = 0x58;
    g_loop[k++] = 0xC3;
}
static void run_loop(void) { _disable(); ((void (*)(void))(unsigned)g_loop)(); _enable(); }

#define TAG "[LAPIC] "
static int g_fail;
static void row(const char *k, unsigned long got, unsigned long want)
{
    log_str(TAG); log_str(k); log_str(" got="); log_hex32(got); log_str(" want="); log_hex32(want);
    log_char(' '); log_pass(got == want); log_nl();
    if (got != want) g_fail++;
}
static void spin(unsigned long n) { volatile unsigned long i; for (i = 0; i < n; i++) ; }
/* Wait whole BIOS ticks (0040:006C, 55 ms) — a spin count is engine-speed dependent (HV runs it ~100× faster). */
static void wait_ticks(unsigned n)
{
    volatile unsigned long far *t = (volatile unsigned long far *)MK_FP(0x40, 0x6C);
    unsigned long t0 = *t;
    while (*t - t0 < n) ;
}

int main(void)
{
    unsigned long a, b;

    log_str(TAG); log_str("begin\n");
    unreal_setup();

    rdmsr1b();
    row("msr1b.lo", g_lo, 0xFEE00900UL);
    row("msr1b.hi", g_hi, 0);
    cpuid1();
    row("cpuid1.edx.apic", (g_edx >> 9) & 1, 1);

    row("ver", la(0x030), 0x00050014UL);
    row("id", la(0x020), 0);
    row("dfr.reset", la(0x0E0), 0xFFFFFFFFUL);
    la_w(0x0D0, 0xFFFFFFFFUL);   row("ldr.rw", la(0x0D0), 0xFF000000UL);   la_w(0x0D0, 0);
    la_w(0x080, 0x1FF);          row("tpr.rw", la(0x080), 0xFF);
    la_w(0x080, 0x40);           row("ppr.tpr", la(0x0A0), 0x40);           la_w(0x080, 0);
    row("lvt.error.reset", la(0x370), 0x00010000UL);
    row("lvt.thermal.reset", la(0x330), 0x00010000UL);
    la_w(0x0F0, 0x1FF);          row("svr.rw", la(0x0F0), 0x1FF);          /* software enable */
    la_w(0x080, 0xF0);           /* A3: TPR F0h — nothing below class F is handed to the CPU, so the IRR rows below
                                  * see their bits stay (vectors 40h-64h have no handlers in the real-mode IVT) */

    /* timer — one-shot, ÷1, masked */
    la_w(0x3E0, 0x0B);
    la_w(0x320, 0x00010040UL);
    la_w(0x380, 0xFFFFFFFFUL);
    a = la(0x390); spin(20000UL); b = la(0x390);
    row("timer.counts.down", (a > b && b != 0) ? 1 : 0, 1);
    la_w(0x380, 1000);                           /* 10 µs at 100 MHz */
    wait_ticks(1);
    row("timer.oneshot.zero", la(0x390), 0);
    row("timer.masked.irr", irr_bit(0x40), 0);
    la_w(0x320, 0x00000041UL);                   /* unmasked, vector 41h */
    la_w(0x380, 1000);
    wait_ticks(1);
    row("timer.oneshot.irr", irr_bit(0x41), 1);
    la_w(0x320, 0x00030042UL);                   /* periodic, masked */
    la_w(0x380, 100000UL);                       /* 1 ms */
    wait_ticks(1);
    a = la(0x390);
    row("timer.periodic.running", (a != 0 && a <= 100000UL) ? 1 : 0, 1);
    la_w(0x380, 0);
    row("timer.stop", la(0x390), 0);

    /* self IPI */
    la_w(0x300, 0x00040051UL);                   /* shorthand self · fixed · 51h */
    row("ipi.self.irr", irr_bit(0x51), 1);
    row("ipi.self.tmr", tmr_bit(0x51), 0);
    row("ipi.icr.idle", la(0x300) & 0x1000UL, 0);

    /* I/O APIC → local APIC */
    lpc_wr8(0xD1, (unsigned char)(lpc_rd8(0xD1) | 1));
    io_wr(0x20, 0x00000048UL);                   /* pin 8: 48h · edge · physical dest 0 */
    io_wr(0x21, 0x00000000UL);
    cmos_wr(0x0A, (unsigned char)((cmos_rd(0x0A) & 0xF0) | 0x06));
    cmos_wr(0x0B, (unsigned char)(cmos_rd(0x0B) | 0x40));
    wait_ticks(2);
    row("ioapic.edge.irr", irr_bit(0x48), 1);
    row("ioapic.edge.dstatus", io_rd(0x20) & 0x1000UL, 0);
    cmos_wr(0x0B, (unsigned char)(cmos_rd(0x0B) & ~0x40));
    (void)cmos_rd(0x0C);
    io_wr(0x20, 0x00010048UL);

    io_wr(0x18, 0x00008064UL);                   /* pin 4: 64h · level · unmasked */
    io_wr(0x19, 0);
    outp(0x3F8 + 4, 0x08);                       /* COM1 MCR: OUT2 (the IRQ gate) */
    outp(0x3F8 + 1, 0x02);                       /* IER: THRE — asserts at once (THR empty) */
    wait_ticks(1);
    row("ioapic.level.irr", irr_bit(0x64), 1);
    row("ioapic.level.tmr", tmr_bit(0x64), 1);
    row("ioapic.level.rirr", io_rd(0x18) & 0x4000UL, 0x4000UL);
    wr(IOA + 0x40, 0x64);                        /* EOI register: line still high → sent again */
    row("ioapic.level.eoi.resend", io_rd(0x18) & 0x4000UL, 0x4000UL);
    outp(0x3F8 + 1, 0x00);                       /* IER off — the line drops */
    (void)inp(0x3F8 + 2);
    spin(20000UL);
    wr(IOA + 0x40, 0x64);
    row("ioapic.level.eoi.clear", io_rd(0x18) & 0x4000UL, 0);
    outp(0x3F8 + 4, 0x00);
    io_wr(0x18, 0x00010000UL);
    lpc_wr8(0xD1, (unsigned char)(lpc_rd8(0xD1) & ~1));

    la_w(0x0B0, 0);                              /* EOI with nothing in service: harmless */

    /* global disable / enable through the MSR */
    g_lo = 0xFEE00100UL; g_hi = 0; wrmsr1b();
    cpuid1();
    row("disable.cpuid.apic", (g_edx >> 9) & 1, 0);
    row("disable.window", la(0x030), 0);
    g_lo = 0xFEE00900UL; g_hi = 0; wrmsr1b();
    row("reenable.ver", la(0x030), 0x00050014UL);
    row("reenable.svr", la(0x0F0), 0xFF);
    row("reenable.lvt.timer", la(0x320), 0x00010000UL);
    row("reenable.irr.cleared", irr_bit(0x41), 0);

    /* ── A3: delivery to the CPU ── */
    row("a3.lint0.reset", la(0x350), 0x00000700UL);              /* ExtINT, unmasked (QEMU's BSP reset) */
    a = *(volatile unsigned long far *)MK_FP(0x40, 0x6C);
    wait_ticks(2);                                                /* the 8259 timer arrives through LINT0 */
    row("a3.pic.via.lint0", (*(volatile unsigned long far *)MK_FP(0x40, 0x6C) - a) >= 2 ? 1 : 0, 1);
    la_w(0x0F0, 0x1FF);
    make_counter(h_f8, &g_cnt_f8, 0); make_counter(h_f9, &g_cnt_f9, 0); make_counter(h_fa, &g_cnt_fa, 1);
    _disable(); set_vec(0, 0xF8, h_f8); set_vec(1, 0xF9, h_f9); set_vec(2, 0xFA, h_fa); _enable();
    la_w(0x300, 0x000400F8UL);                                    /* self IPI F8h */
    wait_ticks(1);
    row("a3.ipi.delivered", g_cnt_f8, 1);
    row("a3.ipi.in.service", (la(0x170) >> 24) & 1, 1);          /* ISR F8h (no EOI from the handler) */
    row("a3.ppr.isr", la(0x0A0), 0xF0);
    la_w(0x0B0, 0);
    row("a3.ipi.eoi", (la(0x170) >> 24) & 1, 0);
    la_w(0x320, 0x000000F9UL);                                    /* timer one-shot → F9h */
    la_w(0x380, 1000);
    wait_ticks(1);
    row("a3.timer.delivered", g_cnt_f9, 1);
    la_w(0x0B0, 0);
    lpc_wr8(0xD1, (unsigned char)(lpc_rd8(0xD1) | 1));
    io_wr(0x19, 0); io_wr(0x18, 0x000080FAUL);                    /* pin 4 (COM1): FAh · level */
    outp(0x3F8 + 4, 0x08); outp(0x3F8 + 1, 0x02);
    wait_ticks(1);
    row("a3.level.delivered", g_cnt_fa ? 1 : 0, 1);
    row("a3.level.rirr", io_rd(0x18) & 0x4000UL, 0x4000UL);
    outp(0x3F8 + 1, 0x00); (void)inp(0x3F8 + 2);                  /* line down, then EOI → I/O APIC EOI */
    la_w(0x0B0, 0);
    row("a3.level.eoi.rirr", io_rd(0x18) & 0x4000UL, 0);
    outp(0x3F8 + 4, 0x00);
    io_wr(0x18, 0x00010000UL);
    lpc_wr8(0xD1, (unsigned char)(lpc_rd8(0xD1) & ~1));
    la_w(0x350, 0x00010700UL);                                    /* LINT0 masked: the 8259 is cut off */
    a = *(volatile unsigned long far *)MK_FP(0x40, 0x6C);
    la_w(0x3E0, 0x0B); la_w(0x320, 0x00010000UL); la_w(0x380, 0xFFFFFFFFUL);
    while (0xFFFFFFFFUL - la(0x390) < 22000000UL) ;              /* ≥ 220 ms by the APIC timer (4 BIOS ticks) */
    row("a3.lint0.masked.no.tick", *(volatile unsigned long far *)MK_FP(0x40, 0x6C) - a, 0);
    la_w(0x380, 0);
    la_w(0x350, 0x00000700UL);
    wait_ticks(1);
    row("a3.lint0.unmasked.tick", 1, 1);                          /* reaching here = ticks flow again */

    /* ── A4: timer edges while the guest cannot take them (IF=0) ──
     * A periodic LVT timer (1 ms at the 100 MHz bus · divide by 1) runs 20 periods under CLI, then stops; STI.
     * The chip: IRR holds one → 1 delivery.  The HV engine (§pit-reinject on the local APIC): the first latches,
     * 8 more are kept as backlog → 9.  JIT_ONLY keeps the chip's.  The row takes either and names which. */
    make_eoi_counter(h_fb, &g_cnt_fb);
    _disable(); set_vec(3, 0xFB, h_fb);
    wr_ni(LA + 0x3E0, 0x0B); wr_ni(LA + 0x320, 0x000200FBUL); wr_ni(LA + 0x380, 100000UL);
    {   unsigned long prev = rd_ni(LA + 0x390), cur; unsigned wraps = 0;
        while (wraps < 20) { cur = rd_ni(LA + 0x390); if (cur > prev) wraps++; prev = cur; } }
    wr_ni(LA + 0x380, 0); wr_ni(LA + 0x320, 0x000100FBUL);
    _enable();
    wait_ticks(1);
    log_str(TAG); log_str("a4.backlog delivered="); log_dec(g_cnt_fb); log_nl();
    row("a4.backlog.chip_or_hv", (g_cnt_fb == 1 || g_cnt_fb == 9) ? 1 : 0, 1);
    row("a4.backlog.isr.clear", (la(0x170) >> 27) & 1, 0);
    row("a4.backlog.irr.clear", irr_bit(0xFB), 0);
    _disable(); restore_vec(0, 0xF8); restore_vec(1, 0xF9); restore_vec(2, 0xFA); restore_vec(3, 0xFB); _enable();

    /* ── Q1: host cost of a TPR access (three pairs of [host-mark]: TPR write · TPR read · ISR read, 20000 each) ── */
    (void)la(0x080);                                              /* GS = the 4 GB selector */
    log_str(TAG); log_str("q1.tpr.write x20000\n"); build_loop(1, LA + 0x080, 20000UL); run_loop();
    log_str(TAG); log_str("q1.tpr.read x20000\n");  build_loop(0, LA + 0x080, 20000UL); run_loop();
    log_str(TAG); log_str("q1.isr.read x20000\n");  build_loop(0, LA + 0x100, 20000UL); run_loop();
    row("q1.tpr.after", la(0x080), 0);

    log_str(TAG); log_str("end fail="); log_dec(g_fail); log_nl();
    halt_guest();
    return 0;
}
