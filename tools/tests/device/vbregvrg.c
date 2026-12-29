/*
 * tools/tests/device/vbregvrg.c — vbiosreg, for the S3 ViRGE/DX.
 *
 * Same question vbiosreg.c asks about Cirrus and vbregt64.c asks about the
 * Trio64, asked about the third card whose VBIOS we write ourselves: for the
 * same mode number, does OUR firmware land the card in the same state the real
 * ROM does?
 *
 * Read the header of vbiosreg.c for why the question needs a scenario of its
 * own.  The short version: every other video scenario sets `video_bios = real`
 * so the FIRMWARE is a constant and a difference is the device.  The cost is
 * that our own VBIOS never runs under test, and that hole has already cost this
 * project two silent Cirrus table defects.  This scenario inverts the constant
 * — its ini omits `video_bios = real`, so our axis runs vgasrc/s3virge.c and the
 * oracle runs 86c375_1.bin.  Frames are not compared (fonts and default
 * palettes legitimately differ); every row is `noracle`.
 *
 * WHY A SEPARATE .COM RATHER THAN A CARD SWITCH.  Same reason vbregt64.c is
 * separate from vbiosreg.c: the mode LIST is different (this chip advertises 25
 * VESA modes, three more than the Trio64 — 0x10D/0x10E/0x10F, the 320x200
 * hicolour trio), and a list is firmware state, so it is written down here
 * rather than enumerated (enumerating would let the two axes compare different
 * sets and call that agreement).
 *
 * ★AND IT PROBES WHAT THE LIST DOES NOT ADVERTISE.  Six modes in our table have
 * no advertised VESA number at all — they exist only as native INT10 numbers
 * (0x4E, 0x52, 0x56-0x59) with the OEM VESA numbers S3 gave them.  Enumerating
 * 4F00 would miss every one, and that is not hypothetical: the Trio64's
 * 1152x864 broke while its whole verification axis stayed green, because the
 * driver enters it through native 0x4E and the axis only ever asked the
 * advertised list (feedback_advertised_list_is_not_the_supported_set).  Here
 * they are rows, entered the way a driver enters them — INT10 AH=00 with the
 * native number.
 *
 * THE COLUMN THAT MATTERS IS `xcr=`.  It carries exactly the extended CRTC
 * registers our generated mode tables program (tools/gen-s3-modes.py EXT_REGS),
 * so it asks the sharpest form of the question: for this mode, is the byte our
 * table writes the byte the real ROM wrote?  The exclusions are that list's
 * exclusions and they are all "not firmware state":
 *   0x2D-0x30  read-only chip identity
 *   0x36,0x37  memory/config strap  -> reported as DIAGNOSTIC `strap=` instead
 *   0x38,0x39  the locks this file opens itself
 *   0x59,0x5A  linear-FB base = PCI BAR0 mirror.  The two axes' PCI allocators
 *              are free to put the aperture at different addresses, so this is
 *              the ENVIRONMENT, not the firmware
 * Unlike the Trio64 this card does NOT exclude CR6B/CR6C: that mirror-of-CR59
 * behaviour is the Trio64's (86Box vid_s3.c:3580-3597), and on the ViRGE those
 * two are their own registers — so they stay judged until measurement says
 * otherwise.
 *
 * CR40 and CR5C are judged here too, and that is a DELIBERATE difference from
 * vbregt64.c, which moved them to a diagnostic `art=` column.  There the two
 * diverged on every row and the cause was proven to be 86Box's (its 0x3a0-0x3bf
 * handler is registered only inside the 0x3C2 write path, so the real ROM's
 * power-on unlock through 0x3B4/0x3B5 falls on the floor — UPSTREAM-DEFECTS
 * §1.5).  The MECHANISM is card-independent, but the two bits it landed on were
 * Trio64 values, and on this chip CR5C is a different register (general output
 * port, mask 0xa0 + i2c).  So: measure first.  If these two diverge on every
 * row and only these two, the same analysis applies and they move to `art=` —
 * with the A/B that proves it, not by inheritance.
 *
 * `xsr=` is the extended SEQUENCER file, SR10-1F, where the DCLK PLL lives
 * (SR12 = n | r<<5, SR13 = m).  It is a column on this card as of 2026-08-01:
 * the ViRGE mode tables carried SR00-04 only, because the dump they were
 * generated from read 0x00 across SR10-1F — a zero that was OUR device dropping
 * those writes at dump time, not the ROM declining to program them.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VBREGVRG] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
/* Bit 15 clear = clear display memory, matching how the drivers that these
 * tables serve actually enter the mode. */
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

/* 31 rows x ~480 chars once every blob is on them.  Overflow here is SILENT
 * (the FILE copy loses rows the log still has) and has cost this suite a run
 * before, so the buffer is sized with room to spare — and this card has nine
 * more rows than the Trio64's, which is what made 16384 too small. */
static char rep[24576];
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

/* ---- register access ---- */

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
static unsigned char seq_r(unsigned char idx)
{
    out_byte(0x3C4, idx);
    return in_byte(0x3C5);
}
static void seq_w(unsigned char idx, unsigned char val)
{
    out_byte(0x3C4, idx);
    out_byte(0x3C5, val);
}
static unsigned char gr_r(unsigned char idx)
{
    out_byte(0x3CE, idx);
    return in_byte(0x3CF);
}

/* Balanced attribute read: 3DA to reset the flip-flop, index with PAS=0, data,
 * 3DA, then index 0x20 to put the display back.  Left out of the shared channel
 * (vga_regsch.h) because a scenario that captures a FRAME must not touch that
 * flip-flop; this one has no frame at all. */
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

/* CR38 (CR2D-3F), CR39 (CR40-6F), SR08 (SR09-1C).  Either firmware may have
 * left the file locked, and a locked read answers 0xFF for the whole extended
 * range — which would compare EQUAL on both axes and assert nothing. */
static void s3_unlock(void)
{
    crtc_w(0x38, 0x48);
    crtc_w(0x39, 0xA5);
    seq_w(0x08, 0x06);
}

/* ---- report columns ---- */

/* The datapath registers, the ones that decide how a byte of VRAM becomes a
 * pixel.  Highest authority in the judge's field order, so they are their own
 * short column rather than being read out of the blobs below. */
static void report_regs(void)
{
    static const unsigned char SR[] = { 0x01, 0x04 };
    static const unsigned char GR[] = { 0x05, 0x06 };
    static const unsigned char CR[] = { 0x13, 0x14, 0x17,
                                        0x31, 0x3A, 0x51, 0x67 };
    unsigned int i;
    for (i = 0; i < sizeof SR / sizeof SR[0]; i++) {
        if (i) emit('/');
        hex(seq_r(SR[i]), 2);
    }
    for (i = 0; i < sizeof GR / sizeof GR[0]; i++) {
        emit('/'); hex(gr_r(GR[i]), 2);
    }
    for (i = 0; i < sizeof CR / sizeof CR[0]; i++) {
        emit('/'); hex(crtc_r(CR[i]), 2);
    }
}

static void report_crtc(void)
{
    unsigned int i;
    for (i = 0; i <= 0x18u; i++) {
        if (i) emit('/');
        hex(crtc_r((unsigned char)i), 2);
    }
}

/* The extended CRTC file, exactly the set the mode tables program.  See the
 * file header for why each hole is a hole — and for why this card has two
 * fewer holes than the Trio64. */
static void report_xcrtc(void)
{
    unsigned int i;
    int first = 1;
    for (i = 0x31u; i <= 0x6Fu; i++) {
        if (i >= 0x36 && i <= 0x39)             /* strap + the two locks */
            continue;
        if (i == 0x59 || i == 0x5A)             /* linear-FB base = BAR0 */
            continue;
        if (!first) emit('/');
        first = 0;
        hex(crtc_r((unsigned char)i), 2);
    }
}

static void report_xseq(void)
{
    unsigned int i;
    for (i = 0x10u; i <= 0x1Fu; i++) {
        if (i > 0x10u) emit('/');
        hex(seq_r((unsigned char)i), 2);
    }
}

/* The mode numbers our table carries.  Listed by hand rather than enumerated
 * with 4F00/4F01 on purpose: the mode LIST is itself firmware state, so
 * enumerating would let the two axes compare different sets and call that
 * agreement.  A mode one ROM lacks reports its rc and stays a row.
 *
 * kind 0 = VBE 4F02 with the VESA number.
 * kind 1 = INT10 AH=00 with the NATIVE number — the six modes no 4F00 list
 *          mentions, entered the way the driver that uses them enters them.
 *          Their OEM VESA numbers are in the comment for cross-reference with
 *          third_party/seabios/vgasrc/s3virgemodes.inc. */
static const struct { unsigned char kind; unsigned int num; const char *name; } MODES[] = {
    { 0, 0x100, "640x400x8"     },
    { 0, 0x101, "640x480x8"     },
    { 0, 0x102, "800x600x4"     },
    { 0, 0x103, "800x600x8"     },
    { 0, 0x104, "1024x768x4"    },
    { 0, 0x105, "1024x768x8"    },
    { 0, 0x106, "1280x1024x4"   },
    { 0, 0x107, "1280x1024x8"   },
    { 0, 0x109, "132x25text"    },
    { 0, 0x10A, "132x43text"    },
    { 0, 0x10D, "320x200x15"    },
    { 0, 0x10E, "320x200x16"    },
    { 0, 0x10F, "320x200x32"    },
    { 0, 0x110, "640x480x15"    },
    { 0, 0x111, "640x480x16"    },
    { 0, 0x112, "640x480x32"    },
    { 0, 0x113, "800x600x15"    },
    { 0, 0x114, "800x600x16"    },
    { 0, 0x115, "800x600x32"    },
    { 0, 0x116, "1024x768x15"   },
    { 0, 0x117, "1024x768x16"   },
    { 0, 0x118, "1024x768x32"   },
    { 0, 0x119, "1280x1024x15"  },
    { 0, 0x11A, "1280x1024x16"  },
    { 0, 0x120, "1600x1200x8"   },
    { 1, 0x4E,  "n1152x864x8"   },   /* OEM VESA 0x207 */
    { 1, 0x52,  "n640x400x32"   },   /* OEM VESA 0x213 */
    { 1, 0x56,  "n512x384x8"    },   /* OEM VESA 0x215 */
    { 1, 0x57,  "n512x384x15"   },   /* OEM VESA 0x216 */
    { 1, 0x58,  "n512x384x16"   },   /* OEM VESA 0x217 */
    { 1, 0x59,  "n512x384x32"   },   /* OEM VESA 0x218 */
};
#define MODES_N (sizeof MODES / sizeof MODES[0])

static void probe(unsigned int i)
{
    unsigned int rc;

    /* Back to text between modes so a mode the ROM refuses cannot leave the
     * previous mode's registers standing in for it. */
    int10_set_mode(0x03);

    if (MODES[i].kind == 0) {
        rc = vbe_set_mode(MODES[i].num);
    } else {
        /* INT10 AH=00 returns nothing, so there is no rc to report and no way
         * to tell "set it" from "ignored it" at the call.  The registers are
         * the answer: a number the ROM does not know leaves mode 3 standing,
         * and mode 3's register file is unmistakable in every column below.
         * 004F is written so the row shape matches the VBE rows. */
        int10_set_mode((unsigned char)MODES[i].num);
        rc = 0x004Fu;
    }

    say(TAG); hex(MODES[i].num, 3); emit(' '); say(MODES[i].name);
    say("  rc="); hex(rc, 4);
    if (rc == 0x004Fu) {
        s3_unlock();
        say(" regs="); report_regs();
        say(" misc="); hex(in_byte(0x3CC), 2);
        say(" attr="); {
            unsigned int j;
            for (j = 0; j <= 0x14u; j++) {
                if (j) emit('/');
                hex(attr_r((unsigned char)j), 2);
            }
        }
        say(" crtc="); report_crtc();
        say(" xcr="); report_xcrtc();
        say(" xsr="); report_xseq();
        say(" strap="); hex(crtc_r(0x36), 2); emit('/'); hex(crtc_r(0x37), 2);
    }
    /* The screen has no oracle here — see the file header.  The token must be
     * on EVERY row, including the rc!=004F ones, or the judge would hold a row
     * that printed no frame to a frame comparison. */
    say(" noracle");
    nl();
}

int main(void)
{
    unsigned int i;

    say(TAG); say("begin"); nl();
    for (i = 0; i < MODES_N; i++) probe(i);
    say(TAG); say("end"); nl();

    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
