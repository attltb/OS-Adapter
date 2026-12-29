/*
 * tools/tests/device/s3blit.c
 *
 * S3 ViRGE 2D-engine oracle probe — the differential verifier for the
 * BitBLT / RectFill engine (src/guest/vga/vbe.c s3d_execute, ported from
 * 86Box vid_s3_virge.c s3_virge_bitblt).
 *
 * Same contract as scrncrc.c: drive the hardware through a deterministic
 * sequence, then ask the EMULATOR for a CRC-32 of what ended up on screen.
 * Run it on our VMM and on 86Box (OSA_86BOX_GFXCARD=virge_dx_pci) and the
 * numbers either match or they do not -- no screenshots, no eyeballing.
 *
 * What it is for.  s3d_rop_mix() replaces 86Box's 256-case ROPMIX switch with
 * the ternary truth table it encodes, indexed by (P<<2)|(S<<1)|D.  That
 * derivation was checked by hand against SIX of the 256 cases.  Sweeps 1 and 2
 * below exercise all 256 with both operand sets, so a single CRC settles
 * whether the table is right everywhere rather than in the spots I sampled.
 *
 * Sweep 3 covers the mono 8x8 pattern build (bit-reversed within each row,
 * 86Box writes index 7-x) and sweep 4 covers CPU-to-screen colour expand,
 * whose missing byte-swap is what shredded Korean glyphs.
 *
 * The engine register file is reachable from real mode: setting CRTC 0x53
 * bit 4 ("old MMIO") maps it over the 0xA0000 legacy window, so segment
 * 0xA000 addresses both the registers (0x8000-0xBFFF) and the image transfer
 * port (0x0000-0x7FFF).  The framebuffer aperture is gone while that bit is
 * set, so all prefill happens first, with the bit clear.
 *
 * Layout, all inside VRAM bank 0 (rows 0-95 of 640x480x8 = 61 440 bytes):
 *      rows  0- 7   source band (gradient), the BitBLT source
 *      rows  8-39   sweep 1: RectFill, ROP 0..255, 64 cells x 4 rows, 10x8
 *      rows 40-71   sweep 2: screen-to-screen BitBLT, same grid
 *      rows 72-79   sweep 3: mono 8x8 pattern fill
 *      rows 80-95   sweep 4: CPU-to-screen mono colour expand
 *
 * Output goes to BOTH channels: 0xE9 LOG (ours, machine-readable) and INT 21h
 * screen (86Box, which has no port-0xE9 console).
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[S3BLIT] "

/* ---- DOS screen output, for the 86Box axis ---- */

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* AX=4F02h BX=mode -- the real S3 VBIOS services this and programs the S3
 * extended CRTC, which is what puts us in an enhanced 8bpp mode. */
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

/* AX=4F05h BH=0 (set) BL=0 (window A) DX=window# in 64KB units. */
extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = \
    "mov ax, 4F05h" "xor bx, bx" "int 10h" parm [dx] value [ax] modify [];

#define S3_MODE   0x101u        /* 640x480x8 */
#define SCR_W     640u
#define SCR_STR   640u          /* byte stride at 8bpp */

/* ---- buffered report (mode switch at the end would wipe the screen) ---- */

static char rep[8192];   /* band lines tripled the report; 3K silently truncated the FILE copy (the oracle channel) while our log kept everything, so the two axes disagreed on row COUNT */
static unsigned int rep_n;

static void emit(char c)
{
    log_char(c);
    if (rep_n < sizeof(rep) - 1) rep[rep_n++] = c;
}
static void say(const char *s) { while (*s) emit(*s++); }
static void say_nl(void) { emit('\n'); }
static void say_hex(unsigned long v, unsigned int digits)
{
    static const char hex[] = "0123456789ABCDEF";
    while (digits--) emit(hex[(unsigned int)((v >> (digits * 4)) & 0x0F)]);
}
static void flush_screen(void)
{
    unsigned int i;
    for (i = 0; i < rep_n; i++) {
        if (rep[i] == '\n') dos_putch('\r');
        dos_putch(rep[i]);
    }
}

/* ---- CRTC access ---- */

static unsigned char crtc_r(unsigned char idx)
{
    out_byte(0x3D4, idx);
    return in_byte(0x3D5);
}
static void crtc_w(unsigned char idx, unsigned char val)
{
    out_byte(0x3D4, idx);
    out_byte(0x3D5, val);
}

/* CR38/CR39 gate the extended registers; 0x48 / 0xA5 are the unlock keys
 * every S3 driver writes. */
static void s3_unlock(void)
{
    crtc_w(0x38, 0x48);
    crtc_w(0x39, 0xA5);
}

/* ---- MMIO register file at 0xA000:xxxx (old MMIO) ---- */

static void mmio_on(void)  { s3_unlock(); crtc_w(0x53, (unsigned char)(crtc_r(0x53) |  0x10)); }
static void mmio_off(void) { s3_unlock(); crtc_w(0x53, (unsigned char)(crtc_r(0x53) & ~0x10)); }

/* These MUST be single 32-bit stores.  A plain `*(unsigned long far *)p = v`
 * compiles to two 16-bit stores even at -3, and the engine then sees only the
 * low half of every register — command, ROP, width and stride all silently
 * lose their high 16 bits.  That is not a theory: it produced cmd=00000801
 * (BitBLT/ROP 0 instead of RectFill/ROP i) with dest_str=0.  The value goes
 * through a global because Watcom will not take a 32-bit register in a parm
 * list here; same shape as lfbtest.c's g_lfb_wval. */
unsigned long g_s3val;

extern void reg_store(unsigned int off);
#pragma aux reg_store =      \
    "push es"                \
    "mov ax, 0A000h"         \
    "mov es, ax"             \
    "mov eax, g_s3val"       \
    "mov es:[bx], eax"       \
    "pop es"                 \
    parm [bx] modify [ax];

static void reg_w(unsigned int off, unsigned long val)
{
    g_s3val = val;
    reg_store(off);
}
static void img_w(unsigned long val)      /* image transfer port, offset 0 */
{
    g_s3val = val;
    reg_store(0);
}

/* 2D register offsets (the 0xA4xx BitBLT view). */
#define R_SRC_BASE   0xA4D4u
#define R_DST_BASE   0xA4D8u
#define R_CLIP_LR    0xA4DCu
#define R_CLIP_TB    0xA4E0u
#define R_STRIDE     0xA4E4u
#define R_MONO_PAT0  0xA4E8u
#define R_MONO_PAT1  0xA4ECu
#define R_PAT_BG     0xA4F0u
#define R_PAT_FG     0xA4F4u
#define R_SRC_BG     0xA4F8u
#define R_SRC_FG     0xA4FCu
#define R_CMD_SET    0xA500u
#define R_RECT_WH    0xA504u
#define R_SRC_XY     0xA508u
#define R_DEST_XY    0xA50Cu

/* CMD_SET bits */
#define C_AE        0x00000001UL
#define C_HC        0x00000002UL
#define C_FMT8      0x00000000UL
#define C_MS        0x00000040UL
#define C_IDS       0x00000080UL
#define C_MP        0x00000100UL
#define C_ITA_DW    0x00000800UL
#define C_XP        0x02000000UL
#define C_YP        0x04000000UL
#define C_BITBLT    0x00000000UL
#define C_RECTFILL  0x10000000UL

#define ROP(r)      (((unsigned long)(r) & 0xFFUL) << 17)

/* Common command tail: 8bpp, left-to-right, top-to-bottom, autoexecute. */
#define C_BASE      (C_FMT8 | C_XP | C_YP | C_AE | C_ITA_DW)

/* ---- the palette ----
 *
 * The CRC is taken over displayed RGB, so the DAC is part of what is being
 * compared and must not be left to whichever VBIOS loaded first.  Worse, the
 * two axes expand a 6-bit DAC value to 8 bits differently — we replicate bits,
 * 86Box computes (v/63.0)*255 — and those agree on only 34 of the 64 values.
 * Same reasoning and same table as scrncrc.c: build the palette out of the 34
 * values both axes render identically, so a CRC difference means a real pixel
 * difference and not sub-LSB rounding.
 *
 * Unlike scrncrc this test does NOT reserve an index for the disagreeing set:
 * here the question is whether the 2D engine computes the same 8-bit indices,
 * and a deliberate rounding-difference strip would only muddy that.
 */
static const unsigned char DAC_SAFE[34] = {
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15,
    21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    42, 43, 44, 45, 46, 47, 63
};

static void set_palette(void)
{
    unsigned int i;
    out_byte(0x3C8, 0);          /* auto-incrementing write index */
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, DAC_SAFE[i % 34]);
        out_byte(0x3C9, DAC_SAFE[(i / 3) % 34]);
        out_byte(0x3C9, DAC_SAFE[(i * 5 + 1) % 34]);
    }
}

/* ---- framebuffer prefill (only valid while old MMIO is OFF) ---- */

static void fb_put(unsigned int x, unsigned int y, unsigned char v)
{
    unsigned char far *p = (unsigned char far *)MK_FP(0xA000,
                            (unsigned int)((unsigned long)y * SCR_STR + x));
    *p = v;
}

/* Deterministic, bit-rich fill so every (P,S,D) combination shows up
 * somewhere in each cell rather than only the few a flat fill would give. */
static unsigned char pat_d(unsigned int x, unsigned int y)
{
    return (unsigned char)((x * 13u + y * 7u + 0x5Au) & 0xFFu);
}
static unsigned char pat_s(unsigned int x, unsigned int y)
{
    return (unsigned char)((x * 5u + y * 11u + 0xA3u) & 0xFFu);
}

/* ---- sweep geometry ---- */

#define CELL_W   10u
#define CELL_H    8u
#define CELLS_X  64u            /* 64 * 10 = 640 */
#define SRC_Y     0u            /* rows 0-7    */
#define SW1_Y     8u            /* rows 8-39   */
#define SW2_Y    40u            /* rows 40-71  */
#define SW3_Y    72u            /* rows 72-79  */
#define SW4_Y    80u            /* rows 80-95  */

static void engine_common(void)
{
    reg_w(R_SRC_BASE, 0);
    reg_w(R_DST_BASE, 0);
    reg_w(R_STRIDE, ((unsigned long)SCR_STR << 16) | SCR_STR);
    reg_w(R_CLIP_LR, ((unsigned long)0 << 16) | (SCR_W - 1));
    reg_w(R_CLIP_TB, ((unsigned long)0 << 16) | 479UL);
}

/* Sweep 1 -- RectFill with ROP i.  Pattern is pat_fg_clr, source is 0, so
 * this pins down the P/D half of the truth table. */
static void sweep_rectfill(void)
{
    unsigned int i;
    engine_common();
    reg_w(R_PAT_FG, 0x3CUL);
    for (i = 0; i < 256u; i++) {
        unsigned int cx = (i % CELLS_X) * CELL_W;
        unsigned int cy = SW1_Y + (i / CELLS_X) * CELL_H;
        reg_w(R_CMD_SET, C_RECTFILL | C_BASE | ROP(i));
        reg_w(R_RECT_WH, ((unsigned long)(CELL_W - 1) << 16) | (CELL_H - 1));
        reg_w(R_DEST_XY, ((unsigned long)cx << 16) | cy);   /* fires it */
    }
}

/* Sweep 2 -- screen-to-screen BitBLT with ROP i.  Source comes from the
 * gradient band at rows 0-7, so P, S and D are all live. */
static void sweep_bitblt(void)
{
    unsigned int i;
    engine_common();
    reg_w(R_PAT_FG, 0x3CUL);
    for (i = 0; i < 256u; i++) {
        unsigned int cx = (i % CELLS_X) * CELL_W;
        unsigned int cy = SW2_Y + (i / CELLS_X) * CELL_H;
        reg_w(R_CMD_SET, C_BITBLT | C_BASE | ROP(i));
        reg_w(R_RECT_WH, ((unsigned long)(CELL_W - 1) << 16) | (CELL_H - 1));
        reg_w(R_SRC_XY,  ((unsigned long)cx << 16) | SRC_Y);
        reg_w(R_DEST_XY, ((unsigned long)cx << 16) | cy);   /* fires it */
    }
}

/* Sweep 3 -- mono 8x8 pattern.  The pattern is built from mono_pat_0/1 with
 * the bit order reversed inside each row; a straight (non-reversed) build
 * mirrors the pattern horizontally and changes the CRC. */
static void sweep_monopat(void)
{
    engine_common();
    reg_w(R_MONO_PAT0, 0x8142243CUL);
    reg_w(R_MONO_PAT1, 0x3C244281UL);
    reg_w(R_PAT_FG, 0x2AUL);
    reg_w(R_PAT_BG, 0x15UL);
    reg_w(R_CMD_SET, C_RECTFILL | C_BASE | C_MP | ROP(0xF0));
    reg_w(R_RECT_WH, ((unsigned long)(SCR_W - 1) << 16) | (CELL_H - 1));
    reg_w(R_DEST_XY, ((unsigned long)0 << 16) | SW3_Y);
}

/* Sweep 4 -- CPU-to-screen 1bpp colour expand.  Each dword written to the
 * image port is 32 pixels; the engine consumes bits MSB-first AFTER the
 * mono byte-swap, so a missing swap reverses every 8-pixel run. */
static void sweep_cpuexpand(void)
{
    unsigned int row, w;
    engine_common();
    reg_w(R_SRC_FG, 0x0EUL);
    reg_w(R_SRC_BG, 0x01UL);
    reg_w(R_CMD_SET, C_BITBLT | C_BASE | C_IDS | C_MS | ROP(0xCC));
    reg_w(R_RECT_WH, ((unsigned long)(SCR_W - 1) << 16) | 15UL);
    reg_w(R_SRC_XY,  0);
    reg_w(R_DEST_XY, ((unsigned long)0 << 16) | SW4_Y);     /* arms it */
    /* 16 rows x 640 px = 20 dwords per row. */
    for (row = 0; row < 16u; row++)
        for (w = 0; w < 20u; w++)
            img_w(0x0F33AA55UL ^ ((unsigned long)row << 8) ^ w);
}

int main(void)
{
    unsigned int  dims[8];
    unsigned long crc;
    unsigned int  rc, x, y;

    say(TAG); say("start"); say_nl();

    rc = vbe_set_mode(S3_MODE);
    say(TAG); say("set_mode="); say_hex(S3_MODE, 4);
    say(" rc="); say_hex(rc, 4); say_nl();
    if (rc != 0x004Fu) {
        say(TAG); say("FAIL: mode set rejected"); say_nl();
        int10_set_mode(0x03); flush_screen(); return 1;
    }

    /* Report the enhanced-mode registers so a geometry disagreement is
     * distinguishable from an engine disagreement. */
    s3_unlock();
    say(TAG);
    say("CR3A="); say_hex(crtc_r(0x3A), 2);
    say(" CR31="); say_hex(crtc_r(0x31), 2);
    say(" CR13="); say_hex(crtc_r(0x13), 2);
    say(" CR51="); say_hex(crtc_r(0x51), 2);
    say(" CR67="); say_hex(crtc_r(0x67), 2);
    say_nl();

    /* ---- deterministic palette, then prefill (framebuffer still at 0xA0000) ---- */
    set_palette();
    vbe_set_window(0);
    for (y = 0; y < 8u; y++)                    /* BitBLT source band */
        for (x = 0; x < SCR_W; x++)
            fb_put(x, y, pat_s(x, y));
    for (y = SW1_Y; y < SW3_Y; y++)             /* both ROP sweep areas */
        for (x = 0; x < SCR_W; x++)
            fb_put(x, y, pat_d(x, y));
    for (y = SW3_Y; y < 96u; y++)               /* pattern + expand areas */
        for (x = 0; x < SCR_W; x++)
            fb_put(x, y, pat_d(x, y));

    /* Read row 0 back BEFORE the engine runs.  If the byte is already wrong
     * here the prefill write itself was lost; if it is right here and wrong at
     * the end, something during the engine phase zeroed it. */
    say(TAG); say("row0 early=");
    {
        unsigned char far *q = (unsigned char far *)MK_FP(0xA000, 0);
        for (x = 0; x < 8u; x++) { say_hex(q[x], 2); emit(' '); }
    }
    say_nl();

    /* ---- run the engine ---- */
    mmio_on();
    sweep_rectfill();
    sweep_bitblt();
    sweep_monopat();
    sweep_cpuexpand();
    mmio_off();

    /* Read back the first bytes of row 0 straight from VRAM.  The displayed
     * CRC for exactly these four pixels differs across axes while every other
     * slice matches, so this splits the two possibilities: identical bytes
     * here means the divergence is in scan-out/DAC, different bytes means it
     * is in the write path. */
    vbe_set_window(0);
    say(TAG); say("row0 vram=");
    {
        unsigned char far *p = (unsigned char far *)MK_FP(0xA000, 0);
        for (x = 0; x < 8u; x++) { say_hex(p[x], 2); emit(' '); }
    }
    say_nl();

    /* ---- ask the emulator what is on screen ---- */
    if (!ut_arm()) {
        say(TAG); say("SKIP: no unit tester"); say_nl();
        int10_set_mode(0x03); flush_screen(); return 0;
    }
    ut_settle(10);
    if (!ut_capture(0x01, dims)) {
        say(TAG); say("FAIL: capture"); say_nl();
        int10_set_mode(0x03); flush_screen(); return 1;
    }
    say(TAG); say("geom "); say_hex(dims[0], 4); say("x"); say_hex(dims[1], 4); say_nl();

    if (ut_crc(SCR_W, 8,  0, (int)SRC_Y, &crc)) { say(TAG); say("src   crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(SCR_W, 32, 0, (int)SW1_Y, &crc)) { say(TAG); say("rop_fill  crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(SCR_W, 32, 0, (int)SW2_Y, &crc)) { say(TAG); say("rop_blt   crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(SCR_W, 8,  0, (int)SW3_Y, &crc)) { say(TAG); say("monopat   crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(SCR_W, 16, 0, (int)SW4_Y, &crc)) { say(TAG); say("cpuexpand crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(SCR_W, 96, 0, 0,          &crc)) { say(TAG); say("all       crc="); say_hex(crc, 8); say_nl(); }

    /* The src band is the only region the engine never rewrote, and it is the
     * only one that differs across axes.  rop_blt reads all of it as source
     * and matches, so its VRAM content is identical on both — the difference
     * is in what gets DISPLAYED.  Slice it per row, and per column half, to
     * find which pixels. */
    for (y = 0; y < 8u; y++) {
        if (ut_crc(SCR_W, 1, 0, (int)y, &crc)) {
            say(TAG); say("srcrow"); say_hex(y, 1);
            say("   crc="); say_hex(crc, 8); say_nl();
        }
    }
    if (ut_crc(320, 8, 0,   0, &crc)) { say(TAG); say("src_L crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(320, 8, 320, 0, &crc)) { say(TAG); say("src_R crc="); say_hex(crc, 8); say_nl(); }
    /* Control: a row the engine did write, expected to match. */
    if (ut_crc(SCR_W, 1, 0, 8, &crc)) { say(TAG); say("ctlrow8  crc="); say_hex(crc, 8); say_nl(); }

    /* Bisect row 0 by x.  The only thing addressing offset 0 of the 0xA0000
     * window is img_w (the image transfer port is at 0x0000-0x7FFF and every
     * dword goes to the same address).  If those writes are also reaching
     * VRAM, the damage is exactly the first four bytes of row 0 — so a split
     * at x=4 says yes or no. */
    if (ut_crc(4,   1, 0,  0, &crc)) { say(TAG); say("r0_x0_3   crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(4,   1, 4,  0, &crc)) { say(TAG); say("r0_x4_7   crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(8,   1, 8,  0, &crc)) { say(TAG); say("r0_x8_15  crc="); say_hex(crc, 8); say_nl(); }
    if (ut_crc(304, 1, 16, 0, &crc)) { say(TAG); say("r0_x16_319 crc="); say_hex(crc, 8); say_nl(); }

    say(TAG); say("done"); say_nl();
    int10_set_mode(0x03);
    flush_screen();
    return 0;
}
