/*
 * tools/tests/i8042p.c
 *
 * OS Adapter Layer 2 scenario S51 — i8042 P2 pulse generalization.
 *
 * Covers one reset source:
 *   i8042 `0x64 ← 0xF0..0xFD` pulse bits 3:0=0 → reset
 *
 * The 0xFE row is already ✓L0 (FreeDOS `fdapm coldboot`).  This test
 * exercises the generalised handler for a DIFFERENT command byte
 * (0xF2 = 0b11110010, bit 0 = 0 → pulse P2 bit 0 = CPU INIT) to
 * prove the 0xF0..0xFD branch covers all variants, not just 0xFE.
 *
 * Verification: host log captures `[RESET SRC] i8042 0x64 ← f2
 * (pulse P2 → CPU INIT)` which proves the generalised handler at
 * i8042.c:320-326 routed our 0xF2 write to vm_request_reset.  The
 * subsequent SeaBIOS tryReboot fallback (`CF9 ← 6 → UEFI Warm`) +
 * full POST cycle proves end-to-end reset path.
 *
 * BDA marker pre-/post-detection won't work here: our datasheet-
 * faithful SOFT reset is escalated by SeaBIOS to a 0xCF9 HARD reset
 * which clears DRAM (and the marker).  So the test fires once, halts
 * via BREAK, and relies on host-log inspection for the proof.
 *
 * Filename `i8042p` is 6 chars — FAT 8.3 fit.
 */

#include <i86.h>
#include "test_lib.h"

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[I8042P] "

int main(void)
{
    log_str(TAG); log_str("begin\n");
    log_str(TAG); log_str("triggering pulse 0x64 \xc2\xab 0xF2 (low nibble = 0010, bit 0 pulsed)\n");

    /* 0xF2 = 0b11110010.  Bits 3:0 = 0010 — bit 0 = 0 selects pulse
     * of P2 bit 0 (CPU INIT line).  Same generalised handler as
     * 0xFE which only differs in which OTHER P2 bits get pulsed
     * (irrelevant on PC/AT). */
    out_byte(0x64, 0xF2);

    /* Issue BREAK so the test terminates cleanly before SeaBIOS
     * fallback POST cycle starts re-running us.  The reset_requested
     * flag is checked between VMEXITs, so the BREAK still completes
     * first; the reset is then applied + POST follows in host log. */
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
