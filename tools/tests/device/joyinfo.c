/*
 * tools/tests/device/joyinfo.c
 *
 * INT 15h AH=84h (joystick support) — what the system BIOS returns, register
 * by register, on a machine with no game port.  The axis it exists for: the
 * same machine with our SeaBIOS and with the period ROM (`system_bios = real`).
 * DOS Defender reads its stick only through this call and never checks CF, so
 * the raw registers — not just the status — are the BIOS's answer.
 *
 * Inputs are seeded (AL, BX, CX and the DX selector's neighbours) so the dump
 * tells «the BIOS wrote 0» from «the BIOS left the register alone».
 *
 * Output: port 0xE9, one record per line, all hex:
 *   EQ  int11=<ax> bda410=<word>                equipment word (bit 12 = game adapter)
 *   P201 <in before trigger> <in after out 201h>  the port itself
 *   J<dx> al=<seed> ax=<..> bx=<..> cx=<..> dx=<..> cf=<0|1>
 * Ends with "[JOYINFO] end".
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[JOYINFO] "

extern unsigned int j84_ax(unsigned int ax, unsigned int dx);
#pragma aux j84_ax = "push ds" "push es" "push si" "push di" "push bp" \
    "mov bx, 1111h" "mov cx, 2222h" "int 15h" \
    "pop bp" "pop di" "pop si" "pop es" "pop ds" \
    parm [ax] [dx] value [ax] modify [ax bx cx dx];
extern unsigned int j84_bx(unsigned int ax, unsigned int dx);
#pragma aux j84_bx = "push ds" "push es" "push si" "push di" "push bp" \
    "mov bx, 1111h" "mov cx, 2222h" "int 15h" \
    "pop bp" "pop di" "pop si" "pop es" "pop ds" \
    parm [ax] [dx] value [bx] modify [ax bx cx dx];
extern unsigned int j84_cx(unsigned int ax, unsigned int dx);
#pragma aux j84_cx = "push ds" "push es" "push si" "push di" "push bp" \
    "mov bx, 1111h" "mov cx, 2222h" "int 15h" \
    "pop bp" "pop di" "pop si" "pop es" "pop ds" \
    parm [ax] [dx] value [cx] modify [ax bx cx dx];
extern unsigned int j84_dx(unsigned int ax, unsigned int dx);
#pragma aux j84_dx = "push ds" "push es" "push si" "push di" "push bp" \
    "mov bx, 1111h" "mov cx, 2222h" "int 15h" \
    "pop bp" "pop di" "pop si" "pop es" "pop ds" \
    parm [ax] [dx] value [dx] modify [ax bx cx dx];
/* CF after the call: sbb turns it into 0 / FFFF */
extern unsigned int j84_cf(unsigned int ax, unsigned int dx);
#pragma aux j84_cf = "push ds" "push es" "push si" "push di" "push bp" \
    "mov bx, 1111h" "mov cx, 2222h" "int 15h" "sbb ax, ax" \
    "pop bp" "pop di" "pop si" "pop es" "pop ds" \
    parm [ax] [dx] value [ax] modify [ax bx cx dx];

extern unsigned int int11(void);
#pragma aux int11 = "int 11h" value [ax] modify [ax];

static void hexn(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) log_char(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}

static void probe(unsigned int sel, unsigned int al)
{
    unsigned int ax = 0x8400 | al;
    log_str("J"); hexn(sel, 4);
    log_str(" al=");  hexn(al, 2);
    log_str(" ax=");  hexn(j84_ax(ax, sel), 4);
    log_str(" bx=");  hexn(j84_bx(ax, sel), 4);
    log_str(" cx=");  hexn(j84_cx(ax, sel), 4);
    log_str(" dx=");  hexn(j84_dx(ax, sel), 4);
    log_str(" cf=");  log_char(j84_cf(ax, sel) ? '1' : '0');
    log_char('\n');
}

int main(void)
{
    unsigned int __far *bda = MK_FP(0x40, 0x10);
    unsigned char a, b;

    log_str(TAG); log_str("begin\n");

    log_str("EQ int11="); hexn(int11(), 4);
    log_str(" bda410=");  hexn(*bda, 4); log_char('\n');

    a = in_byte(0x201);
    out_byte(0x201, 0);
    b = in_byte(0x201);
    log_str("P201 "); hexn(a, 2); log_char(' '); hexn(b, 2); log_char('\n');

    /* DX=0 buttons, DX=1 axes (the two DOS Defender uses), DX=2 one
     * beyond the defined range; each with two AL seeds. */
    probe(0, 0x00); probe(0, 0x5A);
    probe(1, 0x00); probe(1, 0x5A);
    probe(2, 0x00); probe(2, 0x5A);

    log_str(TAG); log_str("end\n");
    return 0;
}
