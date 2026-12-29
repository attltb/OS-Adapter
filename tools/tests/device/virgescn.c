/*
 * tools/tests/device/virgescn.c
 *
 * ViRGE/DX SCAN-OUT BEHAVIOUR conformance — seventh suite of the spec
 * conformance track (docs/device/CONFORMANCE-VIRGE-DX.md 부 A §3 CR5D/CR16 ·
 * §5 AR/AFF · §8 hardware cursor · §9 CR67 · 요약 «상위 10 공백» 5, 7-10).
 * The readback suite (virgerb) proves these registers STORE; this one judges
 * what they do to the PICTURE and to the state the chip reports back.
 *
 * The judge is the SPEC — DB019-B (docs/ref/datasheets/S3-DB019-B-ViRGE-
 * 1996-08.txt, "spec NNNN" = a line there) as amended by the ViRGE/DX & GX
 * delta book (S3-ViRGE-DX-GX-1997-04-delta.txt, "delta NNNN"; the delta
 * wins).  Never an emulator.  Pixels come from the 86Box Unit Tester
 * (READ_RECT/CRC, BGRX), so the same binary judges both axes.
 *
 * Row:  <id> PASS
 *       <id> FAIL x=<x> y=<y> got=BBGGRR want=BBGGRR nbad=<n>    (picture rows)
 *       <id> FAIL <key=value ...>                                 (register rows)
 *       <id> SILENT <observation>  — the spec does not fix the result
 *
 * Expected colours are never assumed from a DAC conversion: every colour the
 * model needs is read back from a SWATCH of the same pixel value drawn in the
 * frame buffer (8-pixel blocks at y = 300).  Where the spec leaves a reading
 * open the model accepts each reading it allows:
 *   - «NOT Current Screen Pixel» (7312): the pixel value inverted (swatch of
 *     ~p — and the DAC entry of ~p is programmed as 63-v of p's, so a 6-bit
 *     output inversion is the same picture) or the 24-bit output inverted;
 *   - which byte(s) of the 3-deep colour stack a depth uses is not stated
 *     (10881-10884 «24 bits of true color»): the three bytes are always
 *     written equal, and in 8 bpp the value is a grey whose LUT entry expands
 *     to the same byte (0x28 = 6-bit 10, 0x14 = 6-bit 5 — exact under v<<2,
 *     bit replication and v*255/63), so «index through the LUT» and «direct
 *     colour» are the same picture.  In 16 bpp fg/bg are FF../00.. and the
 *     rows are judged on the top 5/6/5 bits (mask F8FCF8);
 *   - the bit order INSIDE a pattern word is not stated (7369-7370 only says
 *     «word interleaved»): every pattern word is 0000h or FFFFh, so only the
 *     word order (raster order, 4 words per 64-pixel row) is relied on.
 *
 * Cursor pattern: 1 KB at VRAM C0000h (CR4C/4D = 0300h, 1 KB units, 7371-7383 —
 * inside every disputed width of CR4C, 17864 / 10924 / 7375).  Row r, 16-pixel
 * group g holds code c = ((r>>3) + g) & 3 = AND<<1 | XOR, so every 16x8 block
 * exercises one line of the truth table (7308-7312) and the code changes on
 * every word and every 8 rows — position, offset and word order all show.
 * Screen under the cursor: 1-pixel stripes of two values A/B, so «current
 * screen pixel» is checked per pixel.
 *
 * Environment: VBE 0x101 (640x480x8) and 0x111 (640x480x16) through the
 * card's own VBIOS (video_bios = real), VRAM through the VBE window
 * (AX=4F05h) — the fixture runs under JEMMEX (V86), so no flat addressing.
 * Then INT 10h mode 12h (planar, VGA-compatible) and 13h.  Extensions
 * unlocked with CR38=48h CR39=A5h SR08=06h after every mode set.  At the end
 * INT 10h mode 3, the lock keys go back and the buffered rows are replayed.
 *
 * Rows for the CR5D / start-extension decode (spec lines as cited):
 *   cr5d_b2_3da    — 3DA b0 (DTM «not in the display mode», 7628-7632) with
 *                    CR5D b2 = SHB bit 8 (11305): a start past the horizontal
 *                    total takes the horizontal part away.  Judged only when b0
 *                    follows CR2/CR3 at all (the book ties DTM to «retrace»,
 *                    not to the blank registers — otherwise SILENT).  CR5D b3
 *                    is not judged (7th end bit 11307 vs +64 DCLKs 5680-5682).
 *   cr5d_b1_width  — mode 13h: displayed width = (CR1 | CR5D b1 << 8) + 1
 *                    characters (CR1 7993-8007, CR5D b1 11303, Table 14-1
 *                    5676-5677).
 *   cur_ext        — mode 03h: the text cursor CRE/CRF is extended by the same
 *                    CR69 b3-0 as the display start (CRE 8346-8347, CR69
 *                    11570-11580, Table 14-1 5692-5695; CR31 b5-4 «start
 *                    address … and cursor location» 10267-10268); CR32 b6 = 0
 *                    (10312-10321).  The 03h page is written beforehand
 *                    through the VBE 0x101 window.
 *
 *   tools/verify-vga.sh virgescn          (both axes)
 *   tools/verify-vga.sh --ours virgescn   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VIRGESCN] "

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

extern unsigned int vbe_mode_info(unsigned int mode, unsigned char __near *buf);
#pragma aux vbe_mode_info = "push es" "push ds" "pop es" "mov ax, 4F01h" \
    "int 10h" "pop es" parm [cx] [di] value [ax] modify [bx cx dx si di];

#define SCR_W   640u
#define SCR_H   480u
#define PAT     0xC0000UL       /* cursor pattern, VRAM byte offset */
#define PAT_SEG 0x300u          /* PAT / 1024 */
#define SW_Y    300u            /* swatch row */

/* ------------------------------------------------------------------ report */

static char line[320];             /* the cr67_01_sec observation row is ~230 chars */
static unsigned int line_n;
static unsigned int rep_h;
static char scr[8192];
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
static void kv(const char *k, unsigned long v, unsigned int d)
{ say(k); emit('='); hex(v, d); emit(' '); }
static void kd(const char *k, unsigned int v)
{ say(k); emit('='); dec(v); emit(' '); }
/* 0x00RRGGBB printed as BBGGRR (BGRX order) */
static void bgr(unsigned long c)
{
    hex(c & 0xFFUL, 2); hex((c >> 8) & 0xFFUL, 2); hex((c >> 16) & 0xFFUL, 2);
}

static unsigned int n_pass, n_fail, n_silent;
static void r_pass(const char *id) { say(id); say(" PASS\n"); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }      /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }
static void r_eq(const char *id, unsigned long got, unsigned long want, unsigned int d)
{
    if (got == want) { r_pass(id); return; }
    r_fail(id); kv("got", got, d); kv("want", want, d); emit('\n');
}

/* ------------------------------------------------------------ VGA / CRTC */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }

static void unlock(void) { crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06); }

static void wait_vr(void)
{
    unsigned int g = 0;
    while ((in_byte(0x3DA) & 0x08) && ++g) ;
    g = 0;
    while (!(in_byte(0x3DA) & 0x08) && ++g) ;
}

static void dac(unsigned char i, unsigned char r, unsigned char g, unsigned char b)
{ out_byte(0x3C8, i); out_byte(0x3C9, r); out_byte(0x3C9, g); out_byte(0x3C9, b); }

/* ------------------------------------------------- VRAM through the VBE window */

static unsigned int win_shift = 16;
static unsigned int cur_win = 0xFFFFu;
static unsigned int g_pitch = SCR_W;
static unsigned int g_gran;
static unsigned char mi[256];

static void vput(unsigned long lin, unsigned char v)
{
    unsigned int w = (unsigned int)(lin >> win_shift);
    if (w != cur_win) { vbe_set_window(w); cur_win = w; }
    *(unsigned char far *)MK_FP(0xA000,
        (unsigned int)(lin & ((1UL << win_shift) - 1UL))) = v;
}

static unsigned int vbe_mode(unsigned int mode, unsigned int bpp)
{
    unsigned int rc = vbe_set_mode(mode);
    if (rc != 0x004Fu) return rc;
    g_gran = 64; g_pitch = SCR_W * bpp;
    if (vbe_mode_info(mode, mi) == 0x004Fu) {
        if ((mi[4] | (mi[5] << 8)) != 0) g_gran = mi[4] | (mi[5] << 8);
        if ((mi[16] | (mi[17] << 8)) != 0) g_pitch = mi[16] | (mi[17] << 8);
    }
    for (win_shift = 10; (1u << (win_shift - 10)) < g_gran && win_shift < 16; win_shift++) ;
    cur_win = 0xFFFFu;
    unlock();
    return rc;
}

/* ------------------------------------------------------------------ MMIO */

unsigned long g_v32;
extern void mm_st(unsigned int off);
#pragma aux mm_st = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [bx] modify [ax];
static void w32(unsigned int off, unsigned long v) { g_v32 = v; mm_st(off); }

/* ------------------------------------------------------- the picture model */

static unsigned int g_bpp;              /* bytes per pixel: 1 or 2 */
static unsigned long g_mask = 0xFFFFFFUL;
/* pixel values: stripe A, stripe B, ~A, ~B, cursor fg byte, cursor bg byte, 0 */
static unsigned int pv[7];
#define R_A   0
#define R_B   1
#define R_NA  2
#define R_NB  3
#define R_FG  4
#define R_BG  5
#define R_K   6
static unsigned long ref[7];            /* captured colour of each swatch */

static int k_on, k_x11;                 /* cursor model */
static unsigned int k_x, k_y, k_ox, k_oy;
static unsigned int b_x0 = 1, b_x1 = 0; /* blanked pixel columns (empty if x0 > x1) */
static unsigned int b_y0 = 1, b_y1 = 0; /* blanked scan lines */

static unsigned int pcode(unsigned int px, unsigned int py)
{ return ((py >> 3) + (px >> 4)) & 3u; }

static void want(unsigned int x, unsigned int y, unsigned long *w1, unsigned long *w2)
{
    unsigned int s = x & 1u, px, py, c;
    unsigned long sc = ref[s ? R_B : R_A];
    *w1 = *w2 = sc;
    /* Table 4-6 (spec 2249-2255): BLANK active -> 0 output whatever the data */
    if ((x >= b_x0 && x <= b_x1) || (y >= b_y0 && y <= b_y1)) { *w1 = *w2 = 0; return; }
    if (!k_on || x < k_x || y < k_y) return;
    px = x - k_x + k_ox; py = y - k_y + k_oy;
    if (px >= 64u || py >= 64u) return;
    c = pcode(px, py);
    if (!k_x11) {                       /* MS-Windows column, 7309-7312 */
        if (c == 0) *w1 = *w2 = ref[R_BG];
        else if (c == 1) *w1 = *w2 = ref[R_FG];
        else if (c == 3) { *w1 = ref[s ? R_NB : R_NA]; *w2 = sc ^ 0xFFFFFFUL; }
    } else {                            /* X11 column, 7309-7312 */
        if (c == 2) *w1 = *w2 = ref[R_BG];
        else if (c == 3) *w1 = *w2 = ref[R_FG];
    }
}

/* ---------------------------------------------------------------- capture */

static unsigned char g_px[SCR_W * 4u];
static unsigned int dims[6];

static unsigned long gotpx(unsigned int i)
{
    return ((unsigned long)g_px[i * 4u + 2u] << 16)
         | ((unsigned long)g_px[i * 4u + 1u] << 8) | g_px[i * 4u];
}
static int cap(void)
{
    ut_settle(4);                       /* cursor position: once per frame (7364) */
    return ut_capture(0x01, dims);
}
static int rd_row(unsigned int x, unsigned int y, unsigned int w)
{
    if (!ut_read_rect(w, 1, (int)x, (int)y)) return 0;
    ut_read_bytes(g_px, w * 4u);
    return 1;
}

static unsigned int rc_n;
static unsigned int rc_v[6][4];
static void rc_clear(void) { rc_n = 0; }
static void rc_add(unsigned int x, unsigned int y, unsigned int w, unsigned int h)
{
    if (x >= SCR_W || y >= SCR_H || rc_n >= 6u) return;
    if (x + w > SCR_W) w = SCR_W - x;
    if (y + h > SCR_H) h = SCR_H - y;
    rc_v[rc_n][0] = x; rc_v[rc_n][1] = y; rc_v[rc_n][2] = w; rc_v[rc_n][3] = h;
    rc_n++;
}
/* Cursor box of the model with a 4-pixel / 2-line margin. */
static void rc_cursor(void)
{
    unsigned int x0 = k_x >= 4u ? k_x - 4u : 0, y0 = k_y >= 2u ? k_y - 2u : 0;
    rc_add(x0, y0, 72u, 68u);
}

/* Judge the rectangles against the model on one capture.  Returns 1 = pass. */
static int judge(const char *id)
{
    unsigned int r, x, y, i, n = 0, fx = 0, fy = 0;
    unsigned long g, w1, w2, fg = 0, fw = 0;
    say(id);
    if (!cap()) { say(" FAIL capture\n"); n_fail++; return 0; }
    for (r = 0; r < rc_n; r++)
        for (y = rc_v[r][1]; y < rc_v[r][1] + rc_v[r][3]; y++) {
            if (!rd_row(rc_v[r][0], y, rc_v[r][2])) { say(" FAIL read\n"); n_fail++; return 0; }
            for (i = 0; i < rc_v[r][2]; i++) {
                x = rc_v[r][0] + i;
                g = gotpx(i); want(x, y, &w1, &w2);
                if ((g & g_mask) != (w1 & g_mask) && (g & g_mask) != (w2 & g_mask)) {
                    if (!n) { fx = x; fy = y; fg = g; fw = w1; }
                    n++;
                }
            }
        }
    if (!n) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL x="); dec(fx); say(" y="); dec(fy);
        say(" got="); bgr(fg); say(" want="); bgr(fw);
        say(" nbad="); dec(n);
        n_fail++;
    }
    if (g_mask != 0xFFFFFFUL) { say(" mask="); hex(g_mask, 6); }
    emit('\n');
    return n == 0;
}
/* SILENT: n pixels of one row of a fresh capture. */
static void silent_px(const char *id, const char *what, unsigned int x, unsigned int y, unsigned int n)
{
    unsigned int i;
    r_silent(id); say(what);
    if (!cap() || !rd_row(x, y, n)) say(" capture-failed");
    else for (i = 0; i < n; i++) { emit(' '); bgr(gotpx(i)); }
    emit('\n');
}

/* --------------------------------------------------------- frame buffer */

static void put_px(unsigned int x, unsigned int y, unsigned int v)
{
    unsigned long a = (unsigned long)y * g_pitch + (unsigned long)x * g_bpp;
    vput(a, (unsigned char)v);
    if (g_bpp == 2u) vput(a + 1u, (unsigned char)(v >> 8));
}
static void fill(unsigned int y0, unsigned int y1)
{
    unsigned int x, y;
    for (y = y0; y < y1; y++)
        for (x = 0; x < SCR_W; x++)
            put_px(x, y, pv[(x & 1u) ? R_B : R_A]);
}
static void swatches(void)
{
    unsigned int k, x, y;
    for (k = 0; k < 7u; k++)
        for (y = SW_Y; y < SW_Y + 4u; y++)
            for (x = 0; x < 8u; x++) put_px(k * 8u + x, y, pv[k]);
}
static int read_refs(void)
{
    unsigned int k;
    if (!cap() || !rd_row(0, SW_Y + 1u, 56u)) return 0;
    for (k = 0; k < 7u; k++) ref[k] = gotpx(k * 8u + 4u);
    return 1;
}
/* 64x64x2 pattern, word interleaved AND/XOR (7369-7371), words 0000/FFFF */
static void pat_write(void)
{
    unsigned int r, g, c;
    unsigned long a;
    for (r = 0; r < 64u; r++)
        for (g = 0; g < 4u; g++) {
            c = pcode(g * 16u, r);
            a = PAT + (unsigned long)r * 16u + g * 4u;
            vput(a,      (unsigned char)((c & 2u) ? 0xFF : 0x00));
            vput(a + 1u, (unsigned char)((c & 2u) ? 0xFF : 0x00));
            vput(a + 2u, (unsigned char)((c & 1u) ? 0xFF : 0x00));
            vput(a + 3u, (unsigned char)((c & 1u) ? 0xFF : 0x00));
        }
}

/* ------------------------------------------------------- cursor registers */

static unsigned char c45o, c55o;

/* CR46/47 X, CR4E/4F offsets, CR49 then CR48 last — the position is
 * registered on the CR48 write (10864). */
static void hwc_pos(unsigned int x, unsigned int y, unsigned int ox, unsigned int oy)
{
    crtc_w(0x46, (unsigned char)((x >> 8) & 7u)); crtc_w(0x47, (unsigned char)x);
    crtc_w(0x4E, (unsigned char)ox); crtc_w(0x4F, (unsigned char)oy);
    crtc_w(0x49, (unsigned char)y); crtc_w(0x48, (unsigned char)((y >> 8) & 7u));
    k_x = x; k_y = y; k_ox = ox; k_oy = oy;
}
/* Stacks: reading CR45 resets the common pointer (7316-7318, 10881-10884). */
static void hwc_col(unsigned char fg, unsigned char bg)
{
    (void)crtc_r(0x45);
    crtc_w(0x4A, fg); crtc_w(0x4A, fg); crtc_w(0x4A, fg);
    (void)crtc_r(0x45);
    crtc_w(0x4B, bg); crtc_w(0x4B, bg); crtc_w(0x4B, bg);
}
static void hwc_mode(int on, int x11)
{
    crtc_w(0x55, (unsigned char)((c55o & ~0x10) | (x11 ? 0x10 : 0)));    /* 11130-11136 */
    crtc_w(0x45, (unsigned char)((c45o & ~0x11) | (on ? 0x01 : 0)));     /* 10808-10812 */
    k_on = on; k_x11 = x11;
}
static void hwc_base(void)
{
    crtc_w(0x4C, (unsigned char)(PAT_SEG >> 8)); crtc_w(0x4D, (unsigned char)PAT_SEG);
    hwc_col((unsigned char)pv[R_FG], (unsigned char)pv[R_BG]);
}

/* ================================================================== cases */

/* 1. Hardware cursor in VBE 0x101 (8 bpp). */
static void case_cursor8(void)
{
    hwc_base();

    /* CR45 b0 = 0: «disabled in any mode» (10810) */
    hwc_pos(200, 100, 0, 0); hwc_mode(0, 0);
    rc_clear(); rc_cursor(); judge("hwc_off");

    /* MS-Windows truth table (7308-7312), 64x64 at X,Y (7330-7333) */
    hwc_mode(1, 0);
    rc_clear(); rc_cursor(); judge("hwc_ms");

    /* X11 column (CR55 b4 = 1, 11130-11136, 7301-7312) */
    hwc_mode(1, 1);
    rc_clear(); rc_cursor(); judge("hwc_x11");
    hwc_mode(1, 0);

    /* odd position: per-pixel placement against the 1-pixel stripes */
    hwc_pos(333, 201, 0, 0);
    rc_clear(); rc_cursor(); judge("hwc_pos_odd");

    /* pattern offsets: the cursor shows pattern column OX.. / row OY.. at
     * X,Y — the right 64-OX columns and bottom 64-OY rows (7339-7344,
     * 10941-10944, 10965-10968) */
    hwc_pos(200, 100, 5, 3);
    rc_clear(); rc_cursor(); judge("hwc_offset_5_3");

    /* partial at the right edge (7333-7336): no wrap onto the left side */
    hwc_pos(600, 100, 0, 0);
    rc_clear(); rc_add(596, 98, 44, 68); rc_add(0, 98, 16, 68); judge("hwc_part_right");

    /* partial at the bottom edge (7333-7336): no wrap onto the top lines */
    hwc_pos(200, 440, 0, 0);
    rc_clear(); rc_add(196, 438, 72, 42); rc_add(196, 0, 72, 26); judge("hwc_part_bottom");

    /* Y beyond the displayed lines: «not visible; it is residing in the
     * off-screen area» (7337 — said for Y >= 768 at 1024x768) */
    hwc_pos(200, 480, 0, 0);
    rc_clear(); rc_add(196, 454, 72, 26); rc_add(196, 0, 72, 26); judge("hwc_offscreen_y");

    /* registration: CR46/47/49 written without CR48 must not move the
     * cursor (10864); the CR48 write then moves it */
    hwc_pos(200, 100, 0, 0);
    (void)cap();
    crtc_w(0x46, 0x01); crtc_w(0x47, 0x04);         /* X = 260 */
    crtc_w(0x49, 140);                              /* Y = 140, CR48 not written */
    rc_clear(); rc_add(196, 98, 132, 108); judge("hwc_reg_hold");
    crtc_w(0x48, 0x00);
    k_x = 260; k_y = 140;
    rc_clear(); rc_add(196, 98, 132, 108); judge("hwc_reg_cr48");

    /* stack pointer reset by a CR45 read (7316-7317, 10881-10884): fg[0] is
     * set to 99 (red), the pointer is reset, 28 is written once.  With the
     * reset all three bytes are 28 again; without it fg[0] stays 99 (seen
     * only by a depth that uses the low byte — the spec does not say which). */
    hwc_pos(200, 100, 0, 0);
    hwc_col((unsigned char)pv[R_FG], (unsigned char)pv[R_BG]);
    (void)crtc_r(0x45); crtc_w(0x4A, 0x99);
    (void)crtc_r(0x45); crtc_w(0x4A, (unsigned char)pv[R_FG]);
    rc_clear(); rc_cursor(); judge("hwc_stack_reset");
    hwc_col((unsigned char)pv[R_FG], (unsigned char)pv[R_BG]);

    /* CR45 b4 «right storage» (10816-10822): the 8 bpp layout («last 512
     * bytes in each 2-KByte line … bits 1-0 of CR4D must be 11b») does not
     * say how the 1 KB pattern maps onto those lines — observed only */
    crtc_w(0x4D, (unsigned char)(PAT_SEG | 3u));
    crtc_w(0x45, (unsigned char)((c45o & ~0x11) | 0x11));
    r_silent("hwc_1280"); say("b4=1 CR4D=03 row Y+4 x=X+0,8..56:");
    if (!cap() || !rd_row(200, 104, 64)) say(" capture-failed");
    else { unsigned int i; for (i = 0; i < 64u; i += 8u) { emit(' '); bgr(gotpx(i)); } }
    say(" (1 KB pattern -> 2 KB-line layout unstated)\n");
    crtc_w(0x4D, (unsigned char)PAT_SEG);
    hwc_mode(0, 0);
}

/* 2. Horizontal blank (CR2 / CR3 / CR5 b7 / CR5D b2-b3, 8023-8053,
 *    11305-11307).  Blank in the middle of the displayed line: with CR33 b5 =
 *    0 the BLANK time is CR2..CR3 (10356) and BLANK forces 0 output (Table
 *    4-6, 2249-2255).  Edges are not judged: a 4-character margin absorbs
 *    display skew (CR3 b6-5) and the BLANK delay (CR65 b4-3). */
static void set_hb(unsigned int shb, unsigned int ehb, unsigned char c3, unsigned char c5, unsigned char c5d)
{
    crtc_w(0x02, (unsigned char)shb);
    crtc_w(0x03, (unsigned char)((c3 & 0xE0) | (ehb & 0x1F)));
    crtc_w(0x05, (unsigned char)((c5 & 0x7F) | ((ehb & 0x20) ? 0x80 : 0)));
    crtc_w(0x5D, (unsigned char)((c5d & ~0x0C) | ((shb & 0x100) ? 0x04 : 0) | ((ehb & 0x40) ? 0x08 : 0)));
}
static void case_hblank(void)
{
    unsigned char c0 = crtc_r(0x00), c1 = crtc_r(0x01), c2 = crtc_r(0x02), c3 = crtc_r(0x03);
    unsigned char c5 = crtc_r(0x05), c5d = crtc_r(0x5D), c43 = crtc_r(0x43), c34 = crtc_r(0x34);
    unsigned int hde = c1 + 1u + ((c5d & 2u) ? 256u : 0u);     /* 7998-8007, 11303 */
    unsigned int ht = c0 + ((c5d & 1u) ? 256u : 0u) + 5u;      /* 7979-7989, 11301 */
    unsigned int ppc, ok;

    if ((c43 & 0x80) || hde < 60u || hde > 86u || (SCR_W % hde) || ht < 92u) {
        r_silent("hb_base"); kv("cr0", c0, 2); kv("cr1", c1, 2); kv("cr5d", c5d, 2); kv("cr43", c43, 2);
        say("(timing outside the case's geometry: hb rows not run)\n");
        return;
    }
    ppc = SCR_W / hde;
    /* CR3B «must lie in the horizontal blanking period» (10655) once CR34 b4
     * enables it — the moved blank would break that rule, so it is off */
    crtc_w(0x34, (unsigned char)(c34 & ~0x10));

    /* base: blank characters 20..39 (EHB 40: CR5 b7 = 1, CR5D b3 = 0) */
    set_hb(20, 40, c3, c5, c5d);
    b_x0 = 20u * ppc; b_x1 = 40u * ppc - 1u;
    rc_clear();
    rc_add(24u * ppc, 50, 12u * ppc, 2); rc_add(0, 50, 16u * ppc, 2);
    rc_add(44u * ppc, 50, (hde - 48u) * ppc, 2); rc_add(24u * ppc, 200, 12u * ppc, 2);
    ok = judge("hb_base");

    /* CR5D b2 = bit 8 of the start (11305, 8023-8024): start = 276 > the
     * horizontal total — BLANK never asserts inside the line */
    set_hb(276, 40, c3, c5, c5d);
    b_x0 = 1; b_x1 = 0;
    if (ok) { rc_clear(); rc_add(0, 50, (hde - 4u) * ppc, 2); rc_add(0, 200, (hde - 4u) * ppc, 2); judge("cr5d_b2_shb8"); }
    else silent_px("cr5d_b2_shb8", "(hb_base failed: blank not observable) chars 20,30:", 20u * ppc + 4u, 50, 1);

    /* CR5D b3: the register page calls it the 7th bit of the end (8049-8053,
     * 11307), Table 14-1 (5680-5681) says the blank «can be extended by 64
     * DCLKs».  As a 7th compare bit, every real-ROM mode (b3 = 0, e.g. 0101:
     * CR02=50h, end 22h, htotal 100) would blank past htotal over the left of
     * the screen, yet those modes display — SILENT, observation only. */
    set_hb(20, 90, c3, c5, c5d);
    silent_px("cr5d_b3_ehb6", "(7th end bit vs 64-DCLK extension, 8049 vs 5680) char 40:", 40u * ppc, 50, 1);

    b_x0 = 1; b_x1 = 0;
    crtc_w(0x02, c2); crtc_w(0x03, c3); crtc_w(0x05, c5); crtc_w(0x5D, c5d);
    crtc_w(0x34, c34);
}

/* 3. Vertical blank end CR16 compared on 8 bits (8557-8562 «least significant
 *    8 bits … maximum … 255»).  Start: CR15 + CR7 b3 + CR9 b5 + CR5E b2 = 99
 *    -> BLANK from line 100 (8533-8542).  Margins of >= 4 lines. */
static void case_vblank(void)
{
    unsigned char c7 = crtc_r(0x07), c9 = crtc_r(0x09), c15 = crtc_r(0x15), c16 = crtc_r(0x16);
    unsigned char c17 = crtc_r(0x17), c5e = crtc_r(0x5E), c12 = crtc_r(0x12);
    unsigned int vde = c12 + ((c7 & 0x02) ? 256u : 0u) + ((c7 & 0x40) ? 512u : 0u) + 1u;
    int ok;

    if ((c9 & 0x9F) || (c17 & 0x04) || vde < 300u) {
        r_silent("vb_base"); kv("cr9", c9, 2); kv("cr17", c17, 2); kv("vde", vde, 4);
        say("(scan line != picture row: vb rows not run)\n");
        return;
    }
    crtc_w(0x15, 99); crtc_w(0x07, (unsigned char)(c7 & ~0x08));
    crtc_w(0x09, (unsigned char)(c9 & ~0x20)); crtc_w(0x5E, (unsigned char)(c5e & ~0x04));

    /* base: end 116 (< 128: 7- and 8-bit compares agree) -> lines 100..115 */
    crtc_w(0x16, 116);
    b_y0 = 100; b_y1 = 115;
    rc_clear(); rc_add(0, 104, 320, 8); rc_add(0, 84, 320, 4); rc_add(0, 124, 320, 4);
    ok = judge("vb_base");
    /* the start edge: CR15 = (line at which BLANK becomes active) - 1, so line 99 is still picture and 100 is blank */
    if (ok) { rc_clear(); rc_add(0, 98, 320, 4); judge("vb_start_edge"); }

    /* end F4h: lines 100..243; a 7-bit compare (74h) would end at 116 */
    crtc_w(0x16, 0xF4);
    b_y0 = 100; b_y1 = 243;
    if (ok) {
        rc_clear(); rc_add(0, 130, 320, 8); rc_add(0, 228, 320, 4);
        rc_add(0, 84, 320, 4); rc_add(0, 256, 320, 4);
        judge("cr16_8bit");
    } else silent_px("cr16_8bit", "(vb_base failed: blank not observable) line 104,130:", 4, 104, 1);

    b_y0 = 1; b_y1 = 0;
    crtc_w(0x16, c16); crtc_w(0x15, c15); crtc_w(0x5E, c5e); crtc_w(0x09, c9); crtc_w(0x07, c7);
}

/* 3b. 3DA b0 «DTM — not in the display mode … horizontal or vertical retrace
 *     period» (7628-7632) against the horizontal blank start CR2 + CR5D b2
 *     (SHB bit 8, 11305; Table 14-1 5678-5679).  The share of 3DA reads with
 *     b0 = 1 is counted over whole frames (vertical-retrace edge to edge,
 *     interrupts off): d = v + (1 - v)·h, v = the vertical part, h = the
 *     blank's share of a line.  v is unknown, so only DIFFERENCES between
 *     settings are judged, scaled by the character counts they should be in:
 *       A 10..40   B 10..60   C 266..40 (266 > htotal — no horizontal part;
 *       without bit 8 the same as A).
 *     CR5D b3 stays 0 (every end < 64): the book gives it two readings (7th
 *     end bit 11307 vs «extended by 64 DCLKs» 5680-5682) — not judged here.
 *     Gate: B - A must show (b0 follows CR3 at all); the book names «retrace»,
 *     not the blank registers, so an axis whose b0 ignores CR2/CR3 is SILENT. */
static unsigned int dtm_frames(unsigned int frames)
{
    unsigned long t = 0, o = 0;
    unsigned int f = 0, g = 0;
    unsigned char v, prev;
    _disable();
    while ((in_byte(0x3DA) & 0x08) && ++g) ;
    g = 0;
    while (!(in_byte(0x3DA) & 0x08) && ++g) ;
    prev = 0x08;
    while (f < frames && t < 2000000UL) {
        v = in_byte(0x3DA);
        t++;
        if (v & 0x01) o++;
        if ((v & 0x08) && !prev) f++;
        prev = (unsigned char)(v & 0x08);
    }
    _enable();
    if (f < frames || t < 10000UL) return 0xFFFFu;
    return (unsigned int)((o * 100UL) / (t / 100UL));     /* 1/10000 */
}
static void case_hb3da(void)
{
    unsigned char c0 = crtc_r(0x00), c2 = crtc_r(0x02), c3 = crtc_r(0x03), c5 = crtc_r(0x05);
    unsigned char c5d = crtc_r(0x5D), c43 = crtc_r(0x43), c34 = crtc_r(0x34);
    unsigned int ht = c0 + ((c5d & 1u) ? 256u : 0u) + 5u;      /* 7979-7989, 11301 */
    unsigned int dA, dB, dC;
    long r;

    if ((c43 & 0x80) || ht < 92u || ht >= 266u) {
        r_silent("cr5d_b2_3da"); kv("cr0", c0, 2); kv("cr5d", c5d, 2); kv("cr43", c43, 2);
        say("(timing outside the case's geometry)\n");
        return;
    }
    crtc_w(0x34, (unsigned char)(c34 & ~0x10));     /* CR3B rule, see case_hblank */
    set_hb(10, 40, c3, c5, c5d);  dA = dtm_frames(4);
    set_hb(10, 60, c3, c5, c5d);  dB = dtm_frames(4);
    set_hb(266, 40, c3, c5, c5d); dC = dtm_frames(4);
    crtc_w(0x02, c2); crtc_w(0x03, c3); crtc_w(0x05, c5); crtc_w(0x5D, c5d);
    crtc_w(0x34, c34);

    say(TAG); say("dtm/10000 "); kd("A10_40", dA); kd("B10_60", dB); kd("C266_40", dC);
    kd("ht", ht); emit('\n');
    if (dA == 0xFFFFu || dB == 0xFFFFu || dC == 0xFFFFu) {
        r_silent("cr5d_b2_3da"); say("(no vertical retrace edges while polling)\n");
        return;
    }
    if (dB < dA + 200u) {
        r_silent("cr5d_b2_3da"); kd("A", dA); kd("B", dB);
        say("(b0 does not follow the blank end CR3: DTM-to-blank relation not observable)\n");
        return;
    }
    /* (A - C) / (B - A) · 20/30: 1 with bit 8, 0 without */
    r = ((long)dA - (long)dC) * 200L / (((long)dB - (long)dA) * 3L);
    if (r >= 60L && r <= 160L) r_pass("cr5d_b2_3da");
    else {
        r_fail("cr5d_b2_3da"); kd("A", dA); kd("B", dB); kd("C", dC);
        say("ratio%="); if (r < 0) { emit('-'); r = -r; } dec((unsigned int)(r > 9999L ? 9999L : r));
        say(" want=100 (0 = bit 8 ignored)\n");
    }
}

/* VBE 0x101: palette, stripes, swatches, cursor and blank cases. */
static void run_vbe8(void)
{
    unsigned int rc;
    unsigned char c66, c11, c33, c35;

    rc = vbe_mode(0x101, 1);
    if (rc != 0x004Fu) { r_silent("vbe_0101"); kv("rc", rc, 4); say("(8 bpp cases not run)\n"); return; }
    g_bpp = 1; g_mask = 0xFFFFFFUL;
    c66 = crtc_r(0x66);
    say(TAG); say("mode=0101 gran="); dec(g_gran); say(" pitch="); dec(g_pitch);
    kv(" cr66", c66, 2); kv("cr31", crtc_r(0x31), 2); kv("cr3a", crtc_r(0x3A), 2);
    kv("cr67", crtc_r(0x67), 2); kv("cr45", c45o, 2); kv("cr55", c55o, 2); emit('\n');
    /* 11424-11426: a VESA non-planar mode runs with ENBL ENH = 1 — the
     * cursor is enabled «in Enhanced mode» only (10812, 7322-7323) */
    crtc_w(0x66, (unsigned char)(c66 | 0x01));

    /* DAC (6-bit).  ~A / ~B are 63-v of A / B (see head). */
    out_byte(0x3C6, 0xFF);
    pv[R_A] = 0x21; pv[R_B] = 0x42; pv[R_NA] = 0xDE; pv[R_NB] = 0xBD;
    pv[R_FG] = 0x28; pv[R_BG] = 0x14; pv[R_K] = 0x00;
    dac(0x21, 12, 40, 20); dac(0xDE, 51, 23, 43);
    dac(0x42, 50, 8, 30);  dac(0xBD, 13, 55, 33);
    dac(0x28, 10, 10, 10); dac(0x14, 5, 5, 5);
    dac(0x00, 0, 0, 0);    dac(0x99, 63, 0, 0);
    fill(0, SCR_H);
    swatches();
    pat_write();
    if (!read_refs()) { r_fail("refs8"); say("capture\n"); crtc_w(0x66, c66); return; }
    say(TAG); say("ref8"); { unsigned int k; for (k = 0; k < 7u; k++) { emit(' '); bgr(ref[k]); } } emit('\n');

    case_cursor8();

    /* timing registers: CR11 b7 / CR35 b4-b5 locks off, CR33 b5 = 0 */
    c11 = crtc_r(0x11); c33 = crtc_r(0x33); c35 = crtc_r(0x35);
    crtc_w(0x11, (unsigned char)(c11 & 0x7F));
    crtc_w(0x35, (unsigned char)(c35 & ~0x30));
    crtc_w(0x33, (unsigned char)(c33 & ~0x20));
    case_hblank();
    case_vblank();
    case_hb3da();
    crtc_w(0x33, c33); crtc_w(0x35, c35); crtc_w(0x11, c11);
    crtc_w(0x66, c66);
}

/* 4. VBE 0x111 (16 bpp): the same pattern, MS and X11.  X is the screen
 *    pixel coordinate (10835-10838 — no depth rule is stated). */
static void run_vbe16(void)
{
    unsigned int rc;
    unsigned char c66;

    rc = vbe_mode(0x111, 2);
    if (rc != 0x004Fu) { r_silent("vbe_0111"); kv("rc", rc, 4); say("(16 bpp cases not run)\n"); return; }
    g_bpp = 2; g_mask = 0xF8FCF8UL;
    c66 = crtc_r(0x66);
    say(TAG); say("mode=0111 gran="); dec(g_gran); say(" pitch="); dec(g_pitch);
    kv(" cr66", c66, 2); kv("cr67", crtc_r(0x67), 2); emit('\n');
    crtc_w(0x66, (unsigned char)(c66 | 0x01));

    pv[R_A] = 0x4A69; pv[R_B] = 0x9CD3; pv[R_NA] = 0xB596; pv[R_NB] = 0x632C;
    pv[R_FG] = 0xFFFF; pv[R_BG] = 0x0000; pv[R_K] = 0x0000;
    fill(90, 176);
    swatches();
    pat_write();
    if (!read_refs()) { r_fail("refs16"); say("capture\n"); crtc_w(0x66, c66); return; }
    say(TAG); say("ref16"); { unsigned int k; for (k = 0; k < 7u; k++) { emit(' '); bgr(ref[k]); } } emit('\n');

    crtc_w(0x4C, (unsigned char)(PAT_SEG >> 8)); crtc_w(0x4D, (unsigned char)PAT_SEG);
    hwc_col(0xFF, 0x00);
    hwc_pos(201, 100, 0, 0);
    hwc_mode(1, 0);
    rc_clear(); rc_cursor(); judge("hwc16_ms");
    hwc_mode(1, 1);
    rc_clear(); rc_cursor(); judge("hwc16_x11");
    hwc_mode(0, 0);
    g_mask = 0xFFFFFFUL;
    crtc_w(0x66, c66);
}

/* 5. Mode 12h (VGA-compatible, planar). */
static unsigned char ar_rd(unsigned char idx)
{
    unsigned char v;
    (void)in_byte(0x3DA); out_byte(0x3C0, idx); v = in_byte(0x3C1); (void)in_byte(0x3DA);
    return v;
}
static void ar_wr(unsigned char idx, unsigned char v)
{ (void)in_byte(0x3DA); out_byte(0x3C0, idx); out_byte(0x3C0, v); (void)in_byte(0x3DA); }
static void pas_on(void) { (void)in_byte(0x3DA); out_byte(0x3C0, 0x20); (void)in_byte(0x3DA); }

/* Latch-loading reads must survive the optimiser: Watcom drops a discarded
 * `(void)*m` even through a volatile pointer. */
volatile unsigned char g_sink;

static void run_vga12(void)
{
    static const unsigned char la[4] = { 0x11, 0x5A, 0xC3, 0x7E };
    static const unsigned char lb[4] = { 0xE8, 0x07, 0x96, 0x3C };
    unsigned char c66, c31, c3a, s2, g1, g3, g4, g5, g8, v0, v1, w0, w1, r0, r1, e, o14, nv, r, s0, s3;
    unsigned char got[4];
    unsigned long crc0 = 0, crc1 = 1;
    unsigned int p, bad;
    volatile unsigned char far *m;

    int10_set_mode(0x12);
    unlock();
    c66 = crtc_r(0x66); c31 = crtc_r(0x31); c3a = crtc_r(0x3A);
    say(TAG); say("mode=12 "); kv("cr66", c66, 2); kv("cr31", c31, 2); kv("cr3a", c3a, 2); emit('\n');

    /* «The hardware cursor is disabled when a VGA-compatible mode is in use»
     * (7322) / «enabled in Enhanced mode» (10812).  ENBL ENH = 0 is the VGA
     * planar setting (11424-11425).  The pattern written in VBE mode is still
     * at C0000h (beyond the 256 KB mode 12h clears) and is not transparent. */
    if (c66 & 0x01) crtc_w(0x66, (unsigned char)(c66 & ~0x01));
    if ((c31 & 0x08) || (c3a & 0x10)) {
        r_silent("hwc_vga_mode"); say("(CR31 b3 / CR3A b4 set by the BIOS in mode 12h: not a VGA-compatible mapping)\n");
    } else {
        dac(0x28, 10, 10, 10); dac(0x14, 5, 5, 5);
        crtc_w(0x4C, (unsigned char)(PAT_SEG >> 8)); crtc_w(0x4D, (unsigned char)PAT_SEG);
        hwc_col(0x28, 0x14);
        hwc_pos(200, 100, 0, 0);
        hwc_mode(0, 0);
        if (cap()) (void)ut_crc(72, 68, 196, 98, &crc0);
        hwc_mode(1, 0);
        if (cap()) (void)ut_crc(72, 68, 196, 98, &crc1);
        hwc_mode(0, 0);
        if (crc0 == crc1) r_pass("hwc_vga_mode");
        else { r_fail("hwc_vga_mode"); kv("crc_off", crc0, 8); kv("crc_on", crc1, 8); say("(cursor drawn in mode 12h)\n"); }
    }
    crtc_w(0x66, c66);

    /* CR22 (8678-8690): the CPU latch byte of plane GR4[1:0].  Write mode 0,
     * map mask per plane, then one read loads the four latches. */
    s2 = sr_r(0x02); g1 = gr_r(0x01); g3 = gr_r(0x03); g4 = gr_r(0x04); g5 = gr_r(0x05); g8 = gr_r(0x08);
    gr_w(0x05, (unsigned char)(g5 & ~0x0B)); gr_w(0x01, 0); gr_w(0x03, 0); gr_w(0x08, 0xFF);
    for (p = 0; p < 4u; p++) {
        sr_w(0x02, (unsigned char)(1u << p));
        *(unsigned char far *)MK_FP(0xA000, 0x0100) = la[p];
        *(unsigned char far *)MK_FP(0xA000, 0x0200) = lb[p];
    }
    sr_w(0x02, 0x0F);
    m = (volatile unsigned char far *)MK_FP(0xA000, 0x0100); g_sink = *m;
    for (p = 0; p < 4u; p++) { gr_w(0x04, (unsigned char)p); got[p] = crtc_r(0x22); }
    for (bad = 0; bad < 4u && got[bad] == la[bad]; bad++) ;
    if (bad == 4u) r_pass("cr22_latch_a");
    else { r_fail("cr22_latch_a"); kv("plane", bad, 1); kv("got", got[bad], 2); kv("want", la[bad], 2); emit('\n'); }
    m = (volatile unsigned char far *)MK_FP(0xA000, 0x0200); g_sink = *m;
    for (p = 0; p < 4u; p++) { gr_w(0x04, (unsigned char)p); got[p] = crtc_r(0x22); }
    for (bad = 0; bad < 4u && got[bad] == lb[bad]; bad++) ;
    if (bad == 4u) r_pass("cr22_latch_b");
    else { r_fail("cr22_latch_b"); kv("plane", bad, 1); kv("got", got[bad], 2); kv("want", lb[bad], 2); emit('\n'); }
    for (p = 0; p < 4u; p++) {
        sr_w(0x02, (unsigned char)(1u << p));
        *(unsigned char far *)MK_FP(0xA000, 0x0100) = 0;
        *(unsigned char far *)MK_FP(0xA000, 0x0200) = 0;
    }
    sr_w(0x02, s2); gr_w(0x01, g1); gr_w(0x03, g3); gr_w(0x04, g4); gr_w(0x05, g5); gr_w(0x08, g8);

    /* CR24 (8694-8716): b4-0 index, b5 ENV (3C0 b5), b6 = 0, b7 = AFF
     * (inverted).  3DA read presets AFF to «index» (9096-9097); a 3C0 write
     * toggles it; reads of 3C0/3C1 do not (9099); the index reads at 3C0
     * (9100) — in either AFF state. */
    (void)in_byte(0x3DA); out_byte(0x3C0, 0x32);      /* AR12 + ENV; AFF -> data */
    v1 = crtc_r(0x24); w1 = crtc_r(0x26); r1 = in_byte(0x3C0);
    (void)in_byte(0x3DA);                             /* AFF -> index */
    v0 = crtc_r(0x24); w0 = crtc_r(0x26); r0 = in_byte(0x3C0);
    r_eq("cr24_idx_affdata", v1 & 0x7F, 0x32, 2);
    r_eq("cr24_idx_affidx", v0 & 0x7F, 0x32, 2);
    if ((v0 ^ v1) & 0x80) r_pass("cr24_aff_follows");
    else { r_fail("cr24_aff_follows"); kv("idx_state", v0, 2); kv("data_state", v1, 2); say("(b7 did not change with AFF)\n"); }
    r_silent("cr24_aff_polarity"); kv("b7_idx", v0 >> 7, 1); kv("b7_data", v1 >> 7, 1);
    say("(«inverted internal flip-flop» 8716: the flip-flop's own polarity is not given)\n");
    /* ViRGE/DX: CR26 is «Synchronization 2» — read-only, reserved, yet
     * «the BIOS must write 00H» (delta 2522-2535); DB019 8698-8700 make it
     * an alias of CR24.  Delta wins, and it fixes no value: observed. */
    r_silent("cr26_dx"); kv("idx_state", w0, 2); kv("data_state", w1, 2);
    say("(delta 2522-2535 redefines CR26; DB019 8700 alias of CR24)\n");
    r_eq("ar_3c0_rd_affdata", r1 & 0x3F, 0x32, 2);
    r_eq("ar_3c0_rd_affidx", r0 & 0x3F, 0x32, 2);

    (void)in_byte(0x3DA); out_byte(0x3C0, 0x12);      /* ENV = 0 */
    e = crtc_r(0x24);
    pas_on();
    r_eq("cr24_env0", e & 0x7F, 0x12, 2);

    /* reads of 3C0 / 3C1 / CR24 in the data state must not toggle AFF: the
     * next 3C0 write is a DATA write (AR14 colour select, b3-0) */
    o14 = ar_rd(0x34);
    nv = (unsigned char)((o14 ^ 0x05) & 0x0F);
    (void)in_byte(0x3DA); out_byte(0x3C0, 0x34);
    (void)in_byte(0x3C0); (void)in_byte(0x3C1); (void)crtc_r(0x24);
    out_byte(0x3C0, nv);
    r = ar_rd(0x34);
    ar_wr(0x34, o14); pas_on();
    r_eq("ar_rd_no_toggle", r & 0x0F, nv, 2);

    /* SR0 b0/b1 «no function for ViRGE» (7742-7748): toggling them must not
     * clear SR3 (character map select, b5-0) */
    s0 = sr_r(0x00); s3 = sr_r(0x03);
    sr_w(0x03, 0x05);
    r = sr_r(0x03);
    if ((r & 0x3F) != 0x05) { r_silent("sr0_keeps_sr3"); kv("wr", 0x05, 2); kv("got", r, 2); say("(SR3 write lost)\n"); }
    else {
        sr_w(0x00, 0x01); sr_w(0x00, 0x00); sr_w(0x00, 0x02); sr_w(0x00, 0x03);
        r_eq("sr0_keeps_sr3", sr_r(0x03) & 0x3F, 0x05, 2);
    }
    sr_w(0x03, s3); sr_w(0x00, (unsigned char)(s0 | 0x03));
}

/* 5b. Legacy 256-colour width with CR5D b1 = HDE bit 8 (CR1 7993-8007, CR5D
 *    b1 11303, Table 14-1 5676-5677).  CR31 b3 = 0 (10259-10265) and CR3A b4 = 0
 *    (10630-10633): not an Enhanced mode, so the width is (CR1 | CR5D b1 << 8)
 *    + 1 characters of the mode's dots.  First CR1 alone is moved (28h
 *    characters: the capture must follow CR1, or dims is no observable here).
 *    Then CR1 = 1Fh with b1: 120h characters — wider than any capture surface
 *    may hold (>= 257 characters x 8 dots is past 2048), so PASS needs the
 *    exact width, FAIL is the without-bit-8 width 20h, and anything else (a
 *    refused, stale or clipped capture) is SILENT with what was seen.  The
 *    picture is broken meanwhile. */
static void case_cr5d_b1_width(void)
{
    unsigned char c1 = crtc_r(0x01), c5d = crtc_r(0x5D), c11 = crtc_r(0x11), c35 = crtc_r(0x35);
    unsigned char c31 = crtc_r(0x31), c3a = crtc_r(0x3A);
    unsigned int hde0 = (unsigned int)c1 + ((c5d & 0x02) ? 256u : 0u) + 1u;
    unsigned int dots, w0, h0, wc, wt = 0, ht = 0, ow = 0, okc, okt;

    if ((c31 & 0x08) || (c3a & 0x10)) {
        r_silent("cr5d_b1_width"); kv("cr31", c31, 2); kv("cr3a", c3a, 2);
        say("(Enhanced bits set by the BIOS in mode 13h: not the legacy width)\n");
        return;
    }
    if (!cap()) { r_fail("cr5d_b1_width"); say("capture\n"); return; }
    w0 = dims[0]; h0 = dims[1];
    if (!w0 || (w0 % hde0)) {
        r_silent("cr5d_b1_width"); kv("cr1", c1, 2); kv("cr5d", c5d, 2); say("dims="); dec(w0); emit('x'); dec(h0);
        say(" (mode 13h width is not a whole number of characters)\n");
        return;
    }
    dots = w0 / hde0;
    crtc_w(0x11, (unsigned char)(c11 & 0x7F));
    crtc_w(0x35, (unsigned char)(c35 & ~0x30));
    wait_vr();
    crtc_w(0x5D, (unsigned char)(c5d & ~0x02)); crtc_w(0x01, 0x27);
    okc = cap(); wc = dims[0];
    wait_vr();
    crtc_w(0x5D, (unsigned char)(c5d | 0x02)); crtc_w(0x01, 0x1F);
    okt = cap();
    if (okt) { wt = dims[0]; ht = dims[1]; ow = dims[2]; }
    wait_vr();
    crtc_w(0x01, c1); crtc_w(0x5D, c5d);
    crtc_w(0x35, c35); crtc_w(0x11, c11);

    say(TAG); say("cr5d_b1 "); kd("dots", dots); kd("w_base", w0); kd("w_cr1_27", wc);
    kd("w_b1_cr1_1f", wt); kd("h", ht); kd("over_w", ow); kd("model", 0x120u * dots); emit('\n');
    if (!okc || !okt) { r_fail("cr5d_b1_width"); say("capture\n"); return; }
    if (wc != 0x28u * dots) {
        r_silent("cr5d_b1_width"); kd("w_cr1_27", wc); kd("want", 0x28u * dots);
        say("(captured width does not follow CR1 on this axis)\n");
        return;
    }
    if (wt == 0x120u * dots) r_pass("cr5d_b1_width");
    else if (wt == 0x20u * dots) {
        r_fail("cr5d_b1_width"); kd("got", wt); kd("want", 0x120u * dots); say("(width without bit 8)\n");
    } else {
        r_silent("cr5d_b1_width"); kd("got", wt); kd("want", 0x120u * dots); kd("bit8_ignored", 0x20u * dots);
        say("(capture cannot hold the width: refused / stale / clipped)\n");
    }
}

/* 6. CR67 b3-2 = 01 «Secondary stream overlaid on VGA mode background»
 *    (11493-11500, 3838-3848: the setting for a mode D/E/10/12/13 primary).
 *    With the secondary parked off screen (as spec 3910) the picture must be
 *    the plain VGA mode 13h one.  Palette entries <= 10 make the CLUT ->
 *    streams 6-to-8 bit question (4027-4029 vs 3426-3429) moot.  Where the
 *    secondary lands in a 320x200 double-scanned mode and what the VGA
 *    chain-4 VRAM looks like as XRGB is not stated: observed only. */
#define S_SCTL   0x8190u
#define S_HK     0x8198u
#define S_BLEND  0x81A0u
#define S_SFB0   0x81D0u
#define S_SSTR   0x81D8u
#define S_K1V    0x81E0u
#define S_K2V    0x81E4u
#define S_DDAV   0x81E8u
#define S_SSTART 0x81F8u
#define S_SSIZE  0x81FCu

static void run_vga13(void)
{
    unsigned char c40, c53, c67;
    unsigned int x, y, d0w, d0h, i;
    unsigned long crc0 = 0, crc1 = 1, cs0 = 0, cs1 = 1;

    int10_set_mode(0x13);
    unlock();
    c40 = crtc_r(0x40); c53 = crtc_r(0x53); c67 = crtc_r(0x67);
    say(TAG); say("mode=13 "); kv("cr67", c67, 2); kv("cr53", c53, 2); kv("cr40", c40, 2); emit('\n');
    out_byte(0x3C6, 0xFF);
    dac(1, 8, 4, 2); dac(2, 2, 8, 4);
    for (y = 0; y < 200u; y++)
        for (x = 0; x < 320u; x++)
            *(unsigned char far *)MK_FP(0xA000, y * 320u + x) = (unsigned char)(1u + (x & 1u));
    if (!cap()) { r_fail("cr67_01_bg"); say("capture\n"); return; }
    d0w = dims[0]; d0h = dims[1];
    (void)ut_crc(d0w, d0h, 0, 0, &crc0);
    (void)ut_crc(128, 64, 0, 0, &cs0);

    crtc_w(0x40, (unsigned char)(c40 | 0x01));
    crtc_w(0x53, (unsigned char)((c53 & ~0x38) | 0x10));      /* old MMIO, 5768-5779 */
    w32(S_BLEND, 0);                                           /* secondary on top, 14678 */
    w32(S_SCTL, 7UL << 24);                                    /* XRGB-32 */
    w32(S_SSTART, 0x07FF07FFUL);
    w32(S_SSIZE, 0x00010001UL);
    crtc_w(0x53, c53);
    wait_vr();
    crtc_w(0x67, (unsigned char)((c67 & ~0x0C) | 0x04));
    if (!cap()) { r_fail("cr67_01_bg"); say("capture\n"); }
    else {
        (void)ut_crc(d0w, d0h, 0, 0, &crc1);
        if (dims[0] == d0w && dims[1] == d0h && crc0 == crc1) r_pass("cr67_01_bg");
        else {
            r_fail("cr67_01_bg"); say("dims="); dec(dims[0]); emit('x'); dec(dims[1]);
            say(" want="); dec(d0w); emit('x'); dec(d0h); emit(' ');
            kv("crc", crc1, 8); kv("want", crc0, 8); emit('\n');
        }
    }

    /* secondary 32x16 at (16,16), FB0 = 0 (the mode 13h bytes), 1:1 */
    crtc_w(0x53, (unsigned char)((c53 & ~0x38) | 0x10));
    w32(S_SFB0, 0); w32(S_SSTR, 64);
    w32(S_SCTL, (7UL << 24) | 31UL);                           /* DDA 2(W-1)-(W-1) = 31 */
    w32(S_HK, 31UL);                                           /* K1 = W-1, K2 = 0 */
    w32(S_K1V, 15); w32(S_K2V, 0); w32(S_DDAV, (unsigned long)(-15L) & 0xFFFUL);
    w32(S_SSTART, (17UL << 16) | 17UL);
    w32(S_SSIZE, (31UL << 16) | 16UL);
    crtc_w(0x53, c53);
    r_silent("cr67_01_sec"); say("win(16,16 32x16):");
    if (!cap()) say(" capture-failed");
    else {
        (void)ut_crc(128, 64, 0, 0, &cs1);
        say(" dims="); dec(dims[0]); emit('x'); dec(dims[1]);
        say(cs0 == cs1 ? " tl128x64=unchanged" : " tl128x64=changed");
        say(" row20@16:");
        if (rd_row(16, 20, 8)) for (i = 0; i < 8u; i++) { emit(' '); bgr(gotpx(i)); }
        say(" row40@32:");
        if (rd_row(32, 40, 8)) for (i = 0; i < 8u; i++) { emit(' '); bgr(gotpx(i)); }
    }
    say(" (01-mode window coordinates / VGA VRAM as XRGB unstated)\n");

    crtc_w(0x53, (unsigned char)((c53 & ~0x38) | 0x10));
    w32(S_SSTART, 0x07FF07FFUL); w32(S_SSIZE, 0x00010001UL);
    crtc_w(0x53, c53);
    wait_vr();
    crtc_w(0x67, c67);
    crtc_w(0x40, c40);

    case_cr5d_b1_width();
}

/* 7. Text cursor location with the start-address extension (mode 03h).
 *    CRE/CRF «along with bits 3-0 of CR69 are the high order bits» of the
 *    cursor address (8346-8347), as for CRC/CRD (Table 14-1 5692-5695); CR69 non-zero
 *    overrides CR31 b5-4 / CR51 b1-0 (11570-11580).  CR32 b6 = 0: no wrap at a
 *    256K boundary (10312-10321).  Display start = 10000h (CR69 = 1, CRC/CRD = 0).
 *
 *    The 2000-cell page at 10000h is written beforehand in VBE 0x101 through
 *    the window: CRTC address MA in word mode is plane offset 2·MA, and the
 *    planes are dword-interleaved, so char = VRAM byte 8·MA, attr = +1 (plane
 *    1).  Mode 03h is then set with AL b7 (no clear).  High page = blank cells
 *    on blue (1Eh); the low page at B800 = blank cells on red (4Eh) with a
 *    yellow block (DBh/1Eh) in cell 0 and a blue blank in cell 1 — the colour
 *    swatches, captured with the cursor off (CRA b5, 8253-8270).
 *    Precondition: the high page is on screen (else SILENT with what is).
 *
 *    Cursor at row 12 column 40: CRE/CRF = 03E8h (the low 16 bits of 103E8h);
 *    CRA = 0, CRB = CR9 max scan, skew 0 (CRB 8278-8300) — a full block in the
 *    foreground colour (yellow).  Without the extension the cursor address
 *    003E8h is no cell of the page: no cursor at all.  The cursor blinks, so
 *    8 captures a few frames apart: PASS = the cell is the full block in >= 1
 *    capture, every capture has the cell all-block or all-blue, and the rest
 *    of the screen is the cursor-off picture in all of them. */
#define TX_S     0x10000UL
#define TX_K     1000u
#define TX_NCAP  8u

static unsigned int tx_cw, tx_ch;

static void tx_hi(unsigned int k, unsigned char ch, unsigned char at)
{
    unsigned long l = (TX_S + k) << 3;
    vput(l, ch); vput(l + 1u, at);
}
static unsigned long tx_px(unsigned int k)
{
    if (!rd_row((k % 80u) * tx_cw + tx_cw / 2u, (k / 80u) * tx_ch + tx_ch / 2u, 1)) return 0xFFFFFFFFUL;
    return gotpx(0);
}
/* CRCs of the screen minus the cursor cell: above, below, left, right */
static int tx_crcs(unsigned long *c)
{
    unsigned int w = tx_cw * 80u, h = tx_ch * 25u, x = (TX_K % 80u) * tx_cw, y = (TX_K / 80u) * tx_ch;
    return ut_crc(w, y, 0, 0, &c[0]) && ut_crc(w, h - y - tx_ch, 0, (int)(y + tx_ch), &c[1])
        && ut_crc(x, tx_ch, 0, (int)y, &c[2]) && ut_crc(w - x - tx_cw, tx_ch, (int)(x + tx_cw), (int)y, &c[3]);
}
/* pixels of the cursor cell equal to yc / to bc */
static int tx_cell(unsigned long yc, unsigned long bc, unsigned int *ny, unsigned int *nb)
{
    unsigned int x = (TX_K % 80u) * tx_cw, y = (TX_K / 80u) * tx_ch, r, i;
    unsigned long g;
    *ny = *nb = 0;
    for (r = 0; r < tx_ch; r++) {
        if (!rd_row(x, y + r, tx_cw)) return 0;
        for (i = 0; i < tx_cw; i++) {
            g = gotpx(i);
            if (g == yc) (*ny)++; else if (g == bc) (*nb)++;
        }
    }
    return 1;
}
static void run_text03(void)
{
    volatile unsigned char far *t = (volatile unsigned char far *)MK_FP(0xB800, 0);
    unsigned char c0a, c0b, c0c, c0d, c0e, c0f, c09, c32, c69;
    unsigned int rc, k, i, ny, nb, n_on = 0, n_off = 0, nbad = 0, f_i = 0, f_y = 0, f_b = 0, f_r = 0;
    unsigned long ry, rb, rr, p[4], cref[4], c[4];

    rc = vbe_mode(0x101, 1);
    if (rc != 0x004Fu) { r_silent("cur_ext"); kv("rc", rc, 4); say("(mode 0101 not set: high text page not written)\n"); return; }
    for (k = 0; k < 2000u; k++) tx_hi(k, 0x20, 0x1E);
    int10_set_mode(0x83);
    unlock();
    for (k = 0; k < 2000u; k++) { t[2u * k] = 0x20; t[2u * k + 1u] = 0x4E; }
    t[0] = 0xDB; t[1] = 0x1E; t[3] = 0x1E;

    c0a = crtc_r(0x0A); c0b = crtc_r(0x0B); c0c = crtc_r(0x0C); c0d = crtc_r(0x0D);
    c0e = crtc_r(0x0E); c0f = crtc_r(0x0F); c09 = crtc_r(0x09); c32 = crtc_r(0x32); c69 = crtc_r(0x69);
    say(TAG); say("mode=03 "); kv("cr09", c09, 2); kv("cr0a", c0a, 2); kv("cr0b", c0b, 2);
    kv("cr0c", c0c, 2); kv("cr0d", c0d, 2); kv("cr31", crtc_r(0x31), 2); kv("cr32", c32, 2);
    kv("cr51", crtc_r(0x51), 2); kv("cr69", c69, 2); emit('\n');

    crtc_w(0x0A, (unsigned char)((c0a & 0xC0) | 0x20));          /* cursor off */
    if (!cap() || !dims[0] || (dims[0] % 80u) || (dims[1] % 25u)) {
        r_silent("cur_ext"); say("dims="); dec(dims[0]); emit('x'); dec(dims[1]); say(" (not an 80x25 cell grid)\n");
        crtc_w(0x0A, c0a);
        return;
    }
    tx_cw = dims[0] / 80u; tx_ch = dims[1] / 25u;
    ry = tx_px(0); rb = tx_px(1); rr = tx_px(2);
    if (ry == rb || rb == rr || ry == rr || ry == 0xFFFFFFFFUL || rb == 0xFFFFFFFFUL || rr == 0xFFFFFFFFUL) {
        r_silent("cur_ext"); say("low-page swatches Y,B,R:"); emit(' '); bgr(ry); emit(' '); bgr(rb); emit(' '); bgr(rr);
        say(" (colours not distinct)\n");
        crtc_w(0x0A, c0a);
        return;
    }

    crtc_w(0x32, (unsigned char)(c32 & ~0x40));
    crtc_w(0x0C, 0x00); crtc_w(0x0D, 0x00);
    crtc_w(0x69, (unsigned char)((c69 & 0xF0) | 0x01));
    if (!cap()) { r_fail("cur_ext"); say("capture\n"); goto out; }
    p[0] = tx_px(0); p[1] = tx_px(2); p[2] = tx_px(TX_K); p[3] = tx_px(1999);
    if (p[0] != rb || p[1] != rb || p[2] != rb || p[3] != rb) {
        r_silent("cur_ext"); say("cells 0,2,1000,1999:");
        for (k = 0; k < 4u; k++) { emit(' '); bgr(p[k]); }
        say(" want="); bgr(rb); say(" low-page R="); bgr(rr); say(" Y="); bgr(ry);
        say(" (page at 10000h not on screen in mode 03h)\n");
        goto out;
    }
    if (!tx_crcs(cref)) { r_fail("cur_ext"); say("crc\n"); goto out; }

    crtc_w(0x0E, (unsigned char)((TX_S + TX_K) >> 8)); crtc_w(0x0F, (unsigned char)(TX_S + TX_K));
    crtc_w(0x0B, (unsigned char)((c0b & 0x80) | (c09 & 0x1F)));
    crtc_w(0x0A, (unsigned char)(c0a & 0xC0));
    for (i = 0; i < TX_NCAP; i++) {
        ut_settle(2);
        if (!cap() || !tx_crcs(c) || !tx_cell(ry, rb, &ny, &nb)) { r_fail("cur_ext"); say("capture\n"); goto out; }
        for (k = 0; k < 4u && c[k] == cref[k]; k++) ;
        if (ny == tx_cw * tx_ch && k == 4u) n_on++;
        else if (nb == tx_cw * tx_ch && k == 4u) n_off++;
        else { if (!nbad) { f_i = i; f_y = ny; f_b = nb; f_r = k; } nbad++; }
    }
    say(TAG); say("cur_ext "); kd("on", n_on); kd("off", n_off); kd("bad", nbad);
    kd("cell", tx_cw); kd("x", tx_ch); emit('\n');
    if (!nbad && n_on) r_pass("cur_ext");
    else if (nbad) {
        r_fail("cur_ext"); kd("cap", f_i); kd("cell_yellow", f_y); kd("cell_blue", f_b);
        say(f_r < 4u ? "(picture changed outside the cursor cell: region " : "(cell neither block nor blank");
        if (f_r < 4u) { dec(f_r); emit(')'); } else emit(')');
        emit('\n');
    } else {
        r_fail("cur_ext"); kd("captures", TX_NCAP); say("(no cursor at row 12 col 40 in any capture: extension not applied?)\n");
    }
out:
    crtc_w(0x0A, c0a); crtc_w(0x0B, c0b); crtc_w(0x0E, c0e); crtc_w(0x0F, c0f);
    crtc_w(0x0C, c0c); crtc_w(0x0D, c0d); crtc_w(0x69, c69); crtc_w(0x32, c32);
}

/* ================================================================== main */

int main(void)
{
    unsigned char k38, k39, k08;
    unsigned int i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    if (!ut_arm()) {
        say(TAG); say("FAIL unittester absent\n");
    } else {
        k38 = crtc_r(0x38); k39 = crtc_r(0x39); k08 = sr_r(0x08);
        unlock();
        c45o = crtc_r(0x45); c55o = crtc_r(0x55);
        say(TAG); kv("cr38", k38, 2); kv("cr39", k39, 2); kv("sr08", k08, 2); emit('\n');

        run_vbe8();
        run_vbe16();
        run_vga12();
        run_vga13();
        run_text03();

        unlock();
        crtc_w(0x45, (unsigned char)(c45o & ~0x01)); crtc_w(0x55, c55o);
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
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);
    halt_guest();
    return 1;
}
