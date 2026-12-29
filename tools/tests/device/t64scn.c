/*
 * tools/tests/device/t64scn.c
 *
 * S3 Trio64 (86C764) SCAN-OUT / CONTROL conformance — Trio64 leg suite ③
 * (docs/device/CONFORMANCE-TRIO64.md part A: hardware cursor, CR67, CR5D /
 * CR5E overflow and blanking, linear window CR58 / 4AE8, MMIO window CR53).
 * The readback suite (t64rb) proves these registers STORE; this one judges
 * what they do to the PICTURE and to what the chip decodes.
 *
 * The judge is the SPEC — S3 DB014-B Trio32/Trio64 data book (docs/ref/
 * datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt, "spec NNNN" = a line
 * there).  Never an emulator: our Trio64 is a port of 86Box vid_s3.c, so
 * agreeing with 86Box is not evidence.  Pixels come from the Unit Tester
 * (READ_RECT / CRC, BGRX), so the same binary judges both axes.
 *
 * Row:  <id> PASS
 *       <id> FAIL x=<x> y=<y> got=BBGGRR want=BBGGRR nbad=<n>    (picture rows)
 *       <id> FAIL got=<v> want=<v>                                (register rows)
 *       <id> SILENT <observation>  — the spec does not fix the result, or the
 *                                    precondition for judging it is missing
 *
 * Expected colours are never assumed from a DAC conversion: every colour the
 * model needs is read back from a SWATCH of the same pixel value (8-pixel
 * blocks at y = 300).  Readings the spec leaves open are all accepted:
 *   - «NOT Current Screen Pixel» (6723): the pixel value inverted (swatch of
 *     ~p, whose DAC entry is 63-v of p's — a 6-bit output inversion is then
 *     the same picture) or the 24-bit output inverted;
 *   - which byte(s) of the 3-deep colour stack 8 bpp uses (6725-6729, 10372-
 *     10377 «24 bits of true color»): the three bytes are written equal and
 *     are greys whose LUT entry expands to the same byte (28h = 6-bit 10,
 *     14h = 6-bit 5), so LUT index and direct colour are one picture;
 *   - the bit order inside a pattern word (6783-6785 says only «word
 *     interleaved»): every pattern word is 0000h or FFFFh;
 *   - what BLANK outputs: this book has no RAMDAC blank truth table (the ViRGE
 *     book's Table 4-6 has no Trio64 counterpart).  CR33 b5 (9809-9811) sets
 *     BLANK against the border, so a blanked pixel is either 0 output or the
 *     border colour; AR11 = 0 and DAC 0 = (0,0,0) make both the swatch R_K.
 *
 * Cursor pattern: 1 KB at VRAM C0000h (CR4C/4D = 0300h, 1 KB segments, 6786-
 * 6792, 10409).  Row r, 16-pixel group g holds code ((r>>3)+g)&3 = AND<<1|XOR,
 * so each 16x8 block shows one line of the truth table (6719-6723).  The screen
 * under it is 1-pixel stripes of two values.
 *
 * Environment: VBE 0x105 (timing dump only), 0x101 (640x480x8) and 0x111
 * through the card's own VBIOS (video_bios = real), VRAM through the VBE
 * window (4F05h) — the fixture runs under JEMMEX (V86): no flat addressing,
 * so the linear window and BAR0+16 MB are not reachable; what IS reachable
 * is whether they take the A0000 window away.  Then mode 12h, 13h and 03h
 * (the 03h page is written beforehand through the 0x101 window).  Unlock keys
 * CR38=48h CR39=A5h SR08=06h after each mode set.  Enhanced mode = 4AE8 b0
 * (11391-11393; 6734 — 5055 says «bit 1», a reserved bit, 11395) with
 * CR40 b0 (10198-10200) for x2E8 access.  Engine registers go by port I/O.
 *
 * Rows added for the CR5D / start-extension decode (spec lines as cited):
 *   cr5d_b2_3da    — 3DA b0 (DTM «not in the display mode», 6967-6971) with
 *                    CR5D b2 = SHB bit 8 (10902): a start past the horizontal
 *                    total takes the horizontal part away.  Judged only when b0
 *                    follows CR2/CR3 at all (the book ties DTM to «retrace»,
 *                    not to the blank registers — otherwise SILENT).
 *   cr5d_b3_3da    — the same with CR5D b3 «BLANK pulse extended by 64 DCLKs»
 *                    (10904-10906): equal to an end register 8 characters on.
 *   cr5d_b1_width  — mode 13h: displayed width = (CR1 | CR5D b1 << 8) + 1
 *                    characters (CR1 7875-7889, CR5D b1 10900, Table 5095).
 *   cur_ext        — mode 03h: the text cursor CRE/CRF is extended by the same
 *                    CR69 b3-0 as the display start (CRE 8237-8242, CR69 11161-
 *                    11174, Table 5122-5125; CR31 b5-4 «start address … and
 *                    cursor location» 9715-9716); CR32 b6 = 0 (9767-9775).
 *
 * Expected FAILs on our axis (catalog part A): hb_base / vb_base (the renderer
 * paints no blanking on the Trio64; the extension rows then turn SILENT),
 * cr67_b32_11 (CR67 b3-2 = 11 read as streams), sr9_mmio_only (SR9 b7 is
 * stored only), possibly la_* (the A0000 window kept with linear addressing on).
 *
 *   tools/verify-vga.sh t64scn          (both axes)
 *   tools/verify-vga.sh --ours t64scn   (ours only)
 *
 * Build: no 32-bit instruction is used — the generic -0 test rule builds it
 * (the virgescn -3 line compiles it the same).
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[T64SCN] "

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

#define P_ADVFN 0x4AE8u
#define P_GPST  0x9AE8u
#define P_BKCOL 0xA2E8u
#define P_FGCOL 0xA6E8u

/* Reads whose value is not used must still happen: Watcom drops a discarded
 * read even through a volatile pointer, so every such read lands here. */
volatile unsigned char g_sink;
volatile unsigned int g_sink16;

/* ------------------------------------------------------------------ report */

static char line[320];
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

static unsigned char ar_rd(unsigned char idx)
{
    unsigned char v;
    g_sink = in_byte(0x3DA); out_byte(0x3C0, idx); v = in_byte(0x3C1); g_sink = in_byte(0x3DA);
    return v;
}
static void ar_wr(unsigned char idx, unsigned char v)
{ g_sink = in_byte(0x3DA); out_byte(0x3C0, idx); out_byte(0x3C0, v); g_sink = in_byte(0x3DA); }

/* Enhanced mode: CR40 b0 opens x2E8 (10198-10200, 4947), 4AE8 b0 = 1 for a
 * VESA non-planar mode (11391-11393).  4AE8 b5 (MIO) off — with it on A0000
 * is not the frame buffer (5367-5372).  Other 4AE8 bits as the VBIOS left. */
static unsigned int g_adv;
static void enh_on(void)
{
    unsigned char c40 = crtc_r(0x40);
    if (!(c40 & 0x01)) crtc_w(0x40, (unsigned char)(c40 | 0x01));
    g_adv = in_word(P_ADVFN);
    say(TAG); kv("cr40", c40, 2); kv("4ae8", g_adv, 4);
    if (!(g_adv & 0x01u) || (g_adv & 0x20u)) {
        g_adv = ((g_adv | 0x01u) & ~0x20u) & 0x00FFu;
        out_word(P_ADVFN, g_adv);
        kv("-> 4ae8", in_word(P_ADVFN), 4);
    }
    emit('\n');
}

/* GP_STAT b0 = 0: >= 8 FIFO slots free (11763-11767); bounded */
static void fifo_wait(void)
{
    unsigned int t = 0;
    while ((in_word(P_GPST) & 0x0001u) && ++t) ;
}
static void eng_w(unsigned int port, unsigned int v) { fifo_wait(); out_word(port, v); }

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
static void win0(void) { if (cur_win != 0u) { vbe_set_window(0); cur_win = 0; } }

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

/* ------------------------------------------------------- the picture model */

static unsigned int g_bpp;              /* bytes per pixel: 1 or 2 */
static unsigned long g_mask = 0xFFFFFFUL;
static unsigned int pv[7];
#define R_A   0
#define R_B   1
#define R_NA  2
#define R_NB  3
#define R_FG  4
#define R_BG  5
#define R_K   6
static unsigned long ref[7];

static int k_on, k_x11;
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
    if ((x >= b_x0 && x <= b_x1) || (y >= b_y0 && y <= b_y1)) { *w1 = *w2 = ref[R_K]; return; }
    if (!k_on || x < k_x || y < k_y) return;
    px = x - k_x + k_ox; py = y - k_y + k_oy;
    if (px >= 64u || py >= 64u) return;
    c = pcode(px, py);
    if (!k_x11) {                       /* Microsoft Windows column, 6719-6723 */
        if (c == 0) *w1 = *w2 = ref[R_BG];
        else if (c == 1) *w1 = *w2 = ref[R_FG];
        else if (c == 3) { *w1 = ref[s ? R_NB : R_NA]; *w2 = sc ^ 0xFFFFFFUL; }
    } else {                            /* X11 column, 6719-6723 */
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
    ut_settle(4);                       /* cursor position: once per frame (6778) */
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
static void rc_cursor(void)
{
    unsigned int x0 = k_x >= 4u ? k_x - 4u : 0, y0 = k_y >= 2u ? k_y - 2u : 0;
    rc_add(x0, y0, 72u, 68u);
}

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
/* 64x64x2, AND word / XOR word interleaved (6783-6785), words 0000/FFFF */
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

/* order of the book's pseudocode (6760-6767): CR46/47, CR49, CR4E/4F, CR48
 * last — the position is registered on the CR48 write (10356). */
static void hwc_pos(unsigned int x, unsigned int y, unsigned int ox, unsigned int oy)
{
    crtc_w(0x46, (unsigned char)((x >> 8) & 7u)); crtc_w(0x47, (unsigned char)x);
    crtc_w(0x49, (unsigned char)y);
    crtc_w(0x4E, (unsigned char)ox); crtc_w(0x4F, (unsigned char)oy);
    crtc_w(0x48, (unsigned char)((y >> 8) & 7u));
    k_x = x; k_y = y; k_ox = ox; k_oy = oy;
}
/* reading CR45 resets the common stack pointer (6727, 10374-10377) */
static void hwc_col(unsigned char fg, unsigned char bg)
{
    g_sink = crtc_r(0x45);
    crtc_w(0x4A, fg); crtc_w(0x4A, fg); crtc_w(0x4A, fg);
    g_sink = crtc_r(0x45);
    crtc_w(0x4B, bg); crtc_w(0x4B, bg); crtc_w(0x4B, bg);
}
static void hwc_mode(int on, int x11)
{
    crtc_w(0x55, (unsigned char)((c55o & ~0x10) | (x11 ? 0x10 : 0)));    /* 10684-10690 */
    crtc_w(0x45, (unsigned char)((c45o & ~0x11) | (on ? 0x01 : 0)));     /* 10301-10303 */
    k_on = on; k_x11 = x11;
}
static void hwc_base(void)
{
    crtc_w(0x4C, (unsigned char)(PAT_SEG >> 8)); crtc_w(0x4D, (unsigned char)PAT_SEG);
    hwc_col((unsigned char)pv[R_FG], (unsigned char)pv[R_BG]);
}

/* ============================================================ timing dump */

/* SILENT: what the card's own VBIOS programs — the blank reading on the
 * Trio64 is still open on our side (catalog part A §3), so the raw values
 * of each mode go on record with the spec's decoding next to them:
 * HT = CR0 + CR5D b0 (+5), HDE = CR1 + CR5D b1 (+1), SHB = CR2 + CR5D b2
 * (7907-7916, 10898-10902), EHB = CR3[4:0] + CR5 b7, 6 bits (7932-7938),
 * EXT = CR5D b3 «+64 DCLKs» (10904-10906), SVB = CR15 + CR7 b3 + CR9 b5 +
 * CR5E b2 (8428-8437, 10941) — BLANK from line SVB+1, EVB = CR16, 8 bits
 * (8454-8465), BDR = CR33 b5 (9809-9811). */
static void dump_timing(const char *id)
{
    static const unsigned char ix[] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x09, 0x10, 0x11,
        0x12, 0x15, 0x16, 0x5D, 0x5E, 0x33, 0x43, 0x3B, 0x34, 0x67 };
    unsigned char c[sizeof ix];
    unsigned int i, ht, hde, shb, ehb, vt, vde, svb;
    char k[5];
    for (i = 0; i < sizeof ix; i++) c[i] = crtc_r(ix[i]);
    r_silent(id);
    k[0] = 'c'; k[1] = 'r'; k[4] = 0;
    for (i = 0; i < sizeof ix; i++) {
        k[2] = "0123456789ABCDEF"[ix[i] >> 4]; k[3] = "0123456789ABCDEF"[ix[i] & 15u];
        kv(k, c[i], 2);
    }
    kv("sr01", sr_r(0x01), 2);
    emit('\n');
    ht  = ((unsigned int)c[0] | ((c[14] & 0x01) ? 0x100u : 0u)) + 5u;
    hde = ((unsigned int)c[1] | ((c[14] & 0x02) ? 0x100u : 0u)) + 1u;
    shb = (unsigned int)c[2] | ((c[14] & 0x04) ? 0x100u : 0u);
    ehb = (c[3] & 0x1Fu) | ((c[5] & 0x80) ? 0x20u : 0u);
    vt  = ((unsigned int)c[6] | ((c[7] & 0x01) ? 0x100u : 0u) | ((c[7] & 0x20) ? 0x200u : 0u)
          | ((c[15] & 0x01) ? 0x400u : 0u)) + 2u;
    vde = ((unsigned int)c[11] | ((c[7] & 0x02) ? 0x100u : 0u) | ((c[7] & 0x40) ? 0x200u : 0u)
          | ((c[15] & 0x02) ? 0x400u : 0u)) + 1u;
    svb = (unsigned int)c[12] | ((c[7] & 0x08) ? 0x100u : 0u) | ((c[8] & 0x20) ? 0x200u : 0u)
          | ((c[15] & 0x04) ? 0x400u : 0u);
    say(TAG); say(id); emit(' ');
    kd("ht", ht); kd("hde", hde); kd("shb", shb); kv("ehb6", ehb, 2);
    kd("ext64", (c[14] & 0x08) ? 1u : 0u); kd("vt", vt); kd("vde", vde);
    kd("vblank_from", svb + 1u); kv("evb8", c[13], 2); kd("bdr", (c[16] & 0x20) ? 1u : 0u);
    emit('\n');
}

static void run_dump105(void)
{
    unsigned int rc = vbe_set_mode(0x105);
    if (rc != 0x004Fu) { r_silent("rom_0105_timing"); kv("rc", rc, 4); say("(mode 0105 not set)\n"); return; }
    unlock();
    dump_timing("rom_0105_timing");
}

/* ================================================================== cases */

/* 1. Hardware cursor in VBE 0x101 (8 bpp). */
static void case_cursor8(void)
{
    hwc_base();

    /* CR45 b0 = 0: «disabled in any mode» (10302) */
    hwc_pos(200, 100, 0, 0); hwc_mode(0, 0);
    rc_clear(); rc_cursor(); judge("hwc_off");

    /* MS-Windows truth table (6719-6723), 64x64 at X,Y (6712-6714) */
    hwc_mode(1, 0);
    rc_clear(); rc_cursor(); judge("hwc_ms");

    /* X11 column (CR55 b4 = 1, 10684-10690) */
    hwc_mode(1, 1);
    rc_clear(); rc_cursor(); judge("hwc_x11");
    hwc_mode(1, 0);

    hwc_pos(333, 201, 0, 0);
    rc_clear(); rc_cursor(); judge("hwc_pos_odd");

    /* offsets: the right 64-OX columns / bottom 64-OY rows at X,Y (6750-6756,
     * CR4E/4F 10420-10450) */
    hwc_pos(200, 100, 5, 3);
    rc_clear(); rc_cursor(); judge("hwc_offset_5_3");

    /* partial at the right edge (6744-6747): no wrap onto the left side */
    hwc_pos(600, 100, 0, 0);
    rc_clear(); rc_add(596, 98, 44, 68); rc_add(0, 98, 16, 68); judge("hwc_part_right");

    /* partial at the bottom edge (6744-6747): no wrap onto the top lines */
    hwc_pos(200, 440, 0, 0);
    rc_clear(); rc_add(196, 438, 72, 42); rc_add(196, 0, 72, 26); judge("hwc_part_bottom");

    /* Y beyond the displayed lines: «not visible; it is residing in the
     * off-screen area» (6747-6748, said for Y >= 768 at 1024x768) */
    hwc_pos(200, 480, 0, 0);
    rc_clear(); rc_add(196, 454, 72, 26); rc_add(196, 0, 72, 26); judge("hwc_offscreen_y");

    /* registration on the CR48 write (10356): CR46/47/49 alone do not move it */
    hwc_pos(200, 100, 0, 0);
    (void)cap();
    crtc_w(0x46, 0x01); crtc_w(0x47, 0x04);         /* X = 260 */
    crtc_w(0x49, 140);                              /* Y = 140, CR48 not written */
    rc_clear(); rc_add(196, 98, 132, 108); judge("hwc_reg_hold");
    crtc_w(0x48, 0x00);
    k_x = 260; k_y = 140;
    rc_clear(); rc_add(196, 98, 132, 108); judge("hwc_reg_cr48");

    /* stack pointer reset by a CR45 read (6727, 10374-10377): fg[0] = 99h
     * (red), reset, 28h written once — with the reset all three bytes are 28h */
    hwc_pos(200, 100, 0, 0);
    hwc_col((unsigned char)pv[R_FG], (unsigned char)pv[R_BG]);
    g_sink = crtc_r(0x45); crtc_w(0x4A, 0x99);
    g_sink = crtc_r(0x45); crtc_w(0x4A, (unsigned char)pv[R_FG]);
    rc_clear(); rc_cursor(); judge("hwc_stack_reset");
    hwc_col((unsigned char)pv[R_FG], (unsigned char)pv[R_BG]);

    /* CR45 b4 «right storage» (10307-10313): how the 1 KB pattern maps onto
     * «the last 512 bytes in each 2-KByte line» is not stated — observed */
    crtc_w(0x4D, (unsigned char)(PAT_SEG | 3u));
    crtc_w(0x45, (unsigned char)((c45o & ~0x11) | 0x11));
    r_silent("hwc_1280"); say("b4=1 CR4D=03 row Y+4 x=X+0,8..56:");
    if (!cap() || !rd_row(200, 104, 64)) say(" capture-failed");
    else { unsigned int i; for (i = 0; i < 64u; i += 8u) { emit(' '); bgr(gotpx(i)); } }
    say(" (1 KB pattern -> 2 KB-line layout unstated)\n");
    crtc_w(0x4D, (unsigned char)PAT_SEG);
    hwc_mode(0, 0);
}

/* 2. CR67 bits 3-1 «Reserved» on the Trio64 (11076; colour mode = b7-4 only,
 *    11080-11088 — no streams processor on this part).  Setting b3-2 to
 *    01 / 10 / 11 must not change the picture (CRC of the whole capture). */
static void case_cr67(void)
{
    static const char *id[3] = { "cr67_b32_01", "cr67_b32_10", "cr67_b32_11" };
    unsigned char c67 = crtc_r(0x67);
    unsigned long crc0 = 0, crc1;
    unsigned int d0w, d0h, v;

    if (!cap()) { r_fail("cr67_b32_01"); say("capture\n"); return; }
    d0w = dims[0]; d0h = dims[1];
    (void)ut_crc(d0w, d0h, 0, 0, &crc0);
    for (v = 1; v <= 3u; v++) {
        wait_vr();
        crtc_w(0x67, (unsigned char)((c67 & ~0x0C) | (v << 2)));
        crc1 = ~crc0;
        if (!cap()) { r_fail(id[v - 1]); say("capture\n"); }
        else {
            (void)ut_crc(d0w, d0h, 0, 0, &crc1);
            if (dims[0] == d0w && dims[1] == d0h && crc1 == crc0) r_pass(id[v - 1]);
            else {
                r_fail(id[v - 1]); say("dims="); dec(dims[0]); emit('x'); dec(dims[1]);
                say(" want="); dec(d0w); emit('x'); dec(d0h); emit(' ');
                kv("crc", crc1, 8); kv("want", crc0, 8); kv("cr67", crtc_r(0x67), 2); emit('\n');
            }
        }
        wait_vr();
        crtc_w(0x67, c67);
    }
}

/* 3. Horizontal blank inside the displayed line (CR2 / CR3 / CR5 b7 / CR5D
 *    b2-b3).  CR33 b5 = 0: BLANK time is CR2..CR3 (9809-9811).  Edges are
 *    not judged: a 4-character margin absorbs display skew (CR3 b6-5) and
 *    any BLANK delay.
 *      start: 9-bit, CR5D b2 = bit 8 (7907-7916, 10902)
 *      end:   6-bit, CR3[4:0] + CR5 b7 (7932-7938, 4903-4906)
 *      CR5D b3: «BLANK pulse extended by 64 DCLKs» (10904-10906, 7938,
 *               5099-5101, 13690) — NOT a 7th end bit as on the ViRGE.
 *    A character clock is 8 dots with SR1 b0 = 1 (7093-7095), so 64 DCLKs =
 *    8 characters of the 8-dot clock. */
static void set_hb(unsigned int shb, unsigned int ehb, int ext,
                   unsigned char c3, unsigned char c5, unsigned char c5d)
{
    crtc_w(0x02, (unsigned char)shb);
    crtc_w(0x03, (unsigned char)((c3 & 0xE0) | (ehb & 0x1F)));
    crtc_w(0x05, (unsigned char)((c5 & 0x7F) | ((ehb & 0x20) ? 0x80 : 0)));
    crtc_w(0x5D, (unsigned char)((c5d & ~0x0C) | ((shb & 0x100) ? 0x04 : 0) | (ext ? 0x08 : 0)));
}
static void case_hblank(void)
{
    unsigned char c0 = crtc_r(0x00), c1 = crtc_r(0x01), c2 = crtc_r(0x02), c3 = crtc_r(0x03);
    unsigned char c5 = crtc_r(0x05), c5d = crtc_r(0x5D), c43 = crtc_r(0x43), c34 = crtc_r(0x34);
    unsigned char s1 = sr_r(0x01);
    unsigned int hde = c1 + 1u + ((c5d & 2u) ? 256u : 0u);     /* 7875-7889, 10900 */
    unsigned int ht = c0 + ((c5d & 1u) ? 256u : 0u) + 5u;      /* 7856-7871, 10898 */
    unsigned int ppc, ok, i, e;

    /* CR43 b7 doubles the parameters (5093-5105): not this case's geometry */
    if ((c43 & 0x80) || !(s1 & 0x01) || hde < 64u || hde > 86u || (SCR_W % hde) || ht < 92u) {
        r_silent("hb_base"); kv("cr0", c0, 2); kv("cr1", c1, 2); kv("cr5d", c5d, 2);
        kv("cr43", c43, 2); kv("sr01", s1, 2);
        say("(timing outside the case's geometry: hb rows not run)\n");
        return;
    }
    ppc = SCR_W / hde;
    /* CR3B «must lie in the horizontal blanking period» (10128-10131) once
     * CR34 b4 enables it (9858) — the moved blank would break that, so off */
    crtc_w(0x34, (unsigned char)(c34 & ~0x10));

    /* base: blank characters 20..39 (EHB 40: CR5 b7 = 1) */
    set_hb(20, 40, 0, c3, c5, c5d);
    b_x0 = 20u * ppc; b_x1 = 40u * ppc - 1u;
    rc_clear();
    rc_add(24u * ppc, 50, 12u * ppc, 2); rc_add(0, 50, 16u * ppc, 2);
    rc_add(44u * ppc, 50, (hde - 48u) * ppc, 2); rc_add(24u * ppc, 200, 12u * ppc, 2);
    ok = judge("hb_base");

    /* CR5D b2 = SHB bit 8: start 276 > the horizontal total — BLANK never
     * asserts inside the line (a reading without bit 8 blanks 20..39) */
    set_hb(276, 40, 0, c3, c5, c5d);
    b_x0 = 1; b_x1 = 0;
    if (ok) { rc_clear(); rc_add(0, 50, (hde - 4u) * ppc, 2); rc_add(0, 200, (hde - 4u) * ppc, 2); judge("cr5d_b2_shb8"); }
    else silent_px("cr5d_b2_shb8", "(hb_base failed: blank not observable) chars 20,30:", 20u * ppc + 4u, 50, 1);

    /* CR5D b3 = +64 DCLKs: the base pulse (end 40) runs on to char 48.
     * Judged: chars 20..35 and 41..44 black, chars 54.. picture — wide of
     * the new edge.  A 7th-end-bit reading (ViRGE) would end at 40|64 = 104
     * > htotal and blank to the line end; ignoring the bit would show chars
     * 41..44 as picture. */
    set_hb(20, 40, 1, c3, c5, c5d);
    b_x0 = 20u * ppc; b_x1 = 48u * ppc - 1u;
    if (ok) {
        rc_clear();
        rc_add(24u * ppc, 50, 12u * ppc, 2); rc_add(41u * ppc, 50, 4u * ppc, 2);
        rc_add(0, 50, 16u * ppc, 2); rc_add(54u * ppc, 50, (hde - 58u) * ppc, 2);
        rc_add(41u * ppc, 200, 4u * ppc, 2);
        judge("cr5d_b3_ext64");
        /* observation: where the extended pulse ends on this axis */
        if (rd_row(40u * ppc, 50, 24u * ppc)) {
            for (i = 0, e = 0xFFFFu; i < 24u * ppc; i++)
                if ((gotpx(i) & g_mask) != (ref[R_K] & g_mask)) { e = 40u * ppc + i; break; }
            say(TAG); say("cr5d_b3 first_unblanked_px=");
            if (e == 0xFFFFu) say("none"); else dec(e);
            say(" (model "); dec(48u * ppc); say(")\n");
        }
    } else silent_px("cr5d_b3_ext64", "(hb_base failed: blank not observable) chars 42,50:", 42u * ppc, 50, 1);

    b_x0 = 1; b_x1 = 0;
    crtc_w(0x02, c2); crtc_w(0x03, c3); crtc_w(0x05, c5); crtc_w(0x5D, c5d);
    crtc_w(0x34, c34);
}

/* 4. Vertical blank.  SVB 11-bit = (line at which BLANK becomes active) - 1
 *    (8428-8437): bit 8 = CR7 b3 (8065), bit 9 = CR9 b5 (8127), bit 10 =
 *    CR5E b2 (10941).  End: CR16, the low 8 bits of the line counter
 *    (8454-8465, 4927-4928).  Margins of >= 4 lines. */
static void svb_set(unsigned int v, unsigned char c7, unsigned char c9, unsigned char c5e)
{
    crtc_w(0x15, (unsigned char)v);
    crtc_w(0x07, (unsigned char)((c7 & ~0x08) | ((v & 0x100) ? 0x08 : 0)));
    crtc_w(0x09, (unsigned char)((c9 & ~0x20) | ((v & 0x200) ? 0x20 : 0)));
    crtc_w(0x5E, (unsigned char)((c5e & ~0x04) | ((v & 0x400) ? 0x04 : 0)));
}
static void case_vblank(void)
{
    unsigned char c6 = crtc_r(0x06), c7 = crtc_r(0x07), c9 = crtc_r(0x09), c15 = crtc_r(0x15);
    unsigned char c16 = crtc_r(0x16), c17 = crtc_r(0x17), c5e = crtc_r(0x5E), c12 = crtc_r(0x12);
    unsigned int vde = c12 + ((c7 & 0x02) ? 256u : 0u) + ((c7 & 0x40) ? 512u : 0u)
                     + ((c5e & 0x02) ? 1024u : 0u) + 1u;
    unsigned int vt = c6 + ((c7 & 0x01) ? 256u : 0u) + ((c7 & 0x20) ? 512u : 0u)
                    + ((c5e & 0x01) ? 1024u : 0u) + 2u;
    int ok;

    if ((c9 & 0x9F) || (c17 & 0x04) || vde < 400u || vt > 611u) {
        r_silent("vb_base"); kv("cr9", c9, 2); kv("cr17", c17, 2); kd("vde", vde); kd("vt", vt);
        say("(scan line != picture row or vtotal > 611: vb rows not run)\n");
        return;
    }

    /* base: start 99 -> lines 100..115 (end 116) */
    svb_set(99, c7, c9, c5e); crtc_w(0x16, 116);
    b_y0 = 100; b_y1 = 115;
    rc_clear(); rc_add(0, 104, 320, 8); rc_add(0, 84, 320, 4); rc_add(0, 124, 320, 4);
    ok = judge("vb_base");
    /* the start edge: CR15 = (line at which BLANK becomes active) - 1, so line 99 is still picture and 100 is blank */
    if (ok) { rc_clear(); rc_add(0, 98, 320, 4); judge("vb_start_edge"); }

    /* CR16 compared on 8 bits: end F4h -> lines 100..243 (a 7-bit compare,
     * 74h, would end at 116) */
    crtc_w(0x16, 0xF4);
    b_y0 = 100; b_y1 = 243;
    if (ok) {
        rc_clear(); rc_add(0, 130, 320, 8); rc_add(0, 228, 320, 4);
        rc_add(0, 84, 320, 4); rc_add(0, 256, 320, 4);
        judge("cr16_8bit");
    } else silent_px("cr16_8bit", "(vb_base failed: blank not observable) line 130:", 4, 130, 1);

    /* CR7 b3 = SVB bit 8: start 355 -> lines 356..370 (end 73h = 371 & FFh).
     * Without bit 8: lines 100..114. */
    svb_set(355, c7, c9, c5e); crtc_w(0x16, 0x73);
    b_y0 = 356; b_y1 = 370;
    if (ok) {
        rc_clear(); rc_add(0, 360, 320, 6); rc_add(0, 104, 320, 8);
        rc_add(0, 340, 320, 4); rc_add(0, 378, 320, 4);
        judge("cr7_b3_svb8");
    } else silent_px("cr7_b3_svb8", "(vb_base failed: blank not observable) line 362:", 4, 362, 1);

    /* CR9 b5 = SVB bit 9: start 611 -> BLANK at line 612 >= vtotal: never.
     * Without bit 9: lines 100..115. */
    svb_set(99u + 512u, c7, c9, c5e); crtc_w(0x16, 116);
    b_y0 = 1; b_y1 = 0;
    if (ok) { rc_clear(); rc_add(0, 96, 320, 24); judge("cr9_b5_svb9"); }
    else silent_px("cr9_b5_svb9", "(vb_base failed: blank not observable) line 104:", 4, 104, 1);

    /* CR5E b2 = SVB bit 10: start 1123 — never (10941) */
    svb_set(99u + 1024u, c7, c9, c5e);
    if (ok) { rc_clear(); rc_add(0, 96, 320, 24); judge("cr5e_b2_svb10"); }
    else silent_px("cr5e_b2_svb10", "(vb_base failed: blank not observable) line 104:", 4, 104, 1);

    b_y0 = 1; b_y1 = 0;
    crtc_w(0x16, c16); crtc_w(0x15, c15); crtc_w(0x5E, c5e); crtc_w(0x09, c9); crtc_w(0x07, c7);
}

/* 4b. 3DA b0 «DTM — not in the display mode … horizontal or vertical retrace
 *     period» (6967-6971) against the horizontal blank registers.  The share of
 *     3DA reads with b0 = 1 is counted over whole frames (vertical-retrace edge
 *     to edge, interrupts off): d = v + (1 - v)·h, v = the vertical part, h =
 *     the blank's share of a line.  v is unknown, so only DIFFERENCES between
 *     settings are judged, scaled by the character counts they should be in:
 *       A 10..40   B 10..60   C 266..40 (CR5D b2: 266 > htotal — no
 *       horizontal part; without bit 8 the same as A)
 *       D 10..40 + CR5D b3 (+64 DCLKs = 8 characters of 8 dots, 10904-10906)
 *       E 10..48 (the end register 8 characters on — what D must equal)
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
    unsigned char s1 = sr_r(0x01);
    unsigned int ht = c0 + ((c5d & 1u) ? 256u : 0u) + 5u;      /* 7856-7871, 10898 */
    unsigned int dA, dB, dC, dD, dE;
    long r;

    if ((c43 & 0x80) || !(s1 & 0x01) || ht < 92u || ht >= 266u) {
        r_silent("cr5d_b2_3da"); kv("cr0", c0, 2); kv("cr5d", c5d, 2); kv("cr43", c43, 2); kv("sr01", s1, 2);
        say("(timing outside the case's geometry)\n");
        r_silent("cr5d_b3_3da"); say("(timing outside the case's geometry)\n");
        return;
    }
    crtc_w(0x34, (unsigned char)(c34 & ~0x10));     /* CR3B rule, see case_hblank */
    set_hb(10, 40, 0, c3, c5, c5d);  dA = dtm_frames(4);
    set_hb(10, 60, 0, c3, c5, c5d);  dB = dtm_frames(4);
    set_hb(266, 40, 0, c3, c5, c5d); dC = dtm_frames(4);
    set_hb(10, 40, 1, c3, c5, c5d);  dD = dtm_frames(4);
    set_hb(10, 48, 0, c3, c5, c5d);  dE = dtm_frames(4);
    crtc_w(0x02, c2); crtc_w(0x03, c3); crtc_w(0x05, c5); crtc_w(0x5D, c5d);
    crtc_w(0x34, c34);

    say(TAG); say("dtm/10000 "); kd("A10_40", dA); kd("B10_60", dB); kd("C266_40", dC);
    kd("D10_40x", dD); kd("E10_48", dE); kd("ht", ht); emit('\n');
    if (dA == 0xFFFFu || dB == 0xFFFFu || dC == 0xFFFFu || dD == 0xFFFFu || dE == 0xFFFFu) {
        r_silent("cr5d_b2_3da"); say("(no vertical retrace edges while polling)\n");
        r_silent("cr5d_b3_3da"); say("(no vertical retrace edges while polling)\n");
        return;
    }
    if (dB < dA + 200u) {
        r_silent("cr5d_b2_3da"); kd("A", dA); kd("B", dB);
        say("(b0 does not follow the blank end CR3: DTM-to-blank relation not observable)\n");
        r_silent("cr5d_b3_3da"); kd("A", dA); kd("B", dB);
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
    if (dE < dA + 200u) {
        r_silent("cr5d_b3_3da"); kd("A", dA); kd("E", dE); say("(8-character end step not observable in b0)\n");
        return;
    }
    /* (D - A) / (E - A): 1 for +64 DCLKs; 0 if ignored; far above 1 for a
     * 7th end bit (40|64 = 104 > htotal: blank to the line end) */
    r = ((long)dD - (long)dA) * 100L / ((long)dE - (long)dA);
    if (r >= 60L && r <= 140L) r_pass("cr5d_b3_3da");
    else {
        r_fail("cr5d_b3_3da"); kd("A", dA); kd("D", dD); kd("E", dE);
        say("ratio%="); if (r < 0) { emit('-'); r = -r; } dec((unsigned int)(r > 9999L ? 9999L : r));
        say(" want=100 (0 = ignored)\n");
    }
}

/* 5. MMIO window (standard memory mapping, 5367-5387, Table 13-1 5389-5418):
 *    CR53 b4 (10619-10624) or 4AE8 b5 (11420-11424, «ORed … equivalent») maps
 *    the Enhanced registers at A000:<port> for ports 8000h+ (A8000-AFFFF);
 *    16-bit reads and writes (5386).  CR53 b3 is RESERVED on the Trio64
 *    (10617) — no «new MMIO» window: with b4 = 0, A000:A6E8 stays frame
 *    buffer.  The A0000-A7FFF half is the image-transfer area while MMIO is
 *    on (5370-5374) and is not touched here.  SR9 b7 MMIO-ONLY (7267-7270). */
static volatile unsigned int far *mw(unsigned int off)
{ return (volatile unsigned int far *)MK_FP(0xA000, off); }

static void case_mmio(void)
{
    unsigned char c53 = crtc_r(0x53), s9 = sr_r(0x09), m0 = c53 & ~0x18, v, o;
    unsigned int a, b;
    volatile unsigned char far *p = (volatile unsigned char far *)MK_FP(0xA000, P_FGCOL);

    say(TAG); kv("mmio cr53", c53, 2); kv("sr09", s9, 2); kv("4ae8", g_adv, 4); emit('\n');
    sr_w(0x09, (unsigned char)(s9 & 0x7F));
    crtc_w(0x53, m0);

    /* CR53 = b3 only: A000:A6E8 is VRAM (window 0), FRGD_COLOR untouched */
    win0();
    eng_w(P_FGCOL, 0x4B4B);
    o = *p;
    crtc_w(0x53, (unsigned char)(m0 | 0x08));
    *p = 0x77;
    v = *p;
    a = in_word(P_FGCOL);
    r_silent("cr53_b3_newmmio"); kv("cr53_rd", crtc_r(0x53), 2);
    say("(BAR0+16MB «new MMIO» not reachable under V86 — Trio64 b3 reserved 10617)\n");
    crtc_w(0x53, m0);
    *p = o;
    if (v == 0x77 && a == 0x4B4Bu) r_pass("cr53_b3_rsvd");
    else { r_fail("cr53_b3_rsvd"); kv("vram", v, 2); kv("want", 0x77, 2); kv("frgd", a, 4); kv("want", 0x4B4B, 4); emit('\n'); }

    /* CR53 b4: I/O write, MMIO read — two registers, so the decode is by address */
    eng_w(P_FGCOL, 0x5AC3); eng_w(P_BKCOL, 0xA53C);
    crtc_w(0x53, (unsigned char)(m0 | 0x10));
    g_sink16 = *mw(P_FGCOL); a = g_sink16;
    g_sink16 = *mw(P_BKCOL); b = g_sink16;
    crtc_w(0x53, m0);
    r_eq("mmio_rd_frgd", a, 0x5AC3, 4);
    r_eq("mmio_rd_bkgd", b, 0xA53C, 4);

    /* CR53 b4: MMIO write, I/O read */
    crtc_w(0x53, (unsigned char)(m0 | 0x10));
    fifo_wait(); *mw(P_FGCOL) = 0x3C96;
    crtc_w(0x53, m0);
    fifo_wait();
    r_eq("mmio_wr_frgd", in_word(P_FGCOL), 0x3C96, 4);

    /* 4AE8 b5 alone opens the same window (11420-11424) */
    eng_w(P_FGCOL, 0x6996);
    out_word(P_ADVFN, (g_adv | 0x21u) & 0x00FFu);
    g_sink16 = *mw(P_FGCOL); a = g_sink16;
    out_word(P_ADVFN, g_adv);
    r_eq("mmio_4ae8_mio", a, 0x6996, 4);

    /* SR9 b7 = 1: with MMIO on «only memory-mapped I/O register accesses are
     * allowed» (7270) — a port write must not land.  No port reads meanwhile. */
    crtc_w(0x53, (unsigned char)(m0 | 0x10));
    fifo_wait(); *mw(P_FGCOL) = 0x1E1E;
    sr_w(0x09, (unsigned char)(s9 | 0x80));
    out_word(P_FGCOL, 0x2D2D);
    g_sink16 = *mw(P_FGCOL); a = g_sink16;
    sr_w(0x09, (unsigned char)(s9 & 0x7F));
    crtc_w(0x53, m0);
    r_eq("sr9_mmio_only", a, 0x1E1E, 4);

    crtc_w(0x53, c53); sr_w(0x09, s9);
}

/* 6. Linear addressing takes A0000-AFFFF away «unless banking is enabled via
 *    bit 0 of CR31, the window size is set to 64K via bits 1-0 of this
 *    register and A000H is specified as the base in CR59-5A» (10800-10807);
 *    the switch is CR58 b4 or 4AE8 b4 (11405-11409 «ORed … equivalent»).
 *    A byte written through A0000 while it is on must not reach VRAM. */
static void la_row(const char *id, int adv, unsigned char c58)
{
    volatile unsigned char far *p = (volatile unsigned char far *)MK_FP(0xA000, 0x0100);
    unsigned char o, v;
    win0();
    o = *p;
    *p = 0x5A;
    if (adv) out_word(P_ADVFN, (g_adv | 0x10u) & 0x00FFu);
    else crtc_w(0x58, (unsigned char)(c58 | 0x10));
    *p = 0xA5;
    if (adv) out_word(P_ADVFN, g_adv);
    else crtc_w(0x58, c58);
    v = *p;
    *p = o;
    r_eq(id, v, 0x5A, 2);
}
static void case_la(void)
{
    unsigned char c58 = crtc_r(0x58), c59 = crtc_r(0x59), c5a = crtc_r(0x5A), c31 = crtc_r(0x31);
    say(TAG); kv("la cr58", c58, 2); kv("cr59", c59, 2); kv("cr5a", c5a, 2); kv("cr31", c31, 2);
    kv("4ae8", g_adv, 4); emit('\n');
    if ((c58 & 0x10) || (g_adv & 0x10u)) {
        r_silent("la_cr58_a0000"); say("(VBIOS left linear addressing on)\n");
        r_silent("la_4ae8_a0000"); say("(VBIOS left linear addressing on)\n");
        return;
    }
    if ((c31 & 0x01) && !(c58 & 0x03) && c59 == 0x00 && c5a == 0x0A) {
        r_silent("la_cr58_a0000"); say("(64K window at A000: the exception of 10804-10807)\n");
        r_silent("la_4ae8_a0000"); say("(64K window at A000: the exception of 10804-10807)\n");
        return;
    }
    la_row("la_cr58_a0000", 0, c58);
    la_row("la_4ae8_a0000", 1, c58);
}

/* VBE 0x101: timing dump, palette, stripes, swatches, then the cases. */
static void run_vbe8(void)
{
    unsigned int rc;
    unsigned char c11, c33, c35, a11;

    rc = vbe_mode(0x101, 1);
    if (rc != 0x004Fu) { r_silent("vbe_0101"); kv("rc", rc, 4); say("(8 bpp cases not run)\n"); return; }
    dump_timing("rom_0101_timing");
    g_bpp = 1; g_mask = 0xFFFFFFUL;
    say(TAG); say("mode=0101 gran="); dec(g_gran); say(" pitch="); dec(g_pitch);
    kv(" cr31", crtc_r(0x31), 2); kv("cr3a", crtc_r(0x3A), 2); kv("cr50", crtc_r(0x50), 2);
    kv("cr45", c45o, 2); kv("cr55", c55o, 2); emit('\n');
    enh_on();                       /* the cursor works in Enhanced mode only (10303, 5055) */

    out_byte(0x3C6, 0xFF);
    pv[R_A] = 0x21; pv[R_B] = 0x42; pv[R_NA] = 0xDE; pv[R_NB] = 0xBD;
    pv[R_FG] = 0x28; pv[R_BG] = 0x14; pv[R_K] = 0x00;
    dac(0x21, 12, 40, 20); dac(0xDE, 51, 23, 43);
    dac(0x42, 50, 8, 30);  dac(0xBD, 13, 55, 33);
    dac(0x28, 10, 10, 10); dac(0x14, 5, 5, 5);
    dac(0x00, 0, 0, 0);    dac(0x99, 63, 0, 0);
    a11 = ar_rd(0x31); ar_wr(0x31, 0x00);           /* border = index 0 (see head) */
    fill(0, SCR_H);
    swatches();
    pat_write();
    if (!read_refs()) { r_fail("refs8"); say("capture\n"); ar_wr(0x31, a11); return; }
    say(TAG); say("ref8"); { unsigned int k; for (k = 0; k < 7u; k++) { emit(' '); bgr(ref[k]); } } emit('\n');

    case_cursor8();
    case_cr67();

    /* timing registers: CR11 b7 / CR35 b4-b5 locks off (9875-9925), CR33 b5 = 0 */
    c11 = crtc_r(0x11); c33 = crtc_r(0x33); c35 = crtc_r(0x35);
    crtc_w(0x11, (unsigned char)(c11 & 0x7F));
    crtc_w(0x35, (unsigned char)(c35 & ~0x30));
    crtc_w(0x33, (unsigned char)(c33 & ~0x20));
    case_hblank();
    case_vblank();
    case_hb3da();
    crtc_w(0x33, c33); crtc_w(0x35, c35); crtc_w(0x11, c11);
    ar_wr(0x31, a11);

    case_mmio();
    case_la();
}

/* 7. VBE 0x111 (16 bpp) — SILENT: the book gives the cursor X in pixels with
 *    no depth rule (10319-10330, 6741-6743), and Table 8-1 runs 16 bpp at one
 *    pixel per VCLK (3584-3586) without saying what DCLK the CRTC counts.
 *    Observed only: where the MS-mode cursor at X=201 lands on row Y+1
 *    (pattern columns 0-15 = background 00, 16-31 = foreground FF). */
static void run_vbe16(void)
{
    unsigned int rc, i, fb = 0xFFFFu, ff = 0xFFFFu, fe = 0xFFFFu;
    unsigned long g;

    rc = vbe_mode(0x111, 2);
    if (rc != 0x004Fu) { r_silent("hwc16_x"); kv("rc", rc, 4); say("(mode 0111 not set)\n"); return; }
    g_bpp = 2; g_mask = 0xF8FCF8UL;
    say(TAG); say("mode=0111 gran="); dec(g_gran); say(" pitch="); dec(g_pitch);
    kv(" cr67", crtc_r(0x67), 2); emit('\n');
    enh_on();
    pv[R_A] = 0x4A69; pv[R_B] = 0x9CD3;
    fill(96, 106);
    pat_write();
    crtc_w(0x4C, (unsigned char)(PAT_SEG >> 8)); crtc_w(0x4D, (unsigned char)PAT_SEG);
    hwc_col(0xFF, 0x00);
    hwc_pos(201, 100, 0, 0);
    hwc_mode(1, 0);
    r_silent("hwc16_x"); say("X=201 row 101:");
    if (!cap() || !rd_row(0, 101, SCR_W)) say(" capture-failed");
    else {
        for (i = 0; i < SCR_W; i++) {
            g = gotpx(i) & g_mask;
            if (g == 0 && fb == 0xFFFFu) fb = i;
            if (g == g_mask) { if (ff == 0xFFFFu) ff = i; fe = i; }
        }
        say(" first_bg="); if (fb == 0xFFFFu) say("none"); else dec(fb);
        say(" fg="); if (ff == 0xFFFFu) say("none"); else { dec(ff); emit('-'); dec(fe); }
    }
    say(" (16 bpp cursor X unit unstated; screen-pixel reading = bg 201, fg 217-232)\n");
    hwc_mode(0, 0);
    g_mask = 0xFFFFFFUL;
}

/* 8. Mode 12h (VGA-compatible planar): «The hardware cursor is disabled when a
 *    VGA-compatible mode is in use» (6733), «enabled in Enhanced mode»
 *    (10303); 4AE8 b0 = 0 is the VGA / planar setting (11392). */
static void run_vga12(void)
{
    unsigned char c31, c3a, c40;
    unsigned long crc0 = 0, crc1 = 1;

    int10_set_mode(0x12);
    unlock();
    c31 = crtc_r(0x31); c3a = crtc_r(0x3A); c40 = crtc_r(0x40);
    say(TAG); say("mode=12 "); kv("cr31", c31, 2); kv("cr3a", c3a, 2); kv("cr40", c40, 2); emit('\n');
    if ((c31 & 0x08) || (c3a & 0x10)) {
        r_silent("hwc_vga_mode"); say("(CR31 b3 / CR3A b4 set by the BIOS in mode 12h: not a VGA-compatible mapping)\n");
        return;
    }
    crtc_w(0x40, (unsigned char)(c40 | 0x01));
    out_word(P_ADVFN, 0x0000u);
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
    crtc_w(0x40, c40);
}

/* 9. Legacy 256-colour width with CR5D b1 = HDE bit 8 (CR1 7875-7889, CR5D
 *    b1 10900, Table 5095-5096).  CR31 b3 = 0 (9707-9713) and CR3A b4 = 0
 *    (10094-10097): not an Enhanced mode, so the width is (CR1 | CR5D b1 << 8)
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

/* 10. Text cursor location with the start-address extension (mode 03h).
 *    CRE/CRF «along with bits 3-0 of CR69 are the high order bits» of the
 *    cursor address (8237-8242), as for CRC/CRD (Table 5122-5125); CR69 non-zero
 *    overrides CR31 b5-4 / CR51 b1-0 (11161-11174).  CR32 b6 = 0: no wrap at a
 *    256K boundary (9767-9775).  Display start = 10000h (CR69 = 1, CRC/CRD = 0).
 *
 *    The 2000-cell page at 10000h is written beforehand in VBE 0x101 through
 *    the window: CRTC address MA in word mode is plane offset 2·MA, and the
 *    planes are dword-interleaved, so char = VRAM byte 8·MA, attr = +1 (plane
 *    1).  Mode 03h is then set with AL b7 (no clear).  High page = blank cells
 *    on blue (1Eh); the low page at B800 = blank cells on red (4Eh) with a
 *    yellow block (DBh/1Eh) in cell 0 and a blue blank in cell 1 — the colour
 *    swatches, captured with the cursor off (CRA b5, 8147-8165).
 *    Precondition: the high page is on screen (else SILENT with what is).
 *
 *    Cursor at row 12 column 40: CRE/CRF = 03E8h (the low 16 bits of 103E8h);
 *    CRA = 0, CRB = CR9 max scan, skew 0 (CRB 8172-8195) — a full block in the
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

/* Mode 13h for the width row. */
static void run_vga13w(void)
{
    int10_set_mode(0x13);
    unlock();
    say(TAG); say("mode=13 "); kv("cr01", crtc_r(0x01), 2); kv("cr5d", crtc_r(0x5D), 2);
    kv("cr31", crtc_r(0x31), 2); kv("cr3a", crtc_r(0x3A), 2); emit('\n');
    case_cr5d_b1_width();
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

        run_dump105();
        run_vbe8();
        run_vbe16();
        run_vga12();
        run_vga13w();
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
