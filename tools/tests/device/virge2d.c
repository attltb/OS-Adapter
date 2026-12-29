/*
 * tools/tests/device/virge2d.c
 *
 * ViRGE/DX S3d 2D EXACT-PIXEL conformance suite — suite 2 of the spec
 * conformance track (docs/device/CONFORMANCE-VIRGE-DX.md §테스트 계획, part B).
 *
 * The judge is the SPEC.  Every expected pixel below is computed in this
 * program from the rules of the S3 ViRGE data book DB019-B (1996-08,
 * docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt — "spec NNNN" below is a
 * line number in that file) and compared with VRAM read back.  The ViRGE/DX &
 * GX delta book (1997-04) changes nothing in the 2D engine, so DB019-B stands
 * as written.  No emulator output is ever used as a reference.
 *
 * Row:  <case-id> PASS
 *       <case-id> FAIL x=<x> y=<y> got=<hh> want=<hh> nbad=<n>   (first mismatch)
 *       <case-id> SILENT <observation>   — the spec does not fix the result
 *       (a trailing " TMO" = the engine never reported idle; it was reset)
 * The check region of every case includes a margin around what is drawn, so
 * a write outside the rectangle is caught as well as a wrong pixel inside it.
 *
 * Environment.  VBE 0x101 (640x480x8) set by the card's own VBIOS (the ini
 * runs video_bios = real).  Extensions unlocked (CR38=48h, CR39=A5h, SR08=06h),
 * CR40 bit 0 (S3d registers, spec 18031-18033) and CR66 bit 0 (S3d engine,
 * spec 11424-11428) set.  The register file is reached through the old-MMIO
 * window, CR53 bits 4-3 = 10 (spec 5768-5779): A000:8000-FFFF registers,
 * A000:0000-7FFF image port.  ★While old MMIO is on, A0000 is NOT the
 * framebuffer — every prefill and readback happens with it off, through the
 * VBE window at bank 0.  All geometry stays inside the first 64 KB (rows
 * 0-101 at stride 640), so no bank switching is needed after the mode set.
 *
 * Ordering (spec 5909-5926): every register / image write first waits for a
 * free S3d FIFO slot (MM8504 bits 12-8, spec 15589-15594) and every case
 * waits for "FIFO empty and engine idle" (MM8504 bit 13 = 1, spec 15596-15598)
 * before old MMIO is switched off and VRAM is read.  Bounded waits: on a
 * timeout the engine is soft-reset (MM8504 W bits 15-14 = 10 then 01, spec
 * 15693-15699) and the row is marked TMO.
 *
 * The DOS screen is graphics while the suite runs, so rows go to VGAREP.TXT
 * and port 0xE9 as they are produced and to the screen only after mode 3 is
 * restored at the end.
 *
 *   tools/verify-vga.sh virge2d          (both axes)
 *   tools/verify-vga.sh --ours virge2d   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VIRGE2D] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

/* AX=4F02h BX=mode — the real S3 VBIOS programs the enhanced CRTC itself. */
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

/* AX=4F05h BH=0 BL=0 (set window A) DX=window in 64 KB units. */
extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = "mov ax, 4F05h" "xor bx, bx" "int 10h" \
    parm [dx] value [ax] modify [bx cx dx si di];

#define SCR_STR 640u            /* byte stride of VBE 0x101 */
#define NROWS   102u            /* rows 0-101 = first 64 KB */

/* ------------------------------------------------------------------ report */

static char line[128];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[6144];          /* replayed on the text screen at the end */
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

/* ------------------------------------------------------------ VGA / CRTC */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }

/* ------------------------------------------------------------ framebuffer
 * Valid only while old MMIO is OFF (A0000 = VBE window, bank 0). */

static unsigned char fb_rd(unsigned int x, unsigned int y)
{ return *(unsigned char far *)MK_FP(0xA000, y * SCR_STR + x); }
static void fb_wr(unsigned int x, unsigned int y, unsigned char v)
{ *(unsigned char far *)MK_FP(0xA000, y * SCR_STR + x) = v; }

/* The destination prefill D(x,y), used everywhere.  Every 8th column holds
 * the classic ROP probe values: rows y%4 = 0,1 hold AA/55 (destination rows of
 * the ROP sweeps), rows y%4 = 2,3 hold CC/33 (their source band).  With P = F0
 * that one pixel evaluates all 8 rows of a ROP truth table at once (Appendix
 * A: P=F0, S=CC, D=AA gives the ROP code itself).  The other columns are a
 * non-linear hash so misplaced, smeared or mirrored data shows up. */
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

/* ---------------------------------------------------------------- MMIO
 * Single 32-bit stores/loads (a C long store is two word writes — s3blit.c). */

unsigned long g_v32;

extern void mm_st(unsigned int off);
#pragma aux mm_st = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [bx] modify [ax];
extern void mm_ld(unsigned int off);
#pragma aux mm_ld = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, es:[bx]" "mov g_v32, eax" "pop es" parm [bx] modify [ax];

/* CR53 bits 4-3 = 10: old MMIO only, window at A0000 (CR53_5 = 0). */
static unsigned char cr53_saved;
static void mmio_on(void)
{
    cr53_saved = crtc_r(0x53);
    crtc_w(0x53, (unsigned char)((cr53_saved & ~0x38) | 0x10));
}
static void mmio_off(void) { crtc_w(0x53, cr53_saved); }

#define MM_SUBSYS 0x8504u

static unsigned int g_tmo_case;     /* a wait in this case timed out */

static unsigned long st_rd(void) { mm_ld(MM_SUBSYS); return g_v32; }
static unsigned int fifo_free(unsigned long st) { return (unsigned int)(st >> 8) & 0x1Fu; }

static void engine_reset(void)
{
    g_v32 = 0x8000UL; mm_st(MM_SUBSYS);     /* bits 15-14 = 10: reset  (spec 15693-15699) */
    g_v32 = 0x4000UL; mm_st(MM_SUBSYS);     /* bits 15-14 = 01: enable */
}
static void w32(unsigned int off, unsigned long v)
{
    unsigned int t = 0;
    while (fifo_free(st_rd()) == 0u)
        if (++t == 0u) { g_tmo_case = 1; break; }
    g_v32 = v; mm_st(off);
}
static void wait_idle(void)
{
    unsigned int t = 0;
    unsigned long st;
    for (;;) {
        st = st_rd();
        if ((st & 0x2000UL) && fifo_free(st) == 16u) return;   /* idle, FIFO empty */
        if (++t == 0u) break;
    }
    g_tmo_case = 1;
    engine_reset();
}

/* ------------------------------------------------- S3d 2D register file
 * Table 19-1 (spec 11775-11822).  The A4xx view is used for BitBLT / fill,
 * A8xx for lines and ACxx for polygons, as the spec's own examples do; the
 * three views of a mnemonic are one register (spec 11760-11765). */
#define R_PAT       0xA100u     /* colour pattern RAM, 8 bpp: 16 dwords (11835-11853) */
#define R_SRC_BASE  0xA4D4u
#define R_DST_BASE  0xA4D8u
#define R_CLIP_LR   0xA4DCu
#define R_CLIP_TB   0xA4E0u
#define R_STRIDE    0xA4E4u
#define R_MPAT0     0xA4E8u
#define R_MPAT1     0xA4ECu
#define R_PAT_BG    0xA4F0u
#define R_PAT_FG    0xA4F4u
#define R_SRC_BG    0xA4F8u
#define R_SRC_FG    0xA4FCu
#define R_CMD       0xA500u
#define R_RWH       0xA504u
#define R_RSRC      0xA508u
#define R_RDEST     0xA50Cu

/* CMD_SET bits (spec 12262-12431) */
#define C_AE    0x00000001UL    /* autoexecute                   12271-12287 */
#define C_HC    0x00000002UL    /* hardware clipping             12289-12294 */
#define C_DE    0x00000020UL    /* draw enable                   12303-12309 */
#define C_MS    0x00000040UL    /* mono source                   12311-12313 */
#define C_IDS   0x00000080UL    /* image data source = CPU       12322-12329 */
#define C_MP    0x00000100UL    /* mono pattern                  12331-12338 */
#define C_TP    0x00000200UL    /* transparent                   12340-12355 */
#define ITA(n)  ((unsigned long)(n) << 10)   /* 00 byte 01 word 10 dword  12357-12370 */
#define FDO(n)  ((unsigned long)(n) << 12)   /* first dword offset       12380-12384 */
#define ROP(r)  (((unsigned long)(r) & 0xFFUL) << 17)                 /* 12388-12398 */
#define C_XP    0x02000000UL    /* left to right                 12400-12402 */
#define C_YP    0x04000000UL    /* top to bottom                 12404-12406 */
#define CMD(n)  ((unsigned long)(n) << 27)   /* 2D COMMAND                12408-12427 */
#define K_BLT   CMD(0)
#define K_FILL  CMD(2)
#define K_LINE  CMD(3)
#define K_POLY  CMD(5)
#define K_NOP   CMD(15)
/* DEST FORMAT 000 = 8 bpp (12296-12297).  XP=YP=1 wherever the direction is
 * not the thing under test: "left to right / top to bottom from the upper-left
 * corner" is then the meaning under every reading (12400-12406, 12508-12529). */
#define F8      (C_DE | C_XP | C_YP)

#define XY(x, y) (((unsigned long)(x) << 16) | (unsigned long)(y))

/* Appendix A (spec 17030-17236): bit i of the ROP code is the result for the
 * operand combination i = (P<<2)|(S<<1)|D — i.e. the code is the ROP applied
 * to P=F0, S=CC, D=AA.  Checked against the reverse-Polish listing:
 *   03 PSon  = ~(P|S): true for i = 0,1        -> 0000 0011 = 03
 *   0A DPna  = D&~P:   true for i = 1,3        -> 0000 1010 = 0A
 *   30 PSna  = P&~S:   true for i = 4,5        -> 0011 0000 = 30
 *   3C PSx   = P^S:    true for i = 2,3,4,5    -> 0011 1100 = 3C
 *   11 DSon  = ~(D|S): true for i = 0,4        -> 0001 0001 = 11
 *   CC S, F0 P, AA D, 5A PDx, 66 DSx, 00 0, FF 1 likewise.  (The catalog
 * evaluated all 256 RPN strings this way: 256/256 equal their code.) */
static unsigned char rop3(unsigned char rop, unsigned char p, unsigned char s, unsigned char d)
{
    unsigned char r = 0;
    unsigned int i;
    for (i = 0; i < 8u; i++)
        if (rop & (1u << i))
            r |= (unsigned char)(((i & 4u) ? p : ~p) & ((i & 2u) ? s : ~s) & ((i & 1u) ? d : ~d));
    return r;
}

/* ------------------------------------------------------------ judging */

typedef unsigned int (*wantfn)(unsigned int x, unsigned int y);
#define DC 0x100u               /* don't care: the spec does not fix this pixel */

static unsigned int n_pass, n_fail, n_silent, n_tmo;
static unsigned int f_x, f_y, f_want;
static unsigned char f_got;

static unsigned int scan(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h, wantfn f)
{
    unsigned int x, y, want, n = 0;
    unsigned char got;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) {
            want = f(x, y);
            if (want == DC) continue;
            got = fb_rd(x, y);
            if (got != (unsigned char)want) {
                if (!n) { f_x = x; f_y = y; f_got = got; f_want = want; }
                n++;
            }
        }
    return n;
}
static void verdict(const char *id, unsigned int n)
{
    say(id);
    if (!n) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL x="); dec(f_x); say(" y="); dec(f_y);
        say(" got="); hex(f_got, 2); say(" want="); hex(f_want, 2);
        say(" nbad="); dec(n);
        n_fail++;
    }
    if (g_tmo_case) { say(" TMO"); n_tmo++; }
}
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w, unsigned int h, wantfn f)
{
    verdict(id, scan(x0, y0, w, h, f));
    emit('\n');
}

/* --------------------------------------------------------- case frame */

static void setup(void)
{
    /* NOP with AE=0 first: disarms any autoexecute left armed (12286-12287),
     * so the parameter writes below cannot fire a stale command. */
    w32(R_CMD, K_NOP);
    w32(R_SRC_BASE, 0);
    w32(R_DST_BASE, 0);
    w32(R_CLIP_LR, XY(0, 639));             /* §19: 26-16 LEFT, 10-0 RIGHT (11946-11960) */
    w32(R_CLIP_TB, XY(0, 479));             /* 26-16 TOP, 10-0 BOTTOM (11980-11997) */
    w32(R_STRIDE, XY(SCR_STR, SCR_STR));    /* 27-16 DEST, 11-0 SRC (12001-12032) */
    w32(R_MPAT0, 0xFFFFFFFFUL);
    w32(R_MPAT1, 0xFFFFFFFFUL);
}
static void cbegin(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    prefill(x0, y0, w, h);
    g_tmo_case = 0;
    mmio_on();
    setup();
}
static void cend(void)
{
    wait_idle();
    mmio_off();
}

/* RWIDTH_HEIGHT: 26-16 = W-1 ("0 equals 1 pixel", 12465), 10-0 = H ("1 equals
 * 1 line", 12457).  With AE=0 the command runs when CMD_SET is written
 * (12274-12275, 5996-5999), so parameters go first — the order of the spec's
 * "Autoexecute Off" examples (6180-6189). */
static void rect(unsigned long cmd, unsigned int dx, unsigned int dy,
                 unsigned int w, unsigned int h, unsigned int sx, unsigned int sy)
{
    w32(R_RWH, XY(w - 1u, h));
    w32(R_RSRC, XY(sx, sy));
    w32(R_RDEST, XY(dx, dy));
    w32(R_CMD, cmd);
}

/* per-case parameters shared with the want functions */
static unsigned int g_x0, g_y0, g_w, g_h;
static int g_ox, g_oy;              /* source - destination, for copies */
static unsigned char g_col, g_fg, g_bg, g_key;
static unsigned int g_tp;

static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }

static unsigned int want_same(unsigned int x, unsigned int y) { return dval(x, y); }
static unsigned int want_fill(unsigned int x, unsigned int y)
{ return in_rect(x, y) ? g_col : dval(x, y); }
static unsigned int want_copy(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dval(x, y);
    return dval((unsigned int)((int)x + g_ox), (unsigned int)((int)y + g_oy));
}

static unsigned int want_copy_keyed(unsigned int x, unsigned int y)
{
    unsigned int src;
    if (!in_rect(x, y)) return dval(x, y);
    src = dval((unsigned int)((int)x + g_ox), (unsigned int)((int)y + g_oy));
    return src == g_key ? dval(x, y) : src;
}

/* =================================================================== 1
 * Screen-to-screen BitBLT, all 256 ROPs (rows 2-17).
 *
 * BitBLT takes all three operands (6080-6094, 12393).  P comes from the mono
 * pattern with every bit 1, i.e. PAT_FG everywhere (Mono Pattern Case 1,
 * 6357-6385; bit = 1 selects PAT_FG, 12131-12137) — so the result does not
 * depend on the pattern origin, which the spec leaves open.  P = F0.
 * Cell for ROP i: 8x2 at x = (i%80)*8, y = 4 + (i/80)*4; source = same x at
 * rows 2-3.  Column 0 of each cell sees S=CC/D=AA and S=33/D=55 (see dval).
 */
static unsigned int want_rop_blt(unsigned int x, unsigned int y)
{
    unsigned int r, i;
    if (y < 4u || ((y - 4u) & 3u) >= 2u) return dval(x, y);
    r = (y - 4u) & 3u;
    i = ((y - 4u) >> 2) * 80u + (x >> 3);
    if (i > 255u) return dval(x, y);
    return rop3((unsigned char)i, 0xF0, dval(x, 2u + r), dval(x, y));
}
static void case_blt_rop(void)
{
    unsigned int i, cx, cy, n, bad = 0, first = 0;
    cbegin(0, 2, 640, 16);
    w32(R_PAT_FG, 0xF0);
    w32(R_PAT_BG, 0x0F);
    for (i = 0; i < 256u; i++) {
        cx = (i % 80u) * 8u;
        cy = 4u + (i / 80u) * 4u;
        rect(K_BLT | F8 | C_MP | ROP(i), cx, cy, 8, 2, cx, 2);
    }
    cend();
    for (i = 0; i < 256u; i++) {
        n = scan((i % 80u) * 8u, 4u + (i / 80u) * 4u, 8, 2, want_rop_blt);
        if (n) { if (!bad) first = i; bad++; }
    }
    verdict("blt_rop256", scan(0, 2, 640, 16, want_rop_blt));
    if (bad) { say(" rop="); hex(first, 2); say(" badrops="); dec(bad); }
    emit('\n');
}

/* =================================================================== 2
 * Rectangle fill, the 16 ROPs without S (rows 20-21).
 *
 * "Only ROPs that do not contain a source can be used" (6540-6541, 12393-12395)
 * — for the other 240 S is undefined, so they are not run.  "If the ROP
 * contains a pattern … the pattern value is forced to a 1 by the hardware,
 * selecting the pattern foreground color" (6541-6542, 12395-12398, 12137-12138):
 * the mono pattern is set to a checkerboard with PAT_BG = 0F and PAT_FG = F0,
 * so obeying the pattern would show.  MP=1 as required (6556-6557, 12337-12338).
 * A ROP is S-free iff bit i = bit i^2 for all i: (r & 33h) == ((r >> 2) & 33h).
 */
static unsigned char sfree[16];
static unsigned int want_rop_fill(unsigned int x, unsigned int y)
{
    if (y < 20u || y > 21u || x >= 128u) return dval(x, y);
    return rop3(sfree[x >> 3], 0xF0, 0x00, dval(x, y));
}
static void case_fill_rop(void)
{
    unsigned int r, n = 0;
    for (r = 0; r < 256u; r++)
        if ((r & 0x33u) == ((r >> 2) & 0x33u) && n < 16u) sfree[n++] = (unsigned char)r;
    cbegin(0, 19, 136, 4);
    w32(R_MPAT0, 0xAA55AA55UL);
    w32(R_MPAT1, 0xAA55AA55UL);
    w32(R_PAT_FG, 0xF0);
    w32(R_PAT_BG, 0x0F);
    for (r = 0; r < 16u; r++)
        rect(K_FILL | F8 | C_MP | ROP(sfree[r]), r * 8u, 20, 8, 2, 0, 0);
    cend();
    judge("fill_rop16", 0, 19, 136, 4, want_rop_fill);
}

/* =================================================================== 3
 * Patterns (rows 24-31).  Destinations at x, y multiples of 8 with DEST_BASE
 * = 0, so a screen-anchored, base-anchored or rectangle-anchored pattern all
 * index the same way: the origin rule is spec-silent (catalog part B §5) and
 * is reported separately, unjudged.
 *
 * Mono pattern bit order (12036-12080): MONO_PAT_0 bits 7-0 = line 1 with
 * bit 7 the leftmost pixel ("L10" … "L17"), bits 15-8 = line 2 …; MONO_PAT_1
 * = lines 5-8.  Bit 1 -> PAT_FG (12131-12137), bit 0 -> PAT_BG (12091-12097).
 * Colour pattern 8 bpp (11847-11853): pixel (x,y) = byte y*8+x from A100,
 * low byte first.  The rows are deliberately not bit-palindromes.
 */
static const unsigned char MP8[8] = { 0x80, 0x41, 0x23, 0x17, 0x0F, 0xF1, 0x3C, 0x06 };
static unsigned char g_rop;
static unsigned long mp_lo(void)
{ return MP8[0] | ((unsigned long)MP8[1] << 8) | ((unsigned long)MP8[2] << 16) | ((unsigned long)MP8[3] << 24); }
static unsigned long mp_hi(void)
{ return MP8[4] | ((unsigned long)MP8[5] << 8) | ((unsigned long)MP8[6] << 16) | ((unsigned long)MP8[7] << 24); }
static unsigned char mpbit(unsigned int px, unsigned int py)   /* pattern coords 0-7 */
{ return (unsigned char)((MP8[py & 7u] >> (7u - (px & 7u))) & 1u); }
static unsigned char cpat(unsigned int k) { return (unsigned char)(k * 0x45u + 0x1Bu); }

static unsigned int want_pat_mono(unsigned int x, unsigned int y)
{
    unsigned char p;
    if (!in_rect(x, y)) return dval(x, y);
    p = mpbit(x - g_x0, y - g_y0) ? g_fg : g_bg;
    return rop3(g_rop, p, dval(x, y), dval(x, y));
}
static unsigned int want_pat_color(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dval(x, y);
    return cpat(((y - g_y0) & 7u) * 8u + ((x - g_x0) & 7u));   /* ROP F0 = P */
}
static void pat_regs(void)
{
    unsigned int j;
    w32(R_MPAT0, mp_lo());
    w32(R_MPAT1, mp_hi());
    w32(R_PAT_FG, 0x2B);
    w32(R_PAT_BG, 0xD4);
    for (j = 0; j < 16u; j++)
        w32(R_PAT + j * 4u, cpat(j * 4u) | ((unsigned long)cpat(j * 4u + 1u) << 8) |
                            ((unsigned long)cpat(j * 4u + 2u) << 16) | ((unsigned long)cpat(j * 4u + 3u) << 24));
}
static void case_patterns(void)
{
    unsigned int x, y, scrn = 0, rel = 0;
    unsigned char got, ps, pr;

    g_fg = 0x2B; g_bg = 0xD4;

    /* pat_mono: PATCOPY (F0) with the mono pattern, screen source (6357-6385). */
    cbegin(0, 23, 20, 10);
    pat_regs();
    rect(K_BLT | F8 | C_MP | ROP(0xF0), 0, 24, 16, 8, 0, 24);
    cend();
    g_x0 = 0; g_y0 = 24; g_w = 16; g_h = 8; g_rop = 0xF0;
    judge("pat_mono", 0, 23, 20, 10, want_pat_mono);

    /* pat_color: PATCOPY with the 8 bpp colour pattern RAM (MP=0, 6171-6211). */
    cbegin(21, 23, 22, 10);
    pat_regs();
    rect(K_BLT | F8 | ROP(0xF0), 24, 24, 16, 8, 24, 24);
    cend();
    g_x0 = 24; g_y0 = 24; g_w = 16; g_h = 8;
    judge("pat_color", 21, 23, 22, 10, want_pat_color);

    /* pat_mono_pdx: ROP 5A = PDx — fg/bg selection feeding a ROP with D. */
    cbegin(45, 23, 22, 10);
    pat_regs();
    rect(K_BLT | F8 | C_MP | ROP(0x5A), 48, 24, 16, 8, 48, 24);
    cend();
    g_x0 = 48; g_y0 = 24; g_w = 16; g_h = 8; g_rop = 0x5A;
    judge("pat_mono_pdx", 45, 23, 22, 10, want_pat_mono);

    /* pat_origin — SILENT.  Same PATCOPY at (78,26), not a multiple of 8.  The
     * spec only says "8x8 array" (6084); whether the pattern is anchored
     * to the screen or to the rectangle is not stated.  Count which reading
     * each of the 32 pixels agrees with; judge nothing. */
    cbegin(76, 25, 12, 6);
    pat_regs();
    rect(K_BLT | F8 | C_MP | ROP(0xF0), 78, 26, 8, 4, 78, 26);
    cend();
    for (y = 26; y < 30u; y++)
        for (x = 78; x < 86u; x++) {
            got = fb_rd(x, y);
            ps = mpbit(x, y) ? g_fg : g_bg;               /* screen-anchored */
            pr = mpbit(x - 78u, y - 26u) ? g_fg : g_bg;   /* rectangle-anchored */
            if (got == ps) scrn++;
            if (got == pr) rel++;
        }
    say("pat_origin SILENT screen="); dec(scrn); say(" rect="); dec(rel); say(" of=32");
    if (g_tmo_case) say(" TMO");
    emit('\n'); n_silent++;
}

/* =================================================================== 4
 * Overlapping screen-to-screen BitBLT, the four cases of Table 15-2 / Figure
 * 15-2 (6131-6141, 6112-6122): "if the drawing direction is negative, add
 * [rectangle dimension -1] in that direction to the normal source/destination
 * location".  With the right direction the source is read before it is
 * overwritten (6108-6110), so the destination must hold the ORIGINAL source.
 * W=12, H=6, offsets of 3 columns and 2 rows.  Rows 34-47, x 0-159.
 */
static void case_overlap(void)
{
    static const char *const ID[4] = { "blt_ovl1_xpyp", "blt_ovl2_xnyn", "blt_ovl3_xnyp", "blt_ovl4_xpyn" };
    /* x1,y1 = source top-left, x2,y2 = destination top-left (relative to B) */
    static const unsigned char X1[4] = { 8, 5, 5, 8 }, Y1[4] = { 38, 36, 38, 36 };
    static const unsigned char X2[4] = { 5, 8, 8, 5 }, Y2[4] = { 36, 38, 36, 38 };
    static const unsigned char XP[4] = { 1, 0, 0, 1 }, YP[4] = { 1, 0, 1, 0 };
    unsigned int c, b, x1, y1, x2, y2, sx, sy, dx, dy;
    const unsigned int W = 12, H = 6;

    for (c = 0; c < 4u; c++) {
        b = c * 40u;
        x1 = b + X1[c]; y1 = Y1[c]; x2 = b + X2[c]; y2 = Y2[c];
        sx = XP[c] ? x1 : x1 + W - 1u;  sy = YP[c] ? y1 : y1 + H - 1u;
        dx = XP[c] ? x2 : x2 + W - 1u;  dy = YP[c] ? y2 : y2 + H - 1u;
        cbegin(b, 34, 32, 14);
        rect(K_BLT | C_DE | (XP[c] ? C_XP : 0) | (YP[c] ? C_YP : 0) | ROP(0xCC), dx, dy, W, H, sx, sy);
        cend();
        g_x0 = x2; g_y0 = y2; g_w = W; g_h = H;
        g_ox = (int)x1 - (int)x2; g_oy = (int)y1 - (int)y2;
        judge(ID[c], b, 34, 32, 14, want_copy);
    }
}

/* =================================================================== 5
 * SRC_BASE / DEST_BASE / strides (11879-11935, 12001-12032).  SRC_BASE is the
 * VRAM address of source pixel (0,0) and the source stride the byte distance
 * of vertically adjacent source pixels; likewise for the destination.  Source
 * base 640*40+168 with stride 320, destination base 640*52 with stride 1280
 * (so the destination rows land on every other screen row and the rows in
 * between must stay untouched).  Bases are quadword aligned, strides have bits
 * 2-0 = 000 as required.  HC = 0.
 */
#define BB_SRC  (640UL * 40UL + 168UL)
#define BB_DST  (640UL * 52UL)
static unsigned int want_base(unsigned int x, unsigned int y)
{
    unsigned long lin = (unsigned long)y * SCR_STR + x, rel, s;
    unsigned int ddx, ddy;
    if (lin < BB_DST) return dval(x, y);
    rel = lin - BB_DST;
    ddy = (unsigned int)(rel / 1280UL); ddx = (unsigned int)(rel % 1280UL);
    if (ddx < 8u || ddx >= 24u || ddy >= 4u) return dval(x, y);
    /* dest (ddx,ddy) <- source (4 + ddx-8, 1 + ddy) */
    s = BB_SRC + (unsigned long)(1u + ddy) * 320UL + (4u + ddx - 8u);
    return dval((unsigned int)(s % SCR_STR), (unsigned int)(s / SCR_STR));
}
static void case_base(void)
{
    cbegin(0, 51, 32, 9);
    w32(R_SRC_BASE, BB_SRC);
    w32(R_DST_BASE, BB_DST);
    w32(R_STRIDE, XY(1280, 320));
    rect(K_BLT | F8 | ROP(0xCC), 8, 0, 16, 4, 4, 1);
    cend();
    judge("blt_base_stride", 0, 51, 32, 9, want_base);
}

/* =================================================================== 6
 * Clipping (11939-11997, 12289-12294): with HC=1 a pixel is drawn only if
 * LEFT <= x <= RIGHT and TOP <= y <= BOTTOM ("first/last pixel/line to be
 * drawn", 11954, 11960, 11989, 11995); with HC=0 the limits have no effect.
 * ★CLIP_L_R field layout is contradictory: §19 11946-11960 says 10-0 RIGHT,
 * 26-16 LEFT; Table B-5 18063-18066 says 10-0 Left, 26-16 Right.  The chapter
 * wins over the table (judging rule), so §19 is used.  clip_lr_eq programs
 * L = R, which reads the same under both layouts.
 * Fill 16x8 at (X0,52), X0 = 64 + 24k, colour C3.
 */
static unsigned int g_cl, g_cr, g_ct, g_cb, g_hc;
static unsigned int want_clip(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dval(x, y);
    if (g_hc && (x < g_cl || x > g_cr || y < g_ct || y > g_cb)) return dval(x, y);
    return g_col;
}
static void case_clip(void)
{
    static const char *const ID[7] = { "clip_left", "clip_right", "clip_top", "clip_bottom",
                                       "clip_lr_eq", "clip_outside", "clip_hc0" };
    unsigned int k, x0;
    for (k = 0; k < 7u; k++) {
        x0 = 64u + 24u * k;
        g_cl = 0; g_cr = 639; g_ct = 0; g_cb = 479; g_hc = 1;
        switch (k) {
        case 0: g_cl = x0 + 5u; break;
        case 1: g_cr = x0 + 10u; break;
        case 2: g_ct = 55; break;
        case 3: g_cb = 56; break;
        case 4: g_cl = g_cr = x0 + 7u; break;
        case 5: g_cl = 600; break;                         /* rectangle fully left of it */
        case 6: g_cl = g_cr = x0 + 7u; g_ct = g_cb = 55; g_hc = 0; break;
        }
        g_x0 = x0; g_y0 = 52; g_w = 16; g_h = 8; g_col = 0xC3;
        cbegin(x0 - 3u, 51, 22, 10);
        w32(R_CLIP_LR, XY(g_cl, g_cr));
        w32(R_CLIP_TB, XY(g_ct, g_cb));
        w32(R_PAT_FG, g_col);
        rect(K_FILL | F8 | C_MP | ROP(0xF0) | (g_hc ? C_HC : 0), x0, 52, 16, 8, 0, 0);
        cend();
        judge(ID[k], x0 - 3u, 51, 22, 10, want_clip);
    }
}

/* ============================================================ image data
 * CPU -> screen (IDS=1).  Bytes go to the image port in address order as
 * little-endian dwords (an application bitmap copied with MOVSD: 6259-6264,
 * 5776-5779).  Line layout (12357-12370): every transfer is dwords; after the
 * end of a line the next line starts at the next byte (ITA 00), at the next
 * word (01: "an upper word … will be used to begin the next line") or at the
 * next dword (10: the rest of the dword is discarded).  FDO (12380-12384)
 * skips 0-3 bytes of the FIRST dword only.
 *
 * Mono data (MS=1): bit 1 -> SRC_FG, bit 0 -> SRC_BG (12177-12179, 12218-12219).
 * The order of the bits inside a byte is NOT stated anywhere (catalog part B
 * §5).  Every mono byte used here is a bit-palindrome (81, A5, E7) and every
 * mono dword repeats one byte unless the case is about byte position, so the
 * expected pixels are the same for MSB-first and LSB-first readings.
 */
static unsigned char g_img[96];
static unsigned int g_ls[8];         /* stream position (bits) of each line start */
static unsigned int g_mono;

static unsigned char imgb(unsigned int k) { return (unsigned char)(k * 0x3Bu + 0x11u); }

/* returns the number of dwords the transfer consumes */
static unsigned int layout(unsigned int w, unsigned int h, unsigned int ita, unsigned int fdo, unsigned int mono)
{
    unsigned int y, pos = fdo * 8u, al = (ita == 0u) ? 8u : (ita == 1u) ? 16u : 32u;
    for (y = 0; y < h; y++) {
        g_ls[y] = pos;
        pos += mono ? w : w * 8u;
        if (y + 1u < h) pos = (pos + al - 1u) / al * al;
    }
    return (pos + 31u) / 32u;
}
static void img_send(unsigned int n)
{
    unsigned int i;
    for (i = 0; i < n; i++)
        w32((i * 4u) & 0x7FFCu,
            g_img[i * 4u] | ((unsigned long)g_img[i * 4u + 1u] << 8) |
            ((unsigned long)g_img[i * 4u + 2u] << 16) | ((unsigned long)g_img[i * 4u + 3u] << 24));
}
static unsigned int want_img(unsigned int x, unsigned int y)
{
    unsigned int p;
    unsigned char c;
    if (!in_rect(x, y)) return dval(x, y);
    if (g_mono) {
        p = g_ls[y - g_y0] + (x - g_x0);
        if ((g_img[p >> 3] >> (7u - (p & 7u))) & 1u) return g_fg;
        return g_tp ? dval(x, y) : g_bg;          /* TP: bit 0 leaves D (12344-12346) */
    }
    p = (g_ls[y - g_y0] >> 3) + (x - g_x0);
    c = g_img[p];
    if (g_tp && c == g_key) return dval(x, y);    /* TP colour: match -> not updated (12346-12350) */
    return c;
}
/* one CPU-source case: geometry in g_x0.., data already in g_img */
static void img_case(const char *id, unsigned long cmdx, unsigned int ita, unsigned int fdo)
{
    unsigned int n = layout(g_w, g_h, ita, fdo, g_mono);
    cbegin(g_x0 - 2u, g_y0 - 1u, g_w + 4u, g_h + 2u);
    w32(R_SRC_FG, ((unsigned long)g_fg << 8) | g_fg);   /* 8 bpp: DATA1 and DATA2 (12243) */
    w32(R_SRC_BG, g_bg);
    if (g_tp && !g_mono) w32(R_SRC_FG, ((unsigned long)g_key << 8) | g_key);
    rect(K_BLT | F8 | C_IDS | (g_mono ? C_MS : 0) | (g_tp ? C_TP : 0) | ITA(ita) | FDO(fdo) |
         ROP(0xCC) | cmdx, g_x0, g_y0, g_w, g_h, 0, 0);
    img_send(n);
    cend();
    judge(id, g_x0 - 2u, g_y0 - 1u, g_w + 4u, g_h + 2u, want_img);
}
static void set_geo(unsigned int x, unsigned int y, unsigned int w, unsigned int h)
{ g_x0 = x; g_y0 = y; g_w = w; g_h = h; }
static void fill_imgb(void)
{ unsigned int k; for (k = 0; k < sizeof g_img; k++) g_img[k] = imgb(k); }
static void fill_mono(unsigned long d0, unsigned long d1)
{
    unsigned int k;
    for (k = 0; k < 4u; k++) {
        g_img[k] = (unsigned char)(d0 >> (k * 8u));
        g_img[4u + k] = (unsigned char)(d1 >> (k * 8u));
    }
}

/* =================================================================== 7
 * CPU colour image (Colour/Mono Pattern Case 2, 6220-6303, 6395-6481), rows 71-79.
 * ITA 00 for colour is not run: the spec calls byte alignment "used only for
 * mono source data" (12369-12370) — whether it is defined for colour is open.
 */
static void case_img_color(void)
{
    g_mono = 0; g_tp = 0;
    fill_imgb();
    set_geo(2, 72, 5, 3);   img_case("img_c_dword", 0, 2, 0);   /* lines at bytes 0, 8, 16 */
    set_geo(14, 72, 5, 3);  img_case("img_c_word", 0, 1, 0);    /* lines at bytes 0, 6, 12 */
    set_geo(26, 72, 5, 2);  img_case("img_c_fdo1", 0, 2, 1);    /* 1..5, then 8.. */
    set_geo(38, 72, 5, 2);  img_case("img_c_fdo2", 0, 2, 2);
    set_geo(50, 72, 5, 2);  img_case("img_c_fdo3", 0, 2, 3);
    set_geo(62, 72, 3, 3);  img_case("img_c_fdo2_word", 0, 1, 2);  /* 2..4, 6..8, 10..12 */
    set_geo(72, 72, 20, 4); img_case("img_c_wide", 0, 2, 0);   /* 5 dwords per line */
}

/* =================================================================== 8
 * CPU mono image (Colour/Mono Pattern Case 3, 6313-6347 / 6491-6527), rows
 * 71-79.  SRC_FG 4C, SRC_BG 93, ROP CC (S).
 */
static void case_img_mono(void)
{
    g_mono = 1; g_tp = 0; g_fg = 0x4C; g_bg = 0x93;
    /* ITA 00, W=12: line 1 starts at the next byte (bit 16), one dword in all. */
    fill_mono(0x81818181UL, 0); set_geo(100, 72, 12, 2); img_case("img_m_byte", 0, 0, 0);
    /* ITA 01, W=8: lines at bits 0,16 | 32,48 — two dwords, lines 0-1 = 81, 2-3 = E7. */
    fill_mono(0x81818181UL, 0xE7E7E7E7UL); set_geo(118, 72, 8, 4); img_case("img_m_word", 0, 1, 0);
    /* ITA 10, W=8: one line per dword. */
    fill_mono(0x81818181UL, 0xE7E7E7E7UL); set_geo(132, 72, 8, 2); img_case("img_m_dword", 0, 2, 0);
    /* FDO 10 + ITA 00: bytes 00 00 81 E7 -> line 0 = byte 2 (81), line 1 = byte 3 (E7).
     * "Start with the third byte" read as address order (little-endian addressing, 5814). */
    fill_mono(0xE7810000UL, 0); set_geo(146, 72, 8, 2); img_case("img_m_fdo2", 0, 0, 2);
}

/* =================================================================== 9
 * Transparency, Draw Enable, autoexecute (rows 63-71).
 */
static void case_tp_de_ae(void)
{
    unsigned int x, y, rd = 0, lu = 0;

    /* tp_blt_screen: a screen-source SRCCOPY with TP=1 skips the source pixels
     * equal to SRC_FG — the colour key.  ★Against the book: 12352 says TP «is
     * effective only when bit 7 [IDS] … is set to 1», and this case used to
     * expect every pixel copied.  The Win98 ViRGE DirectDraw driver does its
     * colour-keyed blits exactly this way (VRAM→VRAM, TP=1, key in SRC_FG —
     * DH4PK Type V, 2026-11-01), so the silicon honours it; 86Box agrees.
     * vbe.c §tp-screen-source. */
    cbegin(0, 63, 18, 8);
    w32(R_SRC_FG, ((unsigned long)dval(1, 64) << 8) | dval(1, 64));
    rect(K_BLT | F8 | C_TP | ROP(0xCC), 0, 67, 16, 2, 0, 64);
    cend();
    g_x0 = 0; g_y0 = 67; g_w = 16; g_h = 2; g_ox = 0; g_oy = -3;
    g_key = dval(1, 64);
    judge("tp_blt_screen", 0, 63, 18, 8, want_copy_keyed);

    /* mono colour expand without and with TP (12340-12346): TP=1 leaves the
     * destination where the image bit is 0.  W=32: one A5/81 dword per line. */
    g_mono = 1; g_fg = 0x3E; g_bg = 0x77;
    fill_mono(0xA5A5A5A5UL, 0x81818181UL);
    g_tp = 0; set_geo(24, 64, 32, 2); img_case("mono_cpu_opaque", 0, 2, 0);
    g_tp = 1; set_geo(62, 64, 32, 2); img_case("mono_cpu_tp", 0, 2, 0);

    /* tp_color_cpu: colour image, TP=1, 8 bpp — a byte equal to SRC_FG (DATA1
     * and DATA2, 12243) is not written (12219-12222, 12346-12350). */
    g_mono = 0; g_tp = 1; g_key = 0x6D;
    fill_imgb();
    for (x = 0; x < 16u; x += 3u) g_img[x] = g_key;
    set_geo(100, 64, 8, 2); img_case("tp_color_cpu", 0, 2, 0);
    g_tp = 0;

    /* DE = 0 (12303-12309): "Don't update screen"; the command still runs. */
    cbegin(122, 63, 20, 6);
    w32(R_PAT_FG, 0x99);
    rect(K_FILL | (F8 & ~C_DE) | C_MP | ROP(0xF0), 124, 64, 16, 4, 0, 0);
    cend();
    judge("de0_fill", 122, 63, 20, 6, want_same);

    cbegin(146, 63, 12, 6);
    rect(K_BLT | (F8 & ~C_DE) | ROP(0xCC), 148, 66, 8, 2, 148, 64);
    cend();
    judge("de0_blt", 146, 63, 12, 6, want_same);

    cbegin(162, 63, 12, 4);
    fill_imgb();
    rect(K_BLT | (F8 & ~C_DE) | C_IDS | ITA(2) | ROP(0xCC), 164, 64, 8, 2, 0, 0);
    img_send(4);
    cend();
    judge("de0_cpu", 162, 63, 12, 4, want_same);

    /* ae_repeat: AE=1 runs the command on every RDEST write, without CMD_SET
     * being written again (12276-12284, 6205-6210).  Two fills of 8x2. */
    cbegin(178, 63, 24, 5);
    w32(R_PAT_FG, 0x99);
    w32(R_CMD, K_FILL | F8 | C_MP | ROP(0xF0) | C_AE);
    w32(R_RWH, XY(7, 2));
    w32(R_RDEST, XY(180, 64));
    w32(R_RDEST, XY(192, 64));
    w32(R_CMD, K_NOP);
    cend();
    {
        unsigned int n;
        g_col = 0x99; g_y0 = 64; g_w = 8; g_h = 2;
        g_x0 = 180; n = scan(178, 63, 12, 5, want_fill);
        g_x0 = 192; n += scan(190, 63, 12, 5, want_fill);
        verdict("ae_repeat", n); emit('\n');
    }

    /* ae_nop: "To turn off autoexecute without executing a command, write to
     * this register with this bit cleared to 0 and bits 30-27 = 1111b"
     * (12286-12287).  After that an RDEST write must draw nothing. */
    cbegin(206, 63, 14, 5);
    w32(R_CMD, K_FILL | F8 | C_MP | ROP(0xF0) | C_AE);
    w32(R_CMD, K_NOP);
    w32(R_RWH, XY(7, 2));
    w32(R_RDEST, XY(208, 64));
    cend();
    judge("ae_nop", 206, 63, 14, 5, want_same);

    /* fill_xy00 — SILENT.  The spec's own fill example (6553) has XP=YP=0 and
     * names RDEST the upper-left corner (12521-12529), but XP/YP are described
     * only "(BitBLT)" (12400-12406); no sentence says what they do to a fill.
     * Report which way an 8x2 fill at (320,68) went, judge nothing. */
    cbegin(300, 64, 41, 8);
    w32(R_PAT_FG, 0x99);
    rect(K_FILL | C_DE | C_MP | ROP(0xF0), 320, 68, 8, 2, 0, 0);
    cend();
    for (y = 67; y < 70u; y++)
        for (x = 313; x < 328u; x++) {
            if (fb_rd(x, y) != 0x99 || dval(x, y) == 0x99) continue;   /* changed to the fill colour */
            if (x > 320u && y >= 68u) rd++;     /* right/down of the corner */
            if (x < 320u && y <= 68u) lu++;     /* left/up of the corner */
        }
    say("fill_xy00 SILENT right_down="); dec(rd); say(" left_up="); dec(lu);
    if (g_tmo_case) say(" TMO");
    emit('\n'); n_silent++;
}

/* ================================================================== 10
 * 2D lines (§15.4.4.3 6571-6725, registers 12544-12689), rows 85-100.
 * Colour = PAT_FG with an S-free ROP (6573-6577, 12137-12138); F0 here.
 * Lines are drawn bottom-up from YSTART (the largest y) for YCNT scanlines
 * (6582-6589, 12646-12689); END0 = x of the first pixel of the bottom
 * scanline, END1 = x of the last pixel of the top scanline (12559-12570).
 * Only lines whose pixels the spec fixes exactly are judged:
 *  - horizontal: X DELTA = 0, "the S3d engine will use the endpoint
 *    parameters to draw the correct line" (6692-6694);
 *  - vertical and 45°: Y-major ("neither X MAJOR or Y MAJOR, so the Y MAJOR
 *    assumption", 6699-6701), X START = x<<20 (6635, 12626), at most
 *    one pixel per scanline, and X DELTA = 0 or +1<<20, so the x of every
 *    scanline is an integer — no rounding rule needed.
 * Not judged: X-major lines (the pixel run of a scanline needs a rounding rule
 * the spec does not give), fractional Y-major deltas (truncate vs round),
 * negative deltas (S11.20 says only "bit 31 is the sign bit", not two's
 * complement, 12606-12608, 12634), last-pixel-off on Y-major lines.
 * The command is A900 with autoexecute; the line runs on the A97C write, as in
 * the spec example (6704-6716).  Our engine does not implement lines.
 */
static unsigned int g_lk;   /* which line */
static unsigned int want_line(unsigned int x, unsigned int y)
{
    int on = 0;
    switch (g_lk) {
    case 0: on = (y == 86u && x >= 10u && x <= 40u); break;
    case 1: on = (y == 88u && x >= 10u && x <= 40u); break;
    case 2: on = (x == 50u && y >= 90u && y <= 99u); break;
    case 3: on = (y >= 90u && y <= 99u && x == 60u + (99u - y)); break;
    }
    return on ? 0xE1u : dval(x, y);
}
static void line2d(unsigned int end0, unsigned int end1, unsigned long xdelta,
                   unsigned int xstart, unsigned int ystart, unsigned int ycnt, unsigned int dir)
{
    w32(0xA8F4u, 0xE1);                                     /* PAT_FG_CLR, A8F4 view */
    w32(0xA96Cu, XY(end0, end1));                           /* END0 31-16, END1 15-0 */
    w32(0xA970u, xdelta);
    w32(0xA974u, (unsigned long)xstart << 20);
    w32(0xA978u, ystart);
    w32(0xA900u, K_LINE | C_DE | ROP(0xF0) | C_AE);
    w32(0xA97Cu, ((unsigned long)dir << 31) | ycnt);       /* runs it */
    w32(0xA900u, K_NOP);
}
static void case_lines(void)
{
    cbegin(5, 85, 41, 3);
    line2d(10, 40, 0, 10, 86, 1, 1);
    cend(); g_lk = 0; judge("line_horiz_lr", 5, 85, 41, 3, want_line);

    /* drawn right to left: DIR=0, first pixel (END0) = 40, last (END1) = 10 */
    cbegin(5, 87, 41, 3);
    line2d(40, 10, 0, 40, 88, 1, 0);
    cend(); g_lk = 1; judge("line_horiz_rl", 5, 87, 41, 3, want_line);

    cbegin(47, 89, 7, 12);
    line2d(50, 50, 0, 50, 99, 10, 1);
    cend(); g_lk = 2; judge("line_vert", 47, 89, 7, 12, want_line);

    /* (60,99) -> (69,90): dX = 9, dY = -9, X DELTA = -(9<<20)/-9 = +1<<20 */
    cbegin(57, 89, 16, 12);
    line2d(60, 69, 0x00100000UL, 60, 99, 10, 1);
    cend(); g_lk = 3; judge("line_diag45", 57, 89, 16, 12, want_line);
}

/* ================================================================== 11
 * 2D polygon fill (§15.4.4.4 6736-6828, registers 12700-12876), rows 89-100.
 * A rectangle: both edges vertical (X DELTA = 0), left x=100, right x=130,
 * Y START 99 (AD78 — 6811 and 12810; 6784 says MMA978, a copy slip), Y COUNT
 * 10 at AD7C with both update bits (6813, 12833-12871).  With X DELTA = 0 the
 * §15/§19 sign contradiction of X START (6763 vs 12734/12789) vanishes.
 * Pattern: 6740-6742 says the polygon takes the pattern registers, 12137-12138
 * and 12393-12398 say PAT_FG is forced — mono pattern all ones with PAT_FG
 * makes both readings the same colour.
 * Judged: the YCNT scanlines are filled strictly between the edges, nothing
 * outside the edges or the scanlines changes.  The edge columns themselves
 * (99-101, 129-131) are DC: which pixels an edge at x+1/2 covers is not stated
 * ("handled automatically", 6746-6747).  Our engine does not implement it.
 */
static unsigned int want_poly(unsigned int x, unsigned int y)
{
    if (y < 90u || y > 99u) return dval(x, y);
    if ((x >= 99u && x <= 101u) || (x >= 129u && x <= 131u)) return DC;
    if (x > 101u && x < 129u) return 0x5Cu;
    return dval(x, y);
}
static void case_poly(void)
{
    cbegin(90, 89, 51, 12);
    w32(0xACE8u, 0xFFFFFFFFUL);
    w32(0xACECu, 0xFFFFFFFFUL);
    w32(0xACF4u, 0x5C);
    w32(0xAD68u, 0);                                        /* right X DELTA */
    w32(0xAD6Cu, (130UL << 20) + (1UL << 19));              /* right X START (Y-major form) */
    w32(0xAD70u, 0);                                        /* left X DELTA */
    w32(0xAD74u, (100UL << 20) + (1UL << 19));              /* left X START */
    w32(0xAD78u, 99);
    w32(0xAD00u, K_POLY | C_DE | C_MP | ROP(0xF0) | C_AE);
    w32(0xAD7Cu, (1UL << 29) | (1UL << 28) | 10UL);         /* ULE, URE, count: runs it */
    w32(0xAD00u, K_NOP);
    cend();
    judge("poly_rect", 90, 89, 51, 12, want_poly);
}

/* ================================================================== main */

int main(void)
{
    unsigned int rc;
    unsigned char cr40, cr66;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu) {
        say(TAG); say("FAIL mode set 0101 rc="); hex(rc, 4); emit('\n');
        say(TAG); say("end\n");
        if (rep_h > 4u) dos_close(rep_h);
        int10_set_mode(0x03);
        halt_guest();
        return 1;
    }
    vbe_set_window(0);

    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); ir_w(0x3C4, 0x08, 0x06);
    cr40 = crtc_r(0x40); crtc_w(0x40, (unsigned char)(cr40 | 0x01));
    cr66 = crtc_r(0x66); crtc_w(0x66, (unsigned char)(cr66 | 0x01));
    say(TAG); say("mode=0101 CR31="); hex(crtc_r(0x31), 2);
    say(" CR53="); hex(crtc_r(0x53), 2); say(" CR40="); hex(cr40, 2);
    say(" CR66="); hex(cr66, 2); emit('\n');

    prefill(0, 0, SCR_STR, NROWS);

    /* once at the start: no command armed, engine idle */
    g_tmo_case = 0;
    mmio_on(); w32(R_CMD, K_NOP); wait_idle(); mmio_off();
    if (g_tmo_case) { say(TAG); say("engine not idle at start (reset)\n"); }

    case_blt_rop();
    case_fill_rop();
    case_patterns();
    case_overlap();
    case_base();
    case_clip();
    case_tp_de_ae();
    case_img_color();
    case_img_mono();
    case_lines();         /* expected FAIL on our axis: not implemented */
    case_poly();          /* expected FAIL on our axis: not implemented */

    crtc_w(0x66, cr66); crtc_w(0x40, cr40);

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
