/*
 * tools/tests/device/clhicol.c
 *
 * Cirrus GD5446 hi-colour (15/16/24bpp) oracle probe — the differential
 * verifier for the 32K/64K-colour increment on the Cirrus card: VBE hi-colour
 * mode-set (SeaBIOS clext on our axis, the real GD5446 VBIOS on 86Box), the
 * resulting register state (SR07 depth bits + hidden DAC route), the banked
 * framebuffer write path at 2/3 bytes per pixel, and the displayed geometry.
 *
 * Contract mirrors s3hicol.c: run on our VMM and on 86Box (default fixed-set
 * video card = GD5446 4MB PCI on both) and compare
 *   - ut_capture dims        — displayed geometry (640x480 whatever the depth;
 *                              Cirrus CRTC counts PIXELS in hi-colour, so a
 *                              bytes-vs-pixels confusion shows as 1280/1920),
 *   - guest-computed VRAM CRC — raw bytes under the banked window, identical
 *                              across axes bit-for-bit (displayed-RGB CRCs are
 *                              sub-LSB incomparable — truncation vs rounding).
 *
 * No engine sweeps: the GD5446 BitBLT is not part of this increment (P2
 * deferred until a driver demands it) — this is a pure framebuffer probe.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_stab.h"
#include "vga_hold.h"

#define TAG "[CLHICOL] "

/* ---- DOS screen output, for the 86Box axis ---- */

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = \
    "mov ax, 4F05h" "xor bx, bx" "int 10h" parm [dx] value [ax] modify [];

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

#define SCR_W    640u
#define FILL_ROWS 96u

/* ---- buffered report ---- */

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

/* ---- register peeks (for the report only) ---- */

static unsigned char seq_r(unsigned char idx)
{
    out_byte(0x3C4, idx);
    return in_byte(0x3C5);
}
static unsigned char crtc_r(unsigned char idx)
{
    out_byte(0x3D4, idx);
    return in_byte(0x3D5);
}

/* ---- VBE window plumbing (granularity from 4F01 — clext hands off 4KB,
 * the real GD5446 VBIOS may use another unit; the mode info block is the
 * contract both axes honour) ---- */

static unsigned int g_gran_kb;
static unsigned int g_cur_win = 0xFFFFu;

static int win_setup(unsigned int mode)
{
    unsigned int rc = vbe_mode_info(mode, g_mib);
    if (rc != 0x004Fu) return 0;
    g_gran_kb = (unsigned int)g_mib[4] | ((unsigned int)g_mib[5] << 8);
    if (!g_gran_kb) return 0;
    g_cur_win = 0xFFFFu;
    return 1;
}

static unsigned int win_map(unsigned long off)
{
    unsigned long gran = (unsigned long)g_gran_kb << 10;
    unsigned int  win  = (unsigned int)(off / gran);
    if (win != g_cur_win) {
        vbe_set_window(win);
        g_cur_win = win;
    }
    return (unsigned int)(off - (unsigned long)win * gran);
}

static void vram_put(unsigned long off, unsigned char v)
{
    unsigned int wo = win_map(off);
    *(unsigned char far *)MK_FP(0xA000, wo) = v;
}

/* ---- guest-side VRAM CRC-32 ---- */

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

/* ---- per-mode probe ---- */

static void report_dims(int have_ut)
{
    unsigned int dims[8];
    if (!have_ut) return;
    ut_settle(10);
    if (!ut_capture(0x01, dims)) {
        say(TAG); say("FAIL: capture"); say_nl();
        return;
    }
    say(TAG); say("geom "); say_hex(dims[0], 4); say("x"); say_hex(dims[1], 4);
    say_nl();
}

/* Deterministic byte fill — depth-agnostic: every VRAM byte of the band gets
 * a position-derived value, so 2 B/px and 3 B/px modes are equally covered
 * without per-depth pixel packing. */
static void fill_band(unsigned int bytes_per_px, unsigned int salt)
{
    unsigned long stride = (unsigned long)SCR_W * bytes_per_px;
    unsigned long len    = stride * FILL_ROWS;
    unsigned long off;
    for (off = 0; off < len; off++)
        vram_put(off, (unsigned char)((off * 131u + (off >> 8) * 17u + salt)));
}

static int probe_mode(unsigned int mode, unsigned int bytes_per_px,
                      unsigned int salt, int have_ut, unsigned int step)
{
    unsigned int rc = vbe_set_mode(mode);
    say(TAG); say("mode="); say_hex(mode, 4);
    say(" rc="); say_hex(rc, 4); say_nl();
    if (rc != 0x004Fu || !win_setup(mode)) {
        say(TAG); say("mode rejected (reported, not fatal)"); say_nl();
        return 0;
    }
    say(TAG); say("gran_kb="); say_hex(g_gran_kb, 4);
    say(" SR07="); say_hex(seq_r(0x07), 2);
    say(" CR01="); say_hex(crtc_r(0x01), 2);
    say(" CR13="); say_hex(crtc_r(0x13), 2);
    say(" CR1B="); say_hex(crtc_r(0x1B), 2);
    say_nl();
    report_dims(have_ut);

    fill_band(bytes_per_px, salt);
    {
        unsigned long crc = vram_crc(0, (unsigned long)SCR_W * bytes_per_px * FILL_ROWS);
        say(TAG); say("fill crc="); say_hex(crc, 8); say_nl();
    }
    /* "Show me that step" costs one boot now, not a new binary (vga_hold.h).
     * ★스냅샷 조사에도 이 자리가 쓰인다 — 하이컬러 모드에 «머무는» 머신이
     * 있어야 Cirrus hidden DAC 이 복원되는지를 화면으로 물을 수 있다. */
    vga_hold_if(step);
    return 1;
}

int main(void)
{
    int have_ut;

    say(TAG); say("begin"); say_nl();

    /* Arm the unit tester from text mode once; it stays armed across
     * mode sets. */
    have_ut = ut_arm();
    if (!have_ut) { say(TAG); say("no unit tester (dims skipped)"); say_nl(); }

    probe_mode(0x110, 2u, 0x15u, have_ut, 1u);   /* 640x480x15 (5:5:5) */
    probe_mode(0x111, 2u, 0x16u, have_ut, 2u);   /* 640x480x16 (5:6:5) */
    probe_mode(0x112, 3u, 0x24u, have_ut, 3u);   /* 640x480x24 (8:8:8) */

    say(TAG); say("end"); say_nl();
    int10_set_mode(0x03);
    flush_screen();
    return 0;
}
