/*
 * tools/tests/device/idxprobe.c
 *
 * Make the frame READ OUT the DAC index, then read out the ADDRESS.
 *
 * WHY THIS BINARY EXISTS.  vgacase 02 (256-colour shift over TEXT timings) has
 * resisted three sessions, and the reason is the instrument, not the defect.
 * The only channel is the screen CRC and, under it, the pixels — but the
 * palette a mode set leaves maps every index >= 0x40 to BLACK, so three
 * quarters of the index space collapses onto one colour.  "Black" then says
 * nothing about which byte was fetched, and a WRONG ADDRESS and a WRONG VALUE
 * TRANSFORM look exactly alike through it.  That is what burned the hypotheses:
 *
 *   - the CR14 chain-4 / Mode X reader split      (rejected: CRC did not move)
 *   - AR10 bit 6 dot doubling                     (rejected: run-length parity)
 *   - the canonical blink substitution on 8bpp    (unconfirmable: we go 100%
 *                                                  black, the oracle is 85.7%)
 *
 * vgatrans already knew the shape of this trap and programs all 256 DAC entries
 * itself (vgatrans.c:272 — "a mode set leaves a palette chosen by whichever
 * VBIOS ran, and the palette is what turns identical VRAM into pixels").
 * vgacase does not, and vgacase is where the open row lives.
 *
 * So this probe fixes the instrument instead of guessing again:
 *
 *   A. REPRODUCE.  Replay vgacase's first three cases exactly — same mode
 *      entry, same apply_class writes, same paint, same order — with the ROM
 *      palette untouched.  The CRCs must come out as vgacase's rows 00/01/02.
 *      A minimal repro that does not first prove it reproduces is how clsbisec
 *      went blind to the blink defect (docs/device/DESIGN-VGA-VERIFIER.md).
 *   B. INJECTIVE PALETTE.  Program all 256 entries so index -> colour is 1:1
 *      and NOTHING is black.  The same state is then reported again, and now
 *      each pixel's colour IS its index: the two axes' frames can be compared
 *      as index maps.  A consistent per-pixel index->index map means a value
 *      transform; the same indices at different places means an address one.
 *   C. SELF-IDENTIFYING VRAM.  Plant a ramp whose byte NAMES its own home --
 *      byte(column c, plane p) = (p << 6) | (c & 0x3F) -- and report the state
 *      once more.  With B's palette the frame now decodes straight to "this
 *      pixel was fetched from plane P, column C".  That is a direct address
 *      trace, not an inference from colour.
 *
 * State fidelity is the thing to get right, so every step prints the registers
 * that define it (GR05/GR06/SR02/SR04/CR14/CR17 and ATC 0x10/0x12).  In
 * particular AR10 bit 3 must still be SET here: vgacase reaches this state with
 * blink alive because GR06 bit 0 is already on when vga_freeze_blink() runs, so
 * it returns early.  clsbisec cleared it one step sooner and passed a defect
 * silently.  Nothing in this file calls vga_freeze_blink() before GR06 bit 0 is
 * up, and the AR10 column proves it on both axes.
 *
 *   tools/prun.sh start experiments/ini/video/idxprobe.ini    # ours
 *   tools/verify-vga.sh idxprobe                              # both axes
 *   tools/vga-frames.sh idxprobe                              # the frames
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rb.h"
#include "vga_stab.h"
#include "vga_rep.h"
#include "vga_dump.h"

#define TAG "[IDXPROBE] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* ---- buffered report (86Box has no 0xE9 console; the screen is the output) */

static char rep[12288];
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

/* ---- register helpers ---------------------------------------------------- */

static void gr_w(unsigned char i, unsigned char v)
{ out_byte(0x3CE, i); out_byte(0x3CF, v); }
static unsigned char gr_r(unsigned char i)
{ out_byte(0x3CE, i); return in_byte(0x3CF); }
static void seq_w(unsigned char i, unsigned char v)
{ out_byte(0x3C4, i); out_byte(0x3C5, v); }
static unsigned char seq_r(unsigned char i)
{ out_byte(0x3C4, i); return in_byte(0x3C5); }
static unsigned char crt_r(unsigned char i)
{ out_byte(0x3D4, i); return in_byte(0x3D5); }
/* ATC reads need the flip-flop reset and the index re-sent with bit 5 (palette
 * address source) held, or the next write lands on a palette entry instead. */
/* Reading the ATC is not symmetric: every write to 0x3C0 TOGGLES the
 * index/data flip-flop, so a helper that writes an ODD number of times leaves
 * the port expecting DATA.  The next `out 0x3C0, index` anywhere in the program
 * is then swallowed as a value — and the register it lands on is whichever was
 * selected last.  This helper used to do exactly that, and the value went into
 * AR13 (horizontal pel panning): the oracle came up with scrollcache != 0 and
 * took 86Box's half_pixel path, which shifts every output pixel by one nibble.
 * Measured as a one-nibble skew between the bytes 86Box FETCHED and the bytes
 * it PUT ON SCREEN.
 *
 * So: reset the flip-flop with a 0x3DA read, write the index once, read the
 * data, and reset again — leaving the port in the INDEX state with nothing
 * pending. */
static unsigned char atc_r(unsigned char i)
{
    unsigned char v;
    (void)in_byte(0x3DA);                       /* flip-flop -> index */
    out_byte(0x3C0, (unsigned char)(i | 0x20u));/* index written; -> data  */
    v = in_byte(0x3C1);
    (void)in_byte(0x3DA);                       /* -> index, nothing pending */
    return v;
}

static int g_ut;
static unsigned int g_n;

/* Read VRAM back THROUGH THE GUEST, plane by plane, and print it.
 *
 * The host-side dump hook turned out to be the wrong instrument twice over: it
 * only sees writes that take the path it is hooked on, and its VRAM pointer is
 * not always host-readable.  This has neither problem, and — the reason it is
 * the right one — it runs identically on the oracle, so every line below is a
 * two-axis comparison at the SAME guest instruction.
 *
 * The read window is set up explicitly (map 1 = A0000 64K, chain/odd-even off,
 * GR04 = read map select) so the read addressing is stated rather than
 * inherited, then the caller's state is restored by re-applying its class. */
static void vram_peek(const char *what, unsigned int ncol)
{
    volatile unsigned char far *a = (volatile unsigned char far *)MK_FP(0xA000u, 0);
    unsigned char s2, s4, g4, g5, g6;
    unsigned int pl, c;

    s2 = seq_r(0x02); s4 = seq_r(0x04);
    g4 = gr_r(0x04);  g5 = gr_r(0x05); g6 = gr_r(0x06);

    seq_w(0x00, 0x01); seq_w(0x04, 0x06); seq_w(0x00, 0x03);
    gr_w(0x05, 0x00); gr_w(0x06, 0x04);

    /* 64 columns = one whole band's worth of the address walk (80 groups read
     * columns 0..158 in word mode, and the first 64 already show the pattern),
     * so the frame decode can be matched against MEASURED VRAM instead of an
     * assumed layout. */
    for (pl = 0; pl < 4u; pl++) {
        gr_w(0x04, (unsigned char)pl);
        say(TAG); say("  vram "); say(what); say(" p"); emit((char)('0' + pl)); say(":");
        for (c = 0; c < ncol; c++) { say(" "); hex(a[c], 2); }
        nl();
    }

    seq_w(0x00, 0x01); seq_w(0x02, s2); seq_w(0x04, s4); seq_w(0x00, 0x03);
    gr_w(0x04, g4); gr_w(0x05, g5); gr_w(0x06, g6);
}

/* ---- the palette --------------------------------------------------------- */

/* Index -> colour, 1:1 and never black.  The two nibbles go to R and G as 16
 * levels spaced by 4, which survives any monotone 6->8 expansion (ours and
 * 86Box's differ in the low bits) — the reader recovers each nibble as the RANK
 * of the observed value among the 16 distinct ones, so it needs to know nothing
 * about either expansion.  B is a constant non-zero marker so that index 0 is
 * still visible: an index that renders black is an index the frame cannot
 * report, which is the whole failure this probe exists to remove. */
static void palette_injective(void)
{
    unsigned int i;
    out_byte(0x3C6, 0xFF);              /* PEL mask — do not fold the index */
    out_byte(0x3C8, 0x00);
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, (unsigned char)((i >> 4) * 4u));    /* high nibble */
        out_byte(0x3C9, (unsigned char)((i & 0x0Fu) * 4u)); /* low  nibble */
        out_byte(0x3C9, 21u);                               /* marker      */
    }
}

/* ---- vgacase replay ------------------------------------------------------ */

/* apply_class(), copied field-for-field from vgacase.c so the state cannot
 * drift.  The three classes replayed are CAT_CLASS[0..2], which are exactly the
 * ones vgacase runs in its first mode (cirrus.text) and in this order — rows
 * 00, 01 and 02 of its report.  Class 2 IS the open row. */
struct cls { unsigned char wm, shift, chain4, oe, mapmode, mask, sr, esr, rop, rot, rdmode, bm; };
static const struct cls CLS[3] = {
    { 0, 0, 0, 1, 1, 0x04, 0x00, 0x00, 0, 0, 0, 0xff },   /* 00 planar4 item */
    { 0, 0, 0, 0, 3, 0x03, 0x00, 0x00, 0, 0, 0, 0xff },   /* 01 text         */
    { 0, 2, 1, 1, 1, 0x0f, 0x00, 0x00, 0, 0, 0, 0xff },   /* 02 THE ROW      */
};

static void apply_class(const struct cls *c)
{
    unsigned char s4, g5;

    s4 = (unsigned char)(seq_r(0x04) & ~0x0Cu);
    if (c->chain4) s4 |= 0x08u;
    if (c->oe)     s4 |= 0x04u;
    seq_w(0x04, s4);
    seq_w(0x02, c->mask);

    g5 = (unsigned char)((c->wm & 3u) | ((c->shift & 3u) << 5));
    if (c->rdmode) g5 |= 0x08u;
    if (!c->oe)    g5 |= 0x10u;
    gr_w(0x05, g5);
    gr_w(0x06, (unsigned char)(((c->mapmode & 3u) << 2) | 0x01u));
    gr_w(0x00, c->sr);
    gr_w(0x01, c->esr);
    gr_w(0x03, (unsigned char)((c->rot & 7u) | ((c->rop & 3u) << 3)));
    gr_w(0x08, c->bm);
}

/* vgacase's paint for a TEXT-format mode: the whole page, char/attr pairs.
 * pat_span(PAT_TEXT) is reproduced here rather than included because vga_pat.h
 * carries a generator this probe has no other use for, and the two must not be
 * able to drift apart silently — this is 4000 bytes of a fixed shape. */
static void paint_text_page(void)
{
    volatile unsigned char far *p = (volatile unsigned char far *)MK_FP(0xB800u, 0);
    unsigned int r, c;
    for (r = 0; r < 25u; r++)
        for (c = 0; c < 80u; c++) {
            p[(r * 80u + c) * 2u]      = (unsigned char)('0' + ((r + c) % 10u));
            p[(r * 80u + c) * 2u + 1u] = (unsigned char)(0x07u + (unsigned char)(r & 7u));
        }
}

/* ---- the self-identifying ramp (phase C) --------------------------------- */

/* byte(column c, plane p) = (p << 6) | (c & 0x3F).
 *
 * Planes 0 and 1 come for free: in text mode the odd/even chain sends even
 * B8000 bytes to plane 0 and odd ones to plane 1, both at column offset >> 1.
 * Plane 2 is the FONT plane and is only reachable through the font window, the
 * same sequence the BIOS uses (SR02 = map plane 2, SR04 = chain off, GR06 = map
 * 1); it is restored afterwards so the caller's state is unchanged.  Plane 3 is
 * left at zero on purpose — index 0 is visible under the injective palette, so
 * "nothing here" is a reportable value rather than a hole. */
static void plant_ramp(void)
{
    volatile unsigned char far *t = (volatile unsigned char far *)MK_FP(0xB800u, 0);
    volatile unsigned char far *a = (volatile unsigned char far *)MK_FP(0xA000u, 0);
    unsigned int c;

    vram_peek("before ", 16u);
    /* SMALL ON PURPOSE.  The question is "where does a guest byte land", not
     * "does it land 4000 times" — and a 16-write batch makes the before/after
     * VRAM diff something a human reads directly instead of a histogram. */
    for (c = 0; c < 16u; c++) {
        t[c * 2u]      = (unsigned char)(0x00u | (c & 0x3Fu));   /* plane 0 */
        t[c * 2u + 1u] = (unsigned char)(0x40u | (c & 0x3Fu));   /* plane 1 */
    }
    vram_peek("afterB8", 16u);

    seq_w(0x00, 0x01);
    seq_w(0x02, 0x04); seq_w(0x04, 0x06);
    seq_w(0x00, 0x03);
    gr_w(0x04, 0x02); gr_w(0x05, 0x00); gr_w(0x06, 0x04);
    for (c = 0; c < 16u; c++)
        a[c] = (unsigned char)(0x80u | (c & 0x3Fu));             /* plane 2 */
    vram_peek("afterA0", 16u);
    seq_w(0x00, 0x01);
    seq_w(0x02, 0x03); seq_w(0x04, 0x03);
    seq_w(0x00, 0x03);
    gr_w(0x04, 0x00); gr_w(0x05, 0x10); gr_w(0x06, 0x0E);
}

/* ---- one reported step --------------------------------------------------- */

/* Force the oracle to REPAINT before we hash its screen.
 *
 * 86Box redraws a scanline only when `changedvram || fullchange`, and a 3CF
 * (GR05/GR06) write dirties neither — so a state built entirely out of register
 * writes can be hashed as the PREVIOUS state's picture.  That is exactly the
 * flakiness this row already showed (docs/device/DESIGN-VGA-VERIFIER.md: the oracle
 * returned case 01's frame on some runs and its own on others).
 *
 * A CRTC write sets fullchange, but only when the value actually CHANGES
 * (86Box gates on `old != val`), so this toggles start-address-high and puts it
 * straight back: two recalcs, fullchange set, final register state identical.
 * The capture happens after ut_settle, so the transient is long gone. */
/* Read the DAC back through the guest and report it.  Steps 03 and 04 differ by
 * exactly one call — palette_injective() — and 03 agrees across axes while 04
 * does not, so the palette the two cards actually hold is the thing to look at
 * rather than the pixels it produces. */
static void dac_peek(const char *what)
{
    unsigned long crc = 0xFFFFFFFFul;
    unsigned int i, k;
    unsigned char v;

    out_byte(0x3C7, 0x00);
    for (i = 0; i < 768u; i++) {
        v = in_byte(0x3C9);
        crc ^= v;
        for (k = 0; k < 8u; k++)
            crc = (crc >> 1) ^ ((crc & 1ul) ? 0xEDB88320ul : 0ul);
    }
    say(TAG); say("  dac "); say(what);
    say(" crc="); hex(crc ^ 0xFFFFFFFFul, 8);
    say(" pelmask="); hex(in_byte(0x3C6), 2);
    for (i = 0; i < 4u; i++) {
        static const unsigned char probe[4] = { 0x00u, 0x07u, 0x88u, 0xFFu };
        out_byte(0x3C7, probe[i]);
        say(" e"); hex(probe[i], 2); say("=");
        hex(in_byte(0x3C9), 2); hex(in_byte(0x3C9), 2); hex(in_byte(0x3C9), 2);
    }
    nl();
}

static void force_repaint(void)
{
    unsigned char v = crt_r(0x0C);
    out_byte(0x3D4, 0x0C); out_byte(0x3D5, (unsigned char)(v ^ 0x01));
    out_byte(0x3D4, 0x0C); out_byte(0x3D5, v);
}

static void step(const char *what)
{
    unsigned long crc = 0;
    unsigned int dims[8];

    say(TAG); hex(++g_n, 2); say(" "); say(what);
    say(" gr05="); hex(gr_r(0x05), 2);
    say(" gr06="); hex(gr_r(0x06), 2);
    say(" sr02="); hex(seq_r(0x02), 2);
    say(" sr04="); hex(seq_r(0x04), 2);
    say(" cr14="); hex(crt_r(0x14), 2);
    say(" cr17="); hex(crt_r(0x17), 2);
    /* AR10 bit3 = blink, AR12 = colour plane enable.  Both feed the canonical
     * substitution that is still unconfirmed, so both are on every line. */
    say(" ar10="); hex(atc_r(0x10), 2);
    say(" ar12="); hex(atc_r(0x12), 2);
    say(" ar13="); hex(atc_r(0x13), 2);
    say(" rb=");   hex(rb_crc(RB_TEXT, RB_LEN), 8);

    if (!g_ut) { say("  (no unit tester)"); nl(); return; }

    force_repaint();
    ut_settle(12);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say(" "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");
    nl();
    vga_dump_frame(g_n, dims);
}

int main(void)
{
    say(TAG); say("begin"); nl();
    g_ut = ut_arm();
    if (!g_ut) { say(TAG); say("no unit tester — screen CRCs skipped"); nl(); }

    /* ---- A. reproduce vgacase rows 00/01/02, ROM palette untouched ------- */
    int10_set_mode(0x03);

    apply_class(&CLS[0]); step("A0 cls00 replay ");
    apply_class(&CLS[1]); paint_text_page(); step("A1 cls01 replay ");
    apply_class(&CLS[2]); step("A2 cls02 THEROW ");

    /* ---- B. same state, injective palette -------------------------------- */
    dac_peek("ROMpal ");
    palette_injective();
    dac_peek("injpal ");
    step("B  same+injpal ");

    /* ---- C. same state, self-identifying VRAM ----------------------------
     * The ramp is planted from the text window, so the class has to be put
     * back afterwards — plant_ramp leaves GR06 at 0x0E (map 3, graphics) and
     * the sequencer in the text configuration. */
    plant_ramp();
    apply_class(&CLS[2]);
    vram_peek("atCAP  ", 160u);
    apply_class(&CLS[2]);   /* vram_peek restores its own window; re-assert */
    step("C  ramp+injpal ");

    /* A second capture of C with nothing written in between: if this moves,
     * every number above is a race and none of them can judge. */
    step("C' repeat      ");

    /* ---- D. same as C with ATC 0x10 bit 3 (blink) CLEARED ----------------
     * The last ambiguity.  64% of the oracle's indices in C carry bits 3 and 7,
     * which is the signature the canonical substitution would leave — but
     * neither blink phase reproduces its frame from ours as a per-pixel
     * function, so blink cannot be the whole story and may be none of it.
     * Turning the bit off changes NOTHING else: if the oracle's frame moves,
     * the substitution is live on the 8bpp path and the residue is addressing;
     * if it does not move, blink was never in play here and the difference is
     * addressing alone.  One register, one question — clsbisec's form. */
    {
        unsigned char v;
        (void)in_byte(0x3DA);
        out_byte(0x3C0, 0x30u); v = in_byte(0x3C1);
        (void)in_byte(0x3DA);
        out_byte(0x3C0, 0x30u);                        /* index; -> data   */
        out_byte(0x3C0, (unsigned char)(v & ~0x08u));  /* data;  -> index  */
        (void)in_byte(0x3DA);                          /* nothing pending  */
    }
    step("D  blink OFF   ");

    say(TAG); say("end"); nl();
    {
        unsigned int h = report_to_file("VGAREP.TXT", rep, rep_n);
        say(TAG); say("report file h="); hex(h, 4); nl();
    }
    int10_set_mode(0x03);
    flush_screen();
    return 0;
}
