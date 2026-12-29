/*
 * tools/tests/elcrtest.c
 *
 * OS Adapter Layer 2 scenario S18 — PIC ELCR (Edge/Level Control Register)
 * at I/O ports 0x4D0 (master) / 0x4D1 (slave).  Pure port-level test —
 * no IRQ scaffolding, no ISR, no BDA scratch.
 *
 * Filename `elcrtest` is 8 chars — FAT 8.3 fit.
 *
 * What's verified:
 *   Phase A — Read initial ELCR values (post-POST BIOS state).  Logged
 *             for cross-axis visibility but not gated; BIOS POST + PCI
 *             init (PIRQ→ISA routing) may pre-set bits for level-
 *             triggered PCI lines.
 *   Phase B — Write 0xFF to both ELCRs, read back.  Verify the masks
 *             the PIIX3 datasheet defines:
 *               master: bits 3-7 settable (IRQs 3,4,5,6,7),
 *                       bits 0-2 hardwired edge (IRQ0/1/2 — PIT/kbd/cascade)
 *                       → 0xFF write reads back as 0xF8
 *               slave:  bits 1-4, 6-7 settable (IRQs 9,10,11,12,14,15),
 *                       bits 0/5 hardwired edge (IRQ8 RTC / IRQ13 FPU)
 *                       → 0xFF write reads back as 0xDE
 *   Phase C — Write 0x00 to both, read back as 0x00.
 *   Phase D — Alternating pattern 0xAA — confirms each settable bit
 *             individually round-trips (mask still applied).
 *   Phase E — Restore initial values.
 *
 * 3-way comparability: the verdicts (bit-mask conformance, all-zero
 * readback) are spec-defined and should match across ours / Bochs /
 * native QEMU.  The Phase A initial values may differ — SeaBIOS POST
 * and BIOS-bochs leave the PIC in slightly different configured states
 * depending on which PIRQ→ISA lines get mapped to level.  That row
 * is informational only.
 */

#include <i86.h>
#include "test_lib.h"

#define ELCR_MASTER  0x4D0
#define ELCR_SLAVE   0x4D1

/* PIIX3 datasheet writable masks (see src/guest/pic/pic.c §ELCR). */
#define ELCR_MASTER_MASK  0xF8u
#define ELCR_SLAVE_MASK   0xDEu

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[ELCRTEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

int main(void)
{
    unsigned char orig_master, orig_slave;
    unsigned char rb_master, rb_slave;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — initial values (informational) ===== */

    orig_master = in_byte(ELCR_MASTER);
    orig_slave  = in_byte(ELCR_SLAVE);

    log_tag("initial_master"); log_hex8(orig_master); log_nl();
    log_tag("initial_slave");  log_hex8(orig_slave);  log_nl();

    /* ===== Phase B — write 0xFF, verify mask ===== */

    out_byte(ELCR_MASTER, 0xFF);
    out_byte(ELCR_SLAVE,  0xFF);
    rb_master = in_byte(ELCR_MASTER);
    rb_slave  = in_byte(ELCR_SLAVE);

    log_tag("ones_master"); log_str("write=FF read=");
    log_hex8(rb_master);
    log_str(" expect="); log_hex8((unsigned char)ELCR_MASTER_MASK);
    log_str(" "); log_pass(rb_master == ELCR_MASTER_MASK); log_nl();

    log_tag("ones_slave"); log_str("write=FF read=");
    log_hex8(rb_slave);
    log_str(" expect="); log_hex8((unsigned char)ELCR_SLAVE_MASK);
    log_str(" "); log_pass(rb_slave == ELCR_SLAVE_MASK); log_nl();

    /* ===== Phase C — write 0x00 ===== */

    out_byte(ELCR_MASTER, 0x00);
    out_byte(ELCR_SLAVE,  0x00);
    rb_master = in_byte(ELCR_MASTER);
    rb_slave  = in_byte(ELCR_SLAVE);

    log_tag("zeros_master"); log_str("write=00 read=");
    log_hex8(rb_master);
    log_str(" "); log_pass(rb_master == 0x00); log_nl();

    log_tag("zeros_slave"); log_str("write=00 read=");
    log_hex8(rb_slave);
    log_str(" "); log_pass(rb_slave == 0x00); log_nl();

    /* ===== Phase D — alternating pattern 0xAA =====
     *
     * 0xAA = 1010 1010.  Master mask 0xF8 intersected = 0xA8
     * (bits 3, 5, 7).  Slave mask 0xDE intersected = 0x8A
     * (bits 1, 3, 7).  Verifies each settable bit independently. */

    out_byte(ELCR_MASTER, 0xAA);
    out_byte(ELCR_SLAVE,  0xAA);
    rb_master = in_byte(ELCR_MASTER);
    rb_slave  = in_byte(ELCR_SLAVE);

    log_tag("pattern_master"); log_str("write=AA read=");
    log_hex8(rb_master);
    log_str(" expect="); log_hex8((unsigned char)(0xAA & ELCR_MASTER_MASK));
    log_str(" "); log_pass(rb_master == (0xAA & ELCR_MASTER_MASK)); log_nl();

    log_tag("pattern_slave"); log_str("write=AA read=");
    log_hex8(rb_slave);
    log_str(" expect="); log_hex8((unsigned char)(0xAA & ELCR_SLAVE_MASK));
    log_str(" "); log_pass(rb_slave == (0xAA & ELCR_SLAVE_MASK)); log_nl();

    /* ===== Phase E — restore ===== */

    out_byte(ELCR_MASTER, orig_master);
    out_byte(ELCR_SLAVE,  orig_slave);
    rb_master = in_byte(ELCR_MASTER);
    rb_slave  = in_byte(ELCR_SLAVE);

    log_tag("restore_master"); log_str("write=");
    log_hex8(orig_master); log_str(" read=");
    log_hex8(rb_master); log_str(" "); log_pass(rb_master == orig_master);
    log_nl();

    log_tag("restore_slave"); log_str("write=");
    log_hex8(orig_slave); log_str(" read=");
    log_hex8(rb_slave); log_str(" "); log_pass(rb_slave == orig_slave);
    log_nl();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
