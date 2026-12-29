/*
 * tools/tests/device/s3hicol.c
 *
 * S3 ViRGE hi-colour (15/16bpp) oracle probe — the differential verifier for
 * the 32K/64K-colour increment: mode-set geometry, the banked framebuffer
 * write path at 2 bytes per pixel, and the 2D engine's 16bpp destination
 * format (x_mul=2 addressing, 16-bit ROP operands, pattern_16 RAM view,
 * 16-bit mono expand colours).
 *
 * Same contract as s3blit.c: drive the hardware through a deterministic
 * sequence on our VMM and on 86Box (OSA_86BOX_GFXCARD=virge_dx_pci) and
 * compare numbers.  Two kinds of numbers come out:
 *
 *   - ut_capture dims  — what the emulator DISPLAYS.  86Box halves hdisp for
 *     15/16bpp on the DX (2 bytes/px through a byte-counting CRTC), so a
 *     wrong geometry decode shows up as 1280x480 against 640x480.
 *   - guest-computed VRAM CRC-32 — what the engine and the banked window
 *     actually wrote.  Raw VRAM bytes are hardware-defined, so this number
 *     must be identical across axes bit-for-bit.  (The DISPLAYED-RGB ut_crc
 *     of s3blit is useless here: the two axes expand 5-bit fields to 8 bits
 *     differently — we truncate like Bochs, 86Box rounds — so every value
 *     disagrees sub-LSB.  VRAM bytes sidestep that entirely.)
 *
 * Layout in the 16bpp mode (stride 1280 bytes), mirroring s3blit's bands:
 *      rows   0-  7   source band (gradient), the BitBLT source
 *      rows   8- 39   sweep 1: RectFill, ROP 0..255, 64 cells x 4 rows
 *      rows  40- 71   sweep 2: screen-to-screen BitBLT, same grid
 *      rows  72- 79   sweep 3: mono 8x8 pattern fill (16-bit fg/bg)
 *      rows  80- 95   sweep 4: CPU-to-screen mono colour expand
 *      rows  96-103   sweep 5: colour-pattern BitBLT (ROP P) — pattern_16 RAM
 *
 * The 15bpp mode is then set and band-filled only (the engine format field
 * does not distinguish 15 from 16 — both are FMT 1), to pin the mode-set
 * (CR67=0x3x) and its geometry.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[S3HICOL] "

/* ---- DOS screen output, for the 86Box axis ---- */

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

/* AX=4F05h BH=0 (set) BL=0 (window A) DX=window# in granularity units. */
extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = \
    "mov ax, 4F05h" "xor bx, bx" "int 10h" parm [dx] value [ax] modify [];

/* AX=4F01h CX=mode ES:DI=buf — mode info block (granularity at offset 4). */
static unsigned char g_mib[256];
extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = \
    "push es"               \
    "mov ax, ds"            \
    "mov es, ax"            \
    "mov ax, 4F01h"         \
    "int 10h"               \
    "pop es"                \
    parm [cx] [di] value [ax] modify [];

#define MODE_16   0x111u        /* 640x480x16 (5:6:5)  */
#define MODE_15   0x110u        /* 640x480x15 (5:5:5)  */
#define SCR_W     640u
#define SCR_STR   1280u         /* byte stride at 2 B/px */
#define CRC_ROWS  104u          /* rows covered by the band CRCs */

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
static void s3_unlock(void)
{
    crtc_w(0x38, 0x48);
    crtc_w(0x39, 0xA5);
}

/* ---- MMIO register file at 0xA000:xxxx (old MMIO) ---- */

static void mmio_on(void)  { s3_unlock(); crtc_w(0x53, (unsigned char)(crtc_r(0x53) |  0x10)); }
static void mmio_off(void) { s3_unlock(); crtc_w(0x53, (unsigned char)(crtc_r(0x53) & ~0x10)); }

/* Single 32-bit stores — see s3blit.c for why this must not be two word
 * stores (the engine registers are 32 bits wide). */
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
static void img_w(unsigned long val)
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
#define R_PATRAM     0xA000u    /* colour pattern RAM base (dword writes) */

/* CMD_SET bits */
#define C_AE        0x00000001UL
#define C_HC        0x00000002UL
#define C_FMT16     0x00000004UL   /* destination format 1 = 16bpp */
#define C_MS        0x00000040UL
#define C_IDS       0x00000080UL
#define C_MP        0x00000100UL
#define C_ITA_DW    0x00000800UL
#define C_XP        0x02000000UL
#define C_YP        0x04000000UL
#define C_BITBLT    0x00000000UL
#define C_RECTFILL  0x10000000UL

#define ROP(r)      (((unsigned long)(r) & 0xFFUL) << 17)

/* Common command tail: 16bpp, left-to-right, top-to-bottom, autoexecute. */
#define C_BASE      (C_FMT16 | C_XP | C_YP | C_AE | C_ITA_DW)

/* ---- VBE window plumbing (granularity from 4F01) ---- */

static unsigned int  g_gran_kb;      /* window granularity, KB */
static unsigned int  g_cur_win = 0xFFFFu;

static int win_setup(unsigned int mode)
{
    unsigned int rc = vbe_mode_info(mode, g_mib);
    if (rc != 0x004Fu) return 0;
    g_gran_kb = (unsigned int)g_mib[4] | ((unsigned int)g_mib[5] << 8);
    if (!g_gran_kb) return 0;
    g_cur_win = 0xFFFFu;
    return 1;
}

/* Map linear byte offset `off` into the 0xA0000 window; returns the window
 * offset.  Switches the VBE window only when the target window changes. */
static unsigned int win_map(unsigned long off)
{
    unsigned long gran = (unsigned long)g_gran_kb << 10;
    unsigned int  win  = (unsigned int)(off / gran);
    if (win != g_cur_win) {
        vbe_set_window(win);
        g_cur_win = win;
    }
    /* Window base = win*gran; the window itself is 64KB wide at 0xA0000. */
    return (unsigned int)(off - (unsigned long)win * gran);
}

static void fb_put16(unsigned int x, unsigned int y, unsigned int v)
{
    unsigned long off = (unsigned long)y * SCR_STR + (unsigned long)x * 2u;
    unsigned int  wo  = win_map(off);
    unsigned char far *p = (unsigned char far *)MK_FP(0xA000, wo);
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

/* Deterministic, bit-rich 16-bit fills. */
static unsigned int pat_d(unsigned int x, unsigned int y)
{
    return (x * 2543u + y * 8191u + 0x5A5Au) & 0xFFFFu;
}
static unsigned int pat_s(unsigned int x, unsigned int y)
{
    return (x * 4099u + y * 12289u + 0xA3C1u) & 0xFFFFu;
}

/* ---- guest-side VRAM CRC-32 (poly 0xEDB88320, init ~0, final ~) ---- */

static unsigned long vram_crc(unsigned long start, unsigned long len)
{
    unsigned long crc = 0xFFFFFFFFUL;
    unsigned long off;
    for (off = start; off < start + len; off++) {
        unsigned int  wo = win_map(off);
        unsigned char far *p = (unsigned char far *)MK_FP(0xA000, wo);
        unsigned int  k;
        crc ^= *p;
        for (k = 0; k < 8u; k++)
            crc = (crc >> 1) ^ ((crc & 1ul) ? 0xEDB88320UL : 0ul);
    }
    return ~crc;
}

static void report_band_crc(const char *name, unsigned int y0, unsigned int rows)
{
    unsigned long crc = vram_crc((unsigned long)y0 * SCR_STR,
                                 (unsigned long)rows * SCR_STR);
    say(TAG); say(name); say(" crc="); say_hex(crc, 8); say_nl();
}

/* ---- sweep geometry (grid identical to s3blit, in PIXELS) ---- */

#define CELL_W   10u
#define CELL_H    8u
#define CELLS_X  64u
#define SRC_Y     0u
#define SW1_Y     8u
#define SW2_Y    40u
#define SW3_Y    72u
#define SW4_Y    80u
#define SW5_Y    96u

static void engine_common(void)
{
    reg_w(R_SRC_BASE, 0);
    reg_w(R_DST_BASE, 0);
    reg_w(R_STRIDE, ((unsigned long)SCR_STR << 16) | SCR_STR);
    reg_w(R_CLIP_LR, ((unsigned long)0 << 16) | (SCR_W - 1));
    reg_w(R_CLIP_TB, ((unsigned long)0 << 16) | 479UL);
}

/* Sweep 1 -- RectFill with ROP i, 16-bit pattern colour. */
static void sweep_rectfill(void)
{
    unsigned int i;
    engine_common();
    reg_w(R_PAT_FG, 0x3C69UL);
    for (i = 0; i < 256u; i++) {
        unsigned int cx = (i % CELLS_X) * CELL_W;
        unsigned int cy = SW1_Y + (i / CELLS_X) * CELL_H;
        reg_w(R_CMD_SET, C_RECTFILL | C_BASE | ROP(i));
        reg_w(R_RECT_WH, ((unsigned long)(CELL_W - 1) << 16) | (CELL_H - 1));
        reg_w(R_DEST_XY, ((unsigned long)cx << 16) | cy);
    }
}

/* Sweep 2 -- screen-to-screen BitBLT with ROP i (P, S, D all live). */
static void sweep_bitblt(void)
{
    unsigned int i;
    engine_common();
    reg_w(R_PAT_FG, 0x3C69UL);
    for (i = 0; i < 256u; i++) {
        unsigned int cx = (i % CELLS_X) * CELL_W;
        unsigned int cy = SW2_Y + (i / CELLS_X) * CELL_H;
        reg_w(R_CMD_SET, C_BITBLT | C_BASE | ROP(i));
        reg_w(R_RECT_WH, ((unsigned long)(CELL_W - 1) << 16) | (CELL_H - 1));
        reg_w(R_SRC_XY,  ((unsigned long)cx << 16) | SRC_Y);
        reg_w(R_DEST_XY, ((unsigned long)cx << 16) | cy);
    }
}

/* Sweep 3 -- mono 8x8 pattern, 16-bit fg/bg colours. */
static void sweep_monopat(void)
{
    engine_common();
    reg_w(R_MONO_PAT0, 0x8142243CUL);
    reg_w(R_MONO_PAT1, 0x3C244281UL);
    reg_w(R_PAT_FG, 0x2A95UL);
    reg_w(R_PAT_BG, 0x1566UL);
    reg_w(R_CMD_SET, C_RECTFILL | C_BASE | C_MP | ROP(0xF0));
    reg_w(R_RECT_WH, ((unsigned long)(SCR_W - 1) << 16) | (CELL_H - 1));
    reg_w(R_DEST_XY, ((unsigned long)0 << 16) | SW3_Y);
}

/* Sweep 4 -- CPU-to-screen 1bpp colour expand into 16bpp. */
static void sweep_cpuexpand(void)
{
    unsigned int row, w;
    engine_common();
    reg_w(R_SRC_FG, 0x0E7BUL);
    reg_w(R_SRC_BG, 0x01A4UL);
    reg_w(R_CMD_SET, C_BITBLT | C_BASE | C_IDS | C_MS | ROP(0xCC));
    reg_w(R_RECT_WH, ((unsigned long)(SCR_W - 1) << 16) | 15UL);
    reg_w(R_SRC_XY,  0);
    reg_w(R_DEST_XY, ((unsigned long)0 << 16) | SW4_Y);
    for (row = 0; row < 16u; row++)
        for (w = 0; w < 20u; w++)
            img_w(0x0F33AA55UL ^ ((unsigned long)row << 8) ^ w);
}

/* Sweep 5 -- COLOUR pattern RAM through the 16bpp view.  The 256-byte RAM is
 * written as 64 dwords; the 16bpp view takes 2 cells per dword ((off>>1)&6 /
 * (off>>4)&7), which no 8bpp test can distinguish from the byte view.  A
 * screen-to-screen BitBLT with ROP 0xF0 (pure P) then tiles the pattern. */
static void sweep_colpat(void)
{
    unsigned int i;
    for (i = 0; i < 64u; i++)
        reg_w(R_PATRAM + i * 4u,
              0x11110000UL + ((unsigned long)i << 16) + (i * 257u));
    engine_common();
    reg_w(R_CMD_SET, C_BITBLT | C_BASE | ROP(0xF0));
    reg_w(R_RECT_WH, ((unsigned long)(SCR_W - 1) << 16) | (CELL_H - 1));
    reg_w(R_SRC_XY,  ((unsigned long)0 << 16) | SRC_Y);
    reg_w(R_DEST_XY, ((unsigned long)0 << 16) | SW5_Y);
}

/* ---- per-mode helpers ---- */

static void report_regs(void)
{
    s3_unlock();
    say(TAG);
    say("CR3A="); say_hex(crtc_r(0x3A), 2);
    say(" CR13="); say_hex(crtc_r(0x13), 2);
    say(" CR51="); say_hex(crtc_r(0x51), 2);
    say(" CR67="); say_hex(crtc_r(0x67), 2);
    say_nl();
}

static void report_dims(void)
{
    unsigned int dims[8];
    ut_settle(10);
    if (!ut_capture(0x01, dims)) {
        say(TAG); say("FAIL: capture"); say_nl();
        return;
    }
    say(TAG); say("geom "); say_hex(dims[0], 4); say("x"); say_hex(dims[1], 4);
    say_nl();
}

int main(void)
{
    unsigned int rc, x, y;
    int have_ut;

    say(TAG); say("begin"); say_nl();

    /* ================= 16bpp: full engine sweep ================= */
    rc = vbe_set_mode(MODE_16);
    say(TAG); say("mode="); say_hex(MODE_16, 4);
    say(" rc="); say_hex(rc, 4); say_nl();
    if (rc != 0x004Fu || !win_setup(MODE_16)) {
        say(TAG); say("FAIL: 16bpp mode set rejected"); say_nl();
        int10_set_mode(0x03); flush_screen(); return 1;
    }
    say(TAG); say("gran_kb="); say_hex(g_gran_kb, 4); say_nl();
    report_regs();

    have_ut = ut_arm();
    if (have_ut) report_dims();
    else { say(TAG); say("no unit tester (dims skipped)"); say_nl(); }

    /* Prefill: source band + a deterministic destination everywhere the
     * sweeps land, so every ROP sees bit-rich (P,S,D). */
    for (y = 0; y < 8u; y++)
        for (x = 0; x < SCR_W; x++)
            fb_put16(x, y, pat_s(x, y));
    for (y = SW1_Y; y < CRC_ROWS; y++)
        for (x = 0; x < SCR_W; x++)
            fb_put16(x, y, pat_d(x, y));

    /* Band CRC of the prefill itself — isolates a banked-window write-path
     * disagreement from an engine disagreement. */
    report_band_crc("prefill", 0, CRC_ROWS);

    mmio_on();
    sweep_rectfill();
    sweep_bitblt();
    sweep_monopat();
    sweep_cpuexpand();
    sweep_colpat();
    mmio_off();

    g_cur_win = 0xFFFFu;              /* mmio toggle may have moved the bank */
    report_band_crc("src    ", SRC_Y, 8);
    report_band_crc("ropfill", SW1_Y, 32);
    report_band_crc("ropblt ", SW2_Y, 32);
    report_band_crc("monopat", SW3_Y, 8);
    report_band_crc("cpuexp ", SW4_Y, 16);
    report_band_crc("colpat ", SW5_Y, 8);
    report_band_crc("all    ", 0, CRC_ROWS);

    /* ================= 15bpp: mode-set + fill only ================= */
    rc = vbe_set_mode(MODE_15);
    say(TAG); say("mode="); say_hex(MODE_15, 4);
    say(" rc="); say_hex(rc, 4); say_nl();
    if (rc == 0x004Fu && win_setup(MODE_15)) {
        report_regs();
        if (have_ut) report_dims();
        for (y = 0; y < 32u; y++)
            for (x = 0; x < SCR_W; x++)
                fb_put16(x, y, pat_d(x, y) ^ 0x7BCDu);
        report_band_crc("fill15 ", 0, 32);
    } else {
        say(TAG); say("15bpp mode set rejected (reported, not fatal)"); say_nl();
    }

    say(TAG); say("end"); say_nl();
    int10_set_mode(0x03);
    flush_screen();
    return 0;
}
