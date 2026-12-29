/*
 * tools/tests/device/virgestr.c
 *
 * ViRGE/DX STREAMS PROCESSOR composition conformance — suite 3 of the spec
 * conformance track (docs/device/CONFORMANCE-VIRGE-DX.md §테스트 계획 ③, part C
 * «스트림 프로세서», part DX §2.4).
 *
 * The judge is the SPEC, read from the DISPLAYED picture.  Every expected
 * pixel is computed here from the S3 ViRGE data book DB019-B (1996-08,
 * docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt — "spec NNNN" is a line
 * there) as amended by the ViRGE/DX & GX delta book (1997-04,
 * S3-ViRGE-DX-GX-1997-04-delta.txt — "delta NNNN"; the delta wins).  The
 * picture comes from the 86Box Unit Tester (READ_RECT, BGRX), so the same
 * binary judges both axes.  No emulator output is ever a reference.
 *
 * Row:  <case-id> PASS
 *       <case-id> FAIL x=<x> y=<y> got=BBGGRR want=BBGGRR nbad=<n>  (first bad)
 *       <case-id> SILENT <observation>  — the spec does not fix the result
 * Colours are printed in the BGRX byte order the Unit Tester delivers.
 * Every judged rectangle carries a 2-pixel margin around the secondary
 * window, so a window one pixel too big/small/shifted fails as well.
 *
 * Environment.  VBE 0x101 (640x480x8) set by the card's own VBIOS (the ini
 * runs video_bios = real).  Extensions unlocked (CR38=48h, CR39=A5h,
 * SR08=06h), CR40 bit 0 set.  Stream registers are reached through the
 * old-MMIO window, CR53 bits 4-3 = 10 (spec 5768-5779); while it is on, A0000
 * is NOT the framebuffer, so every VRAM write happens with it off, through the
 * VBE window (AX=4F05h, granularity from AX=4F01h).
 *
 * Streams set-up (spec 3864-3922): mode set, CR67 bits 3-2 = 11 written
 * during vertical retrace (spec 11493-11500), then the register block.
 * Primary: RGB-8 (8180 PSIDF 000, 14458-14459), FB0 = 0 (81C0, 14714),
 * stride 640 (81C8, 14762), window start (0,0) = 00010001 (81F0 "+1",
 * 15117-15138, the spec's own example 3906), size 640x480 = 027F01E0 (81F4
 * width-1 / height as is, 15142-15161, example 3907).  FIFO split (delta
 * 2228-2257, which replaces DB 15262-15270): 8200 = 0000820C = 32/32 slots,
 * both thresholds 16 slots.  819C (delta colour adjust) = 0: it must be off
 * for an RGB secondary (delta 1903-1905).  81DC = 0: opaque overlay control
 * off (14985-14987).  CR66 bit 5 (delta 2194-2196) is cleared so register
 * loading is the ViRGE-compatible "at VSYNC" one.  Off (spec 3916-3922):
 * 8200 = 0000C000, then CR67 bits 3-2 = 00 during retrace.
 *
 * Secondary geometry for 1:1 is programmed with the Table 10-2 formulas
 * (4089-4118) at W0 = W1, H0 = H1: DDA_h = 2(W0-1)-(W1-1), K1_h = W0-1,
 * K2_h = W0-W1 = 0, K1_v = H0-1, K2_v = 0, DDA_v = "2's complement of [H1] - 1"
 * read as (-H1) - 1 (the bracket closes on the height; the other reading,
 * -(H1-1), is noted in the report — at 1:1 the spec does not say it matters).
 * Secondary stride 64 bytes, FB0 = 60000h, FB1 = 61000h (quadword aligned,
 * 14862/14884), far above the 300 KB primary.
 *
 * Palette.  The CLUT is 6 bits per gun and hands RGB666 to the streams
 * processor (spec 3338-3343, 3421-3429), which converts to RGB-24 "padded ...
 * with low order zeros" (4027-4029): 6-bit v -> v<<2.  Entries 1-4 use only
 * values <= 10, where v<<2, bit replication (v<<2 | v>>4) and full-range
 * scaling (v*255/63, rounded or truncated) all give the same byte — so every
 * case except p8_clut_hi is independent of that reading.  All of entries 1-4
 * are multiples of 8 after expansion, which also makes every blend below an
 * exact division (truncation = rounding).
 *
 *   tools/verify-vga.sh virgestr          (both axes)
 *   tools/verify-vga.sh --ours virgestr   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VIRGESTR] "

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

/* AX=4F01h CX=mode ES:DI=256-byte buffer (tiny model: ES = DS). */
extern unsigned int vbe_mode_info(unsigned int mode, unsigned char __near *buf);
#pragma aux vbe_mode_info = "push es" "push ds" "pop es" "mov ax, 4F01h" \
    "int 10h" "pop es" parm [cx] [di] value [ax] modify [bx cx dx si di];

#define SCR_W   640u
#define SCR_H   480u
#define SEC0    0x60000UL
#define SEC1    0x61000UL
#define SSTR    64u             /* secondary stride, bytes */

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

/* ------------------------------------------------------------ VGA / CRTC */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }

/* Into vertical retrace (spec 11500: enable/disable streams only then). */
static void wait_vr(void)
{
    unsigned int g = 0;
    while ((in_byte(0x3DA) & 0x08) && ++g) ;
    g = 0;
    while (!(in_byte(0x3DA) & 0x08) && ++g) ;
}

/* ------------------------------------------------------- VRAM (MMIO off) */

static unsigned int win_shift = 16;     /* log2(granularity bytes) */
static unsigned int cur_win = 0xFFFFu;

static void vput(unsigned long lin, unsigned char v)
{
    unsigned int w = (unsigned int)(lin >> win_shift);
    if (w != cur_win) { vbe_set_window(w); cur_win = w; }
    *(unsigned char far *)MK_FP(0xA000,
        (unsigned int)(lin & ((1UL << win_shift) - 1UL))) = v;
}

/* ------------------------------------------------------------------ MMIO */

unsigned long g_v32;
extern void mm_st(unsigned int off);
#pragma aux mm_st = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [bx] modify [ax];

static unsigned char cr53_saved;
static void mmio_on(void)
{
    cr53_saved = crtc_r(0x53);
    crtc_w(0x53, (unsigned char)((cr53_saved & ~0x38) | 0x10));
}
static void mmio_off(void) { crtc_w(0x53, cr53_saved); }
static void w32(unsigned int off, unsigned long v) { g_v32 = v; mm_st(off); }

#define S_PCTL   0x8180u
#define S_CKEY   0x8184u
#define S_SCTL   0x8190u
#define S_CKUB   0x8194u
#define S_HK     0x8198u
#define S_CADJ   0x819Cu        /* delta 2844-2915 */
#define S_BLEND  0x81A0u
#define S_PFB0   0x81C0u
#define S_PFB1   0x81C4u
#define S_PSTR   0x81C8u
#define S_BUF    0x81CCu
#define S_SFB0   0x81D0u
#define S_SFB1   0x81D4u
#define S_SSTR   0x81D8u
#define S_OOC    0x81DCu
#define S_K1V    0x81E0u
#define S_K2V    0x81E4u
#define S_DDAV   0x81E8u
#define S_PSTART 0x81F0u
#define S_PSIZE  0x81F4u
#define S_SSTART 0x81F8u
#define S_SSIZE  0x81FCu
#define S_FIFO   0x8200u

/* SDIF (14553-14563) */
#define F_YCC   1u
#define F_YUV   2u
#define F_KRGB  3u
#define F_Y211  4u
#define F_565   5u
#define F_RGB24 6u
#define F_XRGB  7u
/* compose (14677-14688) */
#define M_SOPQ  0u
#define M_POPQ  1u
#define M_DIS   2u
#define M_FADE  3u
#define M_CKP   5u
#define M_CKS   6u

#define KC      (1UL << 28)     /* 14516-14520 */
#define KIDX    (1UL << 29)     /* delta 1892-1899, 2202-2205 */
#define CC(n)   ((unsigned long)(n) << 24)  /* 14504-14512 */

/* --------------------------------------------------------- the picture */

/* DAC entries (6-bit).  1-4: values <= 10 (reading-independent, see head). */
static const unsigned char pal6[7][3] = {
    { 0, 0, 0 }, { 8, 4, 2 }, { 2, 8, 4 }, { 4, 2, 8 }, { 10, 10, 10 },
    { 63, 63, 63 }, { 33, 17, 49 }
};
static unsigned long pcol(unsigned char i)
{
    return ((unsigned long)(pal6[i][0] << 2) << 16)
         | ((unsigned long)(pal6[i][1] << 2) << 8)
         | (unsigned long)(pal6[i][2] << 2);
}
/* Primary index at framebuffer byte (x, y): 2-pixel stripes 1,2,3,4 and a
 * 16x4 block of entries 5/6 at the top left (case p8_clut_hi). */
static unsigned char pidx(unsigned int x, unsigned int y)
{
    if (y < 4u && x < 16u) return (unsigned char)(x < 8u ? 5 : 6);
    return (unsigned char)(1u + ((x >> 1) & 3u));
}

/* ------------------------------------------------------- expected model */

static unsigned int g_wx, g_wy, g_ww, g_wh;     /* secondary window on screen */
static unsigned int g_mode, g_kp, g_ks, g_pshift, g_prep, g_p16;
static unsigned long g_key;
static unsigned int g_cc, g_kidx, g_kbit;
static unsigned long g_mask = 0xFFFFFFUL;
static unsigned long g_sc[16 * 8];              /* secondary pixel, RGB-24; bit 24 = K */

static int cc_eq(unsigned long a, unsigned long b, unsigned int cc)
{
    unsigned long m = (unsigned long)((0xFF00u >> (cc + 1u)) & 0xFFu);
    m = m | (m << 8) | (m << 16);
    return ((a ^ b) & m) == 0UL;
}
static unsigned long mix(unsigned long p, unsigned long s, unsigned int kp, unsigned int ks)
{
    unsigned long r = 0;
    unsigned int sh, c;
    for (sh = 0; sh < 24u; sh += 8u) {
        c = ((unsigned int)((p >> sh) & 0xFFUL) * kp
           + (unsigned int)((s >> sh) & 0xFFUL) * ks) / 8u;
        r |= (unsigned long)c << sh;
    }
    return r;
}
/* The same VRAM read as RGB-16 (5.6.5) with stride 1280: screen (x, y) is
 * the word at byte y*1280 + 2x of the 8 bpp layout; colour bytes padded with
 * low zeros (§10.2.1 4027-4029). */
static unsigned long prim16(unsigned int x, unsigned int y)
{
    unsigned long o = (unsigned long)y * (SCR_W * 2u) + 2UL * x;
    unsigned int lo = pidx((unsigned int)(o % SCR_W), (unsigned int)(o / SCR_W));
    unsigned int hi = pidx((unsigned int)((o + 1UL) % SCR_W), (unsigned int)((o + 1UL) / SCR_W));
    unsigned int v = lo | (hi << 8);
    return ((unsigned long)((v >> 11) << 3) << 16) | ((unsigned long)(((v >> 5) & 63u) << 2) << 8)
         | (unsigned long)((v & 31u) << 3);
}
static unsigned long want(unsigned int x, unsigned int y)
{
    unsigned char pi = pidx((x >> g_prep) + g_pshift, y >> g_prep);
    unsigned long p = g_p16 ? prim16(x, y) : pcol(pi), s;
    int m;
    if (x < g_wx || x >= g_wx + g_ww || y < g_wy || y >= g_wy + g_wh) return p;
    s = g_sc[(y - g_wy) * 16u + (x - g_wx)];
    switch (g_mode) {
    case M_SOPQ: return s & 0xFFFFFFUL;
    case M_POPQ: return p;
    case M_DIS:  return mix(p, s, g_kp, 8u - g_kp);
    case M_FADE: return mix(p, s, g_kp, g_ks);
    case M_CKP:
        m = (g_kidx && !g_p16) ? (pi == (unsigned char)g_key) : cc_eq(p, g_key, g_cc);
        return m ? (s & 0xFFFFFFUL) : p;
    case M_CKS:
        if (g_kbit) return (s & 0x1000000UL) ? (s & 0xFFFFFFUL) : p;
        return cc_eq(s, g_key, g_cc) ? p : (s & 0xFFFFFFUL);
    }
    return p;
}

/* -------------------------------------------------------------- capture */

static unsigned char g_px[20u * 12u * 4u];
static unsigned int dims[6];
static unsigned int n_pass, n_fail, n_silent;

static int grab(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    ut_settle(4);
    if (!ut_capture(0x01, dims)) return 0;
    if (!ut_read_rect(w, h, (int)x0, (int)y0)) return 0;
    ut_read_bytes(g_px, w * h * 4u);
    return 1;
}
static unsigned long got(unsigned int i)
{
    return ((unsigned long)g_px[i * 4u + 2u] << 16)
         | ((unsigned long)g_px[i * 4u + 1u] << 8) | g_px[i * 4u];
}
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w, unsigned int h)
{
    unsigned int x, y, i = 0, n = 0, fx = 0, fy = 0;
    unsigned long g, wv, fg = 0, fw = 0;
    say(id);
    if (!grab(x0, y0, w, h)) { say(" FAIL capture\n"); n_fail++; return; }
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++, i++) {
            g = got(i); wv = want(x, y);
            if ((g & g_mask) != (wv & g_mask)) {
                if (!n) { fx = x; fy = y; fg = g; fw = wv; }
                n++;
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
}
/* SILENT: print n pixels of one row (already the spec cannot judge them). */
static void silent_row(const char *id, const char *what,
                       unsigned int x0, unsigned int y0, unsigned int n)
{
    unsigned int i;
    say(id); say(" SILENT "); say(what);
    if (!grab(x0, y0, n, 1)) say(" capture-failed");
    else for (i = 0; i < n; i++) { emit(' '); bgr(got(i)); }
    emit('\n');
    n_silent++;
}

/* ------------------------------------------------------ stream programming */

static void sp_regs(void)
{
    w32(S_FIFO, 0x0000820CUL);
    w32(S_PCTL, 0);                     /* RGB-8, PSFC 000 */
    w32(S_CKEY, 0);
    w32(S_CKUB, 0);
    w32(S_HK, 0);
    w32(S_CADJ, 0);
    w32(S_BLEND, 0);
    w32(S_PFB0, 0);
    w32(S_PFB1, 0);
    w32(S_PSTR, SCR_W);
    w32(S_BUF, 0);
    w32(S_SFB0, SEC0);
    w32(S_SFB1, SEC1);
    w32(S_SSTR, SSTR);
    w32(S_OOC, 0);
    w32(S_K1V, 0);
    w32(S_K2V, 0);
    w32(S_DDAV, 0);
    w32(S_PSTART, 0x00010001UL);
    w32(S_PSIZE, ((unsigned long)(SCR_W - 1u) << 16) | SCR_H);
    w32(S_SCTL, (unsigned long)F_XRGB << 24);
    w32(S_SSTART, 0x07FF07FFUL);        /* parked off screen, as spec 3910 */
    w32(S_SSIZE, 0x00010001UL);
}

/* Secondary window at (x,y), W0 source pixels shown as W1, H lines (1:1 V). */
static void sec_geom(unsigned int sdif, unsigned int sfc, unsigned int x, unsigned int y,
                     unsigned int w0, unsigned int w1, unsigned int h)
{
    int dda = 2 * ((int)w0 - 1) - ((int)w1 - 1);        /* 14544-14549 */
    int k1 = (int)w0 - 1;                               /* 14621-14626 */
    int k2 = (int)w0 - (int)w1;                         /* 14630-14636 */
    w32(S_SCTL, ((unsigned long)sfc << 28) | ((unsigned long)sdif << 24)
              | ((unsigned long)dda & 0xFFFUL));
    w32(S_HK, ((unsigned long)k1 & 0x7FFUL) | (((unsigned long)k2 & 0x7FFUL) << 16));
    w32(S_K1V, (unsigned long)(h - 1u));                /* 15002-15006 */
    w32(S_K2V, 0);                                      /* H0-H1 = 0, 15028-15033 */
    /* "2's complement of [height … after scaling] - 1" (15050-15054) reads two
     * ways; the shipping S3VIRGE.DRV writes 0F11h for a 240-line window, i.e.
     * -(H1-1).  Use that reading. */
    w32(S_DDAV, (unsigned long)(-(long)(h - 1)) & 0xFFFUL);
    w32(S_SSTART, ((unsigned long)(x + 1u) << 16) | (y + 1u));   /* 15174-15195 */
    w32(S_SSIZE, ((unsigned long)(w1 - 1u) << 16) | h);          /* 15199-15218 */
    g_wx = x; g_wy = y; g_ww = w1; g_wh = h;
}
static void compose(unsigned int mode, unsigned int kp, unsigned int ks)
{
    w32(S_BLEND, ((unsigned long)mode << 24) | ((unsigned long)kp << 10)
               | ((unsigned long)ks << 2));             /* 14661-14688 */
    g_mode = mode; g_kp = kp; g_ks = ks;
}

/* ---------------------------------------------------- secondary contents */

static void put_sec(unsigned long base, unsigned int sx, unsigned int sy,
                    unsigned int bpp, unsigned long v)
{
    unsigned long a = base + (unsigned long)sy * SSTR + (unsigned long)sx * bpp;
    unsigned int i;
    for (i = 0; i < bpp; i++) { vput(a + i, (unsigned char)v); v >>= 8; }
}
/* RGB-24 test colour; R >= 0x80 so it is never a primary colour or a key. */
static unsigned long c24(unsigned int sx, unsigned int sy)
{
    return ((unsigned long)(0x80u + sx * 7u + sy) << 16)
         | ((unsigned long)(0xC0u - sx * 5u + sy * 3u) << 8)
         | (unsigned long)((sx * 17u + sy * 29u + 3u) & 0xFFu);
}
/* Little-endian pixel values (Intel addressing, spec 5799/5814); the field
 * order of every format name is MSB first — K is "the most significant bit"
 * (4210), X is "the ignored upper byte" (3845, 14561). */
static void fill24(unsigned long base, unsigned int bpp, unsigned long (*f)(unsigned int, unsigned int))
{
    unsigned int sx, sy;
    unsigned long c;
    for (sy = 0; sy < 8u; sy++)
        for (sx = 0; sx < 16u; sx++) {
            c = f(sx, sy);
            g_sc[sy * 16u + sx] = c;
            put_sec(base, sx, sy, bpp, bpp == 4u ? (c | 0xA5000000UL) : c);
        }
}
/* 16-bit: KRGB 1.5.5.5 (k = K bit pattern: 0 all 0, 1 all 1, 2 = sx & 1) or
 * RGB 5.6.5.  g_sc gets the colour with its value bits at the TOP of each
 * byte; only those bits are judged (2nd-stream zero fill is unstated). */
static void fill16(unsigned int fmt, unsigned int k)
{
    unsigned int sx, sy, r5, g6, b5, kb, v;
    for (sy = 0; sy < 8u; sy++)
        for (sx = 0; sx < 16u; sx++) {
            r5 = (sx * 2u + sy) & 31u;
            g6 = (sx * 4u + sy * 3u + 5u) & 63u;
            b5 = (31u - sx - sy) & 31u;
            if (sx == 15u && sy == 7u) { r5 = 31; g6 = 63; b5 = 31; }
            kb = (k == 2u) ? (sx & 1u) : k;
            if (fmt == F_KRGB) {
                v = (kb << 15) | (r5 << 10) | ((g6 >> 1) << 5) | b5;
                g_sc[sy * 16u + sx] = ((unsigned long)(r5 << 3) << 16)
                    | ((unsigned long)((g6 >> 1) << 3) << 8) | (b5 << 3)
                    | ((unsigned long)kb << 24);
            } else {
                v = (r5 << 11) | (g6 << 5) | b5;
                g_sc[sy * 16u + sx] = ((unsigned long)(r5 << 3) << 16)
                    | ((unsigned long)(g6 << 2) << 8) | (b5 << 3);
            }
            put_sec(SEC0, sx, sy, 2, v);
        }
}
static unsigned long g_solid;
static unsigned long f_solid(unsigned int sx, unsigned int sy) { (void)sx; (void)sy; return g_solid; }
/* Blend source: every channel a multiple of 8 — the /8 is then exact. */
static unsigned long f_blend(unsigned int sx, unsigned int sy)
{
    return ((unsigned long)(0xF8u - sx * 8u) << 16)
         | ((unsigned long)(0x40u + sy * 16u) << 8) | ((sx * 24u) & 0xF8u);
}
#define KEY_S 0x5AA53CUL
static unsigned long f_keyed(unsigned int sx, unsigned int sy)
{
    return ((sx + sy) % 3u == 0u) ? KEY_S : c24(sx, sy);
}

/* Window used by most cases, and its judged rectangle (2-pixel margin). */
#define WX 200u
#define WY 40u
#define WW 16u
#define WH 8u
#define RX (WX - 2u)
#define RY (WY - 2u)
#define RW (WW + 4u)
#define RH (WH + 4u)

static void reset_model(void)
{
    g_mode = M_SOPQ; g_kp = g_ks = 0; g_pshift = 0; g_prep = 0; g_p16 = 0;
    g_key = 0; g_cc = 7; g_kidx = 0; g_kbit = 0; g_mask = 0xFFFFFFUL;
}
/* Standard opaque window over an XRGB-32 buffer f, then the case's extras. */
static void std_case(unsigned long (*f)(unsigned int, unsigned int))
{
    reset_model();
    fill24(SEC0, 4, f);
    mmio_on();
    w32(S_CKEY, 0); w32(S_CKUB, 0); w32(S_BUF, 0);
    compose(M_SOPQ, 0, 0);
    sec_geom(F_XRGB, 0, WX, WY, WW, WW, WH);
}

/* ================================================================== cases */

/* 1. Primary RGB-8 through the CLUT (3860-3865, 3421-3429, 4027-4029). */
static void case_primary(void)
{
    reset_model();
    g_wx = g_wy = 2046; g_ww = g_wh = 0;        /* secondary parked off screen */
    judge("p8_clut_lo", RX, RY, RW, RH);
    /* 63 -> FC and 33,17,49 -> 84,44,C4 only under "pad with low zeros". */
    judge("p8_clut_hi", 0, 0, 16, 4);
}

/* 1b. PSFC 001: «2X horizontal stretch (replication)», vertical «automatic
 *     and uses line replication» (14472, 4031-4036) — the window size MM81F4
 *     is what is displayed (15151-15158), so screen (x, y) shows primary
 *     pixel (x/2, y/2).  The 16x4 block becomes 32x8 and the 2-pixel stripes
 *     4 pixels wide.  (010, interpolation, has no formula: not judged.) */
static void case_psfc(void)
{
    reset_model();
    g_wx = g_wy = 2046; g_ww = g_wh = 0;
    mmio_on(); w32(S_PCTL, 1UL << 28); mmio_off();
    g_prep = 1;
    judge("psfc_001_rep", 0, 0, 20, 12);
    judge("psfc_001_stripes", 40, 100, 20, 4);
    g_prep = 0;
    mmio_on(); w32(S_PCTL, 0); mmio_off();
}

/* 2. Secondary formats 1:1, compose 000 (14553-14563, 14678, 4137-4145). */
static void case_formats(void)
{
    reset_model();
    /* KRGB with K = 1 everywhere: opaque whether or not K is consulted in
     * compose 000 (the K-bit rule is in the keying section, 4206-4213). */
    fill16(F_KRGB, 1);
    mmio_on(); compose(M_SOPQ, 0, 0); w32(S_CKEY, 0);
    sec_geom(F_KRGB, 0, WX, WY, WW, WW, WH); mmio_off();
    g_mask = 0xF8F8F8UL;
    judge("fmt_krgb16", RX, RY, RW, RH);
    silent_row("fmt_krgb16_lo", "white(K=1,1F,1F,1F)=", WX + 15u, WY + 7u, 1);

    reset_model();
    fill16(F_565, 0);
    mmio_on(); sec_geom(F_565, 0, WX, WY, WW, WW, WH); mmio_off();
    g_mask = 0xF8FCF8UL;
    judge("fmt_rgb16", RX, RY, RW, RH);
    silent_row("fmt_rgb16_lo", "white(1F,3F,1F)=", WX + 15u, WY + 7u, 1);

    reset_model();
    fill24(SEC0, 3, c24);
    mmio_on(); sec_geom(F_RGB24, 0, WX, WY, WW, WW, WH); mmio_off();
    judge("fmt_rgb24", RX, RY, RW, RH);

    reset_model();
    fill24(SEC0, 4, c24);
    mmio_on(); sec_geom(F_XRGB, 0, WX, WY, WW, WW, WH); mmio_off();
    judge("fmt_xrgb32", RX, RY, RW, RH);
}

/* 3. Window encoding: start = pixel/line + 1, width = pixels - 1, height =
 *    lines (15117-15218).  Odd size and place, judged with a margin, so a
 *    start without +1, a width without -1 or a height with -1 all fail. */
static void case_edges(void)
{
    reset_model();
    g_solid = 0x33CC99UL;
    fill24(SEC0, 4, f_solid);
    mmio_on(); sec_geom(F_XRGB, 0, 301, 53, 7, 7, 5); mmio_off();
    judge("win_edges", 299, 51, 12, 9);
}

/* 4. Compose 001: primary opaque on top (14679, 4131-4137).  The primary
 *    window is the whole screen, so the secondary is covered everywhere. */
static void case_ptop(void)
{
    std_case(c24); compose(M_POPQ, 0, 0); mmio_off();
    judge("cmp_ptop", RX, RY, RW, RH);
}

/* 5. Blends (14680-14681, 4191-4237): dissolve [Pp*Kp + Ps*(8-Kp)]/8, Ks
 *    ignored; Kp = 0 shows only the secondary (4201).  Fade [Pp*Kp + Ps*Ks]/8
 *    with Kp+Ks <= 8; Kp = Ks = 0 gives 0 (4234-4235).  Inside the secondary
 *    window only (4185-4189).  All inputs multiples of 8: exact. */
static void case_blend(void)
{
    std_case(f_blend); compose(M_DIS, 3, 6); mmio_off();   /* Ks=6 must be ignored */
    judge("dis_k3", RX, RY, RW, RH);
    mmio_on(); compose(M_DIS, 0, 0); mmio_off();
    judge("dis_k0", RX, RY, RW, RH);
    mmio_on(); compose(M_DIS, 7, 0); mmio_off();
    judge("dis_k7", RX, RY, RW, RH);
    mmio_on(); compose(M_FADE, 2, 5); mmio_off();
    judge("fade_k2s5", RX, RY, RW, RH);
    mmio_on(); compose(M_FADE, 0, 0); mmio_off();
    judge("fade_k0s0", RX, RY, RW, RH);
}

/* 6. Compose 101: key on the primary (8 bpp), match -> secondary (4250-4253,
 *    14683).  MM8184 bit 29 (delta 1892-1899): 1 = index vs bits 7-0,
 *    0 = colour value (the CLUT output, RGB 8.8.8, 4215-4219) compared on the
 *    top CC+1 bits of each gun (14504-14512).  CC = 111 in the index case, so
 *    whether CC also applies to an index is moot. */
static void case_ckey_primary(void)
{
    std_case(c24); compose(M_CKP, 0, 0);
    w32(S_CKEY, KIDX | KC | CC(7) | 2UL); mmio_off();
    g_mode = M_CKP; g_kidx = 1; g_key = 2;
    judge("ckp_idx", RX, RY, RW, RH);

    mmio_on(); w32(S_CKEY, KC | CC(7) | pcol(2)); mmio_off();
    g_kidx = 0; g_key = pcol(2); g_cc = 7;
    judge("ckp_rgb", RX, RY, RW, RH);

    /* CC = 000: bit 7 of each gun only — every entry 1-4 has it clear. */
    mmio_on(); w32(S_CKEY, KC | CC(0) | 0UL); mmio_off();
    g_key = 0; g_cc = 0;
    judge("ckp_rgb_cc0", RX, RY, RW, RH);

    /* CC = 100: bits 7-3.  27,17,0F agrees with entry 1 (20,10,08) there
     * and with no other entry. */
    mmio_on(); w32(S_CKEY, KC | CC(4) | 0x27170FUL); mmio_off();
    g_key = 0x27170FUL; g_cc = 4;
    judge("ckp_rgb_cc4", RX, RY, RW, RH);
}

/* 6b. A 16 bpp primary (PSIDF 101 RGB-16, 14468) composes like an 8 bpp one:
 *     opaque secondary, dissolve, and a colour key on the primary's RGB
 *     (14675-14686 name no primary-format restriction).  The primary is the
 *     8 bpp test VRAM read as 5.6.5 words, stride 1280. */
static void p16_on(void)
{
    mmio_on(); w32(S_PCTL, 5UL << 24); w32(S_PSTR, SCR_W * 2u); mmio_off();
    g_p16 = 1;
}
static void p16_off(void)
{
    mmio_on(); w32(S_PCTL, 0); w32(S_PSTR, SCR_W); mmio_off();
    g_p16 = 0;
}
static void case_p16(void)
{
    unsigned long k;
    std_case(c24); mmio_off(); p16_on();
    judge("p16_sopq", RX, RY, RW, RH);
    p16_off();

    std_case(c24); compose(M_DIS, 3, 0); mmio_off(); p16_on();
    g_mode = M_DIS; g_kp = 3;
    judge("p16_dis_k3", RX, RY, RW, RH);
    p16_off();

    k = prim16(WX + 3u, WY + 2u);
    std_case(c24); compose(M_CKP, 0, 0); w32(S_CKEY, KC | CC(7) | k); mmio_off(); p16_on();
    g_mode = M_CKP; g_kidx = 0; g_key = k; g_cc = 7;
    judge("p16_ckp_rgb", RX, RY, RW, RH);
    p16_off();
}

/* 7. Compose 110: key on the secondary, match -> primary (4254-4258, 14684).
 *    RGB secondary: colour key 8184 with CC; 8194 = the same value, so the
 *    YUV "inclusive range" reading (4225-4235, 14589-14606) gives the same
 *    pixels.  Then KC = 0 with a KRGB secondary: K = 0 shows the other
 *    stream, K = 1 this one (14516-14519, 4206-4213). */
static void case_ckey_secondary(void)
{
    std_case(f_keyed); compose(M_CKS, 0, 0);
    w32(S_CKEY, KC | CC(7) | KEY_S); w32(S_CKUB, KEY_S); mmio_off();
    g_mode = M_CKS; g_key = KEY_S; g_cc = 7;
    judge("cks_rgb", RX, RY, RW, RH);

    reset_model();
    fill16(F_KRGB, 2);
    mmio_on(); w32(S_CKEY, 0); w32(S_CKUB, 0); compose(M_CKS, 0, 0);
    sec_geom(F_KRGB, 0, WX, WY, WW, WW, WH); mmio_off();
    g_mode = M_CKS; g_kbit = 1; g_mask = 0xF8F8F8UL;
    judge("cks_krgb", RX, RY, RW, RH);
}

/* 8. Buffer select 81CC (14783-14826, Table 10-1 3940-3974).  SBS 00 -> FB0,
 *    01 -> FB1.  SBS 1x: the alternative is the one whose LPB address number
 *    LIS selects (LIS 0 = address 0, 1 = address 1): 10 pairs sec 0 with
 *    LPB 0 / sec 1 with LPB 1, 11 pairs sec 0 with LPB 1 / sec 1 with LPB 0.
 *    PBS = 1 selects 81C4 for the primary; 81C4 = 2 shifts it 2 pixels. */
static void dbuf_one(const char *id, unsigned long ctl, int fb1)
{
    unsigned int i;
    for (i = 0; i < 16u * 8u; i++) g_sc[i] = fb1 ? 0x20E0A0UL : 0xE02060UL;
    mmio_on(); w32(S_BUF, ctl); mmio_off();
    judge(id, RX, RY, RW, RH);
}
static void case_dbuf(void)
{
    g_solid = 0x20E0A0UL; fill24(SEC1, 4, f_solid);     /* FB1 = B */
    g_solid = 0xE02060UL; std_case(f_solid); mmio_off(); /* FB0 = A, window on */
    dbuf_one("dbuf_sbs00", 0x00UL, 0);
    dbuf_one("dbuf_sbs01", 0x02UL, 1);
    dbuf_one("dbuf_sbs10_lis0", 0x04UL, 0);
    dbuf_one("dbuf_sbs10_lis1", 0x14UL, 1);
    dbuf_one("dbuf_sbs11_lis0", 0x06UL, 1);
    dbuf_one("dbuf_sbs11_lis1", 0x16UL, 0);

    mmio_on(); w32(S_PFB1, 2); w32(S_BUF, 0x01UL); mmio_off();
    g_pshift = 2;
    { unsigned int i; for (i = 0; i < 16u * 8u; i++) g_sc[i] = 0xE02060UL; }
    judge("dbuf_pbs1", RX, RY, RW, RH);
    mmio_on(); w32(S_BUF, 0); w32(S_PFB1, 0); mmio_off();
    g_pshift = 0;
}

/* 10. YUV / YCbCr: the spec gives no conversion (3850-3852, 4019-4022) and
 *     no byte layout.  Bytes Y0 U Y1 V per pixel pair: 10 80 10 80 · EB 80
 *     EB 80 · 51 5A 51 F0 · 80 80 80 80 (two pixels each), printed only. */
static void case_yuv(void)
{
    static const unsigned char yb[16] = {
        0x10, 0x80, 0x10, 0x80, 0xEB, 0x80, 0xEB, 0x80,
        0x51, 0x5A, 0x51, 0xF0, 0x80, 0x80, 0x80, 0x80 };
    unsigned int sy, i;
    for (sy = 0; sy < 8u; sy++)
        for (i = 0; i < 64u; i++)
            vput(SEC0 + (unsigned long)sy * SSTR + i, yb[i & 15u]);
    mmio_on(); w32(S_CKEY, 0); w32(S_CKUB, 0); w32(S_BUF, 0); compose(M_SOPQ, 0, 0);
    sec_geom(F_YCC, 0, WX, WY, WW, WW, WH); mmio_off();
    silent_row("yuv_ycbcr422", "px0-7=", WX, WY, 8);
    mmio_on(); sec_geom(F_YUV, 0, WX, WY, WW, WW, WH); mmio_off();
    silent_row("yuv_yuv422", "px0-7=", WX, WY, 8);
    mmio_on(); sec_geom(F_Y211, 0, WX, WY, WW, WW, WH); mmio_off();
    silent_row("yuv_yuv211", "px0-7=", WX, WY, 8);
}

/* 11. 2x horizontal stretch, 8 -> 16 (Table 10-2 values: DDA = -1, K1 = 7,
 *     K2 = -8), SFC 000.  The DDA step rule is not given: printed only. */
static unsigned long f_ramp(unsigned int sx, unsigned int sy)
{
    (void)sy;
    return ((unsigned long)(sx * 0x20u) << 16) | ((unsigned long)(0xE0u - sx * 0x20u) << 8) | 0x80u;
}
static void case_scale(void)
{
    fill24(SEC0, 4, f_ramp);
    mmio_on(); sec_geom(F_XRGB, 0, WX, WY, 8, 16, WH); mmio_off();
    silent_row("scale_h2x", "src=00E080+200000*i out0-15=", WX, WY, 16);
}

/* 9. Streams off (3916-3922, 11493-11497): a visible opaque window is set,
 *    then 8200 = C000 and CR67 bits 3-2 = 00 in retrace.  Nothing of the
 *    secondary may show.  Entries 1-4 (<= 10) make the VGA path's 6-to-8 bit
 *    DAC question (3426-3429) moot. */
static void case_off(unsigned char cr67)
{
    std_case(c24); mmio_off();
    mmio_on(); w32(S_FIFO, 0x0000C000UL); mmio_off();
    wait_vr();
    crtc_w(0x67, (unsigned char)(cr67 & ~0x0C));
    g_wx = g_wy = 2046; g_ww = g_wh = 0;
    judge("streams_off", RX, RY, RW, RH);
}

/* ================================================================== main */

static unsigned char mi[256];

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
    unsigned int rc, x, y, gran;
    unsigned long lin;
    unsigned char cr40, cr66, cr67, i;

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

    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); ir_w(0x3C4, 0x08, 0x06);
    cr40 = crtc_r(0x40); crtc_w(0x40, (unsigned char)(cr40 | 0x01));
    cr66 = crtc_r(0x66); crtc_w(0x66, (unsigned char)(cr66 & ~0x20));
    cr67 = crtc_r(0x67);

    /* DAC: PEL mask FF (8.2.1: the index is ANDed with it), entries 0-6 */
    out_byte(0x3C6, 0xFF);
    out_byte(0x3C8, 0);
    for (i = 0; i < 7u; i++) {
        out_byte(0x3C9, pal6[i][0]); out_byte(0x3C9, pal6[i][1]); out_byte(0x3C9, pal6[i][2]);
    }
    lin = 0;
    for (y = 0; y < SCR_H; y++)
        for (x = 0; x < SCR_W; x++)
            vput(lin++, pidx(x, y));

    /* enable (spec 3864-3868): CR67 bits 3-2 = 11 in retrace, then registers */
    wait_vr();
    crtc_w(0x67, (unsigned char)((cr67 & ~0x0C) | 0x0C));
    mmio_on(); sp_regs(); mmio_off();

    ut_settle(2);
    ut_capture(0x01, dims);
    say(TAG); say("mode=0101 gran="); dec(gran); say(" CR67="); hex(cr67, 2);
    say(" CR66="); hex(cr66, 2); say(" CR40="); hex(cr40, 2);
    say(" CR53="); hex(crtc_r(0x53), 2);
    say(" dims="); dec(dims[0]); emit('x'); dec(dims[1]); emit('\n');

    case_primary();
    case_psfc();
    case_formats();
    case_edges();
    case_ptop();
    case_blend();
    case_ckey_primary();
    case_p16();
    case_ckey_secondary();
    case_dbuf();
    case_yuv();
    case_scale();
    case_off(cr67);

    crtc_w(0x67, cr67); crtc_w(0x66, cr66); crtc_w(0x40, cr40);

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); emit('\n');
    finish();
    return 0;
}
