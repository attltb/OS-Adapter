/*
 * tools/tests/planar12.c
 *
 * Minimal diagnostic for S39 planar mode hang.  Calls INT 10h AH=00h
 * AL=0x12 (640x480x16 planar) and reports progress at each step.
 * Used to isolate whether the hang seen in the original S39 4-phase
 * design is in:
 *
 *   (a) SeaVGABIOS vga_set_mode itself (visible: "before" prints,
 *       "after" does not — both ours and native hang the same way)
 *   (b) our device-emul side specifically (ours hangs but native
 *       reaches "after")
 *   (c) Mode 13h → Mode 12h transition (this test starts in mode 3,
 *       not 13h — if it PASSes, the 13h→12h sequence is what hangs)
 */

#include <i86.h>
#include "test_lib.h"

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = \
    "mov ah, 00h"             \
    "int 10h"                 \
    parm [al]                 \
    modify [ax];

int main(void)
{
    log_str("[PLANAR12] begin\n");

    log_str("[PLANAR12] before-int10-mode12\n");
    int10_set_mode(0x12);
    log_str("[PLANAR12] after-int10-mode12\n");

    log_str("[PLANAR12] before-int10-mode3\n");
    int10_set_mode(0x03);
    log_str("[PLANAR12] after-int10-mode3\n");

    log_str("[PLANAR12] end\n");
    halt_guest();
    return 0;
}
