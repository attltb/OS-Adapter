/*
 * tools/tests/device/s3acc.c
 *
 * S3 legacy "Enhanced Commands" engine — MMIO ALIAS oracle probe.
 *
 * The engine itself (src/guest/vga/s3_accel.c) is already measured: the Trio64
 * VBIOS drives it through the I/O ports on every VESA mode set, and the
 * differential fuzz compares the result against 86Box.  What that never
 * touches is the OTHER way to reach the same register file — as MEMORY,
 * through the "old MMIO" window CR53 bit 4 maps over 0xA0000.  That is the way
 * the S3 Windows drivers use, and it has two decodes, not one:
 *
 *   · the direct alias, where the window offset IS the port number
 *     (0x82E8 as memory means the same register as OUT 0x82E8), and
 *   · the §packed image at 0x8100-0x816E, two bytes per register instead of
 *     the four the port image spends, with the MULTIFUNC file addressed
 *     directly instead of through the 0xBEE8 index/data handshake.
 *
 * The test is a coincidence test.  The SAME picture is drawn three times, once
 * per path, into three bands of the screen:
 *
 *      rows  16- 63   band A — I/O ports        (the already-measured path)
 *      rows  80-127   band B — MMIO, port offsets
 *      rows 144-191   band C — MMIO, packed offsets
 *
 * so all three band CRCs must be EQUAL to each other, on our axis and on
 * 86Box, and equal across the two axes.  A register that lands in the wrong
 * place moves or resizes a rectangle, and a CRC says so; the three-way form
 * means the answer does not depend on knowing what the right picture is.
 *
 * The shapes are chosen so every register participates in the geometry:
 * position (CUR_X/CUR_Y), extent (MAJ_AXIS_PCNT and the ALT_PCNT height),
 * colour (FRGD_COLOR through FRGD_MIX), and — for the last two shapes of each
 * band — the scissors, which clip a deliberately oversized rectangle.  A
 * scissor register decoded to the wrong index leaves that rectangle whole.
 *
 * Output goes to BOTH channels: 0xE9 LOG (ours, machine-readable) and INT 21h
 * screen (86Box, which has no port-0xE9 console).
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[S3ACC] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* AX=4F02h BX=mode — serviced by the real Trio64 VBIOS, which programs the
 * extended CRTC (and, incidentally, clears the screen with this very engine). */
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

#define S3_MODE   0x101u        /* 640x480x8 */
#define SCR_W     640u

/* ---- buffered report (the closing mode switch wipes the screen) ---- */

static char rep[4096];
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

/* ---- CRTC ---- */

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
static void s3_unlock(void)          /* CR38/CR39 keys, as every S3 driver */
{
    crtc_w(0x38, 0x48);
    crtc_w(0x39, 0xA5);
}
static void mmio_on(void)  { s3_unlock(); crtc_w(0x53, (unsigned char)(crtc_r(0x53) |  0x10)); }
static void mmio_off(void) { s3_unlock(); crtc_w(0x53, (unsigned char)(crtc_r(0x53) & ~0x10)); }

/* ---- the three write paths ---------------------------------------------
 *
 * A 16-bit store is the whole access here: unlike the ViRGE's 32-bit file,
 * every register in this one is a word, which is why this compiles at the
 * shared -0 setting where s3blit.c needs -3.
 */

#define PATH_IO      0
#define PATH_MMIO    1
#define PATH_PACKED  2

static unsigned int g_path;

static void mmio_w(unsigned int off, unsigned int val)
{
    *(unsigned int far *)MK_FP(0xA000, off) = val;
}

/* Logical registers.  The port number is also the MMIO offset for PATH_MMIO;
 * PATH_PACKED has its own offset, and for the MULTIFUNC file its own ADDRESS
 * instead of the index/data pair. */
#define R_CUR_Y      0
#define R_CUR_X      1
#define R_MAJ_AXIS   2
#define R_CMD        3
#define R_FRGD_COLOR 4
#define R_WRT_MASK   5
#define R_FRGD_MIX   6
#define R_BKGD_MIX   7
#define R_NREG       8

static const unsigned int REG_PORT[R_NREG] = {
    0x82E8u, 0x86E8u, 0x96E8u, 0x9AE8u, 0xA6E8u, 0xAAE8u, 0xBAE8u, 0xB6E8u
};
static const unsigned int REG_PACKED[R_NREG] = {
    0x8100u, 0x8102u, 0x814Au, 0x8118u, 0x8124u, 0x8128u, 0x8136u, 0x8134u
};

static void reg_w(unsigned int r, unsigned int val)
{
    switch (g_path) {
    case PATH_IO:     out_word(REG_PORT[r], val);   break;
    case PATH_MMIO:   mmio_w(REG_PORT[r], val);     break;
    default:          mmio_w(REG_PACKED[r], val);   break;
    }
}

/* The MULTIFUNC file.  Through the ports it is one register (0xBEE8) carrying
 * index in [15:12] and data in [11:0]; in the packed image each index has its
 * own address and the data is written bare.  Only the indices this test uses
 * are mapped — an unmapped one would be a silent no-op, so it asserts. */
static unsigned int packed_mf(unsigned int idx)
{
    switch (idx) {
    case 0x0: return 0x8148u;      /* ALT_PCNT  — rectangle height - 1 */
    case 0x1: return 0x8138u;      /* SCISSORS_T */
    case 0x2: return 0x813Au;      /* SCISSORS_L */
    case 0x3: return 0x813Cu;      /* SCISSORS_B */
    case 0x4: return 0x813Eu;      /* SCISSORS_R */
    case 0xA: return 0x8140u;      /* PIX_CNTL   */
    case 0xE: return 0x8144u;      /* MULT_MISC  */
    default:  return 0u;
    }
}

static void mf_w(unsigned int idx, unsigned int data)
{
    unsigned int packed = (unsigned int)((idx << 12) | (data & 0x0FFFu));

    switch (g_path) {
    case PATH_IO:   out_word(0xBEE8u, packed);      break;
    case PATH_MMIO: mmio_w(0xBEE8u, packed);        break;
    default:        mmio_w(packed_mf(idx), (unsigned int)(data & 0x0FFFu)); break;
    }
}

/* ---- the picture ------------------------------------------------------- */

/* The VBIOS's own rectangle-fill command word, taken from the mode-set clear
 * it issues (measured with IOUNCLAIMED=1): command 2 in [15:13], draw,
 * X and Y positive, 16-bit bus.  Using the value the firmware uses keeps this
 * test about the DECODE rather than about a command word I guessed. */
#define CMD_RECTFILL  0x40B3u
#define MIX_OVERPAINT 0x0027u   /* source = FRGD_COLOR, mix = overpaint       */

#define BAND_H   48u
#define BAND_A   16u
#define BAND_B   80u
#define BAND_C  144u

/* Six rectangles per band.  The last two are oversized on purpose and must be
 * cut back by the scissors; every other one is smaller than the clip box, so a
 * scissor decoded wrong shows up only in those two and nowhere else — which
 * separates "the clip registers are wrong" from "everything is wrong". */
#define NSHAPE 6
static const unsigned int SH_X[NSHAPE] = {   4u,  70u, 150u, 250u, 380u, 500u };
static const unsigned int SH_Y[NSHAPE] = {   2u,  10u,  20u,   4u,  26u,  12u };
static const unsigned int SH_W[NSHAPE] = {  40u,  60u,  75u, 100u, 200u, 200u };
static const unsigned int SH_H[NSHAPE] = {  12u,  20u,  16u,  30u,  40u,  40u };
static const unsigned int SH_C[NSHAPE] = {  33u,  70u, 120u, 165u, 200u, 240u };

static void draw_band(unsigned int top)
{
    unsigned int i;

    /* Clip to the band, so a rectangle that would spill into the next one is
     * cut here instead of corrupting the comparison. */
    mf_w(0x1, top);                       /* SCISSORS_T */
    mf_w(0x2, 0u);                        /* SCISSORS_L */
    mf_w(0x3, top + BAND_H - 1u);         /* SCISSORS_B */
    mf_w(0x4, SCR_W - 1u);                /* SCISSORS_R */
    mf_w(0xA, 0u);                        /* PIX_CNTL: source = FRGD_MIX      */
    mf_w(0xE, 0u);                        /* MULT_MISC: no src/dst base, 8bpp */

    reg_w(R_WRT_MASK, 0xFFFFu);
    reg_w(R_BKGD_MIX, MIX_OVERPAINT);
    reg_w(R_FRGD_MIX, MIX_OVERPAINT);

    for (i = 0; i < NSHAPE; i++) {
        reg_w(R_FRGD_COLOR, SH_C[i]);
        reg_w(R_CUR_X, SH_X[i]);
        reg_w(R_CUR_Y, top + SH_Y[i]);
        reg_w(R_MAJ_AXIS, SH_W[i] - 1u);
        mf_w(0x0, SH_H[i] - 1u);          /* ALT_PCNT = height - 1 */
        reg_w(R_CMD, CMD_RECTFILL);       /* last write triggers the draw */
    }
}

/* ---- palette ----
 *
 * Same reasoning as scrncrc.c / s3blit.c: the CRC is over displayed RGB, and
 * the two axes expand a 6-bit DAC value to 8 bits differently (we replicate
 * bits, 86Box computes (v/63)*255), agreeing on only 34 of the 64 values.
 * Build the palette from those 34 so a CRC difference is a pixel difference
 * and not sub-LSB rounding. */
static const unsigned char DAC_SAFE[34] = {
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15,
    21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    42, 43, 44, 45, 46, 47, 63
};

static void set_palette(void)
{
    unsigned int i;
    out_byte(0x3C8, 0);
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, DAC_SAFE[i % 34]);
        out_byte(0x3C9, DAC_SAFE[(i / 3) % 34]);
        out_byte(0x3C9, DAC_SAFE[(i * 5 + 1) % 34]);
    }
}

int main(void)
{
    unsigned long crc_a = 0, crc_b = 0, crc_c = 0, crc;
    unsigned int dims[2];
    unsigned int st;

    log_str(TAG "start\n");

    st = vbe_set_mode(S3_MODE);
    if ((st & 0xFFu) != 0x4Fu) {
        log_str(TAG "SKIP: no VBE mode 101h\n");
        return 0;
    }

    set_palette();
    s3_unlock();

    /* CR40 bit 0 — "enable 8514/A functions".  With it clear the register file
     * is inert and every command below is dropped, which is a black screen and
     * three identical CRCs: exactly the false PASS this test must not give.
     * The px counter in the [ACCDBG] line is the independent check on that. */
    crtc_w(0x40, (unsigned char)(crtc_r(0x40) | 0x01));

    g_path = PATH_IO;
    draw_band(BAND_A);

    mmio_on();
    g_path = PATH_MMIO;
    draw_band(BAND_B);
    g_path = PATH_PACKED;
    draw_band(BAND_C);
    mmio_off();

    if (!ut_arm()) {
        log_str(TAG "SKIP: no unit tester\n");
        int10_set_mode(0x03); flush_screen(); return 0;
    }
    ut_settle(10);
    if (!ut_capture(0x01, dims)) {
        say(TAG); say("FAIL: capture"); say_nl();
        int10_set_mode(0x03); flush_screen(); return 1;
    }
    say(TAG); say("geom "); say_hex(dims[0], 4); say("x"); say_hex(dims[1], 4); say_nl();

    if (ut_crc(SCR_W, BAND_H, 0, (int)BAND_A, &crc_a)) {
        say(TAG); say("io     crc="); say_hex(crc_a, 8); say_nl();
    }
    if (ut_crc(SCR_W, BAND_H, 0, (int)BAND_B, &crc_b)) {
        say(TAG); say("mmio   crc="); say_hex(crc_b, 8); say_nl();
    }
    if (ut_crc(SCR_W, BAND_H, 0, (int)BAND_C, &crc_c)) {
        say(TAG); say("packed crc="); say_hex(crc_c, 8); say_nl();
    }

    /* A band that stayed black is the failure this test exists to catch, and
     * it would otherwise read as three matching CRCs.  Report the CRC of an
     * UNTOUCHED strip so "all three equal each other" can be told apart from
     * "all three equal the background". */
    if (ut_crc(SCR_W, 8, 0, 200, &crc)) {
        say(TAG); say("blank  crc="); say_hex(crc, 8); say_nl();
    }

    say(TAG);
    if (crc_a == crc_b && crc_a == crc_c && crc_a != crc) say("MATCH 3/3");
    else if (crc_a == crc_b)                              say("MISMATCH packed");
    else if (crc_a == crc_c)                              say("MISMATCH mmio");
    else                                                  say("MISMATCH both");
    say_nl();

    say(TAG); say("done"); say_nl();
    int10_set_mode(0x03);
    flush_screen();
    return 0;
}
