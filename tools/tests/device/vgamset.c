/*
 * tools/tests/device/vgamset.c — replay every recorded mode-set stream.
 *
 * This is the half of the app recordings that does NOT fold into the case
 * catalogue.  A class or a mode says what the card DID; a mode-set stream says
 * how the app got it there, verbatim — including the writes to the card's own
 * extension registers, which is exactly the part no canonical INT 10h call
 * would exercise.  Issuing INT 10h instead would test the BIOS's sequence, not
 * the app's, and mode-set handling is where several of our defects have been.
 *
 * So the split is: vgacase.c verifies drawing and scan-out per (mode, access
 * path); this verifies REACHING a mode, per distinct stream.  Between them the
 * eighteen per-app binaries have nothing left to do — they were replaying the
 * same streams and re-testing the same classes in a different order, 65% and
 * 66% duplicated respectively.
 *
 * Deduplicated: 112 recorded occurrences are 50 distinct streams.  Each carries
 * which recordings issued it, so a failing stream can say whom it affects.
 *
 * What a row asserts is the GEOMETRY the stream produced plus a CRC of the
 * screen.  A stream that lands on different dimensions on the two axes has a
 * mode-programming difference, and that shows up before any pixel is compared.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_stab.h"
#include "vga_rep.h"
#include "vga_dump.h"
#include "vga_hold.h"
#include "vga_rb.h"
#include "vga_pat.h"

/* WHICH CARD'S CATALOGUE THIS RUNS.  Default Cirrus, overridable by a wrapper
 * translation unit (vgamsetv.c) that names another card's cut.
 *
 * A mode-set stream is replayed VERBATIM and carries the recorded card's
 * EXTENSION registers inside it (SR>=07 / GR>=09 / CR>=19), so a stream is only
 * meaningful on the card it came from — the generated headers say so themselves.
 * One catalogue per card is therefore not an option but the only correct shape,
 * and this indirection is what lets the two share this replay body instead of
 * forking it.  Nothing about the Cirrus axis changes: with no override, this is
 * the same include that stood here before.
 *
 * Spelled as an #ifdef rather than `#include SCEN_CATALOG_H`: Watcom's
 * preprocessor does not expand a macro in the include position, and the failure
 * is not a diagnostic about the include — it is a wall of "CAT_APP_N has not
 * been declared" from a header that simply never arrived. */
#ifdef SCEN_CATALOG_S3_VIRGE
#include "cards/s3_virge/scen_catalog.h"
#else
#include "scen_catalog.h"
#endif

#ifndef TAG
#define TAG "[VGAMSET] "
#endif

/* Which steps declare that their screen CRC has no oracle.  Default: none — a
 * card's catalogue opts in from its wrapper, where the measurement that proved
 * it lives.  See the crc print below for what the declaration does. */
#ifndef VGA_MSET_CRC_NORACLE
#define VGA_MSET_CRC_NORACLE(s) 0
#endif

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* 16 KB, not 8.  A row is ~165 characters once it carries regs/hdr/rb/w0/w1,
 * and 50 rows overran the old buffer — the LAST row came out cut in half, in
 * BOTH the report and the frozen golden, and nothing said so.  A verifier whose
 * output can be silently truncated is a verifier that can lose a finding, so
 * the overflow is now reported rather than absorbed. */
static char rep[16384];
static unsigned int rep_n;
static int rep_lost;
static void emit(char c)
{
    log_char(c);
    if (rep_n < sizeof rep - 1) rep[rep_n++] = c;
    else                        rep_lost = 1;
}
static void say(const char *s) { while (*s) emit(*s++); }
static void nl(void) { emit('\n'); }
static void hex(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}
static void dec(unsigned int v)
{
    char b[6]; int n = 0;
    if (!v) { emit('0'); return; }
    while (v) { b[n++] = (char)('0' + v % 10u); v /= 10u; }
    while (n--) emit(b[n]);
}
static void flush_screen(void)
{
    unsigned int i;
    for (i = 0; i < rep_n; i++) { if (rep[i] == '\n') dos_putch('\r'); dos_putch(rep[i]); }
}

/* AFTER the report primitives above: this header uses emit()/hex(), which each
 * scenario defines locally, and Watcom takes an implicit int prototype if it
 * sees the calls first. */
#include "vga_regsch.h"

static int g_ut;

/* The replay body now lives in a header, so vgarendv.c can reach the
 * same device state before it paints.  See vga_mset_replay.h — including the
 * three end-of-stream re-enable writes, each of which was paid for by rows
 * that measured a blanked card instead of the mode they were named after. */
#include "vga_mset_replay.h"

/*
 * The register-state column (`regs=` / `hdr=`) now lives in vga_regsch.h, so the
 * BIOS-mode-set scenarios can report the same thing — see that header for why
 * sharing it matters more than the column itself did.
 *
 * WHY THIS COLUMN EXISTS, kept here because it is this scenario's history.  A
 * stream is a list of writes; it is not a statement about what the card kept.
 * When rows 14/15/16 (the Windows 16M driver at 800x600 and 640x480) came back
 * with matching dims and a differing CRC, there was no way to ask the obvious
 * next question — do the two axes even agree on the register state the picture
 * was drawn from?  Measured example of why a write is not a keep: stream 14
 * writes SR07=0x15 at index 5 and the SR06 unlock only at index 71, so whether
 * that SR07 survives is a property of the card's lock semantics, not of the
 * stream.
 */
/* Eight raw bytes from the guest's aperture, printed rather than hashed. */
static void report_bytes(unsigned int seg, unsigned int off)
{
    unsigned char __far *p = (unsigned char __far *)(((unsigned long)seg << 16) | off);
    unsigned int i;
    for (i = 0; i < 8u; i++) hex(p[i], 2);
}

int main(void)
{
    unsigned int s, b, apps, dims[8];
    unsigned long crc;

    say(TAG); say("begin  streams="); dec(CAT_MSET_N); nl();
    g_ut = ut_arm();

    for (s = 0; s < CAT_MSET_N; s++) {
        /* Start from a known mode every time.  A stream is a sequence of
         * absolute register writes, but it does not write EVERY register, so
         * whatever the previous stream left behind would leak into this one and
         * the row would describe two streams at once. */
        int10_set_mode(0x03);
        replay(CAT_MSET_AT[s].first, CAT_MSET_AT[s].n);

        vga_freeze_blink();
        say(TAG); hex(s, 2);
        say("  writes="); dec(CAT_MSET_AT[s].n);

        apps = 0;
        for (b = 0; b < CAT_APP_N; b++)
            if ((CAT_MSET_AT[s].apps >> b) & 1UL) apps++;
        say("  n="); dec(apps);

        if (!g_ut) { say("  (no unit tester)"); nl(); continue; }

        /* 12 retraces, not 3: a mode set changes the timing chain, so the first
         * frames after one are drawn against a raster that is still settling —
         * vgatrans learned the same thing the expensive way, from rows that
         * differed only in the top band. */
        ut_settle(12);
        if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); continue; }
        say("  "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
        say(" over="); hex(dims[2], 4); say("x"); hex(dims[3], 4);
        crc = 0;
        /* A step may declare that its SCREEN CRC has no oracle, and then the
         * value is not printed at all — `crc=-` matches the judge's
         * `crc=([0-9A-F]+)` nowhere, so the field is ABSENT for that row and
         * cannot be judged, while dims/regs/rb/hdr still are.  Same instrument
         * vgarendv.c uses for `scrc=-` at 15/16bpp, and the same reason it is
         * spelled in the SCENARIO: the decision "is this column meaningful
         * here" belongs next to the state that makes it meaningless, not in the
         * judge.  Narrower than `noracle`, which would also drop dims — and
         * dims is exactly what this axis exists to assert. */
        if (VGA_MSET_CRC_NORACLE(s))               say(" crc=-");
        else if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
        else                                       say("  FAIL crc");
        say(" regs="); report_regs();
        /* The SECOND judging channel, which this scenario never had.  With the
         * register state proven identical across axes on rows 14/15/16 and the
         * pictures still differing, the open question is exactly the one rb was
         * built to answer: are the two axes even looking at the same BYTES?  A
         * stream leaves whatever mode 03 and each axis's VBIOS put in VRAM, and
         * a row that measures unwritten memory measures firmware, not us.
         * Linear addressing: every mode a stream lands in here is packed or
         * text-through-the-A000 window, and the write side is not ours to pick
         * — there is no write side, which is the point. */
        say(" rb="); hex(rb_crc(RB_LINEAR, RB_LEN), 8);
        /* And the BYTES, not just their hash.  A CRC says "different"; it cannot
         * say WHICH VRAM the 0xA0000 window landed on, and that is the whole
         * question once the bank registers are proven identical.  vlayout made
         * the same move for the same reason — two layouts are indistinguishable
         * by CRC.  Both halves of the window: 0xA0000 uses bank 0 and 0xA8000
         * uses bank 1, so printing both separates "wrong bank" from "wrong
         * second-half rule" (single-bank mode defines bank1 = bank0 + 0x8000). */
        say(" w0="); report_bytes(0xA000u, 0x0000u);
        say(" w1="); report_bytes(0xA000u, 0x8000u);
        nl();
        vga_dump_frame(s, dims);
        /* "Show me that step" costs one boot, not a new binary (vga_hold.h).
         * This row is where a held frame is worth most: the report has dims and
         * a CRC but no way to say WHICH render path produced them, and the geom
         * dump only runs against a paused guest. */
        vga_hold_if(s);
    }

    if (rep_lost) { say(TAG); say("REPORT TRUNCATED — grow rep[]"); nl(); }
    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
