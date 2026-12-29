/*
 * tools/tests/device/vbregt64.c — vbiosreg, for the S3 Trio64.
 *
 * Same question vbiosreg.c asks about Cirrus, asked about the other card whose
 * VBIOS we now write ourselves: for the same mode number, does OUR firmware
 * land the card in the same state the real ROM does?
 *
 * Read the header of vbiosreg.c for why the question needs a scenario of its
 * own — the short version is that every other video scenario sets
 * `video_bios = real` so that the FIRMWARE is a constant and a CRC difference
 * is the device.  The cost of that is our own VBIOS never running under test,
 * and it has already cost this project two silent Cirrus table defects.  This
 * scenario inverts the constant: its ini omits `video_bios = real`, so our axis
 * runs vgasrc/s3trio64.c and the oracle runs 86c764x1.bin.  Frames are not
 * compared (fonts and default palettes legitimately differ) — every row is
 * `noracle`.
 *
 * WHY A SEPARATE .COM RATHER THAN A CARD SWITCH IN vbiosreg.c.  Almost nothing
 * is shared.  The mode list is different, the extension lock is different
 * (CR38/CR39/SR08 instead of Cirrus's SR06 magic), the hidden-DAC arming
 * sequence that vga_regsch.h ends on is a GD54xx behaviour, and the registers
 * that decide this card's datapath are its extended CRTC file — a set that has
 * no counterpart on the other chip.
 *
 * THE COLUMN THAT MATTERS IS `xcr=`.  It carries exactly the extended CRTC
 * registers our generated mode tables program (tools/gen-s3-modes.py
 * EXT_REGS_TRIO64), so it asks the sharpest possible form of the question: for
 * this mode, is the byte our table writes the byte the real ROM wrote?  The
 * exclusions are that list's exclusions and they are all "not firmware state":
 *   0x2D-0x30  read-only chip identity
 *   0x36,0x37  memory/config strap  -> reported as DIAGNOSTIC `strap=` instead,
 *              because the real ROM overwrites CR36 with its own memory sizing
 *              (2MB) while we answer the strap (4MB), and a divergence that is
 *              on every row by design would drown the column it sits in
 *   0x38,0x39  the locks this file opens itself
 *   0x59,0x5A  linear-FB base = PCI BAR0 mirror.  The two axes' PCI allocators
 *              are free to put the aperture at different addresses, so this is
 *              the ENVIRONMENT, not the firmware
 *   0x6B,0x6C  the same base again (86Box returns CR59/CR5A for them
 *              unconditionally on this chip, vid_s3.c:3580-3597)
 *
 * `xsr=` is the extended SEQUENCER file, SR10-1F, and it exists because that is
 * where this chip's DCLK PLL lives (SR12 = n | r<<5, SR13 = m).  It is the one
 * structural difference between the Trio64 mode tables and the ViRGE's, so it
 * is the one most worth a column.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VBREGT64] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
/* Bit 15 clear = clear display memory, matching how the drivers that these
 * tables serve actually enter the mode. */
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

/* 22 rows x ~470 chars once every blob is on them.  Overflow here is SILENT
 * (the FILE copy loses rows the log still has) and has cost this suite a run
 * before, so the buffer is sized with room to spare. */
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
 * file header for why each hole is a hole. */
static void report_xcrtc(void)
{
    unsigned int i;
    int first = 1;
    for (i = 0x31u; i <= 0x6Fu; i++) {
        if (i >= 0x36 && i <= 0x39)             /* strap + the two locks */
            continue;
        if (i == 0x59 || i == 0x5A)             /* linear-FB base = BAR0 */
            continue;
        if (i == 0x6B || i == 0x6C)             /* the same base, mirrored */
            continue;
        if (i == 0x40 || i == 0x5C)             /* -> art=, oracle artifact */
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

/* The mode numbers our table advertises.  Listed by hand rather than
 * enumerated with 4F00/4F01 on purpose: the mode LIST is itself firmware state,
 * so enumerating would let the two axes compare different sets and call that
 * agreement.  A mode one ROM lacks reports its rc and stays a row. */
static const struct { unsigned int vesa; const char *name; } MODES[] = {
    { 0x100, "640x400x8"    },
    { 0x101, "640x480x8"    },
    { 0x102, "800x600x4"    },
    { 0x103, "800x600x8"    },
    { 0x104, "1024x768x4"   },
    { 0x105, "1024x768x8"   },
    { 0x106, "1280x1024x4"  },
    { 0x107, "1280x1024x8"  },
    { 0x109, "132x25text"   },
    { 0x10A, "132x43text"   },
    { 0x110, "640x480x15"   },
    { 0x111, "640x480x16"   },
    { 0x112, "640x480x32"   },
    { 0x113, "800x600x15"   },
    { 0x114, "800x600x16"   },
    { 0x115, "800x600x32"   },
    { 0x116, "1024x768x15"  },
    { 0x117, "1024x768x16"  },
    { 0x118, "1024x768x32"  },
    { 0x119, "1280x1024x15" },
    { 0x11A, "1280x1024x16" },
    { 0x120, "1600x1200x8"  },
};
#define MODES_N (sizeof MODES / sizeof MODES[0])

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
        /* CR40 and CR5C, reported but NOT judged — `art=` for artifact.
         *
         * These two differ from the oracle on every row and the cause is
         * PROVEN, by a one-line A/B, to be 86Box's and not ours.  At power-on
         * MISC bit0 is 0, i.e. the card's I/O Address Select says MONO, so the
         * VBIOS sends its first CRTC unlock (CR38=0x48 / CR39=0xA5) to
         * 0x3B4/0x3B5.  A real VGA decodes that — the whole point of the bit —
         * and so do we.  86Box does not: it installs its 0x3a0-0x3bf handler
         * only inside the 0x3C2 WRITE path (vid_svga.c:363-367), and at
         * power-on no 0x3C2 write has happened yet, so those two writes fall on
         * the floor and its extended file stays locked through a probe ours
         * answers.  Everything downstream follows, and it lands on exactly
         * these two bits: CR40 bit5 and CR5C bit6.
         *
         * MEASURED: dropping 0x3B0-0x3BF unconditionally on our side — i.e.
         * emulating 86Box's registration gap — makes the real ROM write
         * CR40=0xD1 and CR5C=0x00 on our machine, the oracle's exact values.
         * Restoring correct decoding puts them back to 0xF1/0x40.
         *
         * So matching here would mean copying an emulator bug into a device
         * that is currently right, which is the one thing this verifier must
         * not do (project_vga_overscan_border_gap set the same precedent for
         * `over=`).  Printed, so the day 86Box fixes its registration the
         * numbers are already here; not judged, because a column that always
         * differs stops carrying information. */
        say(" art="); hex(crtc_r(0x40), 2); emit('/'); hex(crtc_r(0x5C), 2);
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
