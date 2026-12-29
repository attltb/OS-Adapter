/*
 * tools/tests/device/virgectl.c
 *
 * ViRGE/DX CONTROL-REGISTER BEHAVIOUR conformance suite — sixth suite of the
 * spec conformance track (docs/device/CONFORMANCE-VIRGE-DX.md §테스트 계획 ·
 * 부 A §3/§6/§7/§10/§11 · 부 A 요약 «상위 10 공백» 2-6).  The readback suite
 * (virgerb) proves these registers STORE; this one judges what they DO:
 * register locks, the linear aperture / MMIO window controls, the horizontal
 * timing extensions and the DCLK load rules.
 *
 * The judge is the SPEC — DB019-B (docs/ref/datasheets/S3-DB019-B-ViRGE-
 * 1996-08.txt, line numbers below) as amended by the ViRGE/DX & GX delta book.
 * Never an emulator.  Where the spec contradicts itself the chapter text beats
 * the appendix table; where it does not fix a value the row is SILENT and only
 * reports the observation.
 *
 * Row:  <id> PASS
 *       <id> FAIL <key=value ...>
 *       <id> SILENT <observation>
 *
 * Lock rows («chk»): with the lock OFF the toggled bits must read back (else
 * the write path itself is dead → SILENT, nothing to judge); with the lock ON
 * the same write is made, the lock is lifted again and the register is read:
 * locked bits must hold the old value, unlocked toggled bits the new one.  The
 * register is read only with the lock off — the value a locked register READS
 * as is not fixed by the spec (SILENT rows observe it).
 *
 * Timing rows: the vertical period is measured with PIT channel 2 (mode 2,
 * count 65536, gate on, speaker off) accumulated across 6 rising edges of 3DA
 * bit 3 (VSY, 7637-7639) after 2 discarded edges.  Only RATIOS against a
 * baseline measured right before are judged (±3 %) — never absolute times, so
 * neither the crystal (fREF) nor the guest clock rate enters.  Every wait is
 * bounded by the BIOS tick (0040:006C).
 *
 * Flat 32-bit access (linear aperture, new MMIO) uses unreal mode: FS gets a
 * 4 GB limit through a one-entry GDT, re-entered for every access with IF=0.
 * In V86 (EMM386) that is impossible and the flat rows are SILENT; a CPU that
 * faults on the 32-bit offset is caught once by a temporary INT 0Dh stub that
 * skips the 5-byte access.
 *
 * Order: locks and timing in the VBIOS text mode 3; aperture/MMIO in VBE 0x101
 * (640x480x8, A0000 64 KB window paged by CR6A — 11596-11612).  INT 10h mode 3
 * is set again at the end, the lock keys put back, and the rows (buffered)
 * replayed on the screen.  Rows go to VGAREP.TXT and port 0xE9 as produced.
 *
 *   tools/verify-vga.sh virgectl          (both axes)
 *   tools/verify-vga.sh --ours virgectl   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VIRGECTL] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

/* ------------------------------------------------------------------ report */

static char line[128];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[5120];          /* replayed on the text screen at the end */
static unsigned int scr_n;

static void emit(char c)
{
    if (line_n < sizeof line - 1) line[line_n++] = c;
    if (scr_n < sizeof scr) scr[scr_n++] = c;
    log_char(c);
    if (c == '\n') {
        if (rep_h > 4u) dos_write(rep_h, line, line_n);
        line_n = 0;
    }
}
static void say(const char *s) { while (*s) emit(*s++); }
static void hex(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}
static void dec(unsigned long v)
{
    char b[11]; int n = 0;
    do { b[n++] = (char)('0' + (unsigned int)(v % 10u)); v /= 10u; } while (v);
    while (n) emit(b[--n]);
}
static void kv(const char *k, unsigned long v, unsigned int d)
{ say(k); emit('='); hex(v, d); emit(' '); }

static unsigned int n_pass, n_fail, n_silent;
static void r_pass(const char *id) { say(id); say(" PASS\n"); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }      /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }

/* ------------------------------------------------------------ VGA / CRTC */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }

static unsigned int ticks(void)
{ return *(volatile unsigned int __far *)MK_FP(0x0040, 0x006C); }

/* ------------------------------------------------------------ 32-bit access
 * MMIO through the old window (seg:off, one dword instruction — a C long store
 * is two word stores), PCI mechanism #1, flat unreal-mode access. */

unsigned long g_v32;
unsigned long g_fa;                     /* flat address */
unsigned char g_gdt[16] = { 0, 0, 0, 0, 0, 0, 0, 0,
                            0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 };   /* 8: data, base 0, 4 GB */
unsigned char g_gdtr[6];
unsigned char g_gdtr_save[6];

extern void mm_st(unsigned int seg, unsigned int off);
#pragma aux mm_st = "push es" "mov es, dx" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [dx] [bx] modify [ax];
extern void mm_ld(unsigned int seg, unsigned int off);
#pragma aux mm_ld = "push es" "mov es, dx" \
    "mov eax, es:[bx]" "mov g_v32, eax" "pop es" parm [dx] [bx] modify [ax];
extern void pd_out(unsigned int port);
#pragma aux pd_out = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void pd_in(unsigned int port);
#pragma aux pd_in = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];

/* PE on → FS = 4 GB data → PE off → FS = 0 (limit kept) → one dword access. */
extern void flat_ld(void);
#pragma aux flat_ld = \
    "lgdt fword ptr g_gdtr" \
    "mov eax, cr0" "or al, 1" "mov cr0, eax" 0xEB 0x00 \
    "mov bx, 8" "mov fs, bx" \
    "and al, 0FEh" "mov cr0, eax" 0xEB 0x00 \
    "xor bx, bx" "mov fs, bx" \
    "mov ebx, g_fa" "mov eax, fs:[ebx]" "mov g_v32, eax" \
    modify [ax bx];
extern void flat_st(void);
#pragma aux flat_st = \
    "lgdt fword ptr g_gdtr" \
    "mov eax, cr0" "or al, 1" "mov cr0, eax" 0xEB 0x00 \
    "mov bx, 8" "mov fs, bx" \
    "and al, 0FEh" "mov cr0, eax" 0xEB 0x00 \
    "xor bx, bx" "mov fs, bx" \
    "mov ebx, g_fa" "mov eax, g_v32" "mov fs:[ebx], eax" \
    modify [ax bx];
extern void gdtr_save(void);
#pragma aux gdtr_save = "sgdt fword ptr g_gdtr_save" modify exact [];
extern void gdtr_restore(void);
#pragma aux gdtr_restore = "lgdt fword ptr g_gdtr_save" modify exact [];
extern unsigned int get_msw(void);
#pragma aux get_msw = "smsw ax" value [ax] modify exact [ax];

/* INT 0Dh stub for the one probe access: IP += 5 (the fs:[ebx] dword access
 * is 64 66 67 8B 03), set the flag, IRET.  Real-mode exceptions push no error
 * code.  Bytes 10-11 are patched with the flag's offset (CS = DS in a .COM). */
static unsigned char gp_stub[15] = {
    0x55, 0x8B, 0xEC,                   /* push bp ; mov bp, sp     */
    0x83, 0x46, 0x02, 0x05,             /* add word [bp+2], 5       */
    0x2E, 0xC6, 0x06, 0x00, 0x00, 0x01, /* mov byte cs:[flag], 1    */
    0x5D, 0xCF                          /* pop bp ; iret            */
};
static volatile unsigned char g_gp;

static unsigned long fl_r(unsigned long a)
{ g_fa = a; irq_off(); flat_ld(); irq_on(); return g_v32; }
static void fl_w(unsigned long a, unsigned long v)
{ g_fa = a; g_v32 = v; irq_off(); flat_st(); irq_on(); }

/* 0 = flat access available; else a reason string. */
static const char *flat_init(unsigned long probe)
{
    unsigned long __far *iv = (unsigned long __far *)MK_FP(0, 0x0D * 4);
    unsigned long base, old;
    if (get_msw() & 1u) return "v86";
    base = ((unsigned long)read_ds() << 4) + (unsigned int)g_gdt;
    g_gdtr[0] = 15; g_gdtr[1] = 0;
    g_gdtr[2] = (unsigned char)base; g_gdtr[3] = (unsigned char)(base >> 8);
    g_gdtr[4] = (unsigned char)(base >> 16); g_gdtr[5] = (unsigned char)(base >> 24);
    gp_stub[10] = (unsigned char)(unsigned int)&g_gp;
    gp_stub[11] = (unsigned char)((unsigned int)&g_gp >> 8);
    g_gp = 0;
    g_fa = probe;
    irq_off();
    old = *iv;
    *iv = ((unsigned long)read_ds() << 16) | (unsigned int)gp_stub;
    flat_ld();
    *iv = old;
    irq_on();
    return g_gp ? "gp" : 0;
}

static unsigned long pci_addr;
static unsigned long pci_r32(unsigned int off)
{
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC); return g_v32;
}
static int pci_find_vga(void)
{
    unsigned int dev;
    for (dev = 0; dev < 32u; dev++) {
        pci_addr = 0x80000000UL | ((unsigned long)dev << 11);
        if ((pci_r32(0) & 0xFFFFUL) == 0x5333UL) return 1;
    }
    pci_addr = 0;
    return 0;
}

/* --------------------------------------------------------------- locks */

/* The lock under test: up to two (port, index) registers, each with the full
 * value that means «locked» and «unlocked». */
static unsigned int L_p1, L_p2;
static unsigned char L_i1, L_on1, L_off1, L_i2, L_on2, L_off2;

static void lk_set(int on)
{
    ir_w(L_p1, L_i1, on ? L_on1 : L_off1);
    if (L_p2) ir_w(L_p2, L_i2, on ? L_on2 : L_off2);
}
static void lk_key(unsigned int p, unsigned char i, unsigned char on, unsigned char off)
{ L_p1 = p; L_i1 = i; L_on1 = on; L_off1 = off; L_p2 = 0; }
static void lk_bit(unsigned int p, unsigned char i, unsigned char bit)
{
    unsigned char c = ir_r(p, i);
    lk_key(p, i, (unsigned char)(c | bit), (unsigned char)(c & ~bit));
}

/* tog = bits written inverted; lkm = which of them the lock must hold. */
static void chk(const char *id, unsigned int p, unsigned char i,
                unsigned char tog, unsigned char lkm)
{
    unsigned char o, r, want;
    lk_set(0);
    o = ir_r(p, i);
    ir_w(p, i, (unsigned char)(o ^ tog)); r = ir_r(p, i); ir_w(p, i, o);
    if ((unsigned char)((r ^ o) & tog) != tog) {
        r_silent(id); kv("open_wr", (unsigned char)(o ^ tog), 2); kv("got", r, 2);
        say("(write lost with the lock off)\n");
        return;
    }
    lk_set(1);
    ir_w(p, i, (unsigned char)(o ^ tog));
    lk_set(0);
    r = ir_r(p, i); ir_w(p, i, o);
    want = (unsigned char)(o ^ (tog & ~lkm));
    if (!((r ^ want) & tog)) { r_pass(id); return; }
    r_fail(id); kv("orig", o, 2); kv("wr", (unsigned char)(o ^ tog), 2);
    kv("got", r, 2); kv("want", want, 2); emit('\n');
}

/* Case 1 — lock keys.
 * CR38 (10571-10575): 01xx10xx unlocks CR2D-CR3F.  Table B-3 says CR30-CR3C
 *   (17788-17789) — chapter wins; only CR30-CR3C (both agree) is judged,
 *   with CR3B / CR3C (no side effect outside FIFO fetch / interlace).
 * CR39 (10584-10586): 101xxxxx unlocks CR40-CRFF; table CR40-CR6D
 *   (17790-17792) — judged inside CR40-CR6D with CR4E / CR6B.  A5H also
 *   unlocks CR36 b7-2 / CR37 / CR68 writes (10585-10586, CR68 11520) — judged
 *   on CR68 b6-4 (BIOS area, the only bits virgerb also leaves writable).
 * SR8 (9571-9575, table 17621-17622 agree): xxxx0110 unlocks SR9-SR1C —
 *   judged on SRB b6/b4 (feature-connector colour mode; b0 never touched). */
static void case_keys(void)
{
    unsigned char a, b, c, d;

    lk_key(0x3D4, 0x38, 0x00, 0x48);
    chk("cr38_00_cr3b", 0x3D4, 0x3B, 0xA5, 0xFF);
    chk("cr38_00_cr3c", 0x3D4, 0x3C, 0x5A, 0xFF);
    lk_key(0x3D4, 0x38, 0x4C, 0x48);            /* bit 2 = 1: not 01xx10xx */
    chk("cr38_4c_cr3b", 0x3D4, 0x3B, 0xA5, 0xFF);
    lk_key(0x3D4, 0x38, 0x79, 0x48);            /* 0111 1001 = 01xx10xx: unlocks */
    chk("cr38_79_cr3b", 0x3D4, 0x3B, 0xA5, 0x00);

    /* what a locked register reads as is not fixed (SILENT); CR2D is in the
     * chapter range but not in the table's — the disputed part, read only */
    crtc_w(0x38, 0x00); a = crtc_r(0x3B); b = crtc_r(0x2D);
    crtc_w(0x38, 0x48); c = crtc_r(0x3B); d = crtc_r(0x2D);
    r_silent("cr38_locked_read"); kv("cr3b_lk", a, 2); kv("cr3b", c, 2);
    kv("cr2d_lk", b, 2); kv("cr2d", d, 2);
    say("(read value under lock unspecified; CR2D-2F/3D-3F range disputed 10571 vs 17789)\n");

    lk_key(0x3D4, 0x39, 0x00, 0xA5);
    chk("cr39_00_cr4e", 0x3D4, 0x4E, 0x15, 0xFF);
    chk("cr39_00_cr6b", 0x3D4, 0x6B, 0x5A, 0xFF);
    lk_key(0x3D4, 0x39, 0x80, 0xA5);            /* bit 5 = 0: not 101xxxxx */
    chk("cr39_80_cr4e", 0x3D4, 0x4E, 0x15, 0xFF);
    lk_key(0x3D4, 0x39, 0xBF, 0xA5);            /* 1011 1111 = 101xxxxx: unlocks */
    chk("cr39_bf_cr4e", 0x3D4, 0x4E, 0x15, 0x00);
    lk_key(0x3D4, 0x39, 0xA0, 0xA5);            /* A0 unlocks CR40-FF but is not A5 */
    chk("cr39_a0_cr68", 0x3D4, 0x68, 0x70, 0x70);

    crtc_w(0x39, 0xA0); a = crtc_r(0x68);
    crtc_w(0x39, 0x00); b = crtc_r(0x4E);
    crtc_w(0x39, 0xA5); c = crtc_r(0x68); d = crtc_r(0x4E);
    r_silent("cr39_locked_read"); kv("cr68_a0", a, 2); kv("cr68_a5", c, 2);
    kv("cr4e_lk", b, 2); kv("cr4e", d, 2);
    say("(CR68 read under A0: 11520 'read/write access' vs 10585 'written'; CR6E-FF range disputed 10584 vs 17792, not probed)\n");

    lk_key(0x3C4, 0x08, 0x00, 0x06);
    chk("sr08_00_srb", 0x3C4, 0x0B, 0x50, 0xFF);
    lk_key(0x3C4, 0x08, 0x07, 0x06);            /* xxxx0111: not xxxx0110 */
    chk("sr08_07_srb", 0x3C4, 0x0B, 0x50, 0xFF);
    lk_key(0x3C4, 0x08, 0x16, 0x06);            /* 0001 0110 = xxxx0110: unlocks */
    chk("sr08_16_srb", 0x3C4, 0x0B, 0x50, 0x00);

    sr_w(0x08, 0x00); a = sr_r(0x0B);
    sr_w(0x08, 0x06); b = sr_r(0x0B);
    r_silent("sr08_locked_read"); kv("srb_lk", a, 2); kv("srb", b, 2);
    say("(read value under lock unspecified)\n");
}

/* Case 2 — CR11 bit 7 (8435-8439): all bits of CR0-CR7 except CR7 bit 4 are
 * write protected.  CR33 b1 and CR35 b4/b5 are clear (main). */
static void case_cr11(void)
{
    lk_bit(0x3D4, 0x11, 0x80);
    chk("cr11_cr0", 0x3D4, 0x00, 0x01, 0xFF);
    chk("cr11_cr4", 0x3D4, 0x04, 0x01, 0xFF);
    chk("cr11_cr6", 0x3D4, 0x06, 0x01, 0xFF);
    chk("cr11_cr7_lcm8", 0x3D4, 0x07, 0x11, 0x01);   /* b4 free, b0 held */
    chk("cr11_cr7_vde", 0x3D4, 0x07, 0x42, 0x42);    /* b1/b6 held while CR33 b1 = 0 (10339-10341) */
}

/* DAC full snapshot compare — catches a write that lands anywhere. */
static unsigned char dac0[768], dac1[768];
static void dac_rd(unsigned char *b)
{ unsigned int i; out_byte(0x3C7, 0); for (i = 0; i < 768u; i++) b[i] = in_byte(0x3C9); }
static void dac_wr(const unsigned char *b)
{ unsigned int i; out_byte(0x3C8, 0); for (i = 0; i < 768u; i++) out_byte(0x3C9, b[i]); }

/* AR with ENB PLT (PAS, 3C0 bit 5) = 0: the palette is CPU-accessible
 * (9122-9127).  pas_on() puts the display back. */
static unsigned char ar0_r(unsigned char i)
{ unsigned char v; (void)in_byte(0x3DA); out_byte(0x3C0, i); v = in_byte(0x3C1); (void)in_byte(0x3DA); return v; }
static void ar0_w(unsigned char i, unsigned char v)
{ (void)in_byte(0x3DA); out_byte(0x3C0, i); out_byte(0x3C0, v); (void)in_byte(0x3DA); }
static void ar1_w(unsigned char i, unsigned char v)
{ (void)in_byte(0x3DA); out_byte(0x3C0, (unsigned char)(i | 0x20)); out_byte(0x3C0, v); (void)in_byte(0x3DA); }
static void pas_on(void) { (void)in_byte(0x3DA); out_byte(0x3C0, 0x20); (void)in_byte(0x3DA); }

/* pasmode 0: the locked write is made with CR33 b6 = 1 (PAS = 0);
 * pasmode 1: no CR33 lock, the write is made with PAS = 1. */
static void ar_chk(const char *id, unsigned char idx, unsigned char tog, int pasmode)
{
    unsigned char c33 = crtc_r(0x33), o, r;
    o = ar0_r(idx);
    ar0_w(idx, (unsigned char)(o ^ tog)); r = ar0_r(idx); ar0_w(idx, o);
    if ((unsigned char)((r ^ o) & tog) != tog) {
        pas_on();
        r_silent(id); kv("open_wr", (unsigned char)(o ^ tog), 2); kv("got", r, 2);
        say("(write lost with the lock off)\n");
        return;
    }
    if (pasmode) ar1_w(idx, (unsigned char)(o ^ tog));
    else {
        crtc_w(0x33, (unsigned char)(c33 | 0x40));
        ar0_w(idx, (unsigned char)(o ^ tog));
        crtc_w(0x33, c33);
    }
    r = ar0_r(idx); ar0_w(idx, o); pas_on();
    if (!((r ^ o) & tog)) { r_pass(id); return; }
    r_fail(id); kv("orig", o, 2); kv("got", r, 2); kv("want", o, 2); emit('\n');
}

/* Case 3 — CR33 b1/b4/b6 and CR35 b4/b5. */
static void case_cr33_35(void)
{
    unsigned char c11 = crtc_r(0x11), c33 = crtc_r(0x33), m, r;
    unsigned char p[3];
    unsigned int i;

    /* CR33 b1 (10339-10341, table 14-1 5709-5711): CR7 b1/b6 writable despite
     * CR11 b7; b0 stays protected. */
    L_p1 = 0x3D4; L_i1 = 0x11; L_on1 = (unsigned char)(c11 | 0x80); L_off1 = (unsigned char)(c11 & 0x7F);
    L_p2 = 0x3D4; L_i2 = 0x33; L_on2 = (unsigned char)(c33 | 0x02); L_off2 = (unsigned char)(c33 & ~0x02);
    chk("cr33_vde_cr7", 0x3D4, 0x07, 0x43, 0x01);

    /* CR33 b4 (10351-10353; 5722 «3C6H-3C9H: bit 4 of CR33 controls writes»):
     * a data write to entry FF must not land anywhere. */
    dac_rd(dac0);
    for (i = 0; i < 3u; i++) p[i] = (unsigned char)((dac0[765u + i] ^ 0x15) & 0x3F);
    out_byte(0x3C8, 0xFF); out_byte(0x3C9, p[0]); out_byte(0x3C9, p[1]); out_byte(0x3C9, p[2]);
    out_byte(0x3C7, 0xFF); dac1[0] = in_byte(0x3C9); dac1[1] = in_byte(0x3C9); dac1[2] = in_byte(0x3C9);
    dac_wr(dac0);
    if ((dac1[0] & 0x3F) != p[0] || (dac1[1] & 0x3F) != p[1] || (dac1[2] & 0x3F) != p[2]) {
        r_silent("cr33_dac_data"); kv("open_wr", p[0], 2); kv("got", dac1[0], 2);
        say("(write lost with the lock off)\n");
    } else {
        crtc_w(0x33, (unsigned char)(c33 | 0x10));
        out_byte(0x3C8, 0xFF); out_byte(0x3C9, p[0]); out_byte(0x3C9, p[1]); out_byte(0x3C9, p[2]);
        crtc_w(0x33, c33);
        dac_rd(dac1);
        for (i = 0; i < 768u; i++) if (dac1[i] != dac0[i]) break;
        if (i == 768u) r_pass("cr33_dac_data");
        else {
            dac_wr(dac0);
            r_fail("cr33_dac_data"); kv("entry", i / 3u, 2); kv("comp", i % 3u, 1);
            kv("got", dac1[i], 2); kv("want", dac0[i], 2); emit('\n');
        }
    }
    /* … and the pixel mask 3C6 (same 5722) */
    m = in_byte(0x3C6);
    out_byte(0x3C6, (unsigned char)(m ^ 0x80)); r = in_byte(0x3C6); out_byte(0x3C6, m);
    if (r != (unsigned char)(m ^ 0x80)) {
        r_silent("cr33_dac_mask"); kv("open_wr", (unsigned char)(m ^ 0x80), 2); kv("got", r, 2);
        say("(write lost with the lock off)\n");
    } else {
        crtc_w(0x33, (unsigned char)(c33 | 0x10));
        out_byte(0x3C6, (unsigned char)(m ^ 0x80));
        crtc_w(0x33, c33);
        r = in_byte(0x3C6); out_byte(0x3C6, m);
        if (r == m) r_pass("cr33_dac_mask");
        else { r_fail("cr33_dac_mask"); kv("got", r, 2); kv("want", m, 2); emit('\n'); }
    }

    /* CR33 b6 (10359-10361 «Palette/Border Color registers»; 5721 AR00-AR0F):
     * AR01 (palette) and AR11 (border — chapter only, chapter wins). */
    ar_chk("cr33_pal_ar01", 0x01, 0x15, 0);
    ar_chk("cr33_pal_ar11", 0x11, 0x05, 0);
    /* ENB PLT = 1: palette AR0-ARF not CPU-accessible (9122-9127), 8-bit PA
     * mode only (CR67_4 = 0). */
    if (crtc_r(0x67) & 0x10) { r_silent("ar_pas_ar01"); say("(CR67 b4 = 1: rule not effective)\n"); }
    else ar_chk("ar_pas_ar01", 0x01, 0x15, 1);

    /* CR35 b4 LOCK VTMG (10438-10450; table 14-1 5684-5717 agrees) */
    lk_bit(0x3D4, 0x35, 0x10);
    chk("cr35v_cr06", 0x3D4, 0x06, 0x01, 0xFF);
    chk("cr35v_cr07", 0x3D4, 0x07, 0xFF, 0xAD);      /* 7,5,3,2,0 held; 6,4,1 free */
    chk("cr35v_cr09", 0x3D4, 0x09, 0x60, 0x20);      /* b5 held; b6 free */
    chk("cr35v_cr10", 0x3D4, 0x10, 0x01, 0xFF);
    chk("cr35v_cr11", 0x3D4, 0x11, 0x41, 0x01);      /* b3-0 held; b6 free */
    chk("cr35v_cr12", 0x3D4, 0x12, 0x01, 0x00);      /* not in the list: free */
    chk("cr35v_cr15", 0x3D4, 0x15, 0x01, 0xFF);
    chk("cr35v_cr16", 0x3D4, 0x16, 0x01, 0xFF);

    /* CR35 b5 LOCK HTMG (10452-10465; 5674-5687 agrees) */
    lk_bit(0x3D4, 0x35, 0x20);
    chk("cr35h_cr00", 0x3D4, 0x00, 0x01, 0xFF);
    chk("cr35h_cr01", 0x3D4, 0x01, 0x01, 0xFF);
    chk("cr35h_cr02", 0x3D4, 0x02, 0x01, 0xFF);
    chk("cr35h_cr03", 0x3D4, 0x03, 0x01, 0xFF);
    chk("cr35h_cr04", 0x3D4, 0x04, 0x01, 0xFF);
    chk("cr35h_cr05", 0x3D4, 0x05, 0x01, 0xFF);
    chk("cr35h_cr17", 0x3D4, 0x17, 0x0C, 0x04);      /* b2 held; b3 free */
}

/* -------------------------------------------------------------- timing */

static unsigned int pit2(void)
{
    unsigned int lo;
    out_byte(0x43, 0x80);                       /* latch counter 2 */
    lo = in_byte(0x42);
    return lo | ((unsigned int)in_byte(0x42) << 8);
}

#define NFR 6u
/* PIT ticks over NFR frames (after 2 discarded edges); 0 = no VSY within the bound. */
static unsigned long vper(void)
{
    unsigned int t0 = ticks(), e = 0, s, last, prev, cur;
    unsigned long acc = 0;
    last = in_byte(0x3DA) & 8u;
    while (e < 2u) {
        s = in_byte(0x3DA) & 8u;
        if (s && !last) e++;
        last = s;
        if ((unsigned int)(ticks() - t0) > 40u) return 0;
    }
    e = 0; prev = pit2();
    while (e < NFR) {
        cur = pit2(); acc += (unsigned int)(prev - cur); prev = cur;
        s = in_byte(0x3DA) & 8u;
        if (s && !last) e++;
        last = s;
        if ((unsigned int)(ticks() - t0) > 80u) return 0;
    }
    return acc;
}

/* after/before ×1000 within ±3 % of exp1000 */
static void judge_ratio(const char *id, unsigned long before, unsigned long after, unsigned long exp1000)
{
    unsigned long r, tol = exp1000 * 3u / 100u;
    if (!before || !after) {
        r_fail(id); say("tmo "); kv("before", before, 8); kv("after", after, 8); emit('\n');
        return;
    }
    r = after * 1000UL / before;
    if (r + tol >= exp1000 && r <= exp1000 + tol) { r_pass(id); return; }
    r_fail(id); say("ratio="); dec(r); say(" want="); dec(exp1000);
    say(" before="); dec(before); say(" after="); dec(after); emit('\n');
}

/* Case 6 — horizontal timing extensions.  CR0 (7979-7989): 9-bit value =
 * characters per line - 5, bit 8 = CR5D b0 (11301).  The frame period is
 * (HT+5) × chars × lines / DCLK, so the ratio is (HT'+5)/(HT+5).
 * CR43 b7 (10794-10796; 5674-5687): horizontal CRT parameters doubled →
 * ratio 2 (whether the «+5» doubles is silent: 1.95 and 2.00 both lie
 * inside ±3 % of 2.000). */
static void case_htime(void)
{
    unsigned char c0 = crtc_r(0x00), c5d = crtc_r(0x5D), c43 = crtc_r(0x43);
    unsigned long ht = c0 + ((c5d & 1u) ? 256u : 0u) + 5u;
    unsigned long ht2 = c0 + ((c5d & 1u) ? 0u : 256u) + 5u;
    unsigned long pb, pa;

    pb = vper();
    crtc_w(0x5D, (unsigned char)(c5d ^ 0x01));
    pa = vper();
    crtc_w(0x5D, c5d);
    judge_ratio("cr5d_ht8", pb, pa, ht2 * 1000UL / ht);

    pb = vper();
    crtc_w(0x43, (unsigned char)(c43 ^ 0x80));
    pa = vper();
    crtc_w(0x43, c43);
    judge_ratio("cr43_hctr_x2", pb, pa, (c43 & 0x80) ? 500UL : 2000UL);
}

/* Cases 7/8 — DCLK load rules.  f = (M+2)/((N+2)·2^R)·fREF (3613), so ratios
 * of two PLL settings do not depend on fREF.
 *   PLL_A: SR12 = 62h (R=3, N=2 — R in b6-5, and /DX b7-5 = 011 too), SR13 = 3Dh
 *          (M=61) → 63/32 fREF;  VCO 63/4 fREF ≈ 225 MHz.
 *   PLL_B: SR13 = 28h (M=40) → 42/32 fREF;  VCO ≈ 150 MHz.  A/B = 1.5.
 *   Both inside 135-270 MHz (3620), N ≥ 1. */
#define PLL_N   0x62
#define PLL_MA  0x3D
#define PLL_MB  0x28

static unsigned char s15b;
static void pll(unsigned char m) { sr_w(0x12, PLL_N); sr_w(0x13, m); }
/* SR15 b5 0→1→0: immediate load (9978-9985, 3656-3683) */
static void pulse(unsigned char base) { sr_w(0x15, (unsigned char)(base | 0x20)); sr_w(0x15, base); }

static void case_clock(void)
{
    unsigned char misc = in_byte(0x3CC), s12 = sr_r(0x12), s13 = sr_r(0x13), s15 = sr_r(0x15);
    unsigned char m11 = (unsigned char)(misc | 0x0C), m00 = (unsigned char)(misc & ~0x0C);
    unsigned char m01 = (unsigned char)(m00 | 0x04), a, b;
    unsigned long pa, pn, pb, pd, p, p00, p01;

    s15b = (unsigned char)(s15 & ~0x33);        /* b0/b1 load enables, b4 /2, b5 load: off */

    /* 7: load A with the pulse, then write B without loading */
    sr_w(0x15, s15b);
    pll(PLL_MA);
    out_byte(0x3C2, m11);
    pulse(s15b);
    pa = vper();
    pll(PLL_MB);                                /* b1 = 0, b5 = 0: not loaded (9932-9947, 9978-9981) */
    pn = vper();
    judge_ratio("sr15_noload", pa, pn, 1000UL);
    pulse(s15b);
    pb = vper();
    judge_ratio("sr15_b5_load", pa, pb, 1500UL);
    sr_w(0x15, (unsigned char)(s15b | 0x10));   /* b4 DCLK/2 (9971-9976) */
    pd = vper();
    sr_w(0x15, s15b);
    judge_ratio("sr15_dclk2", pb, pd, 2000UL);
    sr_w(0x15, (unsigned char)(s15b | 0x02));   /* b1: load (delayed) with 3C2 = 11 (9941-9950) */
    pll(PLL_MA);
    p = vper();
    judge_ratio("sr15_b1_load", pb, p, 667UL);

    /* 8 (SR15 b1 = 1 — the condition 7541-7542 states): 00 / 01 select the
     * two VGA clocks (7535-7542) and place their PLL values in SR12/SR13
     * (9801-9806, 9829-9834).  B is written first; reloading SR12/13 through
     * 3C2 = 11 must then give the preset clock again, not B. */
    out_byte(0x3C2, m01);
    p01 = vper();
    out_byte(0x3C2, m00);
    p00 = vper();
    judge_ratio("misc_clk_00_01", p01, p00, 1125UL);     /* 28.322 / 25.175 */

    pll(PLL_MB);                                /* 3C2 = 00 now: not loaded */
    out_byte(0x3C2, m00);                       /* re-select 00: places the 25.175 preset */
    a = sr_r(0x12); b = sr_r(0x13);
    out_byte(0x3C2, m11);
    pulse((unsigned char)(s15b | 0x02));
    p = vper();
    if (a == PLL_N && b == PLL_MB) { r_fail("misc_00_preset"); kv("sr12", a, 2); kv("sr13", b, 2); say("(still PLL_B)\n"); }
    else { judge_ratio("misc_00_preset", p00, p, 1000UL); }

    pll(PLL_MB);
    out_byte(0x3C2, m01);
    p01 = vper();
    a = sr_r(0x12); b = sr_r(0x13);
    out_byte(0x3C2, m11);
    pulse((unsigned char)(s15b | 0x02));
    p = vper();
    if (a == PLL_N && b == PLL_MB) { r_fail("misc_01_preset"); kv("sr12", a, 2); kv("sr13", b, 2); say("(still PLL_B)\n"); }
    else { judge_ratio("misc_01_preset", p01, p, 1000UL); }

    /* SILENT: with SR15 b1 = 0 — 7541-7542 make the preset conditional on b1,
     * 9801-9806 do not. */
    sr_w(0x15, s15b);
    pll(PLL_MB);
    out_byte(0x3C2, m00);
    a = sr_r(0x12); b = sr_r(0x13);
    r_silent("misc_00_b1off"); kv("sr12", a, 2); kv("sr13", b, 2);
    say("(written 62/28; 7541 conditional on SR15 b1 vs 9802 unconditional)\n");

    /* restore: original PLL values loaded, original clock select and SR15 */
    sr_w(0x12, s12); sr_w(0x13, s13);
    out_byte(0x3C2, m11);
    pulse(s15b);
    sr_w(0x15, s15);
    out_byte(0x3C2, misc);
}

/* ------------------------------------------------- aperture / MMIO windows */

#define X_OFF   0x20010UL       /* VRAM offset used by the aperture rows (page 2) */
#define R_OFF   0xA4D4u         /* MMA4D4 SRC_BASE: R/W b21-3 (virgerb), no side effect */
#define R_MASK  0x003FFFF8UL
#define NEWMM   0x01000000UL    /* new MMIO offset from base (table 15-1 5812-5833) */

static unsigned long bar0;
static unsigned char cr58o;

static unsigned int g_page = 0xFFFFu;
static unsigned long __far *vp(unsigned long a)
{
    unsigned int pg = (unsigned int)(a >> 16) & 0x3Fu;
    if (pg != g_page) { crtc_w(0x6A, (unsigned char)pg); g_page = pg; }
    return (unsigned long __far *)MK_FP(0xA000, (unsigned int)(a & 0xFFFFUL));
}
static unsigned long vr32(unsigned long a) { return *vp(a); }
static void vw32(unsigned long a, unsigned long v) { *vp(a) = v; }

static void cr53(unsigned char sel) { crtc_w(0x53, (unsigned char)((crtc_r(0x53) & ~0x38) | sel)); }
/* CR58: size 11 = 4 MB (11187-11191), b4 ENB LA (11202-11210) */
static void lfb(int on)
{ crtc_w(0x58, (unsigned char)((cr58o & ~0x13) | (on ? 0x13 : 0x03))); }
static unsigned long mm_r(unsigned int seg, unsigned int off) { mm_ld(seg, off); return g_v32; }
static void mm_w(unsigned int seg, unsigned int off, unsigned long v) { g_v32 = v; mm_st(seg, off); }

static void want32(const char *id, unsigned long got, unsigned long want)
{
    if (got == want) { r_pass(id); return; }
    r_fail(id); kv("got", got, 8); kv("want", want, 8); emit('\n');
}

/* Case 4 — linear aperture.  All with CR53 b4-3 = 00 (no MMIO window, so
 * table 15-1's «linear addressing» line of the new-MMIO map cannot be what
 * enables the aperture) except where MM850C is reached. */
static void case_lfb(const char *flat)
{
    unsigned long o850, r, r2;

    if (flat) {
        r_silent("lfb"); say("(no flat access: "); say(flat); say(") — case 4 not run\n");
        return;
    }
    /* MM850C b4 is ORed with CR58 b4 (11210, 15732-15736): clear it first */
    cr53(0x10); lfb(0);
    o850 = mm_r(0xA000, 0x850C);
    mm_w(0xA000, 0x850C, o850 & 0x01UL);
    cr53(0x00);

    vw32(X_OFF, 0x11223344UL);
    lfb(1); r = fl_r(bar0 + X_OFF); lfb(0);
    want32("lfb_on_rd", r, 0x11223344UL);                       /* 11202-11205 */

    lfb(1); fl_w(bar0 + X_OFF, 0x55667788UL); lfb(0);
    want32("lfb_on_wr", vr32(X_OFF), 0x55667788UL);

    /* enabled, 4 MB window: A000-AFFF access disabled (11206-11208) */
    lfb(1); vw32(X_OFF, 0x99AABBCCUL); r = fl_r(bar0 + X_OFF); lfb(0);
    want32("lfb_on_a000_wr", r, 0x55667788UL);
    if (r != 0x55667788UL) vw32(X_OFF, 0x55667788UL);

    /* disabled: a write through the aperture must not reach VRAM */
    fl_w(bar0 + X_OFF, 0xDEADBEEFUL);
    r = vr32(X_OFF);
    want32("lfb_off_wr", r, 0x55667788UL);
    if (r != 0x55667788UL) vw32(X_OFF, 0x55667788UL);

    r = fl_r(bar0 + X_OFF);
    r_silent("lfb_off_rd"); kv("got", r, 8); kv("vram", 0x55667788UL, 8);
    say("(read value of a disabled aperture unspecified)\n");

    /* MM850C b4 alone enables the aperture (15732-15736 «ORed … equivalent») */
    cr53(0x10);
    mm_w(0xA000, 0x850C, (o850 & 0x01UL) | 0x10UL);
    cr53(0x00);
    r = fl_r(bar0 + X_OFF);
    r2 = crtc_r(0x58);
    /* clear it through the new MMIO (not in A000, which the aperture may darken) */
    cr53(0x08);
    fl_w(bar0 + NEWMM + 0x850Cu, o850 & 0x01UL);
    cr53(0x10);
    mm_w(0xA000, 0x850C, o850 & 0x01UL);
    cr53(0x00);
    want32("mm850c_la_rd", r, 0x55667788UL);
    r_silent("mm850c_la_cr58"); kv("cr58", r2, 2);
    say("(CR58 b4 readback with MM850C b4 = 1: 'equivalent' 11210 does not say it mirrors)\n");

    /* put MM850C back */
    cr53(0x10); mm_w(0xA000, 0x850C, o850 & 0x11UL); cr53(0x00);
}

/* Case 5 — MMIO windows CR53 b4-3 (11042-11048) / b5 (11050-11056),
 * §15.1.1 5768-5780, §15.1.2 5796-5806, table 15-1. */
static void case_mmio(const char *flat)
{
    unsigned char c53 = crtc_r(0x53);
    unsigned long reg0, r;
    const unsigned long V = 0x13572468UL, M = 0x00012340UL, M2 = 0x00045670UL;

    cr53(0x10); reg0 = mm_r(0xA000, R_OFF);
    mm_w(0xA000, R_OFF, M);
    r = mm_r(0xA000, R_OFF) & R_MASK;
    if (r != M) {
        cr53(0x00); crtc_w(0x53, c53);
        r_silent("mmio"); kv("a4d4", r, 8); say("(old MMIO register does not read back — case 5 not run)\n");
        return;
    }

    /* 00: no MMIO — A000:A4D4 is the frame buffer */
    cr53(0x00); vw32(R_OFF, V);
    want32("cr53_00_a000_vram", vr32(R_OFF), V);
    /* 10: old MMIO — A000:A4D4 is the register again, the VRAM write did not reach it */
    cr53(0x10);
    want32("cr53_10_a000_reg", mm_r(0xA000, R_OFF) & R_MASK, M);
    mm_w(0xA000, R_OFF, M2);
    /* … and the register write did not reach VRAM */
    cr53(0x00);
    want32("cr53_10_wr_not_vram", vr32(R_OFF), V);

    if (flat) {
        r_silent("cr53_new"); say("(no flat access: "); say(flat); say(") — new-MMIO rows not run\n");
    } else {
        /* 01: new only — old window off (VRAM), new window = register */
        cr53(0x08);
        want32("cr53_01_a000_vram", vr32(R_OFF), V);
        want32("cr53_01_new_reg", fl_r(bar0 + NEWMM + R_OFF) & R_MASK, M2);
        /* 11: both */
        cr53(0x18);
        want32("cr53_11_a000_reg", mm_r(0xA000, R_OFF) & R_MASK, M2);
        want32("cr53_11_new_reg", fl_r(bar0 + NEWMM + R_OFF) & R_MASK, M2);
        /* 00: the new window is disabled — a write there must not reach the register */
        cr53(0x00);
        fl_w(bar0 + NEWMM + R_OFF, 0x00300000UL);
        cr53(0x10);
        want32("cr53_00_new_wr_ignored", mm_r(0xA000, R_OFF) & R_MASK, M2);
        mm_w(0xA000, R_OFF, M2);
    }

    /* CR53 b5 = 1 with b4-3 = 10: the window moves to B8000-BFFFF, offsets
     * as in table 15-1 (5768-5775: «PCI configuration … starting at A8000H
     * (or B8000H)») → register A4D4 at B000:A4D4. */
    cr53(0x30);
    r = mm_r(0xB000, R_OFF) & R_MASK;
    cr53(0x10);
    want32("cr53_b5_b8000_reg", r, M2);

    mm_w(0xA000, R_OFF, reg0);
    crtc_w(0x53, c53);
}

/* ------------------------------------------------------------------ main */

int main(void)
{
    unsigned char k38, k39, k08, c11, c33, c35, p61;
    unsigned char c31, c35b, c51, c6a, c53, c40;
    unsigned int rc, i;
    const char *flat = 0;
    int gdt_saved = 0;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    k38 = crtc_r(0x38); k39 = crtc_r(0x39); k08 = sr_r(0x08);
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06);
    c11 = crtc_r(0x11); c33 = crtc_r(0x33); c35 = crtc_r(0x35);
    say(TAG); kv("cr38", k38, 2); kv("cr39", k39, 2); kv("sr08", k08, 2);
    kv("cr11", c11, 2); kv("cr33", c33, 2); kv("cr35", c35, 2); emit('\n');
    crtc_w(0x11, (unsigned char)(c11 & 0x7F));
    crtc_w(0x33, (unsigned char)(c33 & ~0x52));
    crtc_w(0x35, (unsigned char)(c35 & ~0x30));

    /* 1-3: locks (mode 3 as the VBIOS left it) */
    case_keys();
    case_cr11();
    case_cr33_35();
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06);
    crtc_w(0x35, c35); crtc_w(0x33, c33); crtc_w(0x11, c11);

    /* 6-8: timing (PIT 2: mode 2, binary, count 0 = 65536; gate on, speaker off) */
    p61 = in_byte(0x61);
    out_byte(0x61, (unsigned char)((p61 & ~0x02) | 0x01));
    out_byte(0x43, 0xB4); out_byte(0x42, 0); out_byte(0x42, 0);
    case_htime();
    case_clock();
    out_byte(0x61, p61);

    /* 4-5: aperture / MMIO in VBE 0x101 */
    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu) {
        r_silent("vbe_0101"); kv("rc", rc, 4); say("(cases 4-5 not run)\n");
    } else {
        crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06);
        c31 = crtc_r(0x31); c35b = crtc_r(0x35); c51 = crtc_r(0x51); c6a = crtc_r(0x6A);
        c53 = crtc_r(0x53); c40 = crtc_r(0x40); cr58o = crtc_r(0x58);
        crtc_w(0x31, (unsigned char)(c31 | 0x01));      /* banking on (10234-10240) */
        crtc_w(0x35, (unsigned char)(c35b & 0xF0));
        crtc_w(0x51, (unsigned char)(c51 & 0xF3));
        crtc_w(0x40, (unsigned char)(c40 | 0x01));      /* S3d registers (18032-18033) */
        g_page = 0xFFFFu;
        if (!pci_find_vga()) flat = "no-pci";
        else {
            bar0 = pci_r32(0x10) & 0xFFFFFFF0UL;
            if (!(pci_r32(0x04) & 0x02UL)) flat = "pci-mem-off";
            else if (get_msw() & 1u) flat = "v86";   /* LGDT would #GP under the V86 monitor */
            else { gdtr_save(); gdt_saved = 1; flat = flat_init(bar0); }
        }
        say(TAG); kv("bar0", bar0, 8); kv("cr53", c53, 2); kv("cr58", cr58o, 2);
        kv("cr31", c31, 2); say("flat="); say(flat ? flat : "ok"); emit('\n');

        case_lfb(flat);
        case_mmio(flat);

        crtc_w(0x58, cr58o); crtc_w(0x53, c53); crtc_w(0x40, c40);
        crtc_w(0x6A, c6a); crtc_w(0x51, c51); crtc_w(0x35, c35b); crtc_w(0x31, c31);
        if (gdt_saved) gdtr_restore();
    }

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);

    int10_set_mode(0x03);
    crtc_w(0x39, k39); crtc_w(0x38, k38); sr_w(0x08, k08);
    for (i = 0; i < scr_n; i++) {
        if (scr[i] == '\n') dos_putch('\r');
        dos_putch(scr[i]);
    }
    halt_guest();
    return 0;
}
