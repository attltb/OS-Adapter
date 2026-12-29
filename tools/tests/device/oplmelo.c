/*
 * tools/tests/oplmelo.c — OPL3 scale for the §g-mix check (DESIGN-VIDEO-CAPTURE §5).
 * Filename `oplmelo` = 7 chars, FAT 8.3 fit.
 *
 * opl3tone's pure carrier sine, stepping a C-major scale (C5 … C6, 523–1047 Hz) one note per
 * four BIOS ticks (≈ 220 ms of guest time) for 60 s of guest time.  Under Fast Forward ×N the
 * notes come N× as often on the wall clock while each note's pitch must not move — the
 * speaker's time-stretch keeps the pitch; a plain squeeze would raise it ×N.
 *
 * ours-only — logs through the debug port.
 */

#include <i86.h>
#include "test_lib.h"

#define OPL_INDEX  0x388
#define OPL_DATA   0x389

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[OPLMELO] "

static void opl_w(unsigned char reg, unsigned char val)
{
    unsigned int i;
    out_byte(OPL_INDEX, reg);
    for (i = 0; i < 6; i++) (void)in_byte(OPL_INDEX);
    out_byte(OPL_DATA, val);
    for (i = 0; i < 36; i++) (void)in_byte(OPL_INDEX);
}

/* block 5: f = F-num × 49716 / 32768 */
static const unsigned int fnum[8] = { 345, 387, 434, 460, 517, 580, 651, 690 };

int main(void)
{
    volatile unsigned long __far *bios_ticks = (volatile unsigned long __far *)MK_FP(0x40, 0x6C);
    unsigned long t0, next;
    unsigned int n = 0;

    log_str(TAG); log_str("begin\n");
    opl_w(0x04, 0x80);
    opl_w(0x20, 0x21); opl_w(0x40, 0x3F); opl_w(0x60, 0xF0); opl_w(0x80, 0x00); opl_w(0xE0, 0x00);
    opl_w(0x23, 0x21); opl_w(0x43, 0x00); opl_w(0x63, 0xF0); opl_w(0x83, 0x00); opl_w(0xE3, 0x00);
    opl_w(0xC0, 0x01);

    t0 = next = *bios_ticks;
    while (*bios_ticks - t0 < 1092UL) {               /* 60 s of guest time */
        if (*bios_ticks >= next) {
            unsigned int f = fnum[n & 7];
            opl_w(0xB0, (unsigned char)((5 << 2) | ((f >> 8) & 3)));          /* key off */
            opl_w(0xA0, (unsigned char)(f & 0xFF));
            opl_w(0xB0, (unsigned char)(0x20 | (5 << 2) | ((f >> 8) & 3)));   /* key on */
            if ((n & 7) == 0) { log_str(TAG); log_str("scale\n"); }
            n++;
            next += 4;
        }
    }
    opl_w(0xB0, 0x00);
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
