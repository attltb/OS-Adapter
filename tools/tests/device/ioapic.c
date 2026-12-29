/*
 * tools/tests/device/ioapic.c — the ICH2 I/O APIC register surface + pin path (DESIGN-P4-CLASS §6 A1).
 *
 * Machine i845 (ICH2 LPC 00:1F.0), real mode.  FEC0_0000 is reached in unreal mode (flat GS, as lfbtest.c).
 * The test pins are aimed at physical APIC ID 0Fh, which no local APIC has: nothing accepts the message, so a
 * pin that fires shows it by its Delivery Status bit (12) staying set — which is how the pin path (device line →
 * GSI layer → IOAPIC) is seen here, with or without a local APIC on the machine (lapic.c covers acceptance).
 *
 * Rows (290687 §9.5 · §9.1.22):
 *   the BIOS's state (APIC_EN on · ID 1) · decode off: VER reads 0 (unclaimed) · decode on (GEN_CNTL D1h bit 0):
 *   VER = 00170002h · ID / ARBID R/W ·
 *   redirection entry reset = masked (00010000h) · RW mask of lo/hi · RIRR / DSTATUS not writable ·
 *   RTC periodic (IRQ8, an edge source) on pin 8: masked → nothing · unmasked → DSTATUS ·
 *   IRQ pin assertion register (+20h) on pin 5 → DSTATUS · decode off again → VER 0.
 *
 * Reports via 0xE9 LOG + 0x8A00 BREAK (test_lib).  TESTTAG "[IOAPIC]".
 */
#include <i86.h>
#include <conio.h>

/* 32-bit port I/O (the 16-bit library has no outpd/inpd). */
unsigned long g_pv;
extern void out32(unsigned port);
#pragma aux out32 = "mov eax, g_pv" "out dx, eax" parm [dx] modify [ax];
extern void in32(unsigned port);
#pragma aux in32 = "in eax, dx" "mov g_pv, eax" parm [dx] modify [ax];
static void outpd_(unsigned port, unsigned long v) { g_pv = v; out32(port); }
static unsigned long inpd_(unsigned port) { in32(port); return g_pv; }
#define outpd outpd_
#define inpd  inpd_
#include "test_lib.h"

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

#define IOA 0xFEC00000UL
static unsigned long ind_rd(unsigned char r) { wr(IOA, r); return rd(IOA + 0x10); }
static void ind_wr(unsigned char r, unsigned long v) { wr(IOA, r); wr(IOA + 0x10, v); }

/* LPC 00:1F.0 config byte. */
static unsigned char lpc_rd8(unsigned char reg)
{
    outpd(0xCF8, 0x8000F800UL | (reg & 0xFC));
    return (unsigned char)inp(0xCFC + (reg & 3));
}
static void lpc_wr8(unsigned char reg, unsigned char v)
{
    outpd(0xCF8, 0x8000F800UL | (reg & 0xFC));
    outp(0xCFC + (reg & 3), v);
}

static unsigned char cmos_rd(unsigned char r) { outp(0x70, r); return (unsigned char)inp(0x71); }
static void cmos_wr(unsigned char r, unsigned char v) { outp(0x70, r); outp(0x71, v); }

#define TAG "[IOAPIC] "
static int g_fail;
static void row(const char *k, unsigned long got, unsigned long want)
{
    log_str(TAG); log_str(k); log_str(" got="); log_hex32(got); log_str(" want="); log_hex32(want);
    log_char(' '); log_pass(got == want); log_nl();
    if (got != want) g_fail++;
}

/* Wait whole BIOS ticks (0040:006C, 55 ms) — a spin count is engine-speed dependent (HV runs it ~100× faster). */
static void wait_ticks(unsigned n)
{
    volatile unsigned long far *t = (volatile unsigned long far *)MK_FP(0x40, 0x6C);
    unsigned long t0 = *t;
    while (*t - t0 < n) ;
}

int main(void)
{
    unsigned char d1;
    unsigned long v;

    log_str(TAG); log_str("begin\n");
    unreal_setup();
    outpd(0xCF8, 0x8000F800UL);
    row("lpc.id", inpd(0xCFC), 0x24408086UL);

    /* as the BIOS left it: decode on, ID 1 (the MADT's I/O APIC — SeaBIOS ich2_isa_bridge_setup) */
    d1 = lpc_rd8(0xD1);
    row("gen_cntl.apic_en.bios", d1 & 1, 1);
    row("bios.id", ind_rd(0x00), 0x01000000UL);

    /* decode off */
    lpc_wr8(0xD1, (unsigned char)(d1 & ~1));
    row("off.ver", ind_rd(0x01), 0);

    /* decode on */
    lpc_wr8(0xD1, (unsigned char)(d1 | 1));
    row("on.ver", ind_rd(0x01), 0x00170002UL);
    ind_wr(0x00, 0xFF000000UL);
    row("on.id.rw", ind_rd(0x00), 0x0F000000UL);
    row("on.arbid", ind_rd(0x02), 0x0F000000UL);
    ind_wr(0x00, 0x02000000UL);
    row("on.index.readback", rd(IOA) & 0xFF, 0x00);

    /* redirection entries */
    row("rte0.lo.reset", ind_rd(0x10), 0x00010000UL);
    row("rte23.lo.reset", ind_rd(0x3E), 0x00010000UL);
    ind_wr(0x11, 0xFFFFFFFFUL);
    row("rte0.hi.rw", ind_rd(0x11), 0xFF000000UL);
    ind_wr(0x10, 0xFFFFFFFFUL);
    row("rte0.lo.rw", ind_rd(0x10), 0x0001AFFFUL);      /* RIRR (14) · DSTATUS (12) read-only */
    ind_wr(0x10, 0x00010000UL); ind_wr(0x11, 0);

    /* RTC periodic on pin 8 (edge): masked → no message */
    ind_wr(0x21, 0x0F000000UL);                          /* destination: APIC ID 0Fh (nobody) */
    ind_wr(0x20, 0x00010048UL);                          /* pin 8: vector 48h · edge · masked */
    cmos_wr(0x0A, (unsigned char)((cmos_rd(0x0A) & 0xF0) | 0x06));   /* 1024 Hz */
    cmos_wr(0x0B, (unsigned char)(cmos_rd(0x0B) | 0x40));             /* PIE */
    wait_ticks(2);
    row("pin8.masked.dstatus", ind_rd(0x20) & 0x1000UL, 0);
    /* unmasked → a message nobody accepts (no local APIC yet) holds Delivery Status */
    ind_wr(0x20, 0x00000048UL);
    wait_ticks(2);
    v = ind_rd(0x20);
    row("pin8.unmasked.dstatus", v & 0x1000UL, 0x1000UL);
    row("pin8.edge.rirr", v & 0x4000UL, 0);
    cmos_wr(0x0B, (unsigned char)(cmos_rd(0x0B) & ~0x40));
    (void)cmos_rd(0x0C);
    ind_wr(0x20, 0x00010048UL);

    /* IRQ pin assertion register → pin 5 */
    ind_wr(0x1B, 0x0F000000UL);
    ind_wr(0x1A, 0x00000055UL);                          /* pin 5: vector 55h · edge · unmasked · to nobody */
    row("pin5.idle.dstatus", ind_rd(0x1A) & 0x1000UL, 0);
    wr(IOA + 0x20, 5);
    row("pin5.irqpa.dstatus", ind_rd(0x1A) & 0x1000UL, 0x1000UL);
    ind_wr(0x1A, 0x00010000UL);

    /* decode off again */
    lpc_wr8(0xD1, (unsigned char)(lpc_rd8(0xD1) & ~1));
    row("off2.ver", ind_rd(0x01), 0);

    /* MADT as the guest finds it: RSDP (E0000-FFFFF) → RSDT → "APIC" */
    {
        unsigned long rsdp = 0, rsdt, madt = 0, a, len, n, i;
        unsigned char sum = 0;
        for (a = 0xE0000UL; a < 0x100000UL; a += 16)
            if (rd(a) == 0x20445352UL && rd(a + 4) == 0x20525450UL) { rsdp = a; break; }   /* "RSD PTR " */
        row("acpi.rsdp.found", rsdp ? 1 : 0, 1);
        if (rsdp) {
            rsdt = rd(rsdp + 16);
            n = (rd(rsdt + 4) - 36) / 4;
            for (i = 0; i < n; i++) { a = rd(rsdt + 36 + i * 4); if (rd(a) == 0x43495041UL) madt = a; }   /* "APIC" */
        }
        row("madt.found", madt ? 1 : 0, 1);
        if (madt) {
            len = rd(madt + 4);
            row("madt.length", len, 90);                         /* 44 + LAPIC 8 + IOAPIC 12 + ISO 10 ×2 + NMI 6 */
            for (i = 0; i < len; i++) sum = (unsigned char)(sum + (unsigned char)(rd(madt + i) & 0xFF));
            row("madt.checksum", sum, 0);
            row("madt.ioapic", rd(madt + 52) & 0xFFFFFF, 0x010C01UL);      /* type 1 · len 12 · ID 1 */
            row("madt.ioapic.addr", rd(madt + 56), 0xFEC00000UL);
            row("madt.iso0", rd(madt + 64) & 0xFFFFFFFFUL, 0x00000A02UL);  /* type 2 · len 10 · bus 0 · IRQ 0 */
            row("madt.iso0.gsi", rd(madt + 68), 2);
            row("madt.iso9.flags", rd(madt + 82) & 0xFFFF, 0x000D);
            row("madt.nmi", rd(madt + 84) & 0xFFFFFF, 0xFF0604UL);        /* type 4 · len 6 · all processors */
        }
    }

    log_str(TAG); log_str("end fail="); log_dec(g_fail); log_nl();
    halt_guest();
    return 0;
}
