/*
 * tools/tests/device/vplanes.c — what is in EACH of the four planes, at a few
 * named moments, read through the 0xA0000 window.
 *
 * WHY THIS EXISTS.  vgafuzz's `rb` channel hashes the aperture as the guest sees
 * it, which is ONE plane — whichever GR04 selects.  That was enough to find a
 * disagreement (vgafuzz-virge cases 01D and 106, 2026-08-01) and not enough to
 * explain it: at odd plane offsets our axis reads leftover data and the oracle
 * reads zero, and a single-plane view cannot tell "our plane still holds
 * something" from "the two axes are reading different planes".  It also cannot
 * say whether the oracle's zero is a cleared byte or a byte nobody ever wrote.
 *
 * So read the same window FOUR times, once per plane, with a read configuration
 * this file sets itself rather than inheriting.  Four numbers per moment answer
 * both questions at once.
 *
 * WHAT IT DOES NOT DO — reproduce a fuzz case.  It does not need to.  The gated
 * run that produced the dumps ran case 01D FIRST (CASES.TXT = "01D 106"), and
 * the leftovers were already there, so they do not come from a predecessor case:
 * they survive from boot, through mode 3 and through the base mode's set.  That
 * makes the interesting moments a short fixed list rather than a replay.
 *
 * THE MOMENTS, and what each one would prove:
 *   0  mode 3                     what boot left behind (the baseline both axes
 *                                 start from — if this already differs, nothing
 *                                 downstream is evidence about the clear)
 *   1  mode 12h                   what the VBIOS's mode-set CLEAR reached.  Odd
 *                                 plane offsets non-zero here = the clear did
 *                                 not cover them
 *   2  mode 12h + chain-2 fill    the fuzz's actual situation: chain-2 WRITE on,
 *                                 odd/even READ off.  The fill can only land on
 *                                 even plane offsets (addr &= ~1), so whatever
 *                                 stands at odd ones is what moment 1 left
 *   3  mode 13h unchained         the other failing base (modeX320)
 *   4  mode 13h unchained + fill  ditto, with the same asymmetric config
 *
 * PER ROW: crc32 of the 32 KB as that plane, how many bytes are non-zero at
 * EVEN and at ODD plane offsets, and the first few non-zero odd (offset,value)
 * pairs — the same shape the aperture diff prints, so the two read together.
 *
 * The read sweep writes REGISTERS, never VRAM, so measuring does not disturb
 * what is being measured.  It sets GR04/GR05/GR06 and clears SR04's chain-4 bit
 * explicitly: inheriting the mode's own read path is what made the single-plane
 * view ambiguous in the first place.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VPLANES] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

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

static void reg_w(unsigned int port, unsigned char idx, unsigned char val)
{
    out_byte(port, idx);
    out_byte(port + 1, val);
}
static unsigned char crtc_r(unsigned char idx) { out_byte(0x3D4, idx); return in_byte(0x3D5); }
static unsigned char seq_r(unsigned char idx)  { out_byte(0x3C4, idx); return in_byte(0x3C5); }
static unsigned char gr_r(unsigned char idx)   { out_byte(0x3CE, idx); return in_byte(0x3CF); }
static unsigned char reg_r(unsigned int port, unsigned char idx)
{
    out_byte(port, idx);
    return in_byte(port + 1);
}

#define WIN_BYTES 0x8000u

/* Same polynomial and the same bit order vgafuzz uses, so a number printed here
 * can be compared with one printed there without a conversion step. */
static unsigned long crc32(unsigned char __far *p, unsigned int n)
{
    unsigned long crc = 0xFFFFFFFFUL;
    unsigned int i, j;
    for (i = 0; i < n; i++) {
        crc ^= (unsigned long)p[i];
        for (j = 0; j < 8u; j++)
            crc = (crc >> 1) ^ (0xEDB88320UL & (unsigned long)(-(long)(crc & 1UL)));
    }
    return crc ^ 0xFFFFFFFFUL;
}

/* The asymmetric configuration the two failing fuzz rows were in: chain-2 WRITE
 * enabled (SR04 bit2 clear) with odd/even READ disabled (GR05 bit4 clear).  Both
 * halves in the same state is the everyday case and cancels out; this is the
 * corner. */
static void set_asymmetric(void)
{
    reg_w(0x3C4, 0x04, (unsigned char)(reg_r(0x3C4, 0x04) & 0xF3u));  /* -chain4 -chain2off */
    reg_w(0x3CE, 0x05, (unsigned char)(reg_r(0x3CE, 0x05) & 0xEFu));  /* odd/even read off  */
}

/* A deterministic fill through the window, identical on both axes by
 * construction — no seed, no host input. */
static void fill_window(void)
{
    unsigned char __far *p = (unsigned char __far *)0xA0000000UL;
    unsigned int i;
    for (i = 0; i < WIN_BYTES; i++)
        p[i] = (unsigned char)(0xA5u ^ (i & 0xFFu));
}

static void s3_unlock(void);   /* defined below, next to the bank case */

/* Balanced attribute read — 3DA resets the flip-flop, index with PAS clear,
 * data, 3DA again, then 0x20 to put the display back.  AR10 bit 6 is half of
 * the lowres rule and there is no other way to see it from the guest. */
static unsigned char attr_r(unsigned char idx)
{
    unsigned char v;
    (void)in_byte(0x3DA);
    out_byte(0x3C0, idx);
    v = in_byte(0x3C1);
    (void)in_byte(0x3DA);
    out_byte(0x3C0, 0x20);
    return v;
}

/* The registers that decide WHICH renderer and HOW WIDE a pixel is, read after
 * the mode set and before the sweep touches anything.
 *
 * WHY: vgafuzz-virge's packed320 rows draw one source byte over 4 screen pixels
 * on our axis and 8 on the oracle's — an exact lowres doubling the oracle
 * applies and we do not.  Both implement the same rule (86Box vid_s3.c:3773,
 * ours vga_render_gfx.c:951): lowres = AR10 bit6 && !(CR3A bit4).  So either the
 * two axes hold different values in those two registers after the same mode set,
 * or the rule is being read differently.  The fuzz report carries neither
 * register, which is why this line exists. */
static void report_mode_regs(const char *label)
{
    s3_unlock();
    say(TAG); say(label); say(" regs");
    say(" AR10="); hex(attr_r(0x10), 2);
    say(" CR3A="); hex(crtc_r(0x3A), 2);
    say(" GR05="); hex(gr_r(0x05), 2);
    say(" SR01="); hex(seq_r(0x01), 2);
    say(" SR02="); hex(seq_r(0x02), 2);
    say(" SR04="); hex(seq_r(0x04), 2);
    say(" CR09="); hex(crtc_r(0x09), 2);
    say(" CR13="); hex(crtc_r(0x13), 2);
    say(" CR14="); hex(crtc_r(0x14), 2);
    say(" CR17="); hex(crtc_r(0x17), 2);
    say(" CR67="); hex(crtc_r(0x67), 2);
    nl();
}

/* Read the window as ONE plane.  Registers only — see the file header. */
static void sweep_plane(const char *label, unsigned char plane)
{
    unsigned char __far *p = (unsigned char __far *)0xA0000000UL;
    unsigned int i, nz_even = 0, nz_odd = 0, shown = 0;

    reg_w(0x3C4, 0x04, (unsigned char)(reg_r(0x3C4, 0x04) & 0xF7u));  /* chain-4 off */
    reg_w(0x3CE, 0x05, 0x00);          /* read mode 0, odd/even read off, write mode 0 */
    reg_w(0x3CE, 0x06, 0x05);          /* graphics, 64 KB window at 0xA0000            */
    reg_w(0x3CE, 0x04, plane);         /* read map select                              */

    say(TAG); say(label); say(" pl="); hex(plane, 1);
    say(" crc="); hex(crc32(p, WIN_BYTES), 8);

    for (i = 0; i < WIN_BYTES; i++) {
        if (!p[i]) continue;
        if (i & 1u) nz_odd++; else nz_even++;
    }
    say(" nz_even="); hex(nz_even, 4);
    say(" nz_odd=");  hex(nz_odd, 4);

    /* The first few odd hits, because a count says "something is there" and the
     * offsets say WHAT — the aperture diff earned that lesson (the 80-byte stride
     * is what identified the leftovers as a surface row). */
    say(" odd=");
    for (i = 1; i < WIN_BYTES && shown < 6u; i += 2u) {
        if (!p[i]) continue;
        if (shown) emit(',');
        hex(i, 4); emit(':'); hex(p[i], 2);
        shown++;
    }
    if (!shown) say("none");
    nl();
}

/* CR38 (CR2D-3F) and CR39 (CR40-6F) — CR31 and CR51 are both behind these. */
static void s3_unlock(void)
{
    reg_w(0x3D4, 0x38, 0x48);
    reg_w(0x3D4, 0x39, 0xA5);
}

/* The BANK condition, taken verbatim from vgafuzz-virge case 01D's p= column.
 * CR31 = 0x34 has bit 0 (Bank Enable) CLEAR; CR51 = 0x37 has bits 3:2 = bank
 * bits 5:4 SET.  Written in the fuzz's own order — CR31 before CR51 — because
 * the two implementations disagree about exactly that order:
 *
 *   86Box stores the bank at every CR35/CR51/CR6A write (vid_s3.c:3244) and
 *   zeroes it later, at recalctimings, when Bank Enable is clear.  Ours has no
 *   stored bank: s3_aperture_bank_offset() re-evaluates the CR31 predicate at
 *   every access (vbe.c:324), which its own comment already flags as a known
 *   divergence for "clear Bank Enable, then write the bank".
 *
 * If that is what the two residual fuzz rows are, this moment reproduces it
 * without a seed, and m6 — the same thing with Bank Enable SET — is the control
 * that says the bank bits alone are not what does it. */
static void set_bank_case(unsigned char cr31)
{
    s3_unlock();
    reg_w(0x3D4, 0x31, cr31);
    reg_w(0x3D4, 0x51, 0x37);
}

/* ★Case 01E of vgafuzz-virge, register for register.
 *
 * The values are that row's `p=` column — the fuzz's READBACK after its masked
 * perturbation, so writing them straight gives the same state — and they are
 * written in the fuzz's own slot order (PERT_S3: SR01 SR04 CR31 GR05 GR06 CR51
 * CR09 CR13 CR14 CR17 CR69 CR0C CR0D), followed by its stabilize().  Order is
 * kept because the two implementations have already been caught disagreeing
 * about WHEN a register is consumed rather than about its value.
 *
 * WHAT THIS MOMENT IS FOR.  On that row the two axes draw the same bytes in the
 * same order — the first 79 run values match exactly — but ours comes out as
 * PAIRS (a,a,b,b per fetched dword) where the oracle has four identical bytes.
 * Our width decision was instrumented and is right (lowres=1, dotwidth 2), so
 * the difference is what the four planes HOLD, not how wide a pixel is drawn.
 * SR04 here is 0x06: bit 2 SET means odd/even host writes are DISABLED, so with
 * SR02 = 0x0F every plane should receive the same byte.  A pair pattern is what
 * odd/even addressing produces, which is why this needs a per-plane view.
 *
 * If the four planes differ between the axes here, the row is reproduced
 * deterministically and the search narrows to one branch in vga_mem.c. */
static void set_case_01e(void)
{
    s3_unlock();
    reg_w(0x3C4, 0x01, 0x01);   /* SR01 */
    reg_w(0x3C4, 0x04, 0x06);   /* SR04 — chain-4 off, odd/even writes DISABLED */
    reg_w(0x3D4, 0x31, 0x0E);   /* CR31 */
    reg_w(0x3CE, 0x05, 0x40);   /* GR05 — 256-colour shift */
    reg_w(0x3CE, 0x06, 0x05);   /* GR06 — graphics, 64 KB at 0xA0000 */
    reg_w(0x3D4, 0x51, 0x00);   /* CR51 */
    reg_w(0x3D4, 0x09, 0x5C);   /* CR09 */
    reg_w(0x3D4, 0x13, 0xB1);   /* CR13 */
    reg_w(0x3D4, 0x14, 0x40);   /* CR14 — dword */
    reg_w(0x3D4, 0x17, 0xA3);   /* CR17 */
    reg_w(0x3D4, 0x69, 0x00);   /* CR69 */
    reg_w(0x3D4, 0x0C, 0x00);   /* CR0C */
    reg_w(0x3D4, 0x0D, 0x00);   /* CR0D */

    /* vgafuzz stabilize(): sequencer out of reset, screen on, CRTC out of reset. */
    reg_w(0x3C4, 0x00, 0x03);
    reg_w(0x3C4, 0x01, (unsigned char)(reg_r(0x3C4, 0x01) & 0xDFu));
    reg_w(0x3D4, 0x17, (unsigned char)(reg_r(0x3D4, 0x17) | 0x80u));
}

static void moment(const char *label, unsigned char mode, int unchain, int fill,
                   int bank, unsigned char cr31)
{
    unsigned char pl;

    int10_set_mode(mode);
    if (unchain)
        reg_w(0x3C4, 0x04, (unsigned char)(reg_r(0x3C4, 0x04) & 0xF7u));
    report_mode_regs(label);
    if (bank)
        set_bank_case(cr31);
    if (fill) {
        set_asymmetric();
        fill_window();
    }
    for (pl = 0; pl < 4u; pl++)
        sweep_plane(label, pl);
}

int main(void)
{
    say(TAG); say("begin"); nl();

    moment("m0-text3    ", 0x03, 0, 0, 0, 0);
    moment("m1-planar640", 0x12, 0, 0, 0, 0);
    moment("m2-p640+fill", 0x12, 0, 1, 0, 0);
    moment("m3-modeX320 ", 0x13, 1, 0, 0, 0);
    moment("m4-mX320+fil", 0x13, 1, 1, 0, 0);
    /* The bank condition — see set_bank_case().  m5 is case 01D's own CR31/CR51
     * (Bank Enable CLEAR), m6 the control with Bank Enable SET. */
    moment("m5-bank-en0 ", 0x12, 0, 1, 1, 0x34);
    moment("m6-bank-en1 ", 0x12, 0, 1, 1, 0x35);

    /* m7 — vgafuzz-virge case 01E reproduced register for register. */
    {
        unsigned char pl;
        int10_set_mode(0x13);
        set_case_01e();
        report_mode_regs("m7-case01E  ");
        fill_window();
        for (pl = 0; pl < 4u; pl++)
            sweep_plane("m7-case01E  ", pl);
    }

    say(TAG); say("end"); nl();

    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
