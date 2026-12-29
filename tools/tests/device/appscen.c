/*
 * tools/tests/device/appscen.c
 *
 * Generic runner for a trace-derived scenario table.
 *
 *   tools/vgatrace-record.sh pop ...            # record what the app does
 *   tools/vgatrace-gen.py traces/pop.vgtr \     # derive the table
 *       --name=pop > tools/tests/device/scen_pop.h
 *   make build/fixtures/installed-appscen.img   # SCEN_HEADER picks the table
 *
 * ADDING AN APP ADDS NO C CODE.  The table says which VRAM access classes the
 * app used and over which address span; this file knows how to turn one class
 * into device state and paint that span.  That split is the whole point — the
 * scenario set grows by recording, not by someone remembering another feature.
 *
 * It is not a replay.  The recorded write VALUES are gone (folded to per-frame
 * totals) and they are not wanted: both axes run this same binary, so the
 * pattern is ours to choose and only the two CRCs have to agree.  What has to
 * come from the app is the register tuple and where it wrote — and that is
 * exactly what survives in the table.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rb.h"

#ifndef SCEN_HEADER
#define SCEN_HEADER "scen_pop.h"
#endif
#include SCEN_HEADER

#define TAG "[APPSCEN] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

static char rep[3072];
static unsigned int rep_n;
static void emit(char c) { log_char(c); if (rep_n < sizeof rep - 1) rep[rep_n++] = c; }
static void say(const char *s) { while (*s) emit(*s++); }
static void nl(void) { emit('\n'); }
static void hex(unsigned long v, unsigned int d)
{ static const char H[] = "0123456789ABCDEF";
  while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]); }
static void flush_screen(void)
{ unsigned int i; for (i = 0; i < rep_n; i++) {
      if (rep[i] == '\n') dos_putch('\r'); dos_putch(rep[i]); } }

static void seq_w(unsigned char i, unsigned char v)
{ out_byte(0x3C4, i); out_byte(0x3C5, v); }
static unsigned char seq_r(unsigned char i)
{ out_byte(0x3C4, i); return in_byte(0x3C5); }
static void gr_w(unsigned char i, unsigned char v)
{ out_byte(0x3CE, i); out_byte(0x3CF, v); }

static int g_ut;

/* Step mode (appstep.c): hold each scenario until a key arrives, so the screen
 * it produced can actually be looked at.  A CRC line proves two axes differ; it
 * does not prove either one drew something sane. */
#ifdef STEP_MODE
extern unsigned int kb_wait(void);
#pragma aux kb_wait = "xor ax, ax" "int 16h" value [ax] modify [ax];
#define STEP() kb_wait()
#else
#define STEP() ((void)0)
#endif

/* Replay one recorded mode-set stream verbatim.
 *
 * This is why the trace keeps register writes individually: issuing INT 10h
 * would exercise the BIOS's programming order, not the app's, and the app's is
 * where mode-set bugs have actually surfaced.  Index-port writes were folded
 * away in the trace (they are addressing, not events), so each row here is a
 * data write that carries its own index — we re-issue index then data. */
static void replay_modeset(unsigned int si)
{
    unsigned int i, first = SCEN_MODESET_AT[si].first, n = SCEN_MODESET_AT[si].n;

    for (i = 0; i < n; i++) {
        unsigned char port = SCEN_MODESET[first + i].port;
        unsigned char idx  = SCEN_MODESET[first + i].idx;
        unsigned char val  = SCEN_MODESET[first + i].val;

        switch (port) {
        case 0xC5: seq_w(idx, val); break;                    /* sequencer */
        case 0xCF: gr_w(idx, val);  break;                    /* graphics */
        case 0xD5: case 0xB5:
            out_byte(0x3D4, idx); out_byte(0x3D5, val); break;/* CRTC */
        case 0xC0:                                            /* attribute */
            (void)in_byte(0x3DA);
            out_byte(0x3C0, (unsigned char)(idx | 0x20u));
            out_byte(0x3C0, val);
            break;
        case 0xC2: out_byte(0x3C2, val); break;               /* misc output */
        case 0xC6: out_byte(0x3C6, val); break;               /* PEL mask */
        case 0xC8: out_byte(0x3C8, val); break;               /* PEL write idx */
        case 0xC9: out_byte(0x3C9, val); break;               /* PEL data */
        default: break;
        }
    }
}

/* Program the card into one recorded access class.  Every field of the class
 * key maps to exactly one register field — that correspondence is the reason
 * the key was chosen as the unit of coverage in the first place. */
static void apply_class(unsigned int i)
{
    unsigned char s4, g5;

    s4 = (unsigned char)(seq_r(0x04) & ~0x0Cu);
    if (SCEN_CLASS[i].chain4) s4 |= 0x08u;
    if (SCEN_CLASS[i].oe)     s4 |= 0x04u;
    seq_w(0x04, s4);
    seq_w(0x02, SCEN_CLASS[i].mask);

    g5 = (unsigned char)((SCEN_CLASS[i].wm & 3u) |
                         ((SCEN_CLASS[i].shift & 3u) << 5));
    if (SCEN_CLASS[i].rdmode) g5 |= 0x08u;
    if (!SCEN_CLASS[i].oe)    g5 |= 0x10u;      /* odd/even addressing on */
    gr_w(0x05, g5);
    gr_w(0x06, (unsigned char)(((SCEN_CLASS[i].mapmode & 3u) << 2) | 0x01u));
    gr_w(0x00, SCEN_CLASS[i].sr);
    gr_w(0x01, SCEN_CLASS[i].esr);
    gr_w(0x03, (unsigned char)((SCEN_CLASS[i].rot & 7u) |
                               ((SCEN_CLASS[i].rop & 3u) << 3)));
    gr_w(0x08, SCEN_CLASS[i].bm == 0x0F ? 0x3Cu : SCEN_CLASS[i].bm);
}

/* Paint the recorded span with a position-derived pattern.  Bounded so a class
 * that covered the whole aperture does not make the test crawl; the span start
 * is what matters (banking/window), not painting every last byte. */
#define SCEN_MAX_BYTES 16384u

static void paint(unsigned int i)
{
    unsigned long lo = SCEN_CLASS[i].lo, hi = SCEN_CLASS[i].hi;
    unsigned int seg, off, n, j;

    if (lo < 0xA0000UL || lo > 0xBFFFFUL) return;
    seg = (unsigned int)(lo >> 4) & 0xF000u;
    off = (unsigned int)(lo - ((unsigned long)seg << 4));
    n   = (unsigned int)((hi - lo + 1UL) > SCEN_MAX_BYTES
                         ? SCEN_MAX_BYTES : (hi - lo + 1UL));

    for (j = 0; j < n; j++) {
        volatile unsigned char far *p =
            (volatile unsigned char far *)MK_FP(seg, (unsigned int)(off + j));
        if (SCEN_CLASS[i].wm == 1) (void)*p;      /* mode 1 stores latches */
        *p = (unsigned char)((j * 11u + (j >> 5) * 3u + i * 29u) | 1u);
    }
}

/* `rb=` is the guest read-back channel (vga_rb.h): the same bytes fetched back
 * through the addressing they were written with.  A screen CRC alone cannot
 * license a change of internal VRAM layout, because a layout the scanout hides
 * is still visible to the next guest READ — which is precisely what these apps
 * do (latch copies, unchaining a filled mode, save/restore). */
static void report(const char *what, unsigned int idx, unsigned int rbkind)
{
    unsigned long crc = 0;
    unsigned int dims[8];

    say(TAG); say(what); say(" "); hex(idx, 2);
    say("  rb="); hex(rb_crc(rbkind, RB_LEN), 8);
    if (!g_ut) { say("  (no unit tester)"); nl(); return; }
    ut_settle(3);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say("  "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    /* A geometry no real mode has means the programming went in wrong, and the
     * CRC below would just be a hash of the wreckage.  Say so on the line. */
    if ((dims[0] != 320u && dims[0] != 360u && dims[0] != 640u &&
         dims[0] != 720u && dims[0] != 800u && dims[0] != 1024u) ||
        (dims[1] != 200u && dims[1] != 240u && dims[1] != 350u &&
         dims[1] != 400u && dims[1] != 480u && dims[1] != 600u &&
         dims[1] != 768u))
        say("  ODD-GEOM");
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say("  crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");
    nl();
    STEP();
}

int main(void)
{
    unsigned int i;

    say(TAG); say("begin "); say(SCEN_NAME);
    say(" (table recorded on "); say(SCEN_CARD); say(")"); nl();
    /* The card is printed, not asserted: the class and raster scenarios are
     * card-neutral and worth running anywhere.  Only the mode-set replays carry
     * this card's extension registers, so a mismatch here tells the reader
     * which half of the output to trust. */
    g_ut = ut_arm();

    /* Geometry the app reached, printed for the diff. */
    for (i = 0; i < SCEN_MODE_N; i++) {
        say(TAG); say("mode "); hex(i, 2); say("  ");
        hex(SCEN_MODE[i].w, 4); say("x"); hex(SCEN_MODE[i].h, 4);
        say(" flags="); hex(SCEN_MODE[i].flags, 4); nl();
    }

    /* The app's own mode-set streams, re-issued register for register.  The
     * geometry the device settles on is the answer under test: if our mode-set
     * handling reads the stream differently from 86Box, the reported dims (or
     * the CRC of what is on screen after) diverge right here. */
    for (i = 0; i < SCEN_MODESET_N; i++) {
        unsigned int j;
        int10_set_mode(0x03);            /* known start state */
        replay_modeset(i);

        /* Draw AFTER the replay.  Without this the screen holds whatever the
         * previous mode left in VRAM, so the CRC compares garbage that happens
         * to be scanned out — it looked like green stripes and proved nothing.
         * Painting our own bytes makes the question the right one: does this
         * programmed state turn OUR bytes into the same pixels on both axes? */
        seq_w(0x02, 0x0F);
        for (j = 0; j < 16384u; j++)
            *(unsigned char far *)MK_FP(0xA000, j) =
                (unsigned char)((j * 7u + (j >> 6) * 5u + i * 23u) | 1u);

        report("modeset", i, RB_LINEAR);
    }

    /* One scenario per recorded access class. */
    for (i = 0; i < SCEN_CLASS_N; i++) {
        int10_set_mode(SCEN_CLASS[i].chain4 ? 0x13 :
                       (SCEN_CLASS[i].mapmode == 3 ? 0x03 : 0x0D));
        apply_class(i);
        paint(i);
        seq_w(0x02, 0x0F);
        gr_w(0x05, 0x00);
        gr_w(0x08, 0xFF);
        /* Read back the way this class wrote: text classes live at B8000,
         * chain-4 is flat, everything else goes plane by plane. */
        report("class", i,
               SCEN_CLASS[i].lo >= 0xB8000UL ? RB_TEXT :
               (SCEN_CLASS[i].chain4 ? RB_LINEAR : RB_PLANAR));
    }

    /* Registers the app rewrote mid-frame.  Reproduced as "write while the beam
     * is in the visible area", which is the property that separates a raster
     * effect from a vblank page flip. */
    for (i = 0; i < SCEN_RASTER_N; i++) {
        /* The guard has to be a LONG.  int is 16 bits here, so `++guard < 60000u`
         * wrapped at 65535 and the comparison was always true — Watcom said so
         * (W124, "Comparison result always 0") and I nearly shipped a retrace
         * poll with no way out.  A hung poll here would hang the whole run. */
        unsigned long guard = 0;
        int10_set_mode(0x13);
        while (!(in_byte(0x3DA) & 0x08u) && ++guard < 200000UL) ;  /* to vblank */
        guard = 0;
        while ((in_byte(0x3DA) & 0x08u) && ++guard < 200000UL) ;   /* into display */
        switch (SCEN_RASTER[i].file) {
        case 0: seq_w(SCEN_RASTER[i].idx, 0x0F); break;
        case 1: gr_w(SCEN_RASTER[i].idx, 0x00);  break;
        case 2: out_byte(0x3D4, SCEN_RASTER[i].idx); out_byte(0x3D5, 0x28); break;
        default: (void)in_byte(0x3DA);
                 out_byte(0x3C0, (unsigned char)(SCEN_RASTER[i].idx | 0x20u));
                 out_byte(0x3C0, 0x02); break;
        }
        report("raster", i, RB_LINEAR);
    }

    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    flush_screen();
    return 0;
}
