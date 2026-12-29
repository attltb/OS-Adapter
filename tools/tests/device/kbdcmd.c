/*
 * tools/tests/kbdcmd.c
 *
 * OS Adapter Layer 2 scenario S41 — PS/2 keyboard device commands sent
 * through the i8042 controller's data port (0x60).  Covers four
 * commands:
 *
 *   0xED  Set LEDs       — 2-byte (cmd + state byte)
 *   0xF0  Scancode set   — 2-byte (cmd + set number)
 *   0xF3  Typematic rate — 2-byte (cmd + rate/delay byte)
 *   0xF6  Set defaults   — 1-byte (cmd only)
 *
 * The protocol for each is: write byte to 0x60 → keyboard device
 * responds with 0xFA (ACK) → for 2-byte commands, send param, get
 * another 0xFA.  i8042.c queues the ACK in outq and raises IRQ1; we
 * MASK IRQ1 at PIC1 throughout the test and poll status reg (0x64)
 * bit 0 (OBF) instead, then read 0x60 to pop.  Masking avoids the
 * race where the default BIOS INT 9 handler would consume our ACK
 * as if it were a key scancode.
 *
 * No ISR install — simpler than S16 i8042tst.  3-way diff compares
 * ACK bytes per command + final status reg + final IRQ1 mask state.
 *
 * Phase order:
 *   A. Reset 0xFF baseline (sanity, also shared with kbd ID via ✓L0).
 *   B. 0xED — three LED patterns (0x07 all on / 0x00 all off / 0x05).
 *   C. 0xF0 — try Set 2 (default), then Set 1 (XT-compat), Set 3 may
 *      be filtered by some firmware, but ours unconditionally ACKs.
 *   D. 0xF3 — rate byte 0x00 (fastest), 0x7F (slowest), 0x20 (mid).
 *   E. 0xF6 — single-byte default restore.
 *
 * Memory placement-dependent fields: none — we only log ACK bytes
 * and stable status flags.  All fields should be byte-identical
 * across ours / Bochs / native QEMU.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * Port layout (matches QEMU/Bochs/ours and AT spec).
 * =====================================================================
 */

#define KBD_DATA   0x60   /* read: output buffer / write: data byte */
#define KBD_STAT   0x64   /* read: status reg / write: command */

#define KBD_STAT_OBF   0x01   /* output buffer full (data available) */
#define KBD_STAT_IBF   0x02   /* input buffer full (controller busy) */

#define KBD_ACK        0xFA   /* keyboard ACK response */
#define KBD_RESEND     0xFE   /* keyboard NAK / resend request */
#define KBD_BAT_PASS   0xAA   /* Basic Assurance Test pass (post-reset) */

#define PIC1_CMD       0x20
#define PIC1_DATA      0x21

/* IRQ1 = master PIC line 1.  Mask bit during the test so the BIOS
 * INT 9 ISR doesn't see the ACKs we're polling. */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* =====================================================================
 * Helpers
 * =====================================================================
 */

static void pic1_mask_irq(unsigned char irq)
{
    unsigned char mask = in_byte(PIC1_DATA);
    mask |= (unsigned char)(1u << irq);
    out_byte(PIC1_DATA, mask);
}

static void pic1_unmask_irq(unsigned char irq)
{
    unsigned char mask = in_byte(PIC1_DATA);
    mask &= (unsigned char)~(1u << irq);
    out_byte(PIC1_DATA, mask);
}

/* Wait for IBF=0 before writing to data/cmd port (controller idle). */
static int kbd_wait_ibf_clear(void)
{
    unsigned long spin = 0x10000UL;
    while (spin--) {
        if ((in_byte(KBD_STAT) & KBD_STAT_IBF) == 0)
            return 1;
    }
    return 0;
}

/* Drain any stale OBF data the BIOS POST or prior phase may have
 * left in the controller's output queue. */
static void kbd_drain(void)
{
    unsigned long spin = 0x100UL;
    while (spin--) {
        if ((in_byte(KBD_STAT) & KBD_STAT_OBF) == 0) return;
        (void)in_byte(KBD_DATA);
    }
}

/* Send one byte to the keyboard via 0x60, wait for ACK, return it.
 * Returns 0xFF on timeout (impossible as a kbd reply byte under
 * these commands so it doubles as an out-of-band sentinel). */
static unsigned char kbd_send_and_ack(unsigned char b)
{
    unsigned long spin;
    if (!kbd_wait_ibf_clear()) return 0xFF;
    out_byte(KBD_DATA, b);
    spin = 0x100000UL;
    while (spin--) {
        if (in_byte(KBD_STAT) & KBD_STAT_OBF) {
            return in_byte(KBD_DATA);
        }
    }
    return 0xFF;
}

/* Read one byte after waiting for OBF — used post-reset for the BAT
 * pass code (0xAA) that follows the ACK. */
static unsigned char kbd_read_one(void)
{
    unsigned long spin = 0x200000UL;
    while (spin--) {
        if (in_byte(KBD_STAT) & KBD_STAT_OBF) {
            return in_byte(KBD_DATA);
        }
    }
    return 0xFF;
}

/* =====================================================================
 * Reporting
 * =====================================================================
 */

#define TAG "[KBDCMD] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Log ACK byte + PASS/FAIL judgement (PASS iff ACK == 0xFA). */
static void log_ack(const char *key, unsigned char ack)
{
    log_tag(key);
    log_str("ack=");
    log_hex8(ack);
    log_str(" ");
    log_pass(ack == KBD_ACK);
    log_nl();
}

/* =====================================================================
 * Phases
 * =====================================================================
 */

static void phase_a_reset(void)
{
    unsigned char ack, bat;

    /* 0xFF Reset — ACK then BAT-pass byte (0xAA).  Already ✓L0 via
     * POST observation, repeated here to bring the device to a known
     * baseline before the ■구현 commands. */
    ack = kbd_send_and_ack(0xFF);
    log_ack("reset_ack", ack);
    bat = kbd_read_one();
    log_tag("reset_bat"); log_str("byte="); log_hex8(bat);
    log_str(" "); log_pass(bat == KBD_BAT_PASS); log_nl();

    kbd_drain();
}

static void phase_b_leds(void)
{
    unsigned char ack1, ack2;
    static const unsigned char patterns[3] = { 0x07, 0x00, 0x05 };
    int i;

    for (i = 0; i < 3; i++) {
        ack1 = kbd_send_and_ack(0xED);
        log_ack("led_cmd", ack1);
        ack2 = kbd_send_and_ack(patterns[i]);
        log_tag("led_data"); log_str("pat=");
        log_hex8(patterns[i]); log_str(" ack=");
        log_hex8(ack2); log_str(" ");
        log_pass(ack2 == KBD_ACK); log_nl();
        kbd_drain();
    }
}

static void phase_c_scancode_set(void)
{
    unsigned char ack1, ack2;
    static const unsigned char sets[2] = { 0x02, 0x01 };  /* Set 2, Set 1 */
    int i;

    for (i = 0; i < 2; i++) {
        ack1 = kbd_send_and_ack(0xF0);
        log_ack("scset_cmd", ack1);
        ack2 = kbd_send_and_ack(sets[i]);
        log_tag("scset_data"); log_str("set=");
        log_hex8(sets[i]); log_str(" ack=");
        log_hex8(ack2); log_str(" ");
        log_pass(ack2 == KBD_ACK); log_nl();
        kbd_drain();
    }
}

static void phase_d_typematic(void)
{
    unsigned char ack1, ack2;
    /* Rate byte format: bits 0-4 = rate (0=fastest, 31=slowest),
     * bits 5-6 = delay (0=250ms, 1=500ms, 2=750ms, 3=1000ms).
     * Try min (0x00), max (0x7F), and a mid-range (0x20 = 500ms / 30Hz). */
    static const unsigned char rates[3] = { 0x00, 0x7F, 0x20 };
    int i;

    for (i = 0; i < 3; i++) {
        ack1 = kbd_send_and_ack(0xF3);
        log_ack("rate_cmd", ack1);
        ack2 = kbd_send_and_ack(rates[i]);
        log_tag("rate_data"); log_str("byte=");
        log_hex8(rates[i]); log_str(" ack=");
        log_hex8(ack2); log_str(" ");
        log_pass(ack2 == KBD_ACK); log_nl();
        kbd_drain();
    }
}

static void phase_e_default(void)
{
    unsigned char ack;

    ack = kbd_send_and_ack(0xF6);
    log_ack("default_ack", ack);
    kbd_drain();
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    log_str(TAG); log_str("begin\n");

    /* Mask IRQ1 so the BIOS INT 9 handler doesn't snatch our ACKs.
     * Status-poll OBF + read 0x60 is sufficient. */
    pic1_mask_irq(1);

    /* Clear any pre-existing OBF (BIOS POST left some keys behind). */
    kbd_drain();

    phase_a_reset();
    phase_b_leds();
    phase_c_scancode_set();
    phase_d_typematic();
    phase_e_default();

    /* Final status snapshot — should have OBF=0 (queue drained) and
     * SYS=1 (POST-passed flag), matching all axes. */
    log_tag("final_stat"); log_str("byte=");
    log_hex8(in_byte(KBD_STAT)); log_nl();

    pic1_unmask_irq(1);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
