/*
 * tools/tests/device/cl46rb.c
 *
 * CL-GD5446 READBACK conformance suite — suite ① of the Cirrus leg of the spec
 * conformance track (docs/device/CONFORMANCE-GD5446.md).  Same shape as virgerb.
 *
 * The judge is the SPEC (CL-GD5446 Technical Reference Manual, 1996-11), not an
 * emulator.  Every register is listed in cl46rb_tab.h with the bits the TRM defines
 * as read/write (`rw`) and the bits whose value it fixes (`ro_mask`/`ro_val`).  For
 * each register this program:
 *   1. reads the current value (the state the real VBIOS left — defaults are not
 *      judged, POST has already changed them);
 *   2. checks the fixed bits;
 *   3. unless the write has side effects (F_NOWRITE), writes four patterns (0, all rw
 *      bits, 0x55…, 0xAA… masked to rw) with every non-rw bit kept at its current
 *      value — or, for read-only bits (F_ROWR), inverted — and checks the readback;
 *   4. restores the original value.
 * Behaviour that a mask cannot express (SR6 key, hidden DAC sequence, palette, CR22
 * latch, CR24/CR26 attribute readback, line counter, GRB[2] clear, GR33 write
 * protect, BAR sizing) is a SP_SPEC row with its own judge below.
 * One row per register goes to VGAREP.TXT (both axes — 86Box has no 0xE9 console)
 * and to port 0xE9 (ours).
 *
 * Row:  <name> <space>:<idx> orig=<v> <VERDICT> [pat=<p> got=<r> want=<w>]
 *   PASS   — fixed bits right and every pattern read back
 *   FAIL   — first mismatch shown (fixed bits at entry: pat=RO; special rows name
 *            the step: pat=<label>)
 *   RONLY  — F_NOWRITE (or the live VCLK): only the fixed bits were judged
 *   WO     — write-only, nothing to judge (coverage row)
 *   SILENT — the spec is silent/contradictory on this register; reported only
 *
 * Environment.  Text mode 3 is left as the VBIOS set it.  SR6=12h first.  CR11 b7
 * (CR0-7 write protect) is cleared and CR3 b7 (CR10/CR11 readable) set for the run
 * and put back at the end.  No MMIO, no linear frame buffer: every register is
 * reached through its I/O index or PCI configuration mechanism #1.
 *
 *   tools/verify-vga.sh cl46rb          (both axes)
 *   tools/verify-vga.sh --ours cl46rb   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"
#include "cl46rb_tab.h"

#define TAG "[CL46RB] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

/* ---- streaming report (same shape as virgerb: one row at a time) ---- */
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
static void dec(unsigned int v)
{
    char b[6]; int n = 0;
    do { b[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) emit(b[--n]);
}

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

/* Attribute controller: 3DA read resets the flip-flop.  Bit 5 (PAS) is kept set so
 * the screen stays on — except for the palette registers AR0-ARF, which go through
 * b5 = 0 (the IBM VGA rule: the CPU cannot reach the palette while PAS=1; the GD5446
 * TRM states no such rule, so b5 = 0 is valid under both readings), then the display
 * is re-enabled right after.  Every helper ends with AFF = 1 and ARX = 20h. */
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

/* Hidden-DAC sequencer guard: a 3C8 read before every 3C6 access, so a pixel-mask
 * row never becomes the "next access" after four reads (TRM 12647-12649).  That a
 * 3C7/3C8/3C9 access resets the count is spec-silent but universal (86Box
 * vid_cl54xx.c gd54xx_in/out 3C7-3C9, QEMU, ours). */
static void hdr_disarm(void) { (void)in_byte(0x3C8); }

/* ---- PCI config mechanism #1, single 32-bit accesses (s3blit/virgerb lesson:
 * a C `unsigned long` store is two 16-bit stores).  Values go through a global
 * because Watcom will not pass a 32-bit register here. ---- */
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
        if (pci_r(0, 16) == 0x1013u && pci_r(2, 16) == 0x00B8u)
            return 1;
    }
    pci_addr = 0;
    return 0;
}

/* ---- one register: read / write through its space ---- */
static unsigned long rd(const rbent_t *e)
{
    switch (e->sp) {
    case SP_PORT:
        if (e->idx == 0x3C6) hdr_disarm();
        return in_byte((e->flags & F_RPORT) ? e->rport : e->idx);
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
    case SP_PORT:
        if (e->idx == 0x3C6) hdr_disarm();
        out_byte(e->idx, (unsigned char)v); break;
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

static int vclk_live(const rbent_t *e)
{
    unsigned int n = e->idx - ((e->idx >= 0x1Bu) ? 0x1Bu : 0x0Bu);
    return n == ((in_byte(0x3CC) >> 2) & 3u);
}

static const unsigned long PATS[4] = { 0UL, 0xFFFFFFFFUL, 0x55555555UL, 0xAAAAAAAAUL };

/* ===================== special rows ===================== */

/* SR6 key (TRM 10612-10618): loaded with 12h it reads 12h, any other value reads
 * FFh.  The reset table (10602-10609) marks b7/b6/b5/b3 "Don't Care", which would
 * also unlock with e.g. 92h — only values on which both texts agree are used. */
static void x_sr6(const rbent_t *e)
{
    static const unsigned char K[5][2] = {
        {0x12, 0x12}, {0x00, 0xFF}, {0x13, 0xFF}, {0x02, 0xFF}, {0x12, 0x12} };
    unsigned int i;
    unsigned char r;
    row_head(e, sr_r(0x06));
    for (i = 0; i < 5u; i++) {
        sr_w(0x06, K[i][0]);
        r = sr_r(0x06);
        if (r != K[i][1]) { sr_w(0x06, 0x12); row_fail(e, 0, K[i][0], r, K[i][1]); return; }
    }
    row_pass();                       /* left at 12h (driver prerequisite) */
}

/* SR10 low 3 bits (TRM 11001-11002): write the position with index B0h (low bits
 * 101b), then write 10h to 3C4 and read 3C4.  The TRM does not say where in the
 * byte the bits come back — reported only. */
static void x_sr10l(const rbent_t *e)
{
    unsigned char o = sr_r(0x10), r;
    out_byte(0x3C4, 0xB0); out_byte(0x3C5, o);
    out_byte(0x3C4, 0x10); r = in_byte(0x3C4);
    row_head(e, r); row_silent();
    sr_w(0x10, o);
}

/* Hidden DAC (TRM 12645-12649, 13298-13306): reads 1-4 of 3C6 are the pixel mask,
 * the next read or write is the HDR, after which four reads are needed again. */
static unsigned char hdr_r4[4];
static unsigned char hdr_rd(void)
{
    unsigned int i;
    hdr_disarm();
    for (i = 0; i < 4u; i++) hdr_r4[i] = in_byte(0x3C6);
    return in_byte(0x3C6);
}
static void hdr_wr(unsigned char v)
{
    unsigned int i;
    hdr_disarm();
    for (i = 0; i < 4u; i++) (void)in_byte(0x3C6);
    out_byte(0x3C6, v);
}
static int hdr_r4_ok(unsigned char pm, unsigned char *bad)
{
    unsigned int i;
    for (i = 0; i < 4u; i++) if (hdr_r4[i] != pm) { *bad = hdr_r4[i]; return 0; }
    return 1;
}
static void x_hdr(const rbent_t *e)
{
    unsigned char pm, o, x, nx, bad, p;
    unsigned int i;
    hdr_disarm(); pm = in_byte(0x3C6); hdr_disarm();
    o = hdr_rd();
    row_head(e, o);
    if (!hdr_r4_ok(pm, &bad)) { hdr_wr(o); hdr_disarm(); row_fail(e, "PM", 0, bad, pm); return; }
    for (i = 0; i < 4u; i++) {
        p = (unsigned char)PATS[i];
        hdr_wr(p);
        x = hdr_rd();
        nx = in_byte(0x3C6);          /* first access after an HDR access: pixel mask */
        hdr_disarm();
        if (p != pm && !hdr_r4_ok(pm, &bad)) { hdr_wr(o); hdr_disarm(); row_fail(e, "PM", 0, bad, pm); return; }
        if (x != p)                   { hdr_wr(o); hdr_disarm(); row_fail(e, 0, p, x, p); return; }
        if (p != pm && nx != pm)      { hdr_wr(o); hdr_disarm(); row_fail(e, "NX", 0, nx, pm); return; }
    }
    hdr_wr(o); hdr_disarm();
    row_pass();
}

/* Palette (TRM 5034-5049) on LUT entry FFh — unused by text mode — plus DAC State
 * (4970-4973): 3C7 write -> state 11b (read), 3C8 write -> 00b (write).  The LUT is
 * 6 bits per colour (13409-13411; §4.13's 8-bit field 5026-5033 contradicts) — b5-0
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

/* CR22 (TRM 6741-6743): latch GR4[1:0], loaded by CPU reads of display memory.  In
 * text mode (odd/even) B800:0000 and B800:0001 hit the same latch offset: latch 0
 * holds the character, latch 1 the attribute, which the two reads returned. */
static void x_cr22(const rbent_t *e)
{
    volatile unsigned char __far *p = (volatile unsigned char __far *)MK_FP(0xB800, 0);
    unsigned char g4 = gr_r(0x04), c, a, r0, r1;
    c = p[0]; a = p[1];
    gr_w(0x04, 0x00); r0 = crtc_r(0x22);
    gr_w(0x04, 0x01); r1 = crtc_r(0x22);
    gr_w(0x04, g4);
    /* SILENT: which plane offset an odd/even (text) read loads the latches
     * from is not stated by the TRM (§4.46 says only «loaded whenever display
     * memory is read»), and the only implementations at hand (86Box and our
     * port of it) share a lineage.  Report the latches against the bytes read. */
    row_head(e, r0);
    say(" l0="); hex(r0, 2); say(" l1="); hex(r1, 2);
    say(" b8000="); hex(c, 2); say(" b8001="); hex(a, 2);
    row_silent();
}

/* CR24 b7 (TRM 6769-6772): 0 = index next, 1 = data next. */
static void x_cr24(const rbent_t *e)
{
    unsigned char t0, t1;
    (void)in_byte(0x3DA);  t0 = crtc_r(0x24);
    out_byte(0x3C0, 0x31); t1 = crtc_r(0x24);
    (void)in_byte(0x3DA);  out_byte(0x3C0, 0x20);
    row_head(e, t0);
    if (t0 & 0x80) { row_fail(e, "AFF0", 0, t0 & 0x80, 0x00); return; }
    if (!(t1 & 0x80)) { row_fail(e, "AFF1", 0, t1 & 0x80, 0x80); return; }
    row_pass();
}

/* CR26 b5-0 (TRM 6809-6814): copy of ARX[5] and ARX[4:0]. */
static void x_cr26(const rbent_t *e)
{
    static const unsigned char IX[2] = { 0x31, 0x34 };
    unsigned char r[2];
    unsigned int i;
    for (i = 0; i < 2u; i++) {
        (void)in_byte(0x3DA); out_byte(0x3C0, IX[i]);
        r[i] = (unsigned char)(crtc_r(0x26) & 0x3F);
    }
    (void)in_byte(0x3DA); out_byte(0x3C0, 0x20);
    row_head(e, r[0]);
    for (i = 0; i < 2u; i++)
        if (r[i] != IX[i]) { row_fail(e, 0, IX[i], r[i], IX[i]); return; }
    row_pass();
}

/* GR17[1:0]:GR16 (TRM 11903-11918, 11976-11977): the 10-bit vertical line counter,
 * read GR17 first.  Judged: never above the last line (Vertical Total + 1, CR6 +
 * CR7 b0/b5, 5859-5862 "total minus two") and it runs. */
static void x_line(const rbent_t *e)
{
    unsigned int vt, ln, first = 0, mx = 0, i, moved = 0;
    unsigned char cr7 = crtc_r(0x07);
    vt = crtc_r(0x06) | ((cr7 & 0x01u) << 8) | ((cr7 & 0x20u) << 4);
    for (i = 0; i < 4096u; i++) {
        ln = (unsigned int)(gr_r(0x17) & 3u) << 8;
        ln |= gr_r(0x16);
        if (i == 0) first = ln; else if (ln != first) moved = 1;
        if (ln > mx) mx = ln;
    }
    row_head(e, first);
    if (mx > vt + 1u) { row_fail(e, "MAX", 0, mx, vt + 1u); return; }
    if (!moved)       { row_fail(e, "RUN", 0, first, (first + 1u) & 0x3FFu); return; }
    row_pass();
}

/* With GRB[2]=1 GR0/GR1 are 8 bits; after GRB[2] 1->0 they read back as 4 bits
 * (11691-11692) and [7:4] are cleared (11694-11695) — seen by turning GRB[2] back
 * on, where the 4-bit read-back no longer hides them.  Only a GR0B write does it:
 * a GR09 (Offset 0) write with bit 2 clear must leave GR0/GR1 alone. */
static void x_grbclr(const rbent_t *e)
{
    unsigned char grb = gr_r(0x0B), g0 = gr_r(0x00), g1 = gr_r(0x01), g9 = gr_r(0x09), r0, r1;
    row_head(e, grb);
    gr_w(0x0B, (unsigned char)(grb | 0x04));
    gr_w(0x00, 0xA5); gr_w(0x01, 0x5A);
    r0 = gr_r(0x00); r1 = gr_r(0x01);
    if (r0 != 0xA5 || r1 != 0x5A) {
        gr_w(0x0B, grb); gr_w(0x00, g0); gr_w(0x01, g1);
        row_fail(e, "SET", 0, (r0 != 0xA5) ? r0 : r1, (r0 != 0xA5) ? 0xA5 : 0x5A);
        return;
    }
    gr_w(0x09, (unsigned char)(g9 & ~0x04));
    r0 = gr_r(0x00); r1 = gr_r(0x01);
    gr_w(0x09, g9);
    if (r0 != 0xA5 || r1 != 0x5A) {
        gr_w(0x0B, grb); gr_w(0x00, g0); gr_w(0x01, g1);
        row_fail(e, "GR9", 0, (r0 != 0xA5) ? r0 : r1, (r0 != 0xA5) ? 0xA5 : 0x5A);
        return;
    }
    gr_w(0x0B, (unsigned char)(grb & ~0x04));
    r0 = gr_r(0x00); r1 = gr_r(0x01);
    if (r0 != 0x05 || r1 != 0x0A) {
        gr_w(0x0B, grb); gr_w(0x00, g0); gr_w(0x01, g1);
        row_fail(e, "RD4", 0, (r0 != 0x05) ? r0 : r1, (r0 != 0x05) ? 0x05 : 0x0A);
        return;
    }
    gr_w(0x0B, (unsigned char)(grb | 0x04));
    r0 = gr_r(0x00); r1 = gr_r(0x01);
    gr_w(0x0B, grb); gr_w(0x00, g0); gr_w(0x01, g1);
    if (r0 != 0x05) { row_fail(e, "CLR0", 0, r0, 0x05); return; }
    if (r1 != 0x0A) { row_fail(e, "CLR1", 0, r1, 0x0A); return; }
    row_pass();
}

/* GR33 write protect (TRM 11816-11819; 8379-8380 and 8175 agree for this case):
 * GRE[5]=0 and GR31[7]=0 -> the write is discarded.  GR31 is never written; if the
 * VBIOS left GR31[7]=1 the precondition is not ours to make -> silent. */
static void x_gr33wp(const rbent_t *e)
{
    unsigned char gre = gr_r(0x0E), o = gr_r(0x33), r;
    row_head(e, o);
    if (gr_r(0x31) & 0x80) { row_silent(); return; }
    gr_w(0x0E, (unsigned char)(gre & ~0x20));
    gr_w(0x33, (unsigned char)((o & 0xE0) | (~o & 0x1F)));
    r = gr_r(0x33);
    gr_w(0x0E, (unsigned char)(gre | 0x20));     /* lift it to put orig back */
    gr_w(0x33, o);
    gr_w(0x0E, gre);
    if ((r & 0x1F) != (o & 0x1F)) { row_fail(e, "WP", 0, r, o); return; }
    row_pass();
}

/* PCI10 (TRM 10183-10204, Rev A) and PCI30 (10395-10413) sizing: memory decode off
 * and interrupts off around the all-ones write. */
static void x_bar(const rbent_t *e)
{
    unsigned long cmd, o, s, wv;
    if (!pci_addr) { say(e->name); say(" PCI SKIP (no 1013:00B8 function)\n"); return; }
    irq_off();
    cmd = pci_r(0x04, 16);
    o = pci_r(e->rport, 32);
    pci_w(0x04, 16, cmd & ~0x0002UL);
    wv = (e->idx == X_BAR0) ? 0xFFFFFFFFUL : (0xFFFFFFFEUL | (o & 1UL));
    pci_w(e->rport, 32, wv);
    s = pci_r(e->rport, 32);
    pci_w(e->rport, 32, o);
    pci_w(0x04, 16, cmd);
    irq_on();
    row_head(e, o);
    if (e->idx == X_BAR0) {
        if (o & 0x00FFFFFFUL) { row_fail(e, "RO", 0, o & 0x00FFFFFFUL, 0); return; }
        if (s != 0xFF000000UL) { row_fail(e, 0, wv, s, 0xFF000000UL); return; }
    } else {
        if ((s & 0xFFFF8000UL) != 0xFFFF8000UL || (s & 1UL) != (o & 1UL)) {
            row_fail(e, 0, wv, s, (s & 0x00007FFEUL) | 0xFFFF8000UL | (o & 1UL));
            return;
        }
    }
    row_pass();
}

static void special(const rbent_t *e)
{
    switch (e->idx) {
    case X_SR6:    x_sr6(e);    break;
    case X_SR10L:  x_sr10l(e);  break;
    case X_HDR:    x_hdr(e);    break;
    case X_DAC:    x_dac(e);    break;
    case X_CR22:   x_cr22(e);   break;
    case X_CR24:   x_cr24(e);   break;
    case X_CR26:   x_cr26(e);   break;
    case X_LINE:   x_line(e);   break;
    case X_GRBCLR: x_grbclr(e); break;
    case X_GR33WP: x_gr33wp(e); break;
    case X_BAR0:
    case X_ROM:    x_bar(e);    break;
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
    if ((e->flags & F_NOWRITE) || ((e->flags & F_VCLK) && vclk_live(e)) ||
        (!rw && !(e->flags & F_ROWR))) {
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
    unsigned char grb = 0;

    if (e->sp == SP_SPEC) { special(e); return; }
    if (e->sp == SP_PCI && !pci_addr) { say(e->name); say(" PCI SKIP (no 1013:00B8 function)\n"); return; }
    if (e->flags & F_WO) { say(e->name); say(" WO\n"); n_wo++; return; }

    if (e->flags & F_GRB2) { grb = gr_r(0x0B); gr_w(0x0B, (unsigned char)(grb | 0x04)); }
    if (e->flags & F_CLI) irq_off();
    judge_body(e);
    if (e->flags & F_CLI) irq_on();
    if (e->flags & F_GRB2) gr_w(0x0B, grb);
}

int main(void)
{
    unsigned char sr6, cr11, cr3;
    unsigned int i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin n="); dec((unsigned int)CL46RB_N); emit('\n');

    sr6 = sr_r(0x06); sr_w(0x06, 0x12);
    cr11 = crtc_r(0x11); crtc_w(0x11, (unsigned char)(cr11 & 0x7F));
    cr3  = crtc_r(0x03); crtc_w(0x03, (unsigned char)(cr3 | 0x80));

    if (!pci_find_vga()) say("[CL46RB] no PCI function 1013:00B8 — PCI rows skipped\n");

    for (i = 0; i < CL46RB_N; i++)
        judge(&cl46rb_tab[i]);

    crtc_w(0x03, cr3); crtc_w(0x11, cr11);
    sr_w(0x06, (unsigned char)((sr6 == 0x12) ? 0x12 : 0x00));

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" ronly="); dec(n_ronly); say(" wo="); dec(n_wo); say(" silent="); dec(n_silent);
    emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);
    halt_guest();
    return 0;
}
