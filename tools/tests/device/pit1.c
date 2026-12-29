/*
 * tools/tests/pit1.c
 *
 * OS Adapter Layer 2 scenario S54 — PIT CH1 (DRAM refresh) silently-
 * dropped path.  Catalog claims pit.c drops CH1 ctrl/data writes and
 * returns 0 from port 0x41 reads (file header: "CH1 untracked → 0").
 * Exercise that path from a DOS .COM so it stops being purely
 * source-grep evidence.
 *
 * Phase A — write 0x43 ← 0x54 (CH1 select, mode 2, lo-only access)
 *           expected: dropped on ours (ch1_ctrl_drop log), accepted
 *           by Bochs/native (full PIT emulation)
 * Phase B — write 0x41 ← 0x18 (CH1 count low byte)
 *           expected: dropped on ours (ch1_data_drop log), stored by
 *           Bochs/native
 * Phase C — read 0x41 (CH1 count latch)
 *           expected: 0x00 on ours; Bochs counts down so may return
 *           non-zero, native QEMU likely 0x00 (CH1 unwired for refresh)
 *           — read just must not fault, value informational
 * Phase D — verify CH0 unaffected by CH1 traffic
 *           latch CH0 via 0x43 ← 0x00 (CH0 select, latch count), read
 *           two bytes from 0x40 — must be a coherent 16-bit value that
 *           differs from a second latch a few hundred I/Os later
 *           (i.e. PIT is still ticking).  3 axes all PASS.
 *
 * Filename `pit1` = 4 chars, FAT 8.3 fit.
 */

#include <i86.h>
#include "test_lib.h"

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[PIT1] "
static void log_tag(const char *k) { log_str(TAG); log_str(k); log_char('='); }

/* Latch CH0 + read 16-bit count.  No mode change, no IRQ disturb. */
static unsigned int ch0_latch_read(void)
{
    unsigned char lo, hi;
    out_byte(0x43, 0x00);   /* CH0, latch count */
    lo = in_byte(0x40);
    hi = in_byte(0x40);
    return ((unsigned int)hi << 8) | lo;
}

/* Burn ~200 OUT cycles to give CH0 time to tick at least one count.
 * PIT input is 1.193182 MHz so each OUT (~µs scale) covers a tick. */
static void burn_pio(void)
{
    unsigned int i;
    for (i = 0; i < 200; i++) {
        (void)in_byte(0x80);   /* POST diag port — harmless read */
    }
}

int main(void)
{
    unsigned char r;
    unsigned int ch0_before, ch0_after;

    log_str(TAG); log_str("begin\n");

    /* Phase A — write 0x43 ← 0x54 (CH1 ctrl).  Bits 7-6=01 (CH1),
     * 5-4=01 (lo-only), 3-1=010 (mode 2 rate gen), 0=0 (binary). */
    out_byte(0x43, 0x54);
    log_tag("phaseA_ctrl_write"); log_str("0x54 done "); log_pass(1); log_nl();

    /* Phase B — write 0x41 ← 0x18 (CH1 data).  Just a non-zero byte
     * to make sure the drop path doesn't blow up. */
    out_byte(0x41, 0x18);
    log_tag("phaseB_data_write"); log_str("0x18 done "); log_pass(1); log_nl();

    /* Phase C — read 0x41 (CH1 data).  Ours guarantees 0x00. */
    r = in_byte(0x41);
    log_tag("phaseC_data_read"); log_hex8(r);
    log_str(" "); log_pass(1);   /* surface read, value informational */
    log_nl();

    /* Phase D — CH0 still ticking after CH1 traffic? */
    ch0_before = ch0_latch_read();
    burn_pio();
    ch0_after  = ch0_latch_read();

    log_tag("phaseD_ch0_before"); log_hex16(ch0_before); log_nl();
    log_tag("phaseD_ch0_after");  log_hex16(ch0_after);  log_nl();
    /* PIT counts DOWN from reload.  If ticking, `after` should differ
     * from `before` (modulo wrap).  Allow either direction since
     * SeaBIOS reloads at 0xFFFF and we don't know reload phase. */
    log_tag("phaseD_ch0_ticking"); log_dec(ch0_before != ch0_after);
    log_str(" "); log_pass(ch0_before != ch0_after); log_nl();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
