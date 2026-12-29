/*
 * tools/tests/device/vbiosreg.c — compare what each axis's VBIOS PROGRAMS.
 *
 * WHY THIS SCENARIO EXISTS, and why no existing one could do its job.
 *
 * Every other video scenario runs with `video_bios = real` in its ini: our axis
 * loads the same GD5446 ROM 86Box uses.  That is deliberate and correct for what
 * they measure — a different VBIOS brings different fonts, palettes and register
 * defaults, and those would show up as CRC differences that say nothing about
 * our device.  Holding the firmware constant isolates the device.
 *
 * The cost is that OUR OWN VBIOS is then never under test.  SeaVGABIOS/clext is
 * what ships and what every real app boots, and no row in the suite has ever
 * executed a line of it.  Two defects sat in its Cirrus mode tables because of
 * that, and both were found by a user looking at a broken screen:
 *
 *   - the 24bpp row offset was the TIGHT pitch (800*3) where the real ROM pads
 *     to a 1024-byte multiple, so the Win3.1 16M driver drew rows 3072 apart
 *     while we scanned them out 2400 apart;
 *   - SR07's upper nibble was set in every SVGA mode table, which on this card
 *     declares "the framebuffer moved to the linear aperture, the 0xA0000 window
 *     is not decoded" — and Windows' stock SVGA256.DRV banks through exactly
 *     that window.
 *
 * Neither was visible while our DEVICE happened to ignore the diverging field.
 * A firmware difference with no consumer produces no wrong pixel, so it waits,
 * silently, until something starts consuming it — and then surfaces as an app
 * regression rather than a failing row.  Both of these did exactly that.
 *
 * So this scenario inverts the constant: its ini omits `video_bios = real`, so
 * OUR axis runs SeaVGABIOS and the oracle runs its real ROM, and what is
 * compared is the REGISTER STATE each firmware lands on for the same mode
 * number.  The frame is deliberately not compared — across two different ROMs
 * the pixels legitimately differ (fonts, default palette) and would be noise —
 * hence `noracle` on every row.  The registers are not noise: they are what the
 * card is told to be, and a driver that asks both machines for mode 0x105 has
 * every right to expect the same card afterwards.
 *
 * Reading a row: the columns are report_regs()'s, in its order —
 *   SR07/SR01/SR06/GR05/GR06/GR09/GR0A/GR0B/CR13/CR14/CR1B/CR17 and hdr=.
 * A `rc=` other than 004F means that axis's ROM does not offer the mode, which
 * is itself a difference worth seeing rather than a silently skipped row.
 * `crtc=` is the whole timing chain and is DIAGNOSTIC, never a verdict — see
 * tools/vga-golden-fields.py's DIAG for why (two firmwares may legitimately
 * pick different refresh rates for the same mode, and measured, these two do).
 *
 * ONE ROW IS EXPECTED TO DIFFER and is left alone deliberately: mode 0x110
 * (640x480x15) reads CR1B=0x22 here against the oracle's 0x02.  Bit 5 is the
 * Cirrus "special blanking" select, which rewrites hblank start/end
 * (86Box gd54xx_recalctimings, vid_cl54xx.c:1862-1876) — a raster-generation
 * detail our device does not model at all.  Matching it would mean splitting
 * ccrtc_640x480x16, which 0x110 and 0x111 share, to chase one bit whose effect
 * we cannot observe, on the one resolution where the real ROM happens to differ
 * (800x600x15 and 1024x768x15 both agree with us).  Left as a known divergence
 * rather than a table special-cased to match a number nobody consumes.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VBIOSREG] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
/* Bit 15 clear = clear display memory, matching how the drivers that these
 * tables serve actually enter the mode. */
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];
/* INT 10h AH=12h BL=30h — select the TEXT SCAN LINE count (AL 0/1/2 = 200/350/
 * 400) for the NEXT mode set.  The one call in this file that is not about VBE,
 * and the reason the legacy rows below exist: it is how a period BIOS asks for
 * 640x350 text, and nothing in this suite has ever issued it. */
extern unsigned char int10_set_scanlines(unsigned char sel);
#pragma aux int10_set_scanlines = "mov ah, 12h" "mov bl, 30h" "int 10h" \
                                  parm [al] value [al] modify [ax bx];

/* 26 rows (21 VBE + 5 legacy) x ~240 chars once the CRTC blob is on them.
 * Overflow here is SILENT (the FILE copy loses rows the log still has) and has
 * cost this suite a run before, so the buffer is sized with room to spare. */
static char rep[16384];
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

/* AFTER the report primitives above: this header uses emit()/hex(), which each
 * scenario defines locally, and Watcom takes an implicit int prototype if it
 * sees the calls first. */
#include "vga_regsch.h"

/* The WHOLE CRTC timing chain, CR00-CR18 plus the Cirrus extensions, as one
 * blob.  report_regs() carries the eleven registers that decide the datapath;
 * this carries the ones that decide the RASTER, and it exists because a mode
 * our VBIOS does not have at all cannot be added by guessing its timings.
 *
 * Mode 0x100 (640x400x8) is exactly that: the real ROM offers it, our clext
 * table has no entry, and authoring one means knowing every value the oracle
 * programs — not deriving them from the 640x480 table and hoping.  This column
 * is how those numbers get read off the oracle instead of invented. */
static void report_crtc(void)
{
    static const unsigned char IDX[] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,
        0x0A,0x0B,0x0C,0x0D,0x0E,0x0F,0x10,0x11,0x12,0x13,
        0x14,0x15,0x16,0x17,0x18,
        0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F,
    };
    unsigned int i;
    for (i = 0; i < sizeof IDX / sizeof IDX[0]; i++) {
        if (i) emit('/');
        out_byte(0x3D4, IDX[i]);
        hex(in_byte(0x3D5), 2);
    }
}

/* The ATTRIBUTE FILE, AR00-AR14, plus MISC.  Neither was reported anywhere in
 * this suite, and the gap cost a whole session: clext's mode set touched the
 * attribute controller exactly twice (attr_mask(0x10, 0x01, on) then index
 * 0x20), so AR10 kept the previous mode's blink bit and AR13 kept the text pan
 * value, and Duke3D's 640x480x8 textures came out speckled while every judged
 * column on this scenario's rows agreed.  MISC was never programmed at all, so
 * an SVGA mode inherited the previous mode's sync polarity and clock select.
 *
 * ★ The shared channel (vga_regsch.h) leaves the attribute controller out ON
 * PURPOSE — reading it toggles a flip-flop that a stray 0x3DA read resets, and
 * idxprobe was bitten by exactly that (an odd toggle left AR13 poisoned).  That
 * reasoning holds where it was written and does not apply here: those scenarios
 * report registers next to a CAPTURED FRAME, and this one has no frame at all
 * (every row is `noracle`).  The read below is also balanced — 3DA to reset the
 * latch, index with PAS=0, data, 3DA, then index 0x20 to put the display back —
 * so it leaves the port exactly as it found it.  Keeping it local rather than
 * promoting it into the shared header keeps that judgement intact. */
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

static void report_attr(void)
{
    unsigned int i;
    for (i = 0; i <= 0x14u; i++) {
        if (i) emit('/');
        hex(attr_r((unsigned char)i), 2);
    }
}

/* The VESA numbers our clext table advertises.  Listed by hand rather than
 * enumerated with 4F00/4F01 on purpose: the mode LIST is itself firmware state,
 * so enumerating would let the two axes compare different sets and call that
 * agreement.  A mode one ROM lacks reports its rc and stays a row. */
static const struct { unsigned int vesa; const char *name; } MODES[] = {
    { 0x100, "640x400x8"    },
    { 0x101, "640x480x8"    },
    { 0x103, "800x600x8"    },
    { 0x105, "1024x768x8"   },
    { 0x107, "1280x1024x8"  },
    { 0x110, "640x480x15"   },
    { 0x111, "640x480x16"   },
    { 0x112, "640x480x24"   },
    { 0x113, "800x600x15"   },
    { 0x114, "800x600x16"   },
    { 0x115, "800x600x24"   },
    { 0x116, "1024x768x15"  },
    { 0x117, "1024x768x16"  },
    { 0x118, "1024x768x24"  },
    { 0x119, "1280x1024x15" },
    { 0x11A, "1280x1024x16" },
    /* The real ROM's list, in full, since 2026-07-29: our tables are now
     * generated from that ROM's own register dump, so a mode it offers and we
     * do not is a hole in the generation rather than a difference of opinion.
     * These five were exactly that — three planar SVGA modes and the two OEM
     * numbers — and no row asked about them. */
    { 0x102, "800x600x4"    },
    { 0x104, "1024x768x4"   },
    { 0x106, "1280x1024x4"  },
    { 0x07B, "1600x1200x8"  },
    { 0x07C, "1152x864x8"   },
};
#define MODES_N (sizeof MODES / sizeof MODES[0])

/* LEGACY (non-VBE) modes — the half of the firmware this scenario never asked
 * about.
 *
 * Every row above is a VESA number, and `int10_set_mode(0x03)` appears only as
 * the reset BETWEEN them, never as a row.  So the whole legacy mode table —
 * what our VBIOS makes the card be for the modes a plain BIOS and every DOS
 * program actually use — had no way to be expressed here, and the gap was
 * found by a user looking at a POST screen instead:
 *
 *   our VBIOS gives mode 3 as 720x400 (9-dot cells, 16-line font) while the
 *   real ROM gives 640x350 (8-dot, 14-line), on ALL THREE cards.  The Award
 *   POST logo is glyph-tiled, so in 9-dot cells the blank 9th column of each
 *   cell slices it into dashes — one guest pixel every nine.
 *
 * The scan-line select is what makes this measurable rather than a matter of
 * opinion: 200/350/400 is a REQUEST, and the right answer is whatever the
 * requester asked for.  Our handle_101230() records it in the BDA and the mode
 * set never reads it back, so all three rows are expected to come out the same
 * on our axis and to differ on the oracle's — which is the whole point of
 * having three rows instead of one.
 *
 * Order-independent by construction: every row issues its own explicit select
 * before the mode set, so no row inherits the previous one's BDA state.  The
 * two graphics modes take 400 for the same reason — determinism, not meaning.
 *
 * ★The `tag` is not decoration.  vga-golden-fields.py keys a row on
 * `^\[TAG\]\s+[A-Z]?[0-9A-F]{1,3}(\s|$)` and anything else is treated as a
 * CONTINUATION of the previous row — silently, exactly the way an unregistered
 * column is absorbed.  A first attempt labelled these `L03+00`; the `+` failed
 * that pattern, all five rows folded into the last VBE row, and the judge
 * reported "0 rows differ" while the axes plainly disagreed.  Three characters,
 * leading letter, hex tail. */
static const struct {
    const char *tag; unsigned char mode, scan; const char *name;
} LMODES[] = {
    { "T20", 0x03, 0x00, "80x25 text sl=200" },
    { "T35", 0x03, 0x01, "80x25 text sl=350" },
    { "T40", 0x03, 0x02, "80x25 text sl=400" },
    { "G12", 0x12, 0x02, "640x480x4"         },
    { "G13", 0x13, 0x02, "320x200x8"         },
};
#define LMODES_N (sizeof LMODES / sizeof LMODES[0])

static void probe(unsigned int i)
{
    unsigned int rc;

    /* Back to text between modes so a mode the ROM refuses cannot leave the
     * previous mode's registers standing in for it. */
    int10_set_mode(0x03);
    rc = vbe_set_mode(MODES[i].vesa);

    say(TAG); hex(MODES[i].vesa, 3); emit(' '); say(MODES[i].name);
    say("  rc="); hex(rc, 4);
    if (rc == 0x004Fu) {
        say(" regs="); report_regs();
        /* MISC is a plain read of 0x3CC — no unlock, deliberately: report_regs
         * reports SR06 as the extension-lock latch, and unlocking here to be
         * safe would overwrite the very thing that column measures. */
        say(" misc="); hex(in_byte(0x3CC), 2);
        say(" attr="); report_attr();
        say(" crtc="); report_crtc();
    }
    /* The screen has no oracle here — see the file header.  The token must be
     * on EVERY row, including the rc!=004F ones, or the judge would hold a row
     * that printed no frame to a frame comparison. */
    say(" noracle");
    nl();
}

/* Same columns as probe(), minus `rc=`: a legacy mode set has no return code,
 * and inventing 004F for it would put a value in a judged column that no axis
 * measured.  Both axes omit it identically, so the row still compares. */
static void probe_legacy(unsigned int i)
{
    unsigned char sup;

    int10_set_mode(0x03);
    sup = int10_set_scanlines(LMODES[i].scan);
    int10_set_mode(LMODES[i].mode);

    say(TAG); say(LMODES[i].tag);
    emit(' '); say(LMODES[i].name);
    /* AL=0x12 back means the call is supported.  Judged, because "we silently
     * ignore the request" and "we tell the caller we cannot do it" are
     * different firmwares and only one of them is a bug we can act on. */
    say("  sl="); hex(sup, 2);
    say(" regs="); report_regs();
    say(" misc="); hex(in_byte(0x3CC), 2);
    say(" attr="); report_attr();
    say(" crtc="); report_crtc();
    say(" noracle");
    nl();
}

int main(void)
{
    unsigned int i;

    say(TAG); say("begin"); nl();
    for (i = 0; i < MODES_N; i++) probe(i);
    for (i = 0; i < LMODES_N; i++) probe_legacy(i);
    say(TAG); say("end"); nl();

    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
