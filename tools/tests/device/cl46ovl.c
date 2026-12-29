/*
 * tools/tests/device/cl46ovl.c
 *
 * Cirrus Logic CL-GD5446 VIDEO WINDOW (overlay) conformance — suite 3 of the
 * Cirrus leg of the spec conformance track (docs/device/CONFORMANCE-GD5446.md
 * part C «비디오 창», rows C1-C92; its 요약 lists where the spec fixes pixels).
 *
 * The judge is the SPEC, read from the DISPLAYED picture.  Every expected
 * pixel is derived here from the CL-GD5446 Technical Reference Manual
 * (1996-11, docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt — "TRM NNNN" is a
 * line there).  The picture comes from the Unit Tester (READ_RECT, BGRX), so
 * the same binary judges both axes.  No emulator output is ever a reference.
 *
 * Row:  <case-id> PASS
 *       <case-id> FAIL x=<x> y=<y> got=BBGGRR want=BBGGRR nbad=<n>  (first bad)
 *       <case-id> FAIL <what> ...                     (property rows)
 *       <case-id> SILENT <observation>  — the spec does not fix the result
 * Colours are printed in the BGRX byte order the Unit Tester delivers.
 * Every judged rectangle carries a 2-pixel margin of graphics around the
 * window, so a window one pixel too big/small/shifted fails as well.
 *
 * Environment.  The card's own VBIOS (ini: video_bios = real) sets VBE 0x101
 * (640x480x8).  SR6 = 12h unlocks the extensions.  VRAM is written through
 * the banked A0000 window (AX=4F05h, granularity from AX=4F01h) — no linear
 * aperture, no unreal mode (JEMMEX V86).  Graphics = 8 bpp, so one dword of
 * graphics data is 4 pixels and R1SZ/R2SZ count 4-pixel units, R1Adjust/
 * R2Adjust single pixels (Equations 6-3/6-5 = 9-2/9-3, TRM 8678-8684,
 * 8728-8733, 14596-14602, 14613-14628).  YUV16/RGB16/AccuPak video over
 * 8-bit LUT graphics at 640x480 is a supported combination (Table 9-21,
 * TRM 14774-14791).
 *
 * Graphics colours never come from a formula: palette entries 1-4 (6-bit
 * values <= 10, R != B) are measured once as SWATCHES from the screen with
 * the window off, so the DAC's 6->8-bit expansion is not part of any verdict.
 * Every video colour used for geometry has G >= 80h, so it can never be taken
 * for a graphics pixel (all <= 2Bh).
 *
 * What is judged and how (the 5->8 / 6->8 expansion of RGB16 video is not
 * stated — TRM 13480-13582 give only the bit fields — so RGB16 rows compare
 * the TOP 5/6 bits of each gun, mask F8F8F8 / F8FCF8):
 *  - geometry: X = 4*R1SZ + R1Adjust, W = 4*R2SZ + R2Adjust, rows WVS..WVE
 *    inclusive (TRM 8848-8850, 8880-8882, 14568-14573), 10-bit WVS/WVE
 *    (CR39, TRM 8907-8917), R1SZ = 0 starts at the left edge (TRM 14608-14609);
 *    CR5D (TRM 9790-9806).  Video Buffer 1 address [21:2] (Table 9-17, TRM
 *    14680-14688) is the top-left pixel (Table 9-16, TRM 14553), pitch
 *    12-bit, low 3 bits 0 (Table 9-18, TRM 14690-14698).
 *  - formats (CR3E[3:1], TRM 9109-9125, Table 9-20 14744-14757): RGB 5:5:5
 *    [14:10]R [9:5]G [4:0]B (Figure 9-7, TRM 13502-13511), RGB 5:6:5
 *    [15:11]R [10:5]G [4:0]B (Figure 9-10, TRM 13575-13580), with R != B
 *    test pixels so an R/B swap is caught (catalogue C27/C28).
 *  - YUV 4:2:2, dword = U0 Y0 V0 Y1 from byte 0 (Figure 9-11, TRM
 *    13592-13597), excess-128 chroma (TRM 9111).  The TRM gives only the
 *    NAME "CCIR601" for the conversion (TRM 1440, 13584-13586): coefficients,
 *    offsets, rounding and clamping are spec-silent, so no absolute YUV
 *    colour is judged.  Judged are properties every CCIR-601 decoder has,
 *    whatever its output range or fixed-point form, for inputs chosen far
 *    from clipping and with the chroma constant along every source line (so
 *    the unstated chroma interpolation, TRM 13587-13588, cannot matter):
 *      a) Cb = Cr = 128 is achromatic: R = G = B (+-2), monotonic in Y;
 *      b) +Cr raises R most, +Cb raises B most, -Cr lowers R (the sign of each
 *         term of the 601 inverse matrix);
 *      c) the red excess from Cr-128 = d over the blue excess from Cb-128 = d
 *         is (2(1-Kr)) / (2(1-Kb)) = 1.402 / 1.772 = 0.791 with Kr = 0.299,
 *         Kb = 0.114 — the 601 luma weights.  Any output scaling (studio 219,
 *         full 255, Y gain 255/219) multiplies both by the same factor, so the
 *         ratio is fixed by "CCIR601" alone.  Accepted 0.70-0.88 (rounding
 *         at d = 64 moves it < 0.02).  Catalogue C22: Cr->R 309/256 instead
 *         of 409/256 gives 0.60.
 *    Equalities between two YUV pictures of the SAME input are exact (the
 *    hardware is a function), which is how byte order, the koumei regression
 *    window, brightness and the chroma key are judged.
 *  - brightness CR5B: Y' = min(255, Y + CR5B[4:0]) for YUV (TRM 9696-9702,
 *    14969-14972): the picture of (Y, adj) must equal the picture of
 *    (min(255, Y+adj), 0).
 *  - AccuPak (001, Figure 9-6 TRM 13469-13473, "Excess 128 Cr, Cb" TRM 9113):
 *    6-bit U = V = 32 (= 80h) and Y = 31 must come out bright (all guns
 *    >= C0h) in pixels 0..3 of the packet with Y0 in bits 16:12.  The 5/6->8
 *    expansion and chroma interpolation are silent; brightness is not.
 *  - zoom = 256/code, 0 = 1x (Equations 6-1/6-2, 9-5, TRM 8580-8597, 8628-8639,
 *    14864-14873).  X zoom always interpolates with five weights (TRM
 *    14875-14877) — the weights are silent, so a 2x row uses a FLAT source
 *    (a weighted average of equal pixels is that pixel) and leaves the two
 *    rightmost window columns unjudged; the top-left output pixel is source
 *    pixel 0 (TRM 14553).  Y zoom with line replication (CR3E[4] = 1,
 *    TRM 9089-9091, 14888-14889): the DDA phase is silent, so the row judges
 *    only what every phase gives — row 0 = source line 0, each next row the
 *    same or the next line, no line repeated more than ceil(zoom) times, the
 *    last row at line floor or ceil of (rows-1)/zoom.  The window height stays
 *    WVS..WVE (TRM 8638-8639).
 *  - occlusion (CR3E[7], TRM 9079-9082; line replication required, TRM
 *    14890-14891): colour key on the graphics stream, CR1D[5:3] = 000:
 *    ((pix ^ GRC) & ~GRD) == 0 -> video, else graphics (Table 9-22, TRM
 *    14904-14915; §8.22 11740-11745).  Chroma key on the video stream,
 *    CR1D[5] = 1: all three of Y/U/V inside [min,max] inclusive -> graphics
 *    (Table 9-23 14945-14959, TRM 14960-14964, CR1D[5] 12497-12500),
 *    compared before zoom (TRM 14934).
 *  - dbuf_11_blt: CR5E[5:4] = 11 + GR33[4] — each completed BitBLT switches the
 *    video display buffer (Table 9-19 14724-14725); first buffer unstated.
 *  - video double buffer CR5E[5:4] = 00 buffer 1 / 01 buffer 2 (TRM
 *    9836-9851, Table 9-19 14707-14713); buffer 2 address CR58[3:0]/CR5A/CR59
 *    (TRM 9589-9672) — picked with bits 9:2 = 0 so both readings of the CR59
 *    bit list (TRM 9638 vs 9655-9658) give the same address.
 *  - master enable CR3E[0] (TRM 9129-9134).
 *
 * Koumei (Win3.1 DCI54X6.DRV, Media Player AVI) programs exactly CR31=00
 * CR32=00 CR33=06 CR34=50 CR36=00 CR37=2C CR38=1B CR39=04 CR3A/3B/3C=00/00/03
 * CR3D=50 CR3E=11 (vga_render_gfx.c head comment) — row koumei_cr3e11 runs
 * that full 320x240 window at 0xC0000 and judges every pixel.
 *
 * The spec does NOT fix (rows SILENT): RGB16 low bits, absolute YUV colours,
 * X-zoom interpolated pixels, Y interpolation (CR3E[4] = 0) output.
 *
 *   tools/verify-vga.sh cl46ovl          (both axes)
 *   tools/verify-vga.sh --ours cl46ovl   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CL46OVL] "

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

extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = "push es" "mov ax, ds" "mov es, ax" \
    "mov ax, 4F01h" "int 10h" "pop es" parm [cx] [di] value [ax] \
    modify [bx cx dx si di];

#define SCR_W   640u
#define SCR_H   480u

/* VRAM map (bytes).  Framebuffer 0-4AFFFh.  Everything below 1 MB, so a
 * 4 KB-granular 8-bit bank reaches it. */
#define SRC0    0x60000UL       /* RGB16 sources, pitch 64 */
#define SRCY    0x62000UL       /* YUV 4:2:2 test lines 0-11, pitch 64 */
#define SRCK    0x63000UL       /* koumei reference patch, pitch 64 */
#define SRCZ    0x64000UL       /* zoom sources, pitch 64 */
#define SRCA    0x68000UL       /* AccuPak, pitch 64 */
#define SRCP    0x50000UL       /* pitch-bit-11 source, pitch 0x840 */
#define SRCB2   0x70000UL       /* video buffer 2 */
#define SRCKM   0xC0000UL       /* koumei window, pitch 640 */
#define SP      64u
#define PBIG    0x840u

/* ------------------------------------------------------------------ report */

static char line[200];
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
/* 0x00RRGGBB printed as BBGGRR (BGRX order) */
static void bgr(unsigned long c)
{
    hex(c & 0xFFUL, 2); hex((c >> 8) & 0xFFUL, 2); hex((c >> 16) & 0xFFUL, 2);
}

/* -------------------------------------------------------------- registers */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }

/* --------------------------------------------------------- VRAM (banked) */

static unsigned int win_shift = 12;     /* log2(granularity bytes) */
static unsigned int cur_win = 0xFFFFu;

static void vput(unsigned long lin, unsigned char v)
{
    unsigned int w = (unsigned int)(lin >> win_shift);
    if (w != cur_win) { vbe_set_window(w); cur_win = w; }
    *(unsigned char far *)MK_FP(0xA000,
        (unsigned int)(lin & ((1UL << win_shift) - 1UL))) = v;
}
static void put16(unsigned long base, unsigned int pitch, unsigned int sx,
                  unsigned int sy, unsigned int v)
{
    unsigned long a = base + (unsigned long)sy * pitch + (unsigned long)sx * 2u;
    vput(a, (unsigned char)v);
    vput(a + 1u, (unsigned char)(v >> 8));
}
static void put4(unsigned long a, unsigned char b0, unsigned char b1,
                 unsigned char b2, unsigned char b3)
{
    vput(a, b0); vput(a + 1u, b1); vput(a + 2u, b2); vput(a + 3u, b3);
}

/* ------------------------------------------------------------- graphics */

/* DAC entries (6-bit), all <= 10, R != B.  Measured as swatches. */
static const unsigned char pal6[5][3] = {
    { 0, 0, 0 }, { 8, 4, 2 }, { 2, 8, 6 }, { 4, 2, 9 }, { 10, 6, 3 }
};
static unsigned char pidx(unsigned int x, unsigned int y)
{
    return (unsigned char)(1u + ((x + y) & 3u));
}
static unsigned long sw[5];             /* swatch per palette entry */

/* --------------------------------------------------------- video window */

#define SKIP     0xFFFFFFFFUL           /* not judged */
#define C_BRIGHT 0xFE000001UL           /* every gun >= C0h */
#define C_GFX    0xFE000002UL           /* graphics shows here */

static unsigned int g_wx, g_wy, g_ww, g_wh;     /* window on screen */
static unsigned int g_sxoff;                    /* source pixel of window column 0 */
static unsigned int g_occl;                     /* 1 = colour key 8-bit */
static unsigned char g_ckey, g_cmask;
static unsigned long g_mask = 0xFFFFFFUL;
static unsigned long (*g_vexp)(unsigned int sx, unsigned int sy);

/* CR3E values used (TRM 9077-9134) */
#define E_YUV    0x11u      /* YUV 4:2:2, line replication, on (koumei) */
#define E_ACCU   0x13u
#define E_555    0x19u
#define E_565    0x1Bu
#define E_OCCL   0x80u

static void ovl_prog(unsigned char cr3e, unsigned int r1sz, unsigned int r1adj,
                     unsigned int r2sz, unsigned int r2adj, unsigned int sdsz,
                     unsigned int wvs, unsigned int wve, unsigned long addr,
                     unsigned int pitch, unsigned char hz, unsigned char vz)
{
    unsigned long a = addr >> 2;
    crtc_w(0x31, hz);                                   /* TRM 8564-8597 */
    crtc_w(0x32, vz);                                   /* TRM 8608-8645 */
    crtc_w(0x33, (unsigned char)r1sz);                  /* TRM 8655-8700 */
    crtc_w(0x34, (unsigned char)r2sz);                  /* TRM 8705-8750 */
    crtc_w(0x35, (unsigned char)sdsz);                  /* TRM 8754-8790 */
    crtc_w(0x36, (unsigned char)((((sdsz >> 8) & 3u) << 4)
                               | (((r2sz >> 8) & 3u) << 2) | ((r1sz >> 8) & 3u)));
    crtc_w(0x37, (unsigned char)wvs);                   /* TRM 8832-8857 */
    crtc_w(0x38, (unsigned char)wve);                   /* TRM 8863-8885 */
    crtc_w(0x39, (unsigned char)((((wve >> 8) & 3u) << 2) | ((wvs >> 8) & 3u)));
    crtc_w(0x3A, (unsigned char)a);                     /* [9:2]   */
    crtc_w(0x3B, (unsigned char)(a >> 8));              /* [17:10] */
    crtc_w(0x3C, (unsigned char)(((a >> 16) & 0x0FUL)   /* [21:18] */
                               | ((unsigned long)((pitch >> 11) & 1u) << 5)));
    crtc_w(0x3D, (unsigned char)(pitch >> 3));          /* [10:3]  */
    crtc_w(0x5D, (unsigned char)((r2adj << 4) | ((unsigned int)(addr & 3UL) << 2) | r1adj));
    crtc_w(0x3E, cr3e);
    g_wx = 4u * r1sz + r1adj;
    g_ww = 4u * r2sz + r2adj;
    g_wy = wvs;
    g_wh = wve - wvs + 1u;
    g_sxoff = 0;
}
static void ovl_off(void)
{
    crtc_w(0x3E, 0x00);
    g_ww = g_wh = 0; g_wx = g_wy = 2000;
}

/* RGB 5:6:5 with R = B (an R/B swap is invisible), G >= 80h: for geometry. */
static unsigned int sym_r(unsigned int sx, unsigned int sy, unsigned int k)
{ return (sx * 2u + sy * 5u + k) & 31u; }
static unsigned int sym_g(unsigned int sx, unsigned int sy, unsigned int k)
{ return 32u + ((sx * 3u + sy * 7u + k) & 31u); }
static unsigned int g_symk;
static unsigned int sym565(unsigned int sx, unsigned int sy, unsigned int k)
{
    unsigned int r = sym_r(sx, sy, k);
    return (r << 11) | (sym_g(sx, sy, k) << 5) | r;
}
static unsigned long x565(unsigned int v)
{
    return ((unsigned long)((v >> 11) << 3) << 16)
         | ((unsigned long)(((v >> 5) & 63u) << 2) << 8) | ((v & 31u) << 3);
}
static unsigned long x555(unsigned int v)
{
    return ((unsigned long)(((v >> 10) & 31u) << 3) << 16)
         | ((unsigned long)(((v >> 5) & 31u) << 3) << 8) | ((v & 31u) << 3);
}
static unsigned long e_sym(unsigned int sx, unsigned int sy)
{ return x565(sym565(sx, sy, g_symk)); }

static void fill_sym(unsigned long base, unsigned int pitch, unsigned int k)
{
    unsigned int sx, sy;
    for (sy = 0; sy < 8u; sy++)
        for (sx = 0; sx < 24u; sx++)
            put16(base, pitch, sx, sy, sym565(sx, sy, k));
}

/* R != B patterns.  (0,0) pure red, (1,0) pure blue, (15,7) white. */
static unsigned int asym(unsigned int sx, unsigned int sy, int is565)
{
    unsigned int r = (sx * 2u + sy) & 31u, b = (31u - sx - sy * 2u) & 31u, g;
    if (sx == 0u && sy == 0u) return is565 ? 0xF800u : 0x7C00u;
    if (sx == 1u && sy == 0u) return 0x001Fu;
    if (sx == 15u && sy == 7u) return is565 ? 0xFFFFu : 0x7FFFu;
    if (r == b) b = (b + 9u) & 31u;
    if (is565) { g = 32u + ((sx + sy * 3u) & 31u); return (r << 11) | (g << 5) | b; }
    g = 16u + ((sx + sy * 3u) & 15u);
    return (r << 10) | (g << 5) | b;                    /* bit 15 = 0 (TRM 13499-13500) */
}
static unsigned long e_a555(unsigned int sx, unsigned int sy) { return x555(asym(sx, sy, 0)); }
static unsigned long e_a565(unsigned int sx, unsigned int sy) { return x565(asym(sx, sy, 1)); }

/* -------------------------------------------------------------- capture */

static unsigned char g_px[1300];        /* one captured row, BGRX */
static unsigned int dims[6];
static unsigned int n_pass, n_fail, n_silent;

static int grab(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    ut_settle(4);
    if (!ut_capture(0x01, dims)) return 0;
    return ut_read_rect(w, h, (int)x0, (int)y0);
}
static void grab_row(unsigned int w) { ut_read_bytes(g_px, w * 4u); }
static unsigned long got(unsigned int i)
{
    return ((unsigned long)g_px[i * 4u + 2u] << 16)
         | ((unsigned long)g_px[i * 4u + 1u] << 8) | g_px[i * 4u];
}
static unsigned int gun(unsigned long c, unsigned int sh) { return (unsigned int)((c >> sh) & 0xFFUL); }
#define RR(c) gun(c, 16)
#define GG(c) gun(c, 8)
#define BB(c) gun(c, 0)

static unsigned long want(unsigned int x, unsigned int y)
{
    unsigned char gi = pidx(x, y);
    unsigned long v;
    if (x < g_wx || x >= g_wx + g_ww || y < g_wy || y >= g_wy + g_wh) return sw[gi];
    if (g_occl == 1u && ((gi ^ g_ckey) & (unsigned char)~g_cmask)) return sw[gi];
    v = g_vexp(x - g_wx + g_sxoff, y - g_wy);
    return v == C_GFX ? sw[gi] : v;
}
static int ok(unsigned long g, unsigned long w)
{
    if (w == SKIP) return 1;
    if (w == C_BRIGHT) return RR(g) >= 0xC0u && GG(g) >= 0xC0u && BB(g) >= 0xC0u;
    return (g & g_mask) == (w & g_mask);
}
static void fail_hdr(void) { say(" FAIL"); n_fail++; }
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w, unsigned int h)
{
    unsigned int x, y, n = 0, fx = 0, fy = 0;
    unsigned long g, wv, fg = 0, fw = 0;
    say(id);
    if (!grab(x0, y0, w, h)) { say(" FAIL capture\n"); n_fail++; return; }
    for (y = y0; y < y0 + h; y++) {
        grab_row(w);
        for (x = x0; x < x0 + w; x++) {
            g = got(x - x0); wv = want(x, y);
            if (!ok(g, wv)) {
                if (!n) { fx = x; fy = y; fg = g; fw = wv; }
                n++;
            }
        }
    }
    if (!n) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL x="); dec(fx); say(" y="); dec(fy);
        say(" got="); bgr(fg); say(" want=");
        if (fw == C_BRIGHT) say("BRIGHT"); else bgr(fw);
        say(" nbad="); dec(n);
        n_fail++;
    }
    if (g_mask != 0xFFFFFFUL) { say(" mask="); hex(g_mask, 6); }
    emit('\n');
}
static void silent_row(const char *id, const char *what,
                       unsigned int x0, unsigned int y0, unsigned int n)
{
    unsigned int i;
    say(id); say(" SILENT "); say(what);
    if (!grab(x0, y0, n, 1)) say(" capture-failed");
    else { grab_row(n); for (i = 0; i < n; i++) { emit(' '); bgr(got(i)); } }
    emit('\n');
    n_silent++;
}

/* Standard window: (200,40) 16x8, judged rectangle with a 2-pixel margin. */
#define WX 200u
#define WY 40u
#define WW 16u
#define WH 8u
#define RX (WX - 2u)
#define RY (WY - 2u)
#define RW (WW + 4u)
#define RH (WH + 4u)
#define R1 (WX / 4u)
#define R2 (WW / 4u)

static void model_reset(void)
{
    g_occl = 0; g_ckey = 0; g_cmask = 0; g_mask = 0xFFFFFFUL; g_sxoff = 0;
    g_symk = 0; g_vexp = e_sym;
}
/* RGB 5:6:5 1:1 window over a pitch-64 source: sdsz = W/2 (Eq. 9-4). */
static void std565(unsigned char cr3e, unsigned long addr)
{
    ovl_prog(cr3e, R1, 0, R2, 0, WW / 2u, WY, WY + WH - 1u, addr, SP, 0, 0);
}

/* ================================================================== cases */

/* 0. Window off: the graphics pattern is reproduced from the swatches. */
static void case_gfx(void)
{
    model_reset(); ovl_off();
    judge("gfx_ref", RX, RY, RW, RH);
}

/* 1. Geometry, RGB 5:6:5 R = B (TRM 14568-14632, CR5D 9790-9806). */
static void case_geom(void)
{
    model_reset(); g_mask = 0xF8FCF8UL;
    fill_sym(SRC0, SP, 0);

    std565(E_565, SRC0);
    judge("geom_base", RX, RY, RW, RH);

    ovl_prog(E_565, 75, 0, 3, 0, 6, 53, 57, SRC0, SP, 0, 0);       /* 300,53 12x5 */
    judge("geom_odd", 298, 51, 16, 9);

    ovl_prog(E_565, 0, 0, 4, 0, 8, 100, 107, SRC0, SP, 0, 0);      /* R1SZ = 0 */
    judge("geom_r1zero", 0, 98, 18, 12);

    /* WVS = 300 = 12Ch, WVE = 307 = 133h: CR39 = 05h (TRM 8907-8917) */
    ovl_prog(E_565, 100, 0, 4, 0, 8, 300, 307, SRC0, SP, 0, 0);
    judge("geom_v10", 398, 298, 20, 12);

    /* odd X: R1Adjust = 3 bytes = 3 pixels at 8 bpp (Eq. 6-3) */
    ovl_prog(E_565, R1, 3, R2, 0, 8, WY, WY + WH - 1u, SRC0, SP, 0, 0);
    judge("geom_r1adj3", RX + 3u, RY, RW, RH);

    /* width 17: R2Adjust = 1 (Eq. 6-5); sdsz = ceil(17/2) = 9 (Eq. 9-4, "rounded up") */
    ovl_prog(E_565, R1, 0, R2, 1, 9, WY, WY + WH - 1u, SRC0, SP, 0, 0);
    judge("geom_r2adj1", RX, RY, RW + 1u, RH);

    /* both: X 201, width 18 */
    ovl_prog(E_565, R1, 1, R2, 2, 9, WY, WY + WH - 1u, SRC0, SP, 0, 0);
    judge("geom_r12adj", RX + 1u, RY, RW + 2u, RH);

    /* Window Display Start Address [1:0] = CR5D[3:2] = 10b: 2 bytes = the
     * window starts at source pixel 1 (TRM 9798-9802, Table 9-17).  How the
     * source fetch (R2SDSZ) aligns to that start is not stated, so only the
     * left margin and window columns 0-11 are judged. */
    ovl_prog(E_565, R1, 0, R2, 0, 9, WY, WY + WH - 1u, SRC0 + 2UL, SP, 0, 0);
    g_sxoff = 1;
    judge("addr_lo2", RX, RY, 14, RH);
    g_sxoff = 0;

    /* pitch 840h needs bit 11 = CR3C[5] (Table 9-18 TRM 14690-14698;
     * ★TRM 8997 says CR3C[5] extends the offset "to 10 bits"). */
    fill_sym(SRCP, PBIG, 0);
    ovl_prog(E_565, R1, 0, R2, 0, 8, WY, WY + WH - 1u, SRCP, PBIG, 0, 0);
    judge("pitch_b11", RX, RY, RW, RH);

    /* master enable 0 -> no window (TRM 9129-9134) */
    std565(E_565, SRC0);
    ut_settle(2);
    crtc_w(0x3E, E_565 & ~1u);
    g_ww = 0;
    judge("enable_off", RX, RY, RW, RH);
    std565(E_565, SRC0);
    judge("enable_on", RX, RY, RW, RH);
    ovl_off();
}

/* 2. RGB formats with R != B (Figure 9-7 / 9-10). */
static void case_rgb(void)
{
    unsigned int sx, sy;
    model_reset();
    for (sy = 0; sy < 8u; sy++)
        for (sx = 0; sx < 16u; sx++) put16(SRC0, SP, sx, sy, asym(sx, sy, 0));
    std565(E_555, SRC0);
    g_vexp = e_a555; g_mask = 0xF8F8F8UL;
    judge("fmt_rgb555", RX, RY, RW, RH);
    silent_row("fmt_rgb555_lo", "red7C00,blue001F=", WX, WY, 2);
    silent_row("fmt_rgb555_white", "7FFF=", WX + 15u, WY + 7u, 1);

    for (sy = 0; sy < 8u; sy++)
        for (sx = 0; sx < 16u; sx++) put16(SRC0, SP, sx, sy, asym(sx, sy, 1));
    std565(E_565, SRC0);
    g_vexp = e_a565; g_mask = 0xF8FCF8UL;
    judge("fmt_rgb565", RX, RY, RW, RH);
    silent_row("fmt_rgb565_lo", "redF800,blue001F=", WX, WY, 2);
    silent_row("fmt_rgb565_white", "FFFF=", WX + 15u, WY + 7u, 1);
    ovl_off();
}

/* 3. AccuPak (001).  Lines 0-3: Y0-Y3 = 31, U = V = 32 (dword FFFFF820h).
 *    Lines 4-7: Y0 = Y1 = 31, Y2 = Y3 = 0 (003FF820h) — pixels 0,1 of each
 *    packet bright, 2,3 not judged (dark is indistinguishable from graphics).
 *    Video BPP 8: sdsz = 16/4 = 4 (Eq. 9-4). */
static unsigned long e_accu(unsigned int sx, unsigned int sy)
{
    if (sy < 4u || (sx & 3u) < 2u) return C_BRIGHT;
    return SKIP;
}
static void case_accupak(void)
{
    unsigned int sy, k;
    unsigned long a;
    model_reset();
    for (sy = 0; sy < 8u; sy++)
        for (k = 0; k < 4u; k++) {
            a = SRCA + (unsigned long)sy * SP + k * 4u;
            if (sy < 4u) put4(a, 0x20, 0xF8, 0xFF, 0xFF);
            else         put4(a, 0x20, 0xF8, 0x3F, 0x00);
        }
    ovl_prog(E_ACCU, R1, 0, R2, 0, 4, WY, WY + WH - 1u, SRCA, SP, 0, 0);
    g_vexp = e_accu;
    judge("fmt_accupak", RX, RY, RW, RH);
    silent_row("fmt_accupak_px", "Y31,Y31,Y0,Y0=", WX, WY + 4u, 4);
    ovl_off();
}

/* 4. YUV 4:2:2 — dword bytes U0 Y0 V0 Y1 (Figure 9-11).  Lines (pitch 64,
 *    16 pixels = 8 dwords each, chroma constant along each line):
 *      0 grey Y40  1 grey YC0  2 Y40/YC0 alternating  3 +Cb (U=C0) Y60
 *      4 +Cr (V=C0) Y60  5 grey Y60  6 grey ramp Y=10h+0Eh*px  7 -Cr (V=40)
 *      8-11 brightness: V=60, Y = 60, 70, F8, FF */
static const unsigned char yuvl[12][4] = {
    { 0x80, 0x40, 0x80, 0x40 }, { 0x80, 0xC0, 0x80, 0xC0 },
    { 0x80, 0x40, 0x80, 0xC0 }, { 0xC0, 0x60, 0x80, 0x60 },
    { 0x80, 0x60, 0xC0, 0x60 }, { 0x80, 0x60, 0x80, 0x60 },
    { 0x80, 0x00, 0x80, 0x00 }, { 0x80, 0x60, 0x40, 0x60 },
    { 0x80, 0x60, 0x60, 0x60 }, { 0x80, 0x70, 0x60, 0x70 },
    { 0x80, 0xF8, 0x60, 0xF8 }, { 0x80, 0xFF, 0x60, 0xFF }
};
static unsigned long yref[8 * 16];      /* window picture, YUV lines 0-7 */

static unsigned long e_yref(unsigned int sx, unsigned int sy) { return yref[sy * 16u + sx]; }

static void fill_yuv(void)
{
    unsigned int l, k;
    unsigned char y0, y1;
    for (l = 0; l < 12u; l++)
        for (k = 0; k < 8u; k++) {
            y0 = yuvl[l][1]; y1 = yuvl[l][3];
            if (l == 6u) {
                y0 = (unsigned char)(0x10u + (2u * k) * 0x0Eu);
                y1 = (unsigned char)(0x10u + (2u * k + 1u) * 0x0Eu);
            }
            put4(SRCY + (unsigned long)l * SP + k * 4u, yuvl[l][0], y0, yuvl[l][2], y1);
        }
}
static int absd(unsigned int a, unsigned int b) { return a > b ? (int)(a - b) : (int)(b - a); }
static void row_end(int bad)
{
    if (!bad) { say(" PASS"); n_pass++; }
    emit('\n');
}
static void case_yuv(void)
{
    unsigned int x, y, sx, sy, n, bad;
    unsigned long g, c0;
    unsigned int dR, dB;

    model_reset();
    fill_yuv();
    ovl_prog(E_YUV, R1, 0, R2, 0, 8, WY, WY + WH - 1u, SRCY, SP, 0, 0);

    /* one capture: margins judged here, window stored */
    say("yuv_window");
    if (!grab(RX, RY, RW, RH)) { say(" FAIL capture\n"); n_fail++; return; }
    n = 0;
    for (y = RY; y < RY + RH; y++) {
        grab_row(RW);
        for (x = RX; x < RX + RW; x++) {
            g = got(x - RX);
            if (x >= WX && x < WX + WW && y >= WY && y < WY + WH)
                yref[(y - WY) * 16u + (x - WX)] = g;
            else if (g != sw[pidx(x, y)]) {
                if (!n) { say(" FAIL x="); dec(x); say(" y="); dec(y);
                          say(" got="); bgr(g); say(" want="); bgr(sw[pidx(x, y)]); }
                n++;
            }
        }
    }
    if (n) { say(" nbad="); dec(n); n_fail++; }
    row_end(n != 0);

    /* lines with one Y and constant chroma are uniform */
    say("yuv_uniform"); bad = 0;
    for (sy = 0; sy < 8u && !bad; sy++) {
        if (sy == 2u || sy == 6u) continue;
        c0 = yref[sy * 16u];
        for (sx = 1; sx < 16u; sx++)
            if (yref[sy * 16u + sx] != c0) {
                fail_hdr(); say(" line="); dec(sy); say(" px="); dec(sx);
                say(" got="); bgr(yref[sy * 16u + sx]); say(" px0="); bgr(c0);
                bad = 1; break;
            }
    }
    row_end(bad);

    /* byte order: line 2 = 80 40 80 C0 -> Y0 = 40 (even px), Y1 = C0 (odd) */
    say("yuv_order_y0y1"); bad = 0;
    for (sx = 0; sx < 16u; sx++) {
        c0 = yref[((sx & 1u) ? 1u : 0u) * 16u + sx];
        if (yref[2u * 16u + sx] != c0) {
            fail_hdr(); say(" px="); dec(sx); say(" got="); bgr(yref[32u + sx]);
            say(" want="); bgr(c0); bad = 1; break;
        }
    }
    row_end(bad);

    /* a) Cb = Cr = 128 is grey */
    say("yuv_neutral_grey"); bad = 0;
    for (sy = 0; sy < 7u && !bad; sy++) {
        if (sy == 3u || sy == 4u) continue;
        for (sx = 0; sx < 16u; sx++) {
            g = yref[sy * 16u + sx];
            if (absd(RR(g), GG(g)) > 2 || absd(BB(g), GG(g)) > 2) {
                fail_hdr(); say(" line="); dec(sy); say(" px="); dec(sx);
                say(" got="); bgr(g); bad = 1; break;
            }
        }
    }
    row_end(bad);

    say("yuv_grey_monotonic"); bad = 0;
    for (sx = 1; sx < 16u; sx++)
        if (GG(yref[6u * 16u + sx]) <= GG(yref[6u * 16u + sx - 1u])) {
            fail_hdr(); say(" ramp px="); dec(sx); say(" G="); hex(GG(yref[96u + sx]), 2);
            say(" prev="); hex(GG(yref[96u + sx - 1u]), 2); bad = 1; break;
        }
    if (!bad && !(GG(yref[0]) < GG(yref[80]) && GG(yref[80]) < GG(yref[16]))) {
        fail_hdr(); say(" Y40/60/C0 G="); hex(GG(yref[0]), 2); emit('/');
        hex(GG(yref[80]), 2); emit('/'); hex(GG(yref[16]), 2); bad = 1;
    }
    row_end(bad);

    /* b) signs of the 601 inverse matrix, margin 32 (601: >= 93) */
    g = yref[4u * 16u];
    say("yuv_cr_plus_red");
    bad = !(RR(g) >= GG(g) + 32u && RR(g) >= BB(g) + 32u);
    if (bad) { fail_hdr(); say(" got="); bgr(g); }
    row_end(bad);
    g = yref[3u * 16u];
    say("yuv_cb_plus_blue");
    bad = !(BB(g) >= GG(g) + 32u && BB(g) >= RR(g) + 32u);
    if (bad) { fail_hdr(); say(" got="); bgr(g); }
    row_end(bad);
    g = yref[7u * 16u];
    say("yuv_cr_minus_cyan");
    bad = !(GG(g) >= RR(g) + 32u && BB(g) >= RR(g) + 32u);
    if (bad) { fail_hdr(); say(" got="); bgr(g); }
    row_end(bad);

    /* c) red excess (Cr-128 = 64) / blue excess (Cb-128 = 64) = 0.791 */
    dR = RR(yref[64]) > RR(yref[80]) ? RR(yref[64]) - RR(yref[80]) : 0u;
    dB = BB(yref[48]) > BB(yref[80]) ? BB(yref[48]) - BB(yref[80]) : 0u;
    say("yuv_ratio601 dR="); dec(dR); say(" dB="); dec(dB);
    if (dB) { say(" r*1000="); dec((unsigned int)((1000UL * dR) / dB)); }
    say(" want=791(700-880)");
    bad = !(dB >= 32u && 100UL * dR >= 70UL * dB && 100UL * dR <= 88UL * dB);
    if (bad) fail_hdr();
    row_end(bad);

    say("yuv_csc SILENT Y40,YC0,Y60,+Cb,+Cr,-Cr=");
    emit(' '); bgr(yref[0]); emit(' '); bgr(yref[16]); emit(' '); bgr(yref[80]);
    emit(' '); bgr(yref[48]); emit(' '); bgr(yref[64]); emit(' '); bgr(yref[112]);
    emit('\n'); n_silent++;
}

/* 5. Chroma key (CR1D[5] = 1): inside all three ranges -> graphics. */
static unsigned char g_ylo, g_yhi;
static unsigned long e_chroma(unsigned int sx, unsigned int sy)
{
    unsigned char yy, u = yuvl[sy][0], v = yuvl[sy][2];
    yy = (sx & 1u) ? yuvl[sy][3] : yuvl[sy][1];
    if (sy == 6u) yy = (unsigned char)(0x10u + sx * 0x0Eu);
    if (yy >= g_ylo && yy <= g_yhi && u >= 0x7Eu && u <= 0x82u && v >= 0x7Eu && v <= 0x82u)
        return C_GFX;
    return yref[sy * 16u + sx];
}
static void ck_regs(unsigned char ylo, unsigned char yhi)
{
    gr_w(0x0C, ylo); gr_w(0x0D, yhi);
    gr_w(0x1C, 0x7E); gr_w(0x1D, 0x82); gr_w(0x1E, 0x7E); gr_w(0x1F, 0x82);
    g_ylo = ylo; g_yhi = yhi;
}
static unsigned char cr1d0;
static void case_chroma(void)
{
    model_reset(); g_vexp = e_chroma;
    crtc_w(0x1D, (unsigned char)((cr1d0 & ~0x38u) | 0x20u));
    ck_regs(0x5E, 0x62);                /* line 5 (Y60 neutral) only */
    ovl_prog(E_YUV | E_OCCL, R1, 0, R2, 0, 8, WY, WY + WH - 1u, SRCY, SP, 0, 0);
    judge("chroma_y60", RX, RY, RW, RH);
    ck_regs(0x3E, 0x42);                /* line 0 and line 2 even pixels */
    judge("chroma_y40", RX, RY, RW, RH);
    ovl_off();
    crtc_w(0x1D, (unsigned char)(cr1d0 & ~0x38u));
}

/* 6. Brightness CR5B: picture(Y, adj) == picture(min(255, Y+adj), 0). */
static void case_bright(void)
{
    unsigned long bref[4];
    unsigned int i, l, bad;
    unsigned long g;
    static const unsigned char adj[2] = { 0x10, 0x1F };
    static const char *const nm[2] = { "bright_add10", "bright_sat1F" };
    static const unsigned char tl[2] = { 0, 2 };       /* test line -> ref line + 1 */

    model_reset();
    crtc_w(0x5B, 0x00);
    ovl_prog(E_YUV, R1, 0, R2, 0, 8, WY, WY + 3u, SRCY + 8UL * SP, SP, 0, 0);
    if (!grab(WX, WY, 1, 4)) { say("bright FAIL capture\n"); n_fail++; return; }
    for (l = 0; l < 4u; l++) { grab_row(1); bref[l] = got(0); }
    for (i = 0; i < 2u; i++) {
        crtc_w(0x5B, adj[i]);
        say(nm[i]);
        if (!grab(WX, WY + tl[i], WW, 1)) { say(" FAIL capture\n"); n_fail++; continue; }
        grab_row(WW);
        bad = 0;
        for (l = 0; l < WW; l++) {
            g = got(l);
            if (g != bref[tl[i] + 1u]) {
                fail_hdr(); say(" px="); dec(l); say(" got="); bgr(g);
                say(" want="); bgr(bref[tl[i] + 1u]); say(" adj0="); bgr(bref[tl[i]]);
                bad = 1; break;
            }
        }
        row_end(bad);
    }
    crtc_w(0x5B, 0x00);
    ovl_off();
}

/* 7. Colour key on the graphics stream, CR1D[5:3] = 000 (Table 9-22). */
static void case_ckey(void)
{
    model_reset(); g_mask = 0xF8FCF8UL;
    fill_sym(SRC0, SP, 0);
    crtc_w(0x1D, (unsigned char)(cr1d0 & ~0x38u));
    g_occl = 1;
    gr_w(0x0C, 0x02); gr_w(0x0D, 0x00); g_ckey = 0x02; g_cmask = 0x00;
    std565(E_565 | E_OCCL, SRC0);
    judge("ckey8", RX, RY, RW, RH);
    gr_w(0x0D, 0x01); g_cmask = 0x01;  /* entries 2 and 3 */
    judge("ckey8_mask01", RX, RY, RW, RH);
    gr_w(0x0C, 0x06); gr_w(0x0D, 0xFC); g_ckey = 0x06; g_cmask = 0xFC;   /* entry 2 */
    judge("ckey8_maskFC", RX, RY, RW, RH);
    ovl_off();
}

/* 8. Video double buffer CR5E[5:4] (Table 9-19). */
static unsigned char cr5e0;
static void case_dbuf(void)
{
    unsigned long b2 = SRCB2 >> 2;
    model_reset(); g_mask = 0xF8FCF8UL;
    fill_sym(SRC0, SP, 0);
    fill_sym(SRCB2, SP, 16);
    crtc_w(0x58, (unsigned char)((b2 >> 16) & 0x0FUL));   /* [21:18] */
    crtc_w(0x5A, (unsigned char)(b2 >> 8));               /* [17:10] */
    crtc_w(0x59, (unsigned char)b2);                      /* [9:2] = 0 */
    std565(E_565, SRC0);
    crtc_w(0x5E, (unsigned char)(cr5e0 & ~0x30u));
    judge("dbuf_00_buf1", RX, RY, RW, RH);
    crtc_w(0x5E, (unsigned char)((cr5e0 & ~0x30u) | 0x10u));
    g_symk = 16;
    judge("dbuf_01_buf2", RX, RY, RW, RH);
    crtc_w(0x5E, (unsigned char)(cr5e0 & ~0x30u));
    g_symk = 0;
    judge("dbuf_00_again", RX, RY, RW, RH);
    ovl_off();
}

/* 8b. CR5E[5:4] = 11: «Auto-switch buffer on BitBLT completion» with GR33[4] = 1
 *     (Table 9-19 14721-14725, 6.27 9853-9854): each BitBLT that completes
 *     switches the video display buffer.  Which one shows first is not stated
 *     — judged as «one of the two, then the other, then back».  The switch is a
 *     trigger latched at the top of the video window (14727-14729), so each
 *     capture waits frames (grab settles). */
static unsigned int dbuf_bad(unsigned int k)
{
    unsigned int x, y, n = 0;
    g_symk = k;
    if (!grab(RX, RY, RW, RH)) return 0xFFFFu;
    for (y = RY; y < RY + RH; y++) {
        grab_row(RW);
        for (x = RX; x < RX + RW; x++) if (!ok(got(x - RX), want(x, y))) n++;
    }
    return n;
}
static unsigned int dbuf_shown(void)
{
    if (!dbuf_bad(0)) return 1u;
    if (!dbuf_bad(16)) return 2u;
    return 0u;
}
static void ov_gr33_w(unsigned char v)
{
    unsigned char gre = gr_r(0x0E), cr5e = crtc_r(0x5E);
    gr_w(0x30, 0x00); gr_w(0x32, 0x06);
    gr_w(0x0E, (unsigned char)(gre | 0x20));
    crtc_w(0x5E, (unsigned char)(cr5e | 0x20));
    gr_w(0x31, 0x80); gr_w(0x33, v); gr_w(0x31, 0x00);
    crtc_w(0x5E, cr5e); gr_w(0x0E, gre);
}
/* a 2-byte screen-to-screen copy far from anything shown: 0xF8000 -> 0xF8040 */
static void ov_blt(void)
{
    unsigned int t;
    unsigned char grb = gr_r(0x0B);
    gr_w(0x0B, (unsigned char)(grb | 0x04));
    gr_w(0x20, 1); gr_w(0x21, 0); gr_w(0x22, 0); gr_w(0x23, 0);
    gr_w(0x24, 64); gr_w(0x25, 0); gr_w(0x26, 64); gr_w(0x27, 0);
    gr_w(0x28, 0x40); gr_w(0x29, 0x80); gr_w(0x2A, 0x0F);
    gr_w(0x2C, 0x00); gr_w(0x2D, 0x80); gr_w(0x2E, 0x0F);
    gr_w(0x2F, 0); gr_w(0x30, 0x00); gr_w(0x32, 0x0D);
    gr_w(0x31, 0x02);
    for (t = 1; t && (gr_r(0x31) & 0x03u); t++) ;
    gr_w(0x0B, grb);
}
static void case_dbuf_blt(void)
{
    unsigned long b2 = SRCB2 >> 2;
    unsigned int s0, s1, s2;
    model_reset(); g_mask = 0xF8FCF8UL;
    fill_sym(SRC0, SP, 0);
    fill_sym(SRCB2, SP, 16);
    crtc_w(0x58, (unsigned char)((b2 >> 16) & 0x0FUL));
    crtc_w(0x5A, (unsigned char)(b2 >> 8));
    crtc_w(0x59, (unsigned char)b2);
    std565(E_565, SRC0);
    ov_gr33_w(0x10);
    crtc_w(0x5E, (unsigned char)((cr5e0 & ~0x30u) | 0x30u));
    s0 = dbuf_shown();
    ov_blt(); s1 = dbuf_shown();
    ov_blt(); s2 = dbuf_shown();
    crtc_w(0x5E, (unsigned char)(cr5e0 & ~0x30u));
    ov_gr33_w(0x00);
    g_symk = 0;
    say("dbuf_11_blt");
    if ((s0 == 1u || s0 == 2u) && s1 == 3u - s0 && s2 == s0) { say(" PASS"); n_pass++; }
    else { say(" FAIL before="); dec(s0); say(" after1="); dec(s1); say(" after2="); dec(s2);
           say(" (1/2 = video buffer, 0 = neither; each BitBLT end switches, 14724-14725)"); n_fail++; }
    emit('\n');
    ovl_off();
}

/* 9. Zoom (Eq. 9-5). */
static unsigned long e_flat(unsigned int sx, unsigned int sy)
{
    (void)sy;
    if (sx >= 14u) return SKIP;          /* last two columns may blend with px 8 */
    return x565((0x1Cu << 11) | (0x30u << 5) | 0x1Cu);
}
/* Vertical replication: classify each window row as one source line. */
static void vzoom_row(const char *id, unsigned char code, unsigned int zmax,
                      unsigned int last_lo, unsigned int last_hi)
{
    unsigned int x, y, sx, l, map[8], run = 0, n = 0, bad = 0;
    unsigned long g;
    say(id);
    if (!grab(RX, RY, RW, RH)) { say(" FAIL capture\n"); n_fail++; return; }
    for (y = RY; y < RY + RH; y++) {
        grab_row(RW);
        for (x = RX; x < RX + RW; x++) {
            if (x >= WX && x < WX + WW && y >= WY && y < WY + WH) continue;
            if ((got(x - RX) & g_mask) != (sw[pidx(x, y)] & g_mask)) n++;
        }
        if (y < WY || y >= WY + WH) continue;
        map[y - WY] = 99;
        for (l = 0; l < 8u; l++) {
            for (sx = 0; sx < WW; sx++) {
                g = got(WX - RX + sx);
                if ((g & g_mask) != (x565(sym565(sx, l, 0)) & g_mask)) break;
            }
            if (sx == WW) { map[y - WY] = l; break; }
        }
    }
    say(" map=");
    for (y = 0; y < 8u; y++) { if (map[y] == 99u) emit('?'); else dec(map[y]); }
    say(" code="); hex(code, 2);
    if (n) { say(" margin-nbad="); dec(n); bad = 1; }
    if (map[0] != 0u) bad = 1;
    for (y = 1; y < 8u && !bad; y++) {
        if (map[y] == 99u || map[y] < map[y - 1] || map[y] > map[y - 1] + 1u) bad = 1;
        if (map[y] == map[y - 1]) { if (++run >= zmax) bad = 1; } else run = 0;
    }
    if (!bad && (map[7] < last_lo || map[7] > last_hi)) bad = 1;
    if (bad) fail_hdr();
    row_end(bad);
}
static void case_zoom(void)
{
    unsigned int sx, sy, v;
    model_reset(); g_mask = 0xF8FCF8UL;

    /* X 2x, CR31 = 80h: 16 output px from 8 source px (sdsz = 16/(2*2) = 4).
     * Source 0-7 = A, 8-15 = B: a window without zoom shows B on the right. */
    for (sy = 0; sy < 8u; sy++)
        for (sx = 0; sx < 16u; sx++) {
            v = sx < 8u ? ((0x1Cu << 11) | (0x30u << 5) | 0x1Cu)
                        : ((0x08u << 11) | (0x3Cu << 5) | 0x08u);
            put16(SRCZ, SP, sx, sy, v);
        }
    ovl_prog(E_565, R1, 0, R2, 0, 4, WY, WY + WH - 1u, SRCZ, SP, 0x80, 0);
    g_vexp = e_flat;
    judge("hzoom2_flat", RX, RY, RW, RH);

    /* ramp: R = B = 4*sx (5-bit), printed only (weights silent, TRM 14875-14877) */
    for (sx = 0; sx < 16u; sx++) put16(SRCZ, SP, sx, 0, ((sx * 2u) << 11) | (0x3Fu << 5) | (sx * 2u));
    silent_row("hzoom2_interp", "src R=B=10h*i out0-15=", WX, WY, 16);

    /* Y zoom, line replication (CR3E[4] = 1), 8 rows */
    fill_sym(SRC0, SP, 0);
    ovl_prog(E_565, R1, 0, R2, 0, 8, WY, WY + WH - 1u, SRC0, SP, 0, 0x80);
    vzoom_row("vzoom2_rep", 0x80, 2, 3, 4);
    ovl_prog(E_565, R1, 0, R2, 0, 8, WY, WY + WH - 1u, SRC0, SP, 0, 0x40);
    vzoom_row("vzoom4_rep", 0x40, 4, 1, 2);
    ovl_prog(E_565, R1, 0, R2, 0, 8, WY, WY + WH - 1u, SRC0, SP, 0, 0x00);
    vzoom_row("vzoom0_1x", 0x00, 1, 7, 7);

    /* Y interpolation (CR3E[4] = 0, needs 2x+, TRM 1444-1446): filter silent */
    ovl_prog(E_565 & ~0x10u, R1, 0, R2, 0, 8, WY, WY + WH - 1u, SRC0, SP, 0, 0x80);
    say("vzoom2_interp SILENT col0 rows0-7=");
    if (grab(WX, WY, 1, 8)) for (sy = 0; sy < 8u; sy++) { grab_row(1); emit(' '); bgr(got(0)); }
    emit('\n'); n_silent++;
    ovl_off();
}

/* 10. Koumei: the exact DCI54X6 register set, 320x240 YUV at 0xC0000. */
static const unsigned char kY[3] = { 0x30, 0x80, 0xD0 };
static const unsigned char kU[4] = { 0x80, 0x80, 0xB0, 0x60 };
static const unsigned char kV[4] = { 0x80, 0xB0, 0x80, 0x60 };
static unsigned long kref[4][3];
static void fill_k(unsigned long base, unsigned int pitch, unsigned int w, unsigned int h)
{
    unsigned int y, k;
    for (y = 0; y < h; y++)
        for (k = 0; k < w / 2u; k++)
            put4(base + (unsigned long)y * pitch + k * 4u, kU[y & 3u],
                 kY[(2u * k) % 3u], kV[y & 3u], kY[(2u * k + 1u) % 3u]);
}
static unsigned long e_k(unsigned int sx, unsigned int sy) { return kref[sy & 3u][sx % 3u]; }
static void case_koumei(void)
{
    unsigned int y, x;
    model_reset();
    fill_k(SRCK, SP, 16, 8);
    fill_k(SRCKM, 640, 320, 240);

    /* reference patch: a 16x8 window at (200,40) over the same pattern */
    ovl_prog(E_YUV, R1, 0, R2, 0, 8, WY, WY + WH - 1u, SRCK, SP, 0, 0);
    if (!grab(WX, WY, 3, 4)) { say("koumei FAIL capture\n"); n_fail++; return; }
    for (y = 0; y < 4u; y++) { grab_row(3); for (x = 0; x < 3u; x++) kref[y][x] = got(x); }
    g_vexp = e_k;
    judge("koumei_ref", RX, RY, RW, RH);

    /* CR31=00 CR32=00 CR33=06 CR34=50 CR35=A0 CR36=00 CR37=2C CR38=1B CR39=04
     * CR3A=00 CR3B=00 CR3C=03 CR3D=50 CR3E=11 (CR35 = 320/2 by Eq. 9-4) */
    ovl_prog(E_YUV, 6, 0, 0x50, 0, 0xA0, 44, 283, SRCKM, 640, 0, 0);
    say(TAG); say("koumei regs CR33-3E=");
    for (x = 0x33; x <= 0x3E; x++) { hex(crtc_r((unsigned char)x), 2); emit(' '); }
    emit('\n');
    judge("koumei_cr3e11", 22, 42, 324, 244);
    ovl_off();
}

/* ================================================================== main */

static unsigned char mi[256];
static unsigned char cr3f0, cr5b0, cr5d0, cr58_0, cr59_0, cr5a0, grc0, grd0;

static void finish(void)
{
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);
    int10_set_mode(0x03);
    {
        unsigned int i;
        for (i = 0; i < scr_n; i++) {
            if (scr[i] == '\n') dos_putch('\r');
            dos_putch(scr[i]);
        }
    }
    halt_guest();
}

int main(void)
{
    unsigned int rc, x, y, gran, i;
    unsigned long lin;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    if (!ut_arm()) { say(TAG); say("FAIL unittester absent\n"); finish(); return 1; }

    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu) {
        say(TAG); say("FAIL mode set 0101 rc="); hex(rc, 4); emit('\n');
        finish(); return 1;
    }
    gran = 64;
    if (vbe_mode_info(0x101, mi) == 0x004Fu && (mi[4] | (mi[5] << 8)) != 0)
        gran = mi[4] | (mi[5] << 8);
    for (win_shift = 10; (1u << (win_shift - 10)) < gran && win_shift < 16; win_shift++) ;
    ir_w(0x3C4, 0x06, 0x12);                            /* unlock extensions */

    cr1d0 = crtc_r(0x1D); cr3f0 = crtc_r(0x3F); cr5b0 = crtc_r(0x5B);
    cr5d0 = crtc_r(0x5D); cr5e0 = crtc_r(0x5E);
    cr58_0 = crtc_r(0x58); cr59_0 = crtc_r(0x59); cr5a0 = crtc_r(0x5A);
    grc0 = gr_r(0x0C); grd0 = gr_r(0x0D);

    /* window off, no decimation/YUV12 (CR3F[4] = 0, [3] must be 0: TRM 9182),
     * no brightness, buffer 1 displayed, colour key off */
    crtc_w(0x3E, 0x00);
    crtc_w(0x3F, 0x00);
    crtc_w(0x5B, 0x00);
    crtc_w(0x5E, (unsigned char)(cr5e0 & ~0x30u));
    crtc_w(0x1D, (unsigned char)(cr1d0 & ~0x38u));

    out_byte(0x3C6, 0xFF);
    out_byte(0x3C8, 0);
    for (i = 0; i < 5u; i++) {
        out_byte(0x3C9, pal6[i][0]); out_byte(0x3C9, pal6[i][1]); out_byte(0x3C9, pal6[i][2]);
    }
    lin = 0;
    for (y = 0; y < SCR_H; y++)
        for (x = 0; x < SCR_W; x++)
            vput(lin++, pidx(x, y));

    /* swatches: row 0, x = 0..3 hold entries 1..4 */
    if (grab(0, 0, 4, 1)) { grab_row(4); for (i = 0; i < 4u; i++) sw[i + 1u] = got(i); }
    say(TAG); say("mode=0101 gran="); dec(gran);
    say(" CR1D="); hex(cr1d0, 2); say(" CR5E="); hex(cr5e0, 2);
    say(" GRC="); hex(grc0, 2); say(" GRD="); hex(grd0, 2);
    say(" dims="); dec(dims[0]); emit('x'); dec(dims[1]);
    say(" sw="); for (i = 1; i <= 4u; i++) { emit(' '); bgr(sw[i]); }
    emit('\n');

    case_gfx();
    case_geom();
    case_rgb();
    case_accupak();
    case_yuv();
    case_chroma();
    case_bright();
    case_ckey();
    case_dbuf();
    case_dbuf_blt();
    case_zoom();
    case_koumei();

    crtc_w(0x3E, 0x00);
    crtc_w(0x1D, cr1d0); crtc_w(0x3F, cr3f0); crtc_w(0x5B, cr5b0);
    crtc_w(0x5D, cr5d0); crtc_w(0x5E, cr5e0);
    crtc_w(0x58, cr58_0); crtc_w(0x59, cr59_0); crtc_w(0x5A, cr5a0);
    gr_w(0x0C, grc0); gr_w(0x0D, grd0);

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); emit('\n');
    finish();
    return 0;
}
