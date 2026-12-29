/*
 * tools/tests/device/clregs.c
 *
 * Dump the WHOLE Cirrus indexed register space after a BIOS mode set, so the
 * state our SeaVGABIOS/clext leaves behind can be diffed against the state the
 * real CL-GD5446 ROM leaves — register by register, not just the twelve the
 * shared channel carries.
 *
 * WHY.  vbiosreg already compares a mode set across the two firmwares, but its
 * channel (vga_regsch.h, 12 registers + the CRTC timing blob + AR + MISC) was
 * chosen for "what decides the picture".  A driver reads far more than that:
 * the Cirrus scratch/configuration registers (SR08-SR1F, CR20-CR3F) are where
 * an OEM ROM parks board configuration, and a driver that reads one of them and
 * divides by it will fault on a firmware that never wrote it — with every
 * judged column in the suite still agreeing, because nothing draws with it.
 *
 * That is not hypothetical.  Win3.1 + DCI54X6.DRV dies with a divide overflow
 * the moment Media Player opens an .avi on our axis and plays on the oracle;
 * `video_bios = real` alone fixes it, an INT 10h entry/exit probe shows the one
 * DCI-attributable call (AH=12h BL=85h) answering IDENTICALLY on both, and
 * vbiosreg reports zero divergent rows.  So the difference the driver sees is
 * in registers nothing in the suite reads.  This reads them.
 *
 *   tools/prun.sh  start experiments/ini/video/clregs.ini
 *   tools/86run.sh --config experiments/ini/video/clregs.ini --headless
 *
 * Like vbiosreg (and unlike vgacase), this scenario deliberately runs OUR VBIOS
 * on our axis — the firmware is the thing under test, not a constant.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CLREGS] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

static char rep[3072];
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

/* Snapshot buffers — the registers are READ while the mode is up and PRINTED
 * after the return to text, exactly as vbiosreg does it, so the report itself
 * cannot perturb what it reports. */
/* CR is 0x80, not 0x40.  The CL-GD5446 CRTC index is SEVEN bits — the TRM
 * (Nov 1996) documents a video-capture file at CR50-CR5E — and a probe that
 * stops at 0x3F cannot see the half of the space where an index-width bug
 * lives.  It could not have seen ours: we masked the index to six bits, so
 * every capture-file access folded onto CR10-CR1E.  §crtc-index-width. */
static unsigned char sr[0x20], gr[0x20], cr[0x80];
static unsigned char sr06_asfound;

static unsigned char idx_r(unsigned int iport, unsigned char i)
{ out_byte(iport, i); return in_byte((unsigned int)(iport + 1)); }

static void grab(void)
{
    unsigned int i;

    /* SR06 as the firmware left it: the extension lock is itself state, and it
     * has to be read BEFORE unlocking or the answer is always "unlocked". */
    sr06_asfound = idx_r(0x3C4, 0x06);

    /* Unlock the Cirrus extensions the way every Cirrus driver does, so the
     * extended indexes read as themselves rather than as the locked alias. */
    out_byte(0x3C4, 0x06); out_byte(0x3C5, 0x12);

    for (i = 0; i < 0x20; i++) sr[i] = idx_r(0x3C4, (unsigned char)i);
    for (i = 0; i < 0x20; i++) gr[i] = idx_r(0x3CE, (unsigned char)i);
    for (i = 0; i < 0x80; i++) cr[i] = idx_r(0x3D4, (unsigned char)i);
}

static void row(const char *name, unsigned int base, const unsigned char *v)
{
    unsigned int i;
    say(TAG); say(name); hex(base, 2); emit(':');
    for (i = 0; i < 16; i++) { emit(' '); hex(v[base + i], 2); }
    nl();
}

static void probe(unsigned int vesa, unsigned char legacy)
{
    unsigned int rc = 0x004F;

    int10_set_mode(0x03);
    if (vesa) rc = vbe_set_mode(vesa);
    else      int10_set_mode(legacy);
    if (rc == 0x004F) grab();
    int10_set_mode(0x03);

    say(TAG); say("mode=");
    if (vesa) hex(vesa, 4); else { say("__"); hex(legacy, 2); }
    say(" rc="); hex(rc, 4);
    say(" sr06_asfound="); hex(sr06_asfound, 2);
    nl();
    if (rc != 0x004F) return;
    row("SR", 0x00, sr); row("SR", 0x10, sr);
    row("GR", 0x00, gr); row("GR", 0x10, gr);
    row("CR", 0x00, cr); row("CR", 0x10, cr);
    row("CR", 0x20, cr); row("CR", 0x30, cr);
    row("CR", 0x40, cr); row("CR", 0x50, cr);
    row("CR", 0x60, cr); row("CR", 0x70, cr);
}

int main(void)
{
    say(TAG); say("begin"); nl();
    probe(0x0000, 0x03);   /* text — the state the ROM boots into  */
    probe(0x0105, 0x00);   /* 1024x768x8 — what koumei-cirrus runs */
    say(TAG); say("end"); nl();
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
