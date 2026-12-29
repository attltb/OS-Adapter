/*
 * tools/tests/device/clextbio.c
 *
 * Ask the VBIOS the Cirrus INT 10h AH=12h extension questions and print the
 * raw answers, so our SeaVGABIOS/clext can be diffed against the real
 * CL-GD5446 ROM function by function.
 *
 * WHY THIS EXISTS.  Windows 3.1 + DCI54X6.DRV (the Cirrus DCI provider) dies
 * with a divide overflow the instant Media Player opens an .avi on our axis,
 * and plays on the oracle.  Bisecting the environment put the fault squarely
 * on the FIRMWARE: the same guest, the same device model, `video_bios = real`
 * -> plays; our VBIOS -> #DE.  An INT 10h entry/exit probe in vgabios.c then
 * showed exactly ONE call between the launch keystroke and the fault:
 *
 *     ax=1200 bx=0785   ->   ax=1240   (AH=12h BL=85h, "get memory size")
 *
 * So the divisor comes out of the AH=12h surface.  A screenshot of a Windows
 * error box cannot say which answer is wrong; this can — it is the same
 * question asked of both firmwares with everything else held constant.
 *
 * Read it with the vbiosreg contract, NOT the vgacase one: this scenario must
 * run our OWN VBIOS on our axis (that is the thing under test) and the real
 * ROM on the oracle.  experiments/ini/video/clextbio.ini therefore has no
 * `video_bios = real` line.
 *
 *   tools/prun.sh  start experiments/ini/video/clextbio.ini
 *   tools/86run.sh --config experiments/ini/video/clextbio.ini --headless
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CLEXTBIO] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

/* AH=12h with a caller-supplied BX, read back one register at a time.  Watcom
 * pragma-aux returns a single value, and these are pure queries, so asking the
 * same question four times is cheaper than an asm thunk with an out-struct.
 *
 * ★DS/ES/SI/DI are pushed around the INT.  BL=A0h returns a far callback and
 * hands back DS:SI and ES:DI clobbered (our clext_1012a0 sets all four to
 * 0xFFFF, and the real ROM has the same contract).  In a tiny-model .COM, DS
 * IS the data segment — the first version of this probe lost it there and
 * every line after BL=A0h was rendered from garbage memory.  */
extern unsigned int cl12_ax(unsigned int bx);
#pragma aux cl12_ax = "push ds" "push es" "push si" "push di" \
    "mov ax, 1200h" "int 10h" "pop di" "pop si" "pop es" "pop ds" \
    parm [bx] value [ax] modify [ax bx cx dx];
extern unsigned int cl12_bx(unsigned int bx);
#pragma aux cl12_bx = "push ds" "push es" "push si" "push di" \
    "mov ax, 1200h" "int 10h" "pop di" "pop si" "pop es" "pop ds" \
    parm [bx] value [bx] modify [ax bx cx dx];
extern unsigned int cl12_cx(unsigned int bx);
#pragma aux cl12_cx = "push ds" "push es" "push si" "push di" \
    "mov ax, 1200h" "int 10h" "pop di" "pop si" "pop es" "pop ds" \
    parm [bx] value [cx] modify [ax bx cx dx];
extern unsigned int cl12_dx(unsigned int bx);
#pragma aux cl12_dx = "push ds" "push es" "push si" "push di" \
    "mov ax, 1200h" "int 10h" "pop di" "pop si" "pop es" "pop ds" \
    parm [bx] value [dx] modify [ax bx cx dx];

extern unsigned int vbe_get_info(unsigned int es_seg, unsigned int di_off);
#pragma aux vbe_get_info = "push ds" "mov ax, 4F00h" "int 10h" "pop ds" \
    parm [es] [di] value [ax] modify [ax];

extern unsigned int vbe_get_mode_info(unsigned int mode, unsigned int es_seg,
                                      unsigned int di_off);
#pragma aux vbe_get_mode_info = "push ds" "mov ax, 4F01h" "int 10h" "pop ds" \
    parm [cx] [es] [di] value [ax] modify [ax];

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

/* Every BL our clext_1012() answers, asked with both BH values seen in the
 * field: BH=00 (the plain form) and BH=07 (what DCI54X6.DRV actually sends). */
static const unsigned char BL[] = {
    0x80, 0x81, 0x82, 0x85, 0x9A, 0xA0, 0xA1, 0xA2, 0xAE
};
#define BL_N (sizeof BL / sizeof BL[0])

static unsigned char vbeinfo[512];
static unsigned char modeinfo[256];

static unsigned int rd16(const unsigned char *p, unsigned int o)
{ return (unsigned int)p[o] | ((unsigned int)p[o + 1] << 8); }
static unsigned long rd32(const unsigned char *p, unsigned int o)
{ return (unsigned long)rd16(p, o) | ((unsigned long)rd16(p, o + 2) << 16); }

int main(void)
{
    unsigned int i, bh, bx, rc;

    say(TAG); say("begin"); nl();

    for (bh = 0; bh <= 7; bh += 7) {
        for (i = 0; i < BL_N; i++) {
            bx = (bh << 8) | BL[i];
            say(TAG); say("12 bx="); hex(bx, 4);
            /* printed BEFORE the call: if a firmware hangs on one of these,
             * the last line on screen names the question that did it. */
            say(" -> ax=");  hex(cl12_ax(bx), 4);
            say(" bx=");     hex(cl12_bx(bx), 4);
            say(" cx=");     hex(cl12_cx(bx), 4);
            say(" dx=");     hex(cl12_dx(bx), 4);
            nl();
        }
    }

    /* VBE side of "how much memory is there", for cross-checking the units. */
    rc = vbe_get_info(read_ds(), (unsigned int)(void __near *)vbeinfo);
    say(TAG); say("4F00 rc="); hex(rc, 4);
    if (rc == 0x004F) {
        say(" ver=");    hex(rd16(vbeinfo, 4), 4);
        say(" mem64k="); hex(rd16(vbeinfo, 18), 4);
    }
    nl();

    /* 1024x768x8 is the mode koumei-cirrus runs; 640x480x8 is the other
     * master.  Stride/bpp/LFB are the classic DCI divisors. */
    for (i = 0; i < 2; i++) {
        unsigned int mode = i ? 0x0105 : 0x0101;
        rc = vbe_get_mode_info(mode, read_ds(),
                               (unsigned int)(void __near *)modeinfo);
        say(TAG); say("4F01 "); hex(mode, 4); say(" rc="); hex(rc, 4);
        if (rc == 0x004F) {
            say(" pitch="); hex(rd16(modeinfo, 16), 4);
            say(" x=");     hex(rd16(modeinfo, 18), 4);
            say(" y=");     hex(rd16(modeinfo, 20), 4);
            say(" bpp=");   hex(modeinfo[25], 2);
            say(" banks="); hex(modeinfo[26], 2);
            say(" bsize="); hex(modeinfo[28], 2);
            say(" pages="); hex(modeinfo[29], 2);
            say(" lfb=");   hex(rd32(modeinfo, 40), 8);
        }
        nl();
    }

    say(TAG); say("end"); nl();
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
