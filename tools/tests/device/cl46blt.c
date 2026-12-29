/*
 * tools/tests/device/cl46blt.c
 *
 * Cirrus Logic CL-GD5446 BitBLT EXACT-PIXEL conformance suite — suite 2 of
 * the Cirrus leg of the spec conformance track (docs/device/CONFORMANCE-
 * GD5446.md part B «BitBLT 엔진», list «스펙만으로 정확한 기대 픽셀을 계산할
 * 수 있는 곳»).
 *
 * The judge is the SPEC.  Every expected pixel is computed here from the rules
 * of the CL-GD5446 Technical Reference Manual (1996-11,
 * docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt — "TRM NNNN" below is a line
 * number in that file) and compared with VRAM read back.  No emulator output is
 * ever used as a reference.  Where the chapters disagree, chapter 5 / 8 / 9
 * (BitBLT, extension registers, programming notes) win over chapter 4.
 *
 * Row:  <case-id> PASS
 *       <case-id> FAIL x=<x> y=<y> got=<hh> want=<hh> nbad=<n>   (first mismatch)
 *       <case-id> FAIL got=<hh> want=<hh> mask=<hh>               (status rows)
 *       <case-id> SILENT <observation>   — the spec does not fix the result
 *       (a trailing " TMO" = GR31[1:0] never went to 0; the engine was reset)
 * x is a BYTE column (= pixel in 8 bpp, 2 bytes per pixel in 16 bpp).  Every
 * check region includes a margin around what is drawn, so a write outside the
 * rectangle is caught as well as a wrong pixel inside it.
 *
 * Environment.  The card's own VBIOS (the ini runs video_bios = real) sets VBE
 * 0x101 (640x480x8) and later 0x111 (640x480x16); the pitch is taken from the
 * VBE mode info and must be 640 / 1280.  SR6 = 12h unlocks the extensions.
 * VRAM is reached through the VBE window at bank 0 (4F05h), so every case stays
 * in the first 64 KB.  The engine is programmed through 3CE/3CF only (MMIO is
 * not used: TRM 12961 "ordinary I/O can still be used").
 *
 * Engine phase.  GR0/GR1 are the colour-expansion bg/fg (TRM 7748-7773), but
 * TRM 6879/6914 ("all eight bits") and GRB[2] (TRM 11691-11692, "GR0 extended
 * from 4 to 8 bits") disagree on whether 8 bits need GRB[2] = 1.  GRB[2] is set
 * to 1 while the engine is programmed so both readings give 8-bit colours; it
 * also turns SR2 into a BitBLT byte write protect (TRM 14355-14358), so SR2 is
 * FFh (nothing protected) for the same span.  Both are restored, and GR0/GR1/
 * GR10/GR11 are zeroed (they are Set/Reset for CPU write mode 0), before any
 * VRAM is touched by the CPU again.
 *
 * GR33 is write-protected unless GR31[7] and CR5E[5] (TRM 8379-8380) / GRE[5]
 * or GR31[7] (TRM 11816-11819) / GR31[7] (TRM 8175).  gr33_w() sets all three
 * enables, so it writes under every reading; before that it loads GR30 = 0 and
 * ROP = 06h (D), so a blit autostarted by GR31[7] would rewrite D with itself.
 *
 * System-to-screen data (GR30[2] = 1) is written as dwords (TRM 8127-8132,
 * 14005-14006) to the A0000 window, a display memory address (TRM 8126-8127
 * "ignores the address", 8213-8215 "writes to the display memory address range
 * are sent to the BitBLT engine").  The Rev A primary path, the linear aperture
 * (GR31[6] = 0, TRM 8180-8182), needs flat/unreal addressing, which cannot be
 * done under JEMMEX V86 — that row is SILENT.  The dword stores are 66h-prefixed
 * by hand, so this file builds with the generic -0 rule as well as with -3.
 *
 * The DOS screen is graphics while the suite runs, so rows go to VGAREP.TXT
 * and port 0xE9 as they are produced and to the screen after mode 3 at the end.
 *
 *   tools/verify-vga.sh cl46blt          (both axes)
 *   tools/verify-vga.sh --ours cl46blt   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CL46BLT] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = "mov ax, 4F05h" "xor bx, bx" "int 10h" \
    parm [dx] value [ax] modify [bx cx dx si di];

static unsigned char g_mib[256];
extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = "push es" "mov ax, ds" "mov es, ax" \
    "mov ax, 4F01h" "int 10h" "pop es" parm [cx] [di] value [ax] \
    modify [bx cx dx si di];

/* One 32-bit store of g_v32 to A000:off (66h + mov ax,[g_v32] = mov eax;
 * 66h + mov es:[bx],ax = mov es:[bx],eax). */
unsigned long g_v32;
extern void a0_st32(unsigned int off);
#pragma aux a0_st32 = "push es" "mov ax, 0A000h" "mov es, ax" \
    "db 66h" "mov ax, word ptr g_v32" "db 66h" "mov es:[bx], ax" "pop es" \
    parm [bx] modify [ax];

/* ------------------------------------------------------------------ report */

static char line[128];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[6144];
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
static void dec(unsigned int v)
{
    char b[6]; int n = 0;
    do { b[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) emit(b[--n]);
}

/* -------------------------------------------------------------- registers */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }

/* ------------------------------------------------------------ framebuffer */

static unsigned int g_pitch;       /* bytes per scanline of the current mode */

static unsigned char fb_rd(unsigned int x, unsigned int y)
{ return *(unsigned char far *)MK_FP(0xA000, y * g_pitch + x); }
static void fb_wr(unsigned int x, unsigned int y, unsigned char v)
{ *(unsigned char far *)MK_FP(0xA000, y * g_pitch + x) = v; }
static void fb_wr_lin(unsigned int off, unsigned char v)
{ *(unsigned char far *)MK_FP(0xA000, off) = v; }

/* Destination prefill D(x,y): every 8th column holds the ROP probe values
 * (rows y%4 = 0,1 -> AA/55, 2,3 -> CC/33), the rest is a non-linear hash, so
 * misplaced, smeared or mirrored data shows up. */
static const unsigned char T4[4] = { 0xAA, 0x55, 0xCC, 0x33 };
static unsigned char dval(unsigned int x, unsigned int y)
{
    if (!(x & 7u)) return T4[y & 3u];
    return (unsigned char)(x * 37u + y * 101u + ((x ^ y) << 3) + 0x5Au);
}
static void prefill(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    unsigned int x, y;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++)
            fb_wr(x, y, dval(x, y));
}

/* Store area = scanline 0 (and 1 in 8 bpp), never inside a check region. */
#define ST_CPAT  0u     /* 8 bpp colour pattern, 64 B, 64-byte aligned (TRM 8077, 14253) */
#define ST_MPAT  64u    /* mono pattern, 8 B (TRM 8075, 14251) */
#define ST_BM    128u   /* mono bitmap for screen-source colour expansion */
#define ST16_BM  0u
#define SYS_PORT 0xFF00u  /* A0000 offset the system-source dwords are written to */

static unsigned char cpat(unsigned int k) { return (unsigned char)(k * 0x45u + 0x1Bu); }
static const unsigned char MP8[8] = { 0x80, 0x41, 0x23, 0x17, 0x0F, 0xF1, 0x3C, 0x06 };
static unsigned char bmb(unsigned int k)
{ return (unsigned char)((k * 0x5Bu + 0x2Du) ^ (k << 4) ^ (k >> 1)); }
static void store_init8(void)
{
    unsigned int k;
    for (k = 0; k < 64u; k++) fb_wr_lin(ST_CPAT + k, cpat(k));
    for (k = 0; k < 8u; k++) fb_wr_lin(ST_MPAT + k, MP8[k]);
    for (k = 0; k < 64u; k++) fb_wr_lin(ST_BM + k, bmb(k));
}

/* ------------------------------------------------------------ ROP (GR32)
 * Table 5.11 (TRM 8268-8354) = Table 9-10 (14045-14125) = truth table 9-11
 * (14132-14168), one of 16 two-operand functions (8258).  RC[t] is the GR32
 * code whose truth table is t, bit (s<<1 | d) of t = result for that pair:
 *   t=1 ~S.~D 90 · 2 ~S.D 50 · 3 ~S D0 · 4 S.~D 09 · 5 ~D 0B · 6 S^D 59 ·
 *   7 ~S+~D DA · 8 S.D 05 · 9 S=D 95 · A D 06 · B ~S+D D6 · C S 0D ·
 *   D S+~D AD · E S+D 6D · F 1 0E.  The same code is used with P in place of
 * S for pattern copies (8264-8266, 14039-14041). */
static const unsigned char RC[16] = {
    0x00, 0x90, 0x50, 0xD0, 0x09, 0x0B, 0x59, 0xDA,
    0x05, 0x95, 0x06, 0xD6, 0x0D, 0xAD, 0x6D, 0x0E };
static unsigned char rop2(unsigned int t, unsigned char s, unsigned char d)
{
    unsigned char r = 0;
    if (t & 1u) r |= (unsigned char)(~s & ~d);
    if (t & 2u) r |= (unsigned char)(~s & d);
    if (t & 4u) r |= (unsigned char)(s & ~d);
    if (t & 8u) r |= (unsigned char)(s & d);
    return r;
}
#define T_SRCCOPY 12u
#define T_XOR     6u

/* ---------------------------------------------------------------- judging */

typedef unsigned int (*wantfn)(unsigned int x, unsigned int y);

static unsigned int n_pass, n_fail, n_silent, n_tmo;
static unsigned int f_x, f_y, f_want;
static unsigned char f_got;
static unsigned int g_tmo_case;

static unsigned int scan(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h, wantfn f)
{
    unsigned int x, y, want, n = 0;
    unsigned char got;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) {
            want = f(x, y);
            got = fb_rd(x, y);
            if (got != (unsigned char)want) {
                if (!n) { f_x = x; f_y = y; f_got = got; f_want = want; }
                n++;
            }
        }
    return n;
}
static void tail(void)
{
    if (g_tmo_case) { say(" TMO"); n_tmo++; }
    emit('\n');
}
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w, unsigned int h, wantfn f)
{
    unsigned int n = scan(x0, y0, w, h, f);
    say(id);
    if (!n) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL x="); dec(f_x); say(" y="); dec(f_y);
        say(" got="); hex(f_got, 2); say(" want="); hex(f_want, 2);
        say(" nbad="); dec(n);
        n_fail++;
    }
    tail();
}
static void judge_st(const char *id, unsigned char got, unsigned char want, unsigned char mask)
{
    say(id);
    if ((got & mask) == (want & mask)) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL got="); hex(got, 2); say(" want="); hex(want, 2);
        say(" mask="); hex(mask, 2);
        n_fail++;
    }
    tail();
}
static void silent_head(const char *id) { say(id); say(" SILENT"); n_silent++; }

/* ------------------------------------------------------------ engine frame */

static unsigned char g_sr2, g_grb, g_gr33, g_gr2f;

/* GR31 (TRM 8227-8231, 13837-13848): START reads 1 until the BitBLT is
 * complete, STATUS is its read-only copy.  Bounded poll; on a timeout RESET
 * (GR31[2]) and back to 0, never leaving GR31 in reset or start. */
static void eng_reset(void) { gr_w(0x31, 0x04); gr_w(0x31, 0x00); }
static void wait_idle(void)
{
    unsigned int t = 0;
    for (;;) {
        if (!(gr_r(0x31) & 0x03u)) return;
        if (++t == 0u) break;
    }
    g_tmo_case = 1;
    eng_reset();
}

static void gr33_w(unsigned char v)
{
    unsigned char gre = gr_r(0x0E), cr5e = crtc_r(0x5E);
    unsigned int t;
    gr_w(0x30, 0x00);
    gr_w(0x32, 0x06);                       /* D: an autostart would change nothing */
    gr_w(0x0E, (unsigned char)(gre | 0x20));
    crtc_w(0x5E, (unsigned char)(cr5e | 0x20));
    gr_w(0x31, 0x80);
    gr_w(0x33, v);
    gr_w(0x31, 0x00);
    crtc_w(0x5E, cr5e);
    gr_w(0x0E, gre);
    for (t = 1; t && (gr_r(0x31) & 0x03u); t++) ;
    g_gr33 = v;
}

static void eng_on(void)
{
    g_sr2 = sr_r(0x02);
    g_grb = gr_r(0x0B);
    sr_w(0x02, 0xFF);
    gr_w(0x0B, (unsigned char)(g_grb | 0x04));
}
static void eng_off(void)
{
    gr_w(0x00, 0); gr_w(0x01, 0); gr_w(0x10, 0); gr_w(0x11, 0);
    gr_w(0x0B, g_grb);
    sr_w(0x02, g_sr2);
}

/* fg/bg: 8 bpp uses GR1/GR0, 16 bpp adds GR11/GR10 as high bytes (TRM
 * 7748-7768, Tables 9-12/9-13 14194-14219).  Written after GRB[2] = 1. */
static void colours(unsigned int fg, unsigned int bg)
{
    gr_w(0x01, (unsigned char)fg); gr_w(0x11, (unsigned char)(fg >> 8));
    gr_w(0x00, (unsigned char)bg); gr_w(0x10, (unsigned char)(bg >> 8));
}
static void key(unsigned int k)          /* GR34 low, GR35 high (TRM 8440-8451) */
{ gr_w(0x34, (unsigned char)k); gr_w(0x35, (unsigned char)(k >> 8)); }

static void cbegin(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    prefill(x0, y0, w, h);
    g_tmo_case = 0;
    g_gr2f = 0;
}
static void cend(void)
{
    wait_idle();
    if (g_gr33) gr33_w(0);
    gr_w(0x2F, 0);
    eng_off();
}

/* Width = bytes - 1 (TRM 7803-7809, 13741-13758), height = lines - 1
 * (7836-7842), pitches 13 bits (7869-7908), addresses 22 bits (7935-7976).
 * GR31[1] = 1 starts it (8227-8228, 13837-13841) — written last. */
static void blt(unsigned int wb, unsigned int h, unsigned int dp, unsigned int sp,
                unsigned long dst, unsigned long src, unsigned char mode, unsigned char rop)
{
    wb--; h--;
    gr_w(0x20, (unsigned char)wb); gr_w(0x21, (unsigned char)(wb >> 8));
    gr_w(0x22, (unsigned char)h);  gr_w(0x23, (unsigned char)(h >> 8));
    gr_w(0x24, (unsigned char)dp); gr_w(0x25, (unsigned char)(dp >> 8));
    gr_w(0x26, (unsigned char)sp); gr_w(0x27, (unsigned char)(sp >> 8));
    gr_w(0x28, (unsigned char)dst); gr_w(0x29, (unsigned char)(dst >> 8));
    gr_w(0x2A, (unsigned char)(dst >> 16));
    gr_w(0x2C, (unsigned char)src); gr_w(0x2D, (unsigned char)(src >> 8));
    gr_w(0x2E, (unsigned char)(src >> 16));
    gr_w(0x2F, g_gr2f);
    gr_w(0x30, mode);
    gr_w(0x32, rop);
    gr_w(0x31, 0x02);
}
static unsigned long LIN(unsigned int x, unsigned int y) { return (unsigned long)y * g_pitch + x; }

/* per-case parameters shared with the want functions */
static unsigned int g_x0, g_y0, g_w, g_h, g_t, g_voff, g_clip, g_mode;
static int g_ox, g_oy;
static unsigned int g_fg, g_bg, g_key;

static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }

/* =================================================================== 1
 * All 16 ROPs, screen-to-screen (TRM 8258-8354).  Cell t: 8x2 at x = 8t,
 * rows 6-7, source = same x at rows 4-5.  Column 0 of each cell holds S=CC /
 * D=AA and S=33 / D=55, i.e. the whole truth table.  Check rows 3-8, x 0-135.
 * GR30 = 00 (plain, increment, TRM 8133-8142).
 */
static unsigned int want_rop16(unsigned int x, unsigned int y)
{
    if (y < 6u || y > 7u || x >= 128u) return dval(x, y);
    return rop2(x >> 3, dval(x, y - 2u), dval(x, y));
}
static void case_rop16(void)
{
    unsigned int t;
    cbegin(0, 3, 136, 6);
    eng_on();
    for (t = 0; t < 16u; t++) {
        blt(8, 2, 640, 640, LIN(t * 8u, 6), LIN(t * 8u, 4), 0x00, RC[t]);
        wait_idle();
    }
    /* idle after completion: START/STATUS 0, buffered registers free (8218-8231) */
    judge_st("gr31_idle", gr_r(0x31), 0x00, 0x13);
    cend();
    judge("rop16_s2s", 0, 3, 136, 6, want_rop16);
}

/* =================================================================== 2
 * The 12 ROPs that use a source, as PATTERN ROPs (8 bpp colour pattern,
 * GR30 = 40h).  "Pattern fill cannot be used with ROPs that do not have a
 * source" (TRM 8069-8070, 14241-14242) — 00/0B/06/0E are not run.
 * Pattern (TRM 8077, 14253, 14264-14271): 64 bytes, scanline r at bytes
 * 8r..8r+7, pixel 0 at the destination start; vertical offset GR2C[2:0].
 * Cell i: 8x2 at x = 8i, rows 10-11, offset 0.  Check rows 9-12, x 0-99.
 */
static unsigned int g_pt[12];
static unsigned char cp_at(unsigned int x, unsigned int y)   /* x,y relative to the destination start */
{ return cpat(((g_voff + y) & 7u) * 8u + (x & 7u)); }
static unsigned int want_prop(unsigned int x, unsigned int y)
{
    if (y < 10u || y > 11u || x >= 96u) return dval(x, y);
    return rop2(g_pt[x >> 3], cp_at(x & 7u, y - 10u), dval(x, y));
}
static void case_pat_rop(void)
{
    unsigned int t, n = 0;
    for (t = 0; t < 16u; t++)
        if (t != 0u && t != 5u && t != 10u && t != 15u) g_pt[n++] = t;
    g_voff = 0;
    cbegin(0, 9, 100, 4);
    eng_on();
    for (t = 0; t < 12u; t++) {
        blt(8, 2, 640, 0, LIN(t * 8u, 10), ST_CPAT, 0x40, RC[g_pt[t]]);
        wait_idle();
    }
    cend();
    judge("rop12_pat", 0, 9, 100, 4, want_prop);
}

/* =================================================================== 3
 * Pattern placement, rows 14-25.  Rectangles 21x10 at x = 203 + 40k (not a
 * multiple of 8, so a screen-anchored pattern would show).
 *  - colour pattern, vertical offset GR2C[2:0] = 3 (TRM 7974-7976, 14266-14267)
 *  - mono pattern (GR30 = C0h): byte r = scanline r, MSB = leftmost (TRM 8075,
 *    8062-8063, 14251), 1 -> fg GR1, 0 -> bg GR0; offset 5
 *  - mono + transparency (C8h): 0 bits not written (TRM 8113-8116, 14223-14226)
 *  - GR2F[2:0] = n: first n pixels of every scanline not written, the pattern
 *    still anchored at the destination start (TRM 8023-8024, 14268-14271)
 *  - solid fill GR33[2] (C0h): foreground everywhere, "identical results as a
 *    color expanded, pattern-fill BitBLT with a pattern of all 1s" (TRM
 *    8395-8399, 14325-14331) — the mono pattern is not all ones, so obeying
 *    it would show
 *  - mono pattern with ROP 59h (P xor D)
 */
static unsigned int g_solid;
static unsigned int want_pat(unsigned int x, unsigned int y)
{
    unsigned int px, py, bit;
    unsigned char p;
    if (!in_rect(x, y)) return dval(x, y);
    px = x - g_x0; py = y - g_y0;
    if (px < g_clip) return dval(x, y);
    if (g_mode == 0x40u) p = cp_at(px, py);
    else {
        bit = (MP8[(g_voff + py) & 7u] >> (7u - (px & 7u))) & 1u;
        if (g_solid) bit = 1;                          /* solid fill */
        if (!bit && (g_mode & 0x08u)) return dval(x, y);
        p = (unsigned char)(bit ? g_fg : g_bg);
    }
    return rop2(g_t, p, dval(x, y));
}
static void pat_case(const char *id, unsigned int k, unsigned char mode, unsigned int voff,
                     unsigned int clip, unsigned char gr33, unsigned int t)
{
    g_x0 = 203u + 40u * k; g_y0 = 15; g_w = 21; g_h = 10;
    g_mode = mode; g_voff = voff; g_clip = clip; g_t = t;
    g_fg = 0x2B; g_bg = 0xD4; g_solid = (gr33 & 0x04u) != 0;
    cbegin(g_x0 - 3u, 14, 27, 12);
    eng_on();
    if (gr33) gr33_w(gr33);
    colours(g_fg, g_bg);
    g_gr2f = (unsigned char)clip;
    blt(g_w, g_h, 640, 0, LIN(g_x0, g_y0),
        (mode == 0x40u ? ST_CPAT : ST_MPAT) + voff, mode, RC[t]);
    cend();
    judge(id, g_x0 - 3u, 14, 27, 12, want_pat);
}
static void case_patterns(void)
{
    pat_case("pat_color_voff3",   0, 0x40, 3, 0, 0x00, T_SRCCOPY);
    pat_case("pat_mono_voff5",    1, 0xC0, 5, 0, 0x00, T_SRCCOPY);
    pat_case("pat_mono_tp",       2, 0xC8, 5, 0, 0x00, T_SRCCOPY);
    pat_case("pat_color_clip3",   3, 0x40, 0, 3, 0x00, T_SRCCOPY);
    pat_case("pat_mono_clip5",    4, 0xC0, 2, 5, 0x00, T_SRCCOPY);
    pat_case("pat_mono_xor",      5, 0xC0, 0, 0, 0x00, T_XOR);
    pat_case("solid_fill",        6, 0xC0, 0, 0, 0x04, T_SRCCOPY);
}

/* =================================================================== 4
 * Screen-source colour expansion (GR30[7] = 1, GR30[2] = 0), rows 27-34.
 * The mono bitmap is a linear string of bytes, source pitch ignored (TRM
 * 8063-8064, 13775-13777); W = 24 pixels = 3 whole bytes per scanline, so no
 * line-end rule is needed.  MSB of the first byte = first pixel (8062-8063).
 * Rectangles 24x6 at x = 8 + 32k, y = 28; fg 3E, bg 77.
 *  - opaque / transparent (8113-8118) / ROP 59h (all ROPs with a source, 8061)
 *  - GR2F[2:0] = 3: first 3 pixels not written, their bits still consumed
 *    (8023-8024 "prevent writing the first n pixels")
 *  - GR2F = 3 + GR33[3]: only BACKGROUND pixels clipped (8391-8393, 8026-8027)
 *  - GR33[1] + transparency: 1 not written, 0 -> fg (8401-8403; 14221-14222
 *    gives the same result with transparency)
 *  - GR33[1] opaque: SILENT — 8401-8403 limits the bit to "with transparency",
 *    14221-14222 swaps fg/bg in general.
 */
static unsigned int g_bgclip, g_inv;
static unsigned int bm_bit(unsigned int i, unsigned int l, unsigned int wpx)
{
    unsigned int b = l * wpx + i;
    return (bmb(b >> 3) >> (7u - (b & 7u))) & 1u;
}
static unsigned int want_cx(unsigned int x, unsigned int y)
{
    unsigned int px, bit;
    if (!in_rect(x, y)) return dval(x, y);
    px = x - g_x0;
    bit = bm_bit(px, y - g_y0, g_w);
    if (g_inv) {                                       /* transparent case only */
        if (bit) return dval(x, y);
        return rop2(g_t, (unsigned char)g_fg, dval(x, y));
    }
    if (px < g_clip && (!g_bgclip || !bit)) return dval(x, y);
    if (!bit && (g_mode & 0x08u)) return dval(x, y);
    return rop2(g_t, (unsigned char)(bit ? g_fg : g_bg), dval(x, y));
}
static void cx_run(unsigned int k, unsigned char mode, unsigned int t,
                   unsigned int clip, unsigned char gr33)
{
    g_x0 = 8u + 32u * k; g_y0 = 28; g_w = 24; g_h = 6;
    g_mode = mode; g_t = t; g_clip = clip;
    g_fg = 0x3E; g_bg = 0x77;
    g_bgclip = (gr33 & 0x08u) != 0; g_inv = (gr33 & 0x02u) != 0;
    cbegin(g_x0 - 3u, 27, 30, 8);
    eng_on();
    if (gr33) gr33_w(gr33);
    colours(g_fg, g_bg);
    g_gr2f = (unsigned char)clip;
    blt(g_w, g_h, 640, 0, LIN(g_x0, g_y0), ST_BM, mode, RC[t]);
    cend();
}
static void case_cx_screen(void)
{
    unsigned int x, y, swp = 0, keep = 0, bit;
    unsigned char got;

    cx_run(0, 0x80, T_SRCCOPY, 0, 0x00); judge("cx_s2s_opaque", g_x0 - 3u, 27, 30, 8, want_cx);
    cx_run(1, 0x88, T_SRCCOPY, 0, 0x00); judge("cx_s2s_tp", g_x0 - 3u, 27, 30, 8, want_cx);
    cx_run(2, 0x80, T_XOR, 0, 0x00);     judge("cx_s2s_xor", g_x0 - 3u, 27, 30, 8, want_cx);
    cx_run(3, 0x80, T_SRCCOPY, 3, 0x00); judge("cx_s2s_clip3", g_x0 - 3u, 27, 30, 8, want_cx);
    cx_run(4, 0x80, T_SRCCOPY, 3, 0x08); judge("cx_s2s_bgclip3", g_x0 - 3u, 27, 30, 8, want_cx);
    cx_run(5, 0x88, T_SRCCOPY, 0, 0x02); judge("cx_s2s_inv_tp", g_x0 - 3u, 27, 30, 8, want_cx);
    g_bgclip = g_inv = 0;

    cx_run(6, 0x80, T_SRCCOPY, 0, 0x02);
    for (y = 0; y < g_h; y++)
        for (x = 0; x < g_w; x++) {
            got = fb_rd(g_x0 + x, g_y0 + y);
            bit = bm_bit(x, y, g_w);
            if (got == (unsigned char)(bit ? g_fg : g_bg)) keep++;
            if (got == (unsigned char)(bit ? g_bg : g_fg)) swp++;
        }
    silent_head("cx_s2s_inv_opaque"); say(" plain="); dec(keep);
    say(" swapped="); dec(swp); say(" of=144"); tail();
}

/* =================================================================== 5
 * Screen-to-screen copies, rows 36-63.
 *  s2s_compact: the shape of Table 9-9 (TRM 13786-13829) — source rectangle
 *    24x6 at (8,40), pitch 640, copied to a COMPACT destination (pitch = width
 *    = 24) at linear row 37 x 300 (TRM 13744-13778).  Check row 36-38.
 *  overlap (TRM 8138-8142, 14285-14321): with GR30[0] = 1 the bytes are
 *    processed right-to-left, bottom-to-top from the highest address of each
 *    area, so a destination below/right of an overlapping source still gets
 *    the ORIGINAL source; increment is correct for destination above/left.
 *    W=12, H=6, rows 50-63, cases at x = 40c.
 */
#define CMP_D  (640u * 37u + 300u)
static unsigned int want_compact(unsigned int x, unsigned int y)
{
    unsigned int lin = y * 640u + x, k;
    if (lin < CMP_D || lin >= CMP_D + 144u) return dval(x, y);
    k = lin - CMP_D;
    return dval(8u + k % 24u, 40u + k / 24u);
}
static unsigned int want_copy(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dval(x, y);
    return dval((unsigned int)((int)x + g_ox), (unsigned int)((int)y + g_oy));
}
static void case_s2s(void)
{
    static const char *const ID[4] = { "ovl_inc_upleft", "ovl_dec_downright",
                                       "ovl_inc_left", "ovl_dec_right" };
    static const unsigned char X1[4] = { 8, 5, 8, 5 }, Y1[4] = { 54, 52, 54, 54 };
    static const unsigned char X2[4] = { 5, 8, 5, 8 }, Y2[4] = { 52, 54, 54, 54 };
    static const unsigned char DN[4] = { 0, 1, 0, 1 };
    unsigned int c, b, x1, y1, x2, y2;
    unsigned long s, d;
    const unsigned int W = 12, H = 6;

    cbegin(296, 36, 152, 3);
    prefill(8, 40, 24, 6);
    eng_on();
    blt(24, 6, 24, 640, CMP_D, LIN(8, 40), 0x00, RC[T_SRCCOPY]);
    cend();
    judge("s2s_compact", 296, 36, 152, 3, want_compact);

    for (c = 0; c < 4u; c++) {
        b = c * 40u;
        x1 = b + X1[c]; y1 = Y1[c]; x2 = b + X2[c]; y2 = Y2[c];
        s = LIN(x1, y1); d = LIN(x2, y2);
        if (DN[c]) { s += (H - 1u) * 640u + (W - 1u); d += (H - 1u) * 640u + (W - 1u); }
        cbegin(b, 50, 32, 14);
        eng_on();
        blt(W, H, 640, 640, d, s, (unsigned char)(DN[c] ? 0x01 : 0x00), RC[T_SRCCOPY]);
        cend();
        g_x0 = x2; g_y0 = y2; g_w = W; g_h = H;
        g_ox = (int)x1 - (int)x2; g_oy = (int)y1 - (int)y2;
        judge(ID[c], b, 50, 32, 14, want_copy);
    }
}

/* =================================================================== 6
 * Screen-to-screen colour-key transparency, 8 bpp (GR30 = 08h: transparency
 * without colour expansion).  "The pixel about to be written is compared to
 * … GR34-GR35.  If the pixel matches in all 8 or 16 bits, it is not written"
 * (TRM 8120-8123, 8440-8451, 14278-14283); 8 bpp: GR34 = GR35; SRCCOPY only.
 * Source 16x2 at (8,66) with the key 6Dh planted at every 3rd pixel, copied to
 * (8,70).  Check rows 65-72, x 4-27.
 */
static unsigned char sval8(unsigned int x, unsigned int y)
{
    if (y >= 66u && y <= 67u && x >= 8u && x < 24u && ((x - 8u + y) % 3u) == 0u) return 0x6D;
    return dval(x, y);
}
static unsigned int want_key8(unsigned int x, unsigned int y)
{
    unsigned char s;
    if (y >= 66u && y <= 67u) return sval8(x, y);
    if (!in_rect(x, y)) return dval(x, y);
    s = sval8(x, y - 4u);
    return s == 0x6Du ? dval(x, y) : s;
}
static void case_key8(void)
{
    unsigned int x, y;
    cbegin(4, 65, 24, 8);
    for (y = 66; y < 68u; y++)
        for (x = 8; x < 24u; x++) fb_wr(x, y, sval8(x, y));
    eng_on();
    key(0x6D6D);
    blt(16, 2, 640, 640, LIN(8, 70), LIN(8, 66), 0x08, RC[T_SRCCOPY]);
    cend();
    g_x0 = 8; g_y0 = 70; g_w = 16; g_h = 2;
    judge("key8_s2s", 4, 65, 24, 8, want_key8);
}

/* =================================================================== 7
 * GR31 / GR33 register behaviour.
 *  gr31_ro_bits: GR31[4] and [0] are read-only (TRM 8162, 8166, 8218-8231);
 *    writing 11h to an idle engine must read back 00h.
 *  gr33_wp: with GRE[5] = 0 and GR31[7] = 0 the GR33 write is discarded (TRM
 *    11816-11819; 8379-8380 protects in that state too).
 */
static void case_regs(void)
{
    unsigned char v, gre;
    g_tmo_case = 0;
    gr_w(0x31, 0x11);
    v = gr_r(0x31);
    gr_w(0x31, 0x00);
    judge_st("gr31_ro_bits", v, 0x00, 0xFF);

    gr33_w(0x00);
    gre = gr_r(0x0E);
    gr_w(0x0E, (unsigned char)(gre & ~0x20));
    gr_w(0x31, 0x00);
    gr_w(0x33, 0x04);
    v = gr_r(0x33);
    gr_w(0x0E, gre);
    gr33_w(0x00);
    judge_st("gr33_wp", v, 0x00, 0xFF);
}

/* ============================================================ system source
 * CPU -> screen through the A0000 window (see header).  Data = g_img, sent as
 * little-endian dwords in address order.
 *  - no colour expansion: each scanline is W bytes, then "up to three bytes of
 *    the last dword for each scanline is ignored" (TRM 8128-8129, 14008-14011):
 *    scanline l starts at byte 4*ceil(W/4)*l.
 *  - GR2F[6:5] = n: "the position of the first byte within the first dword of
 *    each destination scanline" (8013-8015, 14028-14031); "data is not written
 *    at the destination start address, but is instead clipped … the width value
 *    must be increased" (14032-14035): bytes [dst, dst+n) unchanged, byte k of
 *    the line's dwords (k >= n) -> dst+k.
 *  - colour expansion, GR33[0] = 0: the rest of the byte is discarded at the end
 *    of each scanline, the rest of the dword is used for the next one (8409-
 *    8410, 14012-14016).  Table 9-15 / Figure 9-19 (14373-14440): 150 pixels x
 *    25 scanlines, GR30 = 84h, GR32 = 0Dh, GR33 = 0, GR2F = 0, BG FFh, FG 00h;
 *    the 5th dword = byte0 pixels 128-135, byte1 136-143, byte2 144-149 + 2
 *    bits discarded, byte3 = pixels 0-7 of the next scanline; "Higher-numbered
 *    bits within each byte … further to the left" (14422).  Only the
 *    destination pitch differs (640, ours).
 */
static unsigned char g_img[480];
static unsigned char sysb(unsigned int k)
{ return (unsigned char)(k * 0x3Bu + 0x11u + (k >> 2) * 0x50u); }
static void img_fill(unsigned int n) { unsigned int k; for (k = 0; k < n; k++) g_img[k] = sysb(k); }
static void sys_send(unsigned int ndw)
{
    unsigned int i;
    for (i = 0; i < ndw; i++) {
        g_v32 = g_img[i * 4u] | ((unsigned long)g_img[i * 4u + 1u] << 8) |
                ((unsigned long)g_img[i * 4u + 2u] << 16) | ((unsigned long)g_img[i * 4u + 3u] << 24);
        a0_st32(SYS_PORT + ((i * 4u) & 0xFCu));
    }
}
static unsigned int g_stride, g_skip, g_cxsys;
static unsigned int want_sys(unsigned int x, unsigned int y)
{
    unsigned int px = x - g_x0, l = y - g_y0, bit;
    unsigned char c;
    if (!in_rect(x, y)) return dval(x, y);
    if (g_cxsys) {
        bit = (g_img[l * g_stride + (px >> 3)] >> (7u - (px & 7u))) & 1u;
        if (!bit && (g_mode & 0x08u)) return dval(x, y);
        return bit ? g_fg : g_bg;
    }
    if (px < g_skip) return dval(x, y);
    c = g_img[l * g_stride + px];
    if ((g_mode & 0x08u) && c == (unsigned char)g_key) return dval(x, y);
    return c;
}
/* geometry in g_x0.., g_img filled; returns after the data and the wait */
static unsigned char sys_run(unsigned char mode, unsigned int ndw, unsigned int skip)
{
    unsigned char st;
    cbegin(g_x0 - 4u, g_y0 - 1u, g_w + 8u, g_h + 2u);
    eng_on();
    colours(g_fg, g_bg);
    key(g_key | (g_key << 8));
    g_gr2f = (unsigned char)(skip << 5);
    blt(g_w, g_h, 640, 0, LIN(g_x0, g_y0), 0, mode, RC[T_SRCCOPY]);
    st = gr_r(0x31);
    sys_send(ndw);
    cend();
    return st;
}
static void case_sys(void)
{
    unsigned char st;
    unsigned int k, x, y, ra = 0, rb = 0, ia, ib;
    unsigned char got;

    g_fg = 0x3E; g_bg = 0x77; g_key = 0x6D; g_cxsys = 0; g_skip = 0;

    /* sys_copy_a0k: 13x3, 4 dwords per scanline.  Status right after START:
     * the BitBLT is in progress until its data arrives (8227-8231). */
    img_fill(48);
    g_x0 = 200; g_y0 = 75; g_w = 13; g_h = 3; g_mode = 0x04; g_stride = 16;
    st = sys_run(0x04, 12, 0);
    judge_st("sys_status_pending", st, 0x03, 0x03);
    judge("sys_copy_a0k", g_x0 - 4u, g_y0 - 1u, g_w + 8u, g_h + 2u, want_sys);

    /* sys_gr2f2_a0k: GR2F[6:5] = 2, width 10 + 2 = 12 bytes, 3 dwords/line;
     * destination register = visible start - 2. */
    img_fill(36);
    g_x0 = 228; g_w = 12; g_stride = 12; g_skip = 2;     /* bytes 228-229 stay */
    sys_run(0x04, 9, 2);
    judge("sys_gr2f2_a0k", g_x0 - 4u, g_y0 - 1u, g_w + 8u, g_h + 2u, want_sys);
    g_skip = 0;

    /* sys_key8_a0k: colour key on CPU data (GR30 = 0Ch), 13x2 */
    img_fill(32);
    for (k = 0; k < 32u; k += 3u) g_img[k] = 0x6D;
    g_x0 = 256; g_w = 13; g_h = 2; g_mode = 0x0C; g_stride = 16;
    sys_run(0x0C, 8, 0);
    judge("sys_key8_a0k", g_x0 - 4u, g_y0 - 1u, g_w + 8u, g_h + 2u, want_sys);

    /* sys_cx_fig919: Table 9-15 */
    img_fill(476);
    g_cxsys = 1; g_fg = 0x00; g_bg = 0xFF;
    g_x0 = 8; g_y0 = 75; g_w = 150; g_h = 25; g_mode = 0x84; g_stride = 19;
    sys_run(0x84, 119, 0);
    judge("sys_cx_fig919", g_x0 - 4u, g_y0 - 1u, g_w + 8u, g_h + 2u, want_sys);

    /* sys_cx_tp_a0k: transparent text, 40x3, 5 bytes per scanline */
    img_fill(16);
    g_fg = 0x3E; g_bg = 0x77;
    g_x0 = 296; g_w = 40; g_h = 3; g_mode = 0x8C; g_stride = 5;
    sys_run(0x8C, 4, 0);
    judge("sys_cx_tp_a0k", g_x0 - 4u, g_y0 - 1u, g_w + 8u, g_h + 2u, want_sys);

    /* sys_cx_dword — SILENT.  GR33[0] = 1: one dword per scanline (8405-8408,
     * 14017-14019), but the order of the four bytes inside it is not given
     * (8062-8063 says "first source byte", the only example is byte
     * granularity).  Count which reading each of the 60 pixels agrees with:
     * A = byte 0 first (address order), B = bit 31 first (byte 3 first). */
    img_fill(12);
    g_x0 = 352; g_w = 20; g_h = 3; g_mode = 0x84;
    cbegin(g_x0 - 4u, g_y0 - 1u, g_w + 8u, g_h + 2u);
    eng_on();
    gr33_w(0x01);
    colours(g_fg, g_bg);
    blt(g_w, g_h, 640, 0, LIN(g_x0, g_y0), 0, 0x84, RC[T_SRCCOPY]);
    sys_send(3);
    cend();
    for (y = 0; y < 3u; y++)
        for (x = 0; x < 20u; x++) {
            got = fb_rd(g_x0 + x, g_y0 + y);
            ia = (g_img[y * 4u + (x >> 3)] >> (7u - (x & 7u))) & 1u;
            ib = (g_img[y * 4u + 3u - (x >> 3)] >> (7u - (x & 7u))) & 1u;
            if (got == (unsigned char)(ia ? g_fg : g_bg)) ra++;
            if (got == (unsigned char)(ib ? g_fg : g_bg)) rb++;
        }
    silent_head("sys_cx_dword_order"); say(" byte0first="); dec(ra);
    say(" byte3first="); dec(rb); say(" of=60"); tail();

    /* gr31_reset: arm a 8x2 system-source BitBLT, give it one dword, then
     * GR31[2] = 1 and back to 0: GR31[1:0] clear (8224-8225, 13846-13848). */
    g_tmo_case = 0;
    eng_on();
    blt(8, 2, 640, 0, LIN(400, 75), 0, 0x04, RC[T_SRCCOPY]);
    g_v32 = 0; a0_st32(SYS_PORT);
    gr_w(0x31, 0x04);
    gr_w(0x31, 0x00);
    st = gr_r(0x31);
    wait_idle();
    gr_w(0x2F, 0);
    eng_off();
    judge_st("gr31_reset", st, 0x00, 0x07);

    silent_head("sys_lfb"); say(" not-run: Rev A path is the linear aperture (TRM 8180-8182),");
    say(" needs flat addressing, impossible under JEMMEX V86"); tail();
}

/* ================================================================ 16 bpp
 * VBE 0x111 (640x480x16), pitch 1280, rows 0-50.  GR30[5:4] = 01 (16 bpp)
 * everywhere, which also makes the depth of a non-expanded colour-key BitBLT
 * the same under any reading of what selects it.
 *  cx16_*: 24 pixels (48 bytes) x 6, fg = GR11:GR1 = 9A3Ch, bg = GR10:GR0 =
 *    5EC7h (TRM 7756-7768, Tables 9-12/9-13), low byte at the lower address.
 *  key16_s2s: "matches in all … 16 bits" (TRM 8122, 8447, 14280); GR34 low,
 *    GR35 high (8450-8451, 14281-14282).  Key 34ABh; source pixels cycle
 *    34ABh (match), 12ABh (low byte only), 3412h (high byte only), D(x,y):
 *    only the exact match may be left unwritten.
 */
static unsigned int sval16(unsigned int xb, unsigned int y)    /* pixel at byte xb (even) */
{
    if (y >= 4u && y <= 5u && xb >= 400u && xb < 432u) {
        switch (((xb - 400u) >> 1) & 3u) {
        case 0: return 0x34AB;
        case 1: return 0x12AB;
        case 2: return 0x3412;
        }
    }
    return dval(xb, y) | ((unsigned int)dval(xb + 1u, y) << 8);
}
static unsigned int want_key16(unsigned int x, unsigned int y)
{
    unsigned int s;
    if (y >= 4u && y <= 5u) {
        s = sval16(x & ~1u, y);
        return (x & 1u) ? s >> 8 : s & 0xFFu;
    }
    if (!in_rect(x, y)) return dval(x, y);
    s = sval16(x & ~1u, y - 4u);
    if (s == 0x34ABu) return dval(x, y);
    return (x & 1u) ? s >> 8 : s & 0xFFu;
}
static unsigned int want_cx16(unsigned int x, unsigned int y)
{
    unsigned int bit, c;
    if (!in_rect(x, y)) return dval(x, y);
    bit = bm_bit((x - g_x0) >> 1, y - g_y0, 24);
    if (!bit && (g_mode & 0x08u)) return dval(x, y);
    c = bit ? g_fg : g_bg;
    return ((x - g_x0) & 1u) ? c >> 8 : c & 0xFFu;
}
static void phase16(void)
{
    unsigned int x, y, k;

    for (k = 0; k < 64u; k++) fb_wr_lin(ST16_BM + k, bmb(k));
    g_fg = 0x9A3C; g_bg = 0x5EC7; g_t = T_SRCCOPY;

    for (k = 0; k < 2u; k++) {
        g_x0 = 32u + 96u * k; g_y0 = 4; g_w = 48; g_h = 6;
        g_mode = k ? 0x98 : 0x90;
        cbegin(g_x0 - 4u, 3, 56, 8);
        eng_on();
        colours(g_fg, g_bg);
        blt(48, 6, 1280, 0, LIN(g_x0, 4), ST16_BM, (unsigned char)g_mode, RC[T_SRCCOPY]);
        cend();
        judge(k ? "cx16_s2s_tp" : "cx16_s2s_opaque", g_x0 - 4u, 3, 56, 8, want_cx16);
    }

    cbegin(396, 3, 40, 8);
    for (y = 4; y < 6u; y++)
        for (x = 400; x < 432u; x += 2u) {
            k = sval16(x, y);
            fb_wr(x, y, (unsigned char)k); fb_wr(x + 1u, y, (unsigned char)(k >> 8));
        }
    eng_on();
    key(0x34AB);
    blt(32, 2, 1280, 1280, LIN(400, 8), LIN(400, 4), 0x18, RC[T_SRCCOPY]);
    cend();
    g_x0 = 400; g_y0 = 8; g_w = 32; g_h = 2;
    judge("key16_s2s", 396, 3, 40, 8, want_key16);
}

/* ================================================================== main */

static int set_mode(unsigned int mode, unsigned int pitch, unsigned int rows)
{
    unsigned int rc = vbe_set_mode(mode), mi;
    say(TAG); say("mode="); hex(mode, 4); say(" rc="); hex(rc, 4);
    if (rc != 0x004Fu) { say(" FAIL mode set\n"); n_fail++; return 0; }
    mi = vbe_mode_info(mode, g_mib);
    g_pitch = (unsigned int)g_mib[16] | ((unsigned int)g_mib[17] << 8);
    vbe_set_window(0);
    sr_w(0x06, 0x12);                                   /* unlock extensions */
    say(" pitch="); dec(g_pitch); say(" mi="); hex(mi, 4);
    say(" SR07="); hex(sr_r(0x07), 2); say(" SR02="); hex(sr_r(0x02), 2);
    say(" GR0B="); hex(gr_r(0x0B), 2); say(" GR0E="); hex(gr_r(0x0E), 2);
    say(" GR31="); hex(gr_r(0x31), 2); say(" GR33="); hex(gr_r(0x33), 2);
    emit('\n');
    if (g_pitch != pitch) { say(TAG); say("FAIL pitch, phase skipped\n"); n_fail++; return 0; }
    gr_w(0x31, 0x00);
    gr_w(0x2F, 0x00);
    gr33_w(0x00);
    prefill(0, 0, pitch, rows);
    return 1;
}

int main(void)
{
    unsigned int rc;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    if (set_mode(0x101, 640, 102)) {
        store_init8();
        case_rop16();
        case_pat_rop();
        case_patterns();
        case_cx_screen();
        case_s2s();
        case_key8();
        case_regs();
        case_sys();
    }
    if (set_mode(0x111, 1280, 51))
        phase16();

    gr_w(0x31, 0x00); gr_w(0x2F, 0x00); gr33_w(0x00);

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); say(" tmo="); dec(n_tmo); emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);

    int10_set_mode(0x03);
    for (rc = 0; rc < scr_n; rc++) {
        if (scr[rc] == '\n') dos_putch('\r');
        dos_putch(scr[rc]);
    }
    halt_guest();
    return 0;
}
