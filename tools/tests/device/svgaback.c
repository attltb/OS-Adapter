/*
 * tools/tests/device/svgaback.c — does a packed-SVGA visit change what a LATER
 * planar mode stores?
 *
 * WHERE THIS CAME FROM.  Giving vgacase a way to enter VBE modes (so its one
 * SVGA access class stopped being a SKIP) moved 56 other rows off the oracle at
 * once — every legacy-mode case that runs AFTER the SVGA one.  Removing just
 * that entry put them back on the golden byte for byte, so the SVGA visit is
 * the cause and nothing else in that change is.
 *
 * WHAT THE PICTURE SAID, AND WHY IT WAS A RED HERRING.  The 640x480 planar
 * frames come back BANDED: 120 rows of pattern, 84 blank, 121, 84 blank, 71.
 * In plane offsets the blanks are [9600,16320) and [26000,32720), and
 * 4*9600 = 38400, 4*16320 = 65280 — which reads exactly like a WRITE/READ
 * LAYOUT SPLIT, bytes stored linearly (the identity the packed path uses) and
 * fetched interleaved (plane p, offset o -> vram[4o+p]).  cirrus_gd54xx.c names
 * that failure (§layout-SSOT) as the one Prince of Persia's Ctrl+Q exit had.
 *
 * It is not that.  This probe reads the WHOLE surface back, and every chunk is
 * identical with and without the SVGA visit — on both axes.  The bytes are
 * where they belong; the difference is in what scan-out does with them.  The
 * banding is a consequence, not the mechanism.
 *
 * WHY A SEPARATE PROBE.  vgacase cannot answer it: its read-back channel stops
 * at the first 8192 bytes (vga_rb.h) and the visible damage starts at 9600, so
 * the row reads "rb agrees, screen differs" with no way to tell "the bytes are
 * fine" from "the bytes past the window moved".
 *
 * MEASURED (2026-07-28), oracle = 86Box, same binary:
 *
 *              read-back (8 chunks, whole surface)   screen
 *   86Box      identical in A, B, C                  FE593560 in all three
 *   ours       identical in A, B, C                  A FE593560, B/C AF690822
 *
 * So our A agrees with the oracle exactly and our B does not: a packed-SVGA
 * visit leaves scan-out state that INT 10h 12h does not put back.  The passes
 * below bisect what part of the visit does it — the mode set alone, or the
 * writes through the SVGA window — and whether a later mode set heals it.
 *
 * ANSWERED (2026-07-28).  B already failed, so the mode set alone did it, and
 * the mechanism was not in the VGA state at all: TWO devices held a 0xA0000
 * MMIO registration and the wrong one was serving it.  Frame-dumping B and
 * locating its groups in a live VRAM dump showed scan-out reading exactly the
 * right addresses (off = row*80 + group) — the BYTES were not there, because
 * the fill had gone down the legacy plane-separated store while the interleaved
 * renderer read vram[(off<<2)|plane].  The VBE visit released the Cirrus
 * engine's registration, the legacy path claimed the freed slot, and the engine
 * came back at a higher one; mmio_dispatch serves the lowest match.  Fix in
 * cirrus_mem_mapping_update (§layout-SSOT); all six passes now report the
 * oracle's FE593560.  Keep this probe: it is the only thing that watches that
 * transition, and its read-back channel is deliberately blind to the bug (both
 * sides of the split go through the same window), so the SCREEN column is the
 * one that has to stay green.
 *
 *   tools/verify-vga.sh svgaback
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_stab.h"
#include "vga_rep.h"
#include "vga_dump.h"
#include "vga_hold.h"
#include "vga_pat.h"

#define TAG "[SVGABACK] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

static char rep[8192];
static unsigned int rep_n;
static void emit(char c) { log_char(c); if (rep_n < sizeof rep - 1) rep[rep_n++] = c; }
static void say(const char *s) { while (*s) emit(*s++); }
static void nl(void) { emit('\n'); }
static void hex(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}
static void flush_screen(void)
{
    unsigned int i;
    for (i = 0; i < rep_n; i++) { if (rep[i] == '\n') dos_putch('\r'); dos_putch(rep[i]); }
}

static void gr_w(unsigned char i, unsigned char v)
{ out_byte(0x3CE, i); out_byte(0x3CF, v); }

static int g_ut;

/* 640x480x4bpp: 80 bytes per row per plane, 480 rows. */
#define PL_STRIDE  80u
#define PL_ROWS    480u
#define PL_BYTES   (PL_STRIDE * PL_ROWS)      /* 38400 */
#define CHUNKS     8u
#define CHUNK_LEN  (PL_BYTES / CHUNKS)        /* 4800 */

static unsigned long crc_step(unsigned long crc, unsigned char b)
{
    unsigned int k;
    crc ^= b;
    for (k = 0; k < 8u; k++)
        crc = (crc >> 1) ^ ((crc & 1ul) ? 0xEDB88320UL : 0ul);
    return crc;
}

/*
 * Read one chunk back THROUGH THE MODE'S OWN ADDRESSING — all four planes via
 * GR04 read-map select, the same rule vga_rb.h follows and for the same reason:
 * the question is what an app can observe, not what our array holds.
 */
static unsigned long chunk_crc(unsigned int chunk)
{
    unsigned long crc = 0xFFFFFFFFUL;
    unsigned int p, i, base = chunk * CHUNK_LEN;

    for (p = 0; p < 4u; p++) {
        gr_w(0x04, (unsigned char)p);
        for (i = 0; i < CHUNK_LEN; i++)
            crc = crc_step(crc, *(volatile unsigned char far *)
                                 MK_FP(0xA000, (unsigned int)(base + i)));
    }
    gr_w(0x04, 0);
    return crc ^ 0xFFFFFFFFUL;
}

/* The planar fill, byte-identical in both passes: pat_fill_planar4 walks its
 * own map mask over the four planes, so what lands in VRAM is a function of
 * position only — any difference between the passes came from the device. */
static void fill_planar(void)
{
    pat_setup(640u, PL_ROWS, 0u);
    pat_fill_planar4(0xA000, PL_STRIDE, PL_ROWS);
}

/*
 * Scrub the WHOLE 64 KB planar window, not just the 38400 bytes the mode
 * displays.  This is the discriminator between the two families of explanation
 * left standing: a VBE mode set clears display memory, so it changes VRAM well
 * past the planar surface, and a renderer that reads past the surface would
 * show that as a difference no register and no in-surface read-back can see.
 * If a pass with this scrub in front of it agrees with the control, the residue
 * was CONTENT beyond the surface; if it still differs, it is device state.
 */
static void scrub_window(unsigned char v)
{
    unsigned int i;
    out_byte(0x3C4, 0x02); out_byte(0x3C5, 0x0F);      /* all four planes */
    gr_w(0x08, 0xFF);                                  /* full bit mask   */
    gr_w(0x05, 0x00);                                  /* write mode 0    */
    for (i = 0; i < 0xFFFFu; i++)
        *(unsigned char far *)MK_FP(0xA000, i) = v;
    *(unsigned char far *)MK_FP(0xA000, 0xFFFFu) = v;
}

static unsigned int g_step;

static void report(const char *pass)
{
    unsigned long crc = 0;
    unsigned int dims[8], c;

    g_step++;
    vga_freeze_blink();
    say(TAG); say(pass); say(" rb=");
    for (c = 0; c < CHUNKS; c++) { hex(chunk_crc(c), 8); say(c + 1u < CHUNKS ? "," : ""); }

    if (!g_ut) { say("  (no unit tester)"); nl(); return; }
    ut_settle(12);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say("  "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");
    nl();
    /* Same capture the CRC came from (vga_dump.h).  Off unless DUMP.TXT selects
     * the step; "how does it differ" is the question the CRC cannot answer, and
     * here it decides between a palette difference and an address one. */
    vga_dump_frame(g_step, dims);
    /* Hold here when HOLD.TXT names this step (vga_hold.h).  A frame dump says
     * WHAT the screen shows; only a live pause lets the host read VRAM and the
     * geometry registers WHILE the mode is up — and the question left is which
     * VRAM bytes scan-out is fetching, which no guest-visible channel can
     * answer (the guest's own read-back goes through the same window). */
    vga_hold_if(g_step);
}

/* The SVGA visit, with the packed writes made optional — that option is the
 * bisection: "the mode set did it" and "the writes did it" are different bugs
 * in different code. */
static void svga_visit(int write_through)
{
    unsigned int rc;

    int10_set_mode(0x03);
    rc = vbe_set_mode(0x101);
    say(TAG); say("vbe101 rc="); hex(rc, 4);
    say(write_through ? " +writes" : " modeset-only"); nl();
    if (rc == 0x004Fu && write_through) {
        /* One window's worth, so the SVGA path actually writes VRAM.  64000
         * bytes is what fits a 16-bit offset; the pattern does not matter here,
         * only that packed writes happened. */
        pat_setup(640u, 480u, 0u);
        pat_span(0xA000, 0, 64000u, 640u, PAT_PACKED8, 0u);
    }
}

int main(void)
{
    say(TAG); say("begin"); nl();
    g_ut = ut_arm();

    /* A — the control.  Nothing but the mode set and the fill. */
    int10_set_mode(0x12);
    fill_planar();
    report("A.plain  ");

    /* A2 — the control WITH the scrub, so the post-SVGA scrubbed pass below has
     * something to be compared against.  The scrub changes what lies outside the
     * displayed surface, so it has to appear on both sides of the question. */
    scrub_window(0x00);
    fill_planar();
    report("A2.scrub ");

    /* B — the SVGA mode set with NOTHING written through it.  This has to come
     * BEFORE the writing visit or it measures nothing: the residue turns out to
     * be permanent, so whichever visit runs second is testing an already-broken
     * device.  (It ran second the first time and reported the same value as its
     * predecessor, which said only that.) */
    svga_visit(0);
    int10_set_mode(0x12);
    fill_planar();
    report("B.setonly");

    /* C — now the same visit WITH packed writes.  If B already failed this adds
     * nothing but confirmation; if B passed, the writes are the mechanism. */
    svga_visit(1);
    int10_set_mode(0x12);
    fill_planar();
    report("C.written");

    /* D — refill without another mode set.  Separates "the visit left residue"
     * from "a second fill differs for any reason". */
    fill_planar();
    report("D.repeat ");

    /* E — a plain text/12h round trip: does an ordinary mode set put it back? */
    int10_set_mode(0x03);
    int10_set_mode(0x12);
    fill_planar();
    report("E.replain");

    /* F — the same broken state with the window scrubbed first.  F == A2 means
     * the residue was VRAM CONTENT outside the displayed surface (which the VBE
     * mode set clears); F != A2 means it is device state. */
    scrub_window(0x00);
    fill_planar();
    report("F.scrub  ");

    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
