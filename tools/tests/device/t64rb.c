/*
 * tools/tests/device/t64rb.c
 *
 * S3 Trio64 READBACK + register-behaviour conformance suite — suite ① of the
 * Trio64 leg of the spec conformance track (docs/device/CONFORMANCE-TRIO64.md
 * part A).  Same shape as virgerb / cl46rb, plus the lock and DCLK-load rows of
 * virgectl that the Trio64 book defines the same way.
 *
 * Trio64 레지스터 되읽기 + 레지스터 동작 적합성 스위트.  판정자는 S3 DB014-B
 * (1995-03) 데이터북이다 — 86Box·우리 VMM 은 피검자일 뿐이고, 우리 Trio64 는
 * 86Box vid_s3.c 계보라 86Box 와의 일치는 독립 증거가 아니다.
 *
 * The judge is the SPEC (DB014-B, line numbers in t64rb_tab.h and below), not an
 * emulator.  Part 1 walks t64rb_tab.h: for each register
 *   1. read the current value (the state the real VBIOS left — defaults are not
 *      judged, POST has already changed them);
 *   2. check the fixed bits;
 *   3. unless the write has side effects (F_NOWRITE), write four patterns (0, all
 *      rw bits, 0x55…, 0xAA… masked to rw) with every non-rw bit kept at its
 *      current value — or, for read-only bits (F_ROWR), inverted — and check;
 *   4. restore the original value.
 * Behaviour a mask cannot express (SR0, CR22 latch, CR24/CR26, 3C0 read, palette,
 * BAR sizing and the BAR0 <-> CR59/5A sharing) is a SP_SPEC row.
 * Part 2 judges what control registers DO: the CR38/CR39/A5/SR08 keys, CR11 b7,
 * CR33 b1/b4/b6, CR35 b4/b5, ENB PLT, the CR5D/CR43 horizontal extensions and the
 * DCLK load rules (SR15 b1/b5, 3C2 presets).
 *
 * Row:  <name> <space>:<idx> orig=<v> <VERDICT> [pat=<p> got=<r> want=<w>]
 *       <id> PASS | <id> FAIL <key=value ...> | <id> SILENT <observation>
 *   PASS   — fixed bits right and every pattern read back / behaviour as specified
 *   FAIL   — first mismatch shown (fixed bits at entry: pat=RO; special rows name
 *            the step: pat=<label>)
 *   RONLY  — F_NOWRITE: only the fixed bits were judged
 *   SILENT — the spec is silent/contradictory; reported only
 *
 * Lock rows («chk»): with the lock OFF the toggled bits must read back (else the
 * write path itself is dead → SILENT); with the lock ON the same write is made,
 * the lock is lifted again and the register read: locked bits must hold the old
 * value, unlocked toggled bits the new one.  The value a LOCKED register reads as
 * is not fixed by the spec (9593 says "read/write protected") — SILENT rows
 * observe it.
 *
 * Timing rows: the vertical period is measured with PIT channel 2 (mode 2, count
 * 65536, gate on, speaker off) accumulated across 6 rising edges of 3DA bit 3
 * (VSY, 6976-6978) after 2 discarded edges.  Only RATIOS against a baseline
 * measured right before are judged (±3 %) — never absolute times, so neither the
 * crystal (fREF) nor the guest clock rate enters.  Every wait is bounded by the
 * BIOS tick (0040:006C) and by an iteration count.
 *
 * Environment.  Text mode 3 is left as the VBIOS set it.  CR38=48h, CR39=A5h,
 * SR08=06h first; CR11 b7, CR33 b1/b4/b6, CR35 b5-4 and CR32 b4 cleared for the
 * run and put back at the end, then the original lock keys.  No MMIO, no linear
 * aperture, no unreal mode: every register is reached through its I/O index or
 * PCI configuration mechanism #1 — the suite runs under JEMMEX (V86).
 *
 *   tools/verify-vga.sh t64rb          (both axes)
 *   tools/verify-vga.sh --ours t64rb   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"
#include "t64rb_tab.h"

#define TAG "[T64RB] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

/* ---- streaming report (same shape as cl46rb: one row at a time) ---- */
static char line[160];
static unsigned int line_n;
static unsigned int rep_h;

static void emit(char c)
{
    if (line_n < sizeof line - 1) line[line_n++] = c;
    log_char(c);
    if (c == '\n') {
        dos_putch('\r'); dos_putch(c);
        if (rep_h > 4u) dos_write(rep_h, line, line_n);
        line_n = 0;
    } else {
        dos_putch(c);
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

/* ---- indexed register helpers ---- */
static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }

static unsigned int ticks(void)
{ return *(volatile unsigned int __far *)MK_FP(0x0040, 0x006C); }

/* Attribute controller: 3DA read resets the flip-flop.  Bit 5 (ENB PLT) is kept
 * set so the screen stays on — except for the palette registers AR0-ARF, which
 * the CPU cannot access while it is 1 (9049-9055); those go through b5 = 0 and
 * the display is re-enabled right after.  Every helper ends with AFF = index-next
 * and ARX = 20h. */
static unsigned char ar_pas(unsigned char idx)
{ return (unsigned char)(idx < 0x10 ? idx : (idx | 0x20)); }
static unsigned char ar_r(unsigned char idx)
{
    unsigned char v;
    (void)in_byte(0x3DA);
    out_byte(0x3C0, ar_pas(idx));
    v = in_byte(0x3C1);
    (void)in_byte(0x3DA);
    out_byte(0x3C0, 0x20);
    return v;
}
static void ar_w(unsigned char idx, unsigned char v)
{
    (void)in_byte(0x3DA);
    out_byte(0x3C0, ar_pas(idx));
    out_byte(0x3C0, v);
    (void)in_byte(0x3DA);
    out_byte(0x3C0, 0x20);
}

/* ---- PCI config mechanism #1, single 32-bit accesses (a C `unsigned long`
 * store is two 16-bit stores).  Values go through a global because Watcom will
 * not pass a 32-bit register here. ---- */
unsigned long g_v32;

extern void pd_out(unsigned int port);
#pragma aux pd_out = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void pd_in(unsigned int port);
#pragma aux pd_in = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];

static unsigned long pci_addr;     /* 0x80000000 | bus/dev/fn of the VGA function */

static unsigned long pci_r(unsigned int off, unsigned char width)
{
    unsigned long v;
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC); v = g_v32 >> ((off & 3u) * 8u);
    if (width == 8)  v &= 0xFFUL;
    if (width == 16) v &= 0xFFFFUL;
    return v;
}
static void pci_w(unsigned int off, unsigned char width, unsigned long v)
{
    unsigned long cur, mask, sh = (off & 3u) * 8u;
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC); cur = g_v32;
    mask = (width == 32) ? 0xFFFFFFFFUL : (width == 16) ? 0xFFFFUL : 0xFFUL;
    cur = (cur & ~(mask << sh)) | ((v & mask) << sh);
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    g_v32 = cur; pd_out(0xCFC);
}

static int pci_find_vga(void)
{
    unsigned int dev;
    for (dev = 0; dev < 32u; dev++) {
        pci_addr = 0x80000000UL | ((unsigned long)dev << 11);
        if (pci_r(0, 16) == 0x5333u && pci_r(2, 16) == 0x8811u)
            return 1;
    }
    pci_addr = 0;
    return 0;
}

/* ---- one register: read / write through its space ---- */
static unsigned long rd(const rbent_t *e)
{
    switch (e->sp) {
    case SP_PORT: return in_byte((e->flags & F_RPORT) ? e->rport : e->idx);
    case SP_SR:   return sr_r((unsigned char)e->idx);
    case SP_CR:   return crtc_r((unsigned char)e->idx);
    case SP_GR:   return gr_r((unsigned char)e->idx);
    case SP_AR:   return ar_r((unsigned char)e->idx);
    case SP_PCI:  return pci_r(e->idx, e->width);
    }
    return 0;
}
static void wr(const rbent_t *e, unsigned long v)
{
    switch (e->sp) {
    case SP_PORT: out_byte(e->idx, (unsigned char)v); break;
    case SP_SR:   sr_w((unsigned char)e->idx, (unsigned char)v); break;
    case SP_CR:   crtc_w((unsigned char)e->idx, (unsigned char)v); break;
    case SP_GR:   gr_w((unsigned char)e->idx, (unsigned char)v); break;
    case SP_AR:   ar_w((unsigned char)e->idx, (unsigned char)v); break;
    case SP_PCI:  pci_w(e->idx, e->width, v); break;
    }
}

static const char *const SPN[] = { "IO", "SR", "CR", "GR", "AR", "PCI", "X" };

static unsigned int n_pass, n_fail, n_ronly, n_wo, n_silent;

static unsigned int digits(const rbent_t *e)
{ return (e->width == 32) ? 8u : (e->width == 16) ? 4u : 2u; }

static void row_head(const rbent_t *e, unsigned long orig)
{
    unsigned char sp = (unsigned char)((e->sp == SP_SPEC) ? e->rw : e->sp);
    unsigned int  ix = (e->sp == SP_SPEC) ? e->rport : e->idx;
    say(e->name); emit(' ');
    say(SPN[sp]); emit(':'); hex(ix, (sp == SP_PORT) ? 4u : 2u);
    say(" orig="); hex(orig, digits(e));
}
static void row_fail(const rbent_t *e, const char *pat, unsigned long p,
                     unsigned long got, unsigned long want)
{
    unsigned int d = digits(e);
    say(" FAIL pat="); if (pat) say(pat); else hex(p, d);
    say(" got="); hex(got, d); say(" want="); hex(want, d);
    emit('\n');
    n_fail++;
}
static void row_pass(void)   { say(" PASS\n"); n_pass++; }
static void row_silent(void) { say(" SILENT\n"); n_silent++; }

static const unsigned long PATS[4] = { 0UL, 0xFFFFFFFFUL, 0x55555555UL, 0xAAAAAAAAUL };

/* ===================== special rows ===================== */

/* SR0 (7060-7068, table 13003-13004): b1-0 are R/W "for VGA software compatibility
 * only.  It has no function for the Trio32/Trio64."  Judged: the bits read back,
 * and asserting either reset (b0 = 0 / b1 = 0) leaves a register it would reset on
 * an IBM VGA — SR3, set to a value that differs in every R/W bit — unchanged. */
static void x_sr0(const rbent_t *e)
{
    unsigned char o = sr_r(0x00), s3 = sr_r(0x03), t, r, p;
    unsigned int i;
    row_head(e, o);
    t = (unsigned char)((s3 & 0xC0) | (~s3 & 0x3F));
    sr_w(0x03, t);
    for (i = 0; i < 4u; i++) {
        p = (unsigned char)(PATS[i] & 0x03);
        sr_w(0x00, (unsigned char)((o & 0xFC) | p));
        r = sr_r(0x00);
        if ((r & 0x03) != p) {
            sr_w(0x00, o); sr_w(0x03, s3);
            row_fail(e, 0, p, r, (r & 0xFC) | p);
            return;
        }
        r = sr_r(0x03);
        if ((r & 0x3F) != (t & 0x3F)) {
            sr_w(0x00, o); sr_w(0x03, s3);
            row_fail(e, "SR3", 0, r, t);
            return;
        }
    }
    sr_w(0x00, o); sr_w(0x03, s3);
    row_pass();
}

/* CR22 (8582-8588): "used to read the CPU latch in the Graphics Controller.  Bits
 * 1-0 of GR4 select the latch number N."  The latches hold the data of the last
 * CPU read (8857-8858, 8996-8998); in read mode 0 a read returns plane GR4 (8815-
 * 8819).  The odd/even text-mode addressing is switched off for the row (SR4 b2=1
 * b3=0, GR5 b4=0 b3=0, GR6 b1=0, map B8000 kept) so a read at B800:OFF is one
 * byte offset in all four planes: read it once per plane, then — with no further
 * memory read — CR22 under GR4=M must be the byte plane M returned. */
#define LATCH_OFF 0x0F00u
static void x_cr22(const rbent_t *e)
{
    volatile unsigned char __far *p = (volatile unsigned char __far *)MK_FP(0xB800, LATCH_OFF);
    unsigned char s4, g4, g5, g6, v[4], l[4];
    unsigned int n;
    irq_off();
    s4 = sr_r(0x04); g4 = gr_r(0x04); g5 = gr_r(0x05); g6 = gr_r(0x06);
    sr_w(0x04, (unsigned char)((s4 | 0x04) & ~0x08));
    gr_w(0x05, (unsigned char)(g5 & ~0x18));
    gr_w(0x06, (unsigned char)((g6 & ~0x0E) | 0x0C));
    for (n = 0; n < 4u; n++) { gr_w(0x04, (unsigned char)n); v[n] = *p; }
    for (n = 0; n < 4u; n++) { gr_w(0x04, (unsigned char)n); l[n] = crtc_r(0x22); }
    gr_w(0x06, g6); gr_w(0x05, g5); gr_w(0x04, g4); sr_w(0x04, s4);
    irq_on();
    row_head(e, l[0]);
    for (n = 0; n < 4u; n++)
        if (l[n] != v[n]) {
            say(" latch="); hex(n, 1);
            row_fail(e, 0, n, l[n], v[n]);
            return;
        }
    row_pass();
}

/* CR24 = CR26 (8602-8621): "It can be read at either index 24H or 26H."  b4-0 =
 * attribute index, b5 = ENV (3C0 b5), b6 "Reserved = 0", b7 = "Inverted Internal
 * Address flip-flop".  The polarity of "inverted" is not pinned (it would need the
 * book to say which state is called 1), so b7 is judged only to DIFFER between
 * the index-next and data-next states.  Three states: index 31h data-next, the
 * same index after a 3DA read (index-next), index 14h (ENV = 0) data-next. */
static void x_cr24(const rbent_t *e)
{
    unsigned char a[3], b[3], want[3];
    unsigned int i;
    (void)in_byte(0x3DA); out_byte(0x3C0, 0x31);
    a[0] = crtc_r(0x24); b[0] = crtc_r(0x26);
    (void)in_byte(0x3DA);
    a[1] = crtc_r(0x24); b[1] = crtc_r(0x26);
    out_byte(0x3C0, 0x14);
    a[2] = crtc_r(0x24); b[2] = crtc_r(0x26);
    (void)in_byte(0x3DA); out_byte(0x3C0, 0x20);
    want[0] = 0x31; want[1] = 0x31; want[2] = 0x14;
    row_head(e, a[1]);
    say(" aff1="); hex(a[0] >> 7, 1); say(" aff0="); hex(a[1] >> 7, 1);
    for (i = 0; i < 3u; i++) {
        if ((a[i] & 0x7F) != want[i]) { row_fail(e, "IDX", 0, a[i] & 0x7F, want[i]); return; }
        if (b[i] != a[i])              { row_fail(e, "CR26", 0, b[i], a[i]); return; }
    }
    if (!((a[0] ^ a[1]) & 0x80)) { row_fail(e, "AFF", 0, a[1] & 0x80, (~a[0]) & 0x80); return; }
    if (!((a[2] ^ a[1]) & 0x80)) { row_fail(e, "AFF", 0, a[2] & 0x80, (~a[1]) & 0x80); return; }
    row_pass();
}

/* 3C0 read (9021-9028): "Every I/O write to address 3C0H toggles this address
 * flip-flop.  However, it does not toggle for I/O reads at address 3C0H or 3C1H.
 * The Attribute Controller Index register is read at 3C0H".  Index 31h (AR11 with
 * ENB PLT) is read at 3C0 in the data-next state (r1); that read must not toggle
 * the flip-flop, so the next 3C0 write lands in AR11 (g1).  The index is read
 * again in the index-next state (r0).  Then the same for one 3C1 read (g2).  Each
 * step has a single read, so two wrong toggles cannot cancel.  b7-6 R: b5-0 of the
 * index judged; AR11 is 8 bits (9198). */
static void x_arx(const rbent_t *e)
{
    unsigned char o11, nv, nv2, r0, r1, g1, g2;
    o11 = ar_r(0x11);
    nv = (unsigned char)(o11 ^ 0x05);
    nv2 = (unsigned char)(o11 ^ 0x0A);
    (void)in_byte(0x3DA); out_byte(0x3C0, 0x31);
    r1 = in_byte(0x3C0);
    out_byte(0x3C0, nv);                         /* data write if the 3C0 read did not toggle */
    r0 = in_byte(0x3C0);                         /* index-next now */
    g1 = ar_r(0x11);
    (void)in_byte(0x3DA); out_byte(0x3C0, 0x31);
    (void)in_byte(0x3C1);
    out_byte(0x3C0, nv2);                        /* data write if the 3C1 read did not toggle */
    g2 = ar_r(0x11);
    ar_w(0x11, o11);
    row_head(e, r0);
    say(" data_next="); hex(r1, 2);
    if ((r1 & 0x3F) != 0x31) { row_fail(e, "AFF1", 0, r1 & 0x3F, 0x31); return; }
    if (g1 != nv)            { row_fail(e, "TOG0", 0, g1, nv); return; }
    if ((r0 & 0x3F) != 0x31) { row_fail(e, "AFF0", 0, r0 & 0x3F, 0x31); return; }
    if (g2 != nv2)           { row_fail(e, "TOG1", 0, g2, nv2); return; }
    row_pass();
}

/* Palette (9457-9462 read, 9517-9542 write, 9558-9559 data) on LUT entry FFh —
 * unused by text mode — plus DAC state (9496-9499): 3C7 write -> 11b (read cycle),
 * 3C8 write -> 00b (write cycle).  6 bits per colour (9460-9462, 9521-9522) — b5-0
 * judged.  Row values are 00RRGGBB. */
static void x_dac(const rbent_t *e)
{
    static const unsigned char P[4][3] = {
        {0x00, 0x00, 0x00}, {0x3F, 0x3F, 0x3F}, {0x15, 0x2A, 0x15}, {0x2A, 0x15, 0x2A} };
    unsigned char o[3], g[3], st;
    unsigned int i, k;
    unsigned long ov, gv, pv;
    out_byte(0x3C7, 0xFF); st = (unsigned char)(in_byte(0x3C7) & 3u);
    for (k = 0; k < 3u; k++) o[k] = in_byte(0x3C9);
    ov = ((unsigned long)o[0] << 16) | ((unsigned long)o[1] << 8) | o[2];
    row_head(e, ov);
    if (st != 3u) { row_fail(e, "ST7", 0, st, 3); return; }
    for (i = 0; i < 4u; i++) {
        out_byte(0x3C8, 0xFF);
        st = (unsigned char)(in_byte(0x3C7) & 3u);
        for (k = 0; k < 3u; k++) out_byte(0x3C9, P[i][k]);
        out_byte(0x3C7, 0xFF);
        for (k = 0; k < 3u; k++) g[k] = (unsigned char)(in_byte(0x3C9) & 0x3F);
        gv = ((unsigned long)g[0] << 16) | ((unsigned long)g[1] << 8) | g[2];
        pv = ((unsigned long)P[i][0] << 16) | ((unsigned long)P[i][1] << 8) | P[i][2];
        if (st != 0u || gv != pv) {
            out_byte(0x3C8, 0xFF);
            for (k = 0; k < 3u; k++) out_byte(0x3C9, o[k]);
            if (st != 0u) row_fail(e, "ST8", 0, st, 0);
            else          row_fail(e, 0, pv, gv, pv);
            return;
        }
    }
    out_byte(0x3C8, 0xFF);
    for (k = 0; k < 3u; k++) out_byte(0x3C9, o[k]);
    row_pass();
}

/* CR53 power-on 00H (10606), b3 "Reserved" (10617) — the value DOS sees went
 * through POST, so it is not the power-on value; reported only. */
static void x_cr53po(const rbent_t *e)
{
    unsigned char v = crtc_r(0x53);
    row_head(e, v);
    say(" b3="); hex((v >> 3) & 1u, 1);
    row_silent();
}

/* BAR0 b31-23 and CR59 b7-0 : CR5A b7 are one field (10850-10852 "Bits 31-23 are
 * common with bits 31-23 of the base address … Writes to these bits in either
 * register will also be written to the other", 12802-12805 "Bit 23 maps to bit 7
 * of CR5A and bits [31:24] map to bits 7-0 of CR59").  Read-only comparison. */
static void x_lawrel(const rbent_t *e)
{
    unsigned long bar, law;
    if (!pci_addr) { say(e->name); say(" PCI SKIP (no 5333:8811 function)\n"); return; }
    bar = pci_r(0x10, 32);
    law = ((unsigned long)crtc_r(0x59) << 24) | ((unsigned long)(crtc_r(0x5A) & 0x80) << 16);
    row_head(e, bar);
    if ((bar & 0xFF800000UL) != law) { row_fail(e, "CR59", 0, law, bar & 0xFF800000UL); return; }
    row_pass();
}

/* PCI10 (12807-12825): b0 MSI / b2-1 TYPE / b3 PREF hardwired 0, b31-23 base (an
 * 8 MB decode), b22-4 R.  Sizing with FFFFFFFFh, memory decode off, interrupts off.
 * Two more rows from the same window:
 *   BAR2CR — the all-ones BAR must show in CR59 = FFh and CR5A b7 = 1;
 *   CR2BAR — a CR59 write (base ^ 01h) must show in BAR0 b31-24.
 * Everything (BAR0, CR59, CR5A, command) is put back before interrupts return. */
static void x_bar0(const rbent_t *e)
{
    unsigned long cmd, o, s, b2;
    unsigned char c59, c5a, s59, s5a, n59;
    if (!pci_addr) { say(e->name); say(" PCI SKIP (no 5333:8811 function)\n"); return; }
    irq_off();
    cmd = pci_r(0x04, 16);
    o = pci_r(0x10, 32);
    c59 = crtc_r(0x59); c5a = crtc_r(0x5A);
    pci_w(0x04, 16, cmd & ~0x0002UL);
    pci_w(0x10, 32, 0xFFFFFFFFUL);
    s = pci_r(0x10, 32);
    s59 = crtc_r(0x59); s5a = crtc_r(0x5A);
    pci_w(0x10, 32, o);
    crtc_w(0x59, c59); crtc_w(0x5A, c5a);
    n59 = (unsigned char)(c59 ^ 0x01);
    crtc_w(0x59, n59);
    b2 = pci_r(0x10, 32);
    crtc_w(0x59, c59); crtc_w(0x5A, c5a);
    pci_w(0x10, 32, o);
    pci_w(0x04, 16, cmd);
    irq_on();

    row_head(e, o);
    if (o & 0x0000000FUL) row_fail(e, "RO", 0, o & 0x0FUL, 0);
    else if ((s & 0xFF80000FUL) != 0xFF800000UL)
        row_fail(e, 0, 0xFFFFFFFFUL, s, (s & 0x007FFFF0UL) | 0xFF800000UL);
    else row_pass();

    say("BAR2CR PCI:10 orig="); hex(((unsigned long)c59 << 8) | c5a, 4);
    if (s59 != 0xFF || !(s5a & 0x80)) {
        say(" FAIL pat=FFFFFFFF got="); hex(((unsigned long)s59 << 8) | s5a, 4);
        say(" want=FF"); hex(s5a | 0x80, 2); emit('\n'); n_fail++;
    } else { say(" PASS\n"); n_pass++; }

    say("CR2BAR CR:59 orig="); hex(c59, 2);
    if ((unsigned char)(b2 >> 24) != n59) {
        say(" FAIL pat="); hex(n59, 2); say(" got="); hex(b2, 8);
        say(" want="); hex(((unsigned long)n59 << 24) | (b2 & 0x00FFFFFFUL), 8);
        emit('\n'); n_fail++;
    } else { say(" PASS\n"); n_pass++; }
}

/* PCI30 (12838-12853): b31-16 "the upper 16 bits of the BIOS ROM address" R/W,
 * b0 ADE, b15-1 R.  Sizing with FFFFFFFEh | ADE, memory decode off. */
static void x_rom(const rbent_t *e)
{
    unsigned long cmd, o, s, wv;
    if (!pci_addr) { say(e->name); say(" PCI SKIP (no 5333:8811 function)\n"); return; }
    irq_off();
    cmd = pci_r(0x04, 16);
    o = pci_r(0x30, 32);
    pci_w(0x04, 16, cmd & ~0x0002UL);
    wv = 0xFFFFFFFEUL | (o & 1UL);
    pci_w(0x30, 32, wv);
    s = pci_r(0x30, 32);
    pci_w(0x30, 32, o);
    pci_w(0x04, 16, cmd);
    irq_on();
    row_head(e, o);
    if ((s & 0xFFFF0001UL) != (0xFFFF0000UL | (o & 1UL))) {
        row_fail(e, 0, wv, s, (s & 0x0000FFFEUL) | 0xFFFF0000UL | (o & 1UL));
        return;
    }
    row_pass();
}

static void special(const rbent_t *e)
{
    switch (e->idx) {
    case X_SR0:    x_sr0(e);    break;
    case X_CR22:   x_cr22(e);   break;
    case X_CR24:   x_cr24(e);   break;
    case X_ARX:    x_arx(e);    break;
    case X_DAC:    x_dac(e);    break;
    case X_CR53PO: x_cr53po(e); break;
    case X_LAWREL: x_lawrel(e); break;
    case X_BAR0:   x_bar0(e);   break;
    case X_ROM:    x_rom(e);    break;
    }
}

/* ===================== table rows ===================== */

static void judge_body(const rbent_t *e)
{
    unsigned long wmask = (e->width == 32) ? 0xFFFFFFFFUL : (e->width == 16) ? 0xFFFFUL : 0xFFUL;
    unsigned long rw = e->rw & wmask, romask = e->ro_mask & wmask;
    unsigned long orig, roval, r, p, v;
    unsigned int i;

    orig = rd(e) & wmask;
    roval = ((e->flags & F_ROORIG) ? orig : e->ro_val) & romask;
    row_head(e, orig);

    if (e->flags & F_SILENT) { row_silent(); return; }
    if ((orig & romask) != roval) { row_fail(e, "RO", 0, orig & romask, roval); return; }
    if ((e->flags & F_NOWRITE) || (!rw && !(e->flags & F_ROWR))) {
        say(" RONLY\n"); n_ronly++;
        return;
    }
    for (i = 0; i < 4u; i++) {
        p = PATS[i] & rw;
        v = (orig & ~rw & wmask) | p;
        if (e->flags & F_ROWR) v = (v & ~romask) | (~roval & romask);
        wr(e, v);
        r = rd(e) & wmask;
        if ((r & rw) != p || (r & romask) != roval) {
            wr(e, orig);
            row_fail(e, 0, v, r, (r & ~rw & ~romask) | p | roval);
            return;
        }
    }
    wr(e, orig);
    row_pass();
}

static void judge(const rbent_t *e)
{
    if (e->sp == SP_SPEC) { special(e); return; }
    if (e->sp == SP_PCI && !pci_addr) { say(e->name); say(" PCI SKIP (no 5333:8811 function)\n"); return; }
    if (e->flags & F_WO) { say(e->name); say(" WO\n"); n_wo++; return; }
    if (e->flags & F_CLI) irq_off();
    judge_body(e);
    if (e->flags & F_CLI) irq_on();
}

/* ===================== part 2: behaviour rows ===================== */

static void r_pass(const char *id) { say(id); say(" PASS\n"); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }      /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }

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
 * CR38 (10035-10036): 01xx10xx unlocks "the S3 VGA register set".  Which set is
 *   disputed — §15 head "All of these registers" (9591-9595, CR2D-CR3C), §11.2.1
 *   "CR30-CR3F" (4734), table "CR30-CR3C" (13486); judged on CR3B / CR3C, inside
 *   every reading.
 * CR39 (10048-10050): 101xxxxx unlocks the system control / extension registers
 *   (§16 10178-10181, §17 10481-10483; 4745 "CR40-CRFF", table 13489 "CR40-CR4F,
 *   CR50-CR6D") — judged on CR4E and CR63, inside every reading.  Only A5H allows
 *   CR36 b7-2 / CR37 / CR68 writes (10049-10050, 9993, 11107-11108) — judged with
 *   A0H on CR68 b6-4 and CR37 b7-5 (the bits t64rb's readback also leaves writable).
 * SR8 (7249-7253, 4806-4807, table 13042): xxxx0110 unlocks SR9-SR18 — judged on
 *   SRB b6/b4 (feature-connector colour mode) and SR18 b6 (LUT write cycle), the
 *   top of the range.  (4808-4809 "re-locks access to the SRD register" names only
 *   SRD; 7249 "all … SR9 - SR18" is the register description and wins.) */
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

    crtc_w(0x38, 0x00); a = crtc_r(0x3B); b = crtc_r(0x2D);
    crtc_w(0x38, 0x48); c = crtc_r(0x3B); d = crtc_r(0x2D);
    r_silent("cr38_locked_read"); kv("cr3b_lk", a, 2); kv("cr3b", c, 2);
    kv("cr2d_lk", b, 2); kv("cr2d", d, 2);
    say("(read value under lock unspecified; CR2D-2F range disputed 9592 vs 4734/13486)\n");

    lk_key(0x3D4, 0x39, 0x00, 0xA5);
    chk("cr39_00_cr4e", 0x3D4, 0x4E, 0x15, 0xFF);
    chk("cr39_00_cr63", 0x3D4, 0x63, 0x5A, 0xFF);
    lk_key(0x3D4, 0x39, 0x80, 0xA5);            /* bit 5 = 0: not 101xxxxx */
    chk("cr39_80_cr4e", 0x3D4, 0x4E, 0x15, 0xFF);
    lk_key(0x3D4, 0x39, 0xBF, 0xA5);            /* 1011 1111 = 101xxxxx: unlocks */
    chk("cr39_bf_cr4e", 0x3D4, 0x4E, 0x15, 0x00);
    lk_key(0x3D4, 0x39, 0xA0, 0xA5);            /* A0 unlocks CR40-6C but is not A5 */
    chk("cr39_a0_cr68", 0x3D4, 0x68, 0x70, 0x70);
    chk("cr39_a0_cr37", 0x3D4, 0x37, 0xE0, 0xE0);

    crtc_w(0x39, 0xA0); a = crtc_r(0x68);
    crtc_w(0x39, 0x00); b = crtc_r(0x4E);
    crtc_w(0x39, 0xA5); c = crtc_r(0x68); d = crtc_r(0x4E);
    r_silent("cr39_locked_read"); kv("cr68_a0", a, 2); kv("cr68_a5", c, 2);
    kv("cr4e_lk", b, 2); kv("cr4e", d, 2);
    say("(CR68 read under A0: 11107-11108 'read/write access' vs 10049 'written'; CR6D-FF range disputed 4745 vs 13489, not probed)\n");

    lk_key(0x3C4, 0x08, 0x00, 0x06);
    chk("sr08_00_srb", 0x3C4, 0x0B, 0x50, 0xFF);
    chk("sr08_00_sr18", 0x3C4, 0x18, 0x40, 0xFF);
    lk_key(0x3C4, 0x08, 0x07, 0x06);            /* xxxx0111: not xxxx0110 */
    chk("sr08_07_srb", 0x3C4, 0x0B, 0x50, 0xFF);
    lk_key(0x3C4, 0x08, 0x16, 0x06);            /* 0001 0110 = xxxx0110: unlocks */
    chk("sr08_16_srb", 0x3C4, 0x0B, 0x50, 0x00);

    sr_w(0x08, 0x00); a = sr_r(0x0B);
    sr_w(0x08, 0x06); b = sr_r(0x0B);
    r_silent("sr08_locked_read"); kv("srb_lk", a, 2); kv("srb", b, 2);
    say("(read value under lock unspecified)\n");
}

/* Case 2 — CR11 bit 7 (8334-8338): all bits of CR0-CR7 except CR7 bit 4 (LCM8)
 * are write protected.  CR33 b1 and CR35 b4/b5 are clear (main). */
static void case_cr11(void)
{
    lk_bit(0x3D4, 0x11, 0x80);
    chk("cr11_cr0", 0x3D4, 0x00, 0x01, 0xFF);
    chk("cr11_cr4", 0x3D4, 0x04, 0x01, 0xFF);
    chk("cr11_cr6", 0x3D4, 0x06, 0x01, 0xFF);
    chk("cr11_cr7_lcm8", 0x3D4, 0x07, 0x11, 0x01);   /* b4 free, b0 held */
    chk("cr11_cr7_vde", 0x3D4, 0x07, 0x42, 0x42);    /* b1/b6 held while CR33 b1 = 0 (9793-9795) */
}

/* DAC full snapshot compare — catches a write that lands anywhere. */
static unsigned char dac0[768], dac1[768];
static void dac_rd(unsigned char *b)
{ unsigned int i; out_byte(0x3C7, 0); for (i = 0; i < 768u; i++) b[i] = in_byte(0x3C9); }
static void dac_wr(const unsigned char *b)
{ unsigned int i; out_byte(0x3C8, 0); for (i = 0; i < 768u; i++) out_byte(0x3C9, b[i]); }

/* AR with ENB PLT (3C0 bit 5) = 0: the palette is CPU-accessible (9049-9055).
 * pas_on() puts the display back. */
static unsigned char ar0_r(unsigned char i)
{ unsigned char v; (void)in_byte(0x3DA); out_byte(0x3C0, i); v = in_byte(0x3C1); (void)in_byte(0x3DA); return v; }
static void ar0_w(unsigned char i, unsigned char v)
{ (void)in_byte(0x3DA); out_byte(0x3C0, i); out_byte(0x3C0, v); (void)in_byte(0x3DA); }
static void ar1_w(unsigned char i, unsigned char v)
{ (void)in_byte(0x3DA); out_byte(0x3C0, (unsigned char)(i | 0x20)); out_byte(0x3C0, v); (void)in_byte(0x3DA); }
static void pas_on(void) { (void)in_byte(0x3DA); out_byte(0x3C0, 0x20); (void)in_byte(0x3DA); }

/* pasmode 0: the locked write is made with CR33 b6 = 1 (ENB PLT = 0);
 * pasmode 1: no CR33 lock, the write is made with ENB PLT = 1. */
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

/* Case 3 — CR33 b1/b4/b6, ENB PLT, CR35 b4/b5 (table 11-1 4814-4821). */
static void case_cr33_35(void)
{
    unsigned char c11 = crtc_r(0x11), c33 = crtc_r(0x33), m, r;
    unsigned char p[3];
    unsigned int i;

    /* CR33 b1 (9793-9795, 4817): CR7 b1/b6 writable despite CR11 b7; b0 stays
     * protected. */
    L_p1 = 0x3D4; L_i1 = 0x11; L_on1 = (unsigned char)(c11 | 0x80); L_off1 = (unsigned char)(c11 & 0x7F);
    L_p2 = 0x3D4; L_i2 = 0x33; L_on2 = (unsigned char)(c33 | 0x02); L_off2 = (unsigned char)(c33 & ~0x02);
    chk("cr33_vde_cr7", 0x3D4, 0x07, 0x43, 0x01);

    /* CR33 b4 (9805-9807 «Disable writes to RAMDAC registers»; table 13443
     * «3C6H-3C9H»): a data write to entry FF must not land anywhere. */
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
    /* … and the pixel mask 3C6 (same 13443 range) */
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

    /* CR33 b6 (9821-9823 «Lock Palette/Border Color registers», 4819; table 13445
     * «Palette/Overscan registers (AR0-ARF)»): AR01 (palette) and AR11 (border —
     * chapter, chapter wins). */
    ar_chk("cr33_pal_ar01", 0x01, 0x15, 0);
    ar_chk("cr33_pal_ar11", 0x11, 0x05, 0);
    /* ENB PLT = 1: palette AR0-ARF not CPU-accessible (9052-9053), effective only
     * in 8-bit PA mode (CR67_4 = 0, 9055). */
    if (crtc_r(0x67) & 0x10) { r_silent("ar_pas_ar01"); say("(CR67 b4 = 1: rule not effective)\n"); }
    else ar_chk("ar_pas_ar01", 0x01, 0x15, 1);

    /* CR35 b4 LOCK VTMG (9896-9911) */
    lk_bit(0x3D4, 0x35, 0x10);
    chk("cr35v_cr06", 0x3D4, 0x06, 0x01, 0xFF);
    chk("cr35v_cr07", 0x3D4, 0x07, 0xFF, 0xAD);      /* 7,5,3,2,0 held; 6,4,1 free */
    chk("cr35v_cr09", 0x3D4, 0x09, 0x60, 0x20);      /* b5 held; b6 free */
    chk("cr35v_cr10", 0x3D4, 0x10, 0x01, 0xFF);
    chk("cr35v_cr11", 0x3D4, 0x11, 0x41, 0x01);      /* b3-0 held; b6 free */
    chk("cr35v_cr12", 0x3D4, 0x12, 0x01, 0x00);      /* not in the list: free */
    chk("cr35v_cr15", 0x3D4, 0x15, 0x01, 0xFF);
    chk("cr35v_cr16", 0x3D4, 0x16, 0x01, 0xFF);

    /* CR35 b5 LOCK HTMG (9913-9927) */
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
#define SPIN_MAX 20000000UL
/* PIT ticks over NFR frames (after 2 discarded edges); 0 = no VSY within the bound. */
static unsigned long vper(void)
{
    unsigned int t0 = ticks(), e = 0, s, last, prev, cur;
    unsigned long acc = 0, spin = 0;
    last = in_byte(0x3DA) & 8u;
    while (e < 2u) {
        s = in_byte(0x3DA) & 8u;
        if (s && !last) e++;
        last = s;
        if ((unsigned int)(ticks() - t0) > 40u || ++spin > SPIN_MAX) return 0;
    }
    e = 0; prev = pit2();
    while (e < NFR) {
        cur = pit2(); acc += (unsigned int)(prev - cur); prev = cur;
        s = in_byte(0x3DA) & 8u;
        if (s && !last) e++;
        last = s;
        if ((unsigned int)(ticks() - t0) > 80u || ++spin > SPIN_MAX) return 0;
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

/* Case 4 — horizontal timing extensions.  CR0 (7858-7871): 9-bit value =
 * characters per line - 5, bit 8 = CR5D b0 (10898).  The frame period is
 * (HT+5) × chars × lines / DCLK, so the ratio is (HT'+5)/(HT+5).
 * CR43 b7 (10285-10287; table 13572): "horizontal CRT parameters are doubled" →
 * ratio 2 (whether the «+5» doubles is silent: 1.95 and 2.00 both lie inside
 * ±3 % of 2.000). */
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

/* Case 5 — DCLK load rules.  f = (M+2)/((N+2)·2^R)·fREF (3774-3778; R = SR12
 * b6-5, two bits, 7502-7504), so ratios of two PLL settings do not depend on fREF.
 *   PLL_A: SR12 = 62h (R=3, N=2), SR13 = 3Dh (M=61) → 63/32 fREF; VCO 63/4 fREF
 *          ≈ 225 MHz.
 *   PLL_B: SR13 = 28h (M=40) → 42/32 fREF; VCO ≈ 150 MHz.  A/B = 1.5.
 *   Both inside 135-270 MHz (3783), N ≥ 1 (3786).  SR12 b7 = 0 (R). */
#define PLL_N   0x62
#define PLL_MA  0x3D
#define PLL_MB  0x28

static unsigned char s15b;
static void pll(unsigned char m) { sr_w(0x12, PLL_N); sr_w(0x13, m); }
/* SR15 b5 0→1→0: immediate load (7666-7673, 3822-3826, 3874-3877) */
static void pulse(unsigned char base) { sr_w(0x15, (unsigned char)(base | 0x20)); sr_w(0x15, base); }

static void case_clock(void)
{
    unsigned char misc = in_byte(0x3CC), s12 = sr_r(0x12), s13 = sr_r(0x13), s15 = sr_r(0x15);
    unsigned char m11 = (unsigned char)(misc | 0x0C), m00 = (unsigned char)(misc & ~0x0C);
    unsigned char m01 = (unsigned char)(m00 | 0x04), a, b;
    unsigned long pa, pn, pb, pd, p, p00, p01;

    s15b = (unsigned char)(s15 & ~0x33);        /* b0/b1 load enables, b4 /2, b5 load: off */

    /* load A with the pulse, then write B without loading */
    sr_w(0x15, s15b);
    pll(PLL_MA);
    out_byte(0x3C2, m11);
    pulse(s15b);
    pa = vper();
    pll(PLL_MB);                                /* b1 = 0, b5 = 0: not loaded (7630-7638, 7666-7668, 3813-3819) */
    pn = vper();
    judge_ratio("sr15_noload", pa, pn, 1000UL);
    pulse(s15b);
    pb = vper();
    judge_ratio("sr15_b5_load", pa, pb, 1500UL);
    sr_w(0x15, (unsigned char)(s15b | 0x10));   /* b4 DCLK/2 (7659-7661) */
    pd = vper();
    sr_w(0x15, s15b);
    judge_ratio("sr15_dclk2", pb, pd, 2000UL);
    sr_w(0x15, (unsigned char)(s15b | 0x02));   /* b1: load (delayed) with 3C2 = 11 (7630-7638, 3813-3819) */
    pll(PLL_MA);
    p = vper();
    judge_ratio("sr15_b1_load", pb, p, 667UL);

    /* SR15 b1 = 1 — the condition 6880-6881 and 3849-3850 state: 00 / 01 select the
     * two VGA clocks (6875-6876) and place their PLL values in SR12/SR13 (7489-7491,
     * 7516-7518).  B is written first; reloading SR12/13 through 3C2 = 11 must then
     * give the preset clock again, not B.  (Preset values themselves: spec silent.) */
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

    /* SILENT: with SR15 b1 = 0 — 6880-6881 make the preset conditional on b1,
     * 7489-7490 / 7516-7517 do not. */
    sr_w(0x15, s15b);
    pll(PLL_MB);
    out_byte(0x3C2, m00);
    a = sr_r(0x12); b = sr_r(0x13);
    r_silent("misc_00_b1off"); kv("sr12", a, 2); kv("sr13", b, 2);
    say("(written 62/28; 6880 conditional on SR15 b1 vs 7489 unconditional)\n");

    /* restore: original PLL values loaded, original clock select and SR15 */
    sr_w(0x12, s12); sr_w(0x13, s13);
    out_byte(0x3C2, m11);
    pulse(s15b);
    sr_w(0x15, s15);
    out_byte(0x3C2, misc);
}

/* ------------------------------------------------------------------ main */

int main(void)
{
    unsigned char k38, k39, k08, cr11, cr32, cr33, cr35, p61;
    unsigned int i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin n="); dec((unsigned long)T64RB_N); emit('\n');

    k38 = crtc_r(0x38); k39 = crtc_r(0x39); k08 = sr_r(0x08);
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06);
    cr11 = crtc_r(0x11); cr32 = crtc_r(0x32); cr33 = crtc_r(0x33); cr35 = crtc_r(0x35);
    say(TAG); kv("cr38", k38, 2); kv("cr39", k39, 2); kv("sr08", k08, 2);
    kv("cr11", cr11, 2); kv("cr32", cr32, 2); kv("cr33", cr33, 2); kv("cr35", cr35, 2); emit('\n');
    crtc_w(0x11, (unsigned char)(cr11 & 0x7F));
    crtc_w(0x32, (unsigned char)(cr32 & ~0x10));                       /* b4 INT EN off */
    crtc_w(0x33, (unsigned char)(cr33 & ~0x52));                       /* b1 VDE, b4 DAC, b6 palette */
    crtc_w(0x35, (unsigned char)(cr35 & ~0x30));                       /* b4/b5 timing locks */

    if (!pci_find_vga()) say("[T64RB] no PCI function 5333:8811 — PCI rows skipped\n");

    /* part 1: readback table */
    for (i = 0; i < T64RB_N; i++)
        judge(&t64rb_tab[i]);

    /* part 2: locks (mode 3 as the VBIOS left it) */
    case_keys();
    case_cr11();
    case_cr33_35();
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06);
    crtc_w(0x11, (unsigned char)(cr11 & 0x7F));
    crtc_w(0x33, (unsigned char)(cr33 & ~0x52));
    crtc_w(0x35, (unsigned char)(cr35 & ~0x30));

    /* part 2: timing (PIT 2: mode 2, binary, count 0 = 65536; gate on, speaker off) */
    p61 = in_byte(0x61);
    out_byte(0x61, (unsigned char)((p61 & ~0x02) | 0x01));
    out_byte(0x43, 0xB4); out_byte(0x42, 0); out_byte(0x42, 0);
    case_htime();
    case_clock();
    out_byte(0x61, p61);

    crtc_w(0x35, cr35); crtc_w(0x33, cr33); crtc_w(0x32, cr32); crtc_w(0x11, cr11);

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" ronly="); dec(n_ronly); say(" wo="); dec(n_wo); say(" silent="); dec(n_silent);
    emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);
    crtc_w(0x39, k39); crtc_w(0x38, k38); sr_w(0x08, k08);
    halt_guest();
    return 0;
}
