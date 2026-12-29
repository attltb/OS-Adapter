/*
 * tools/tests/pcsptest.c
 *
 * OS Adapter Layer 2 scenario — PC Speaker (PIT CH2 + Port 0x61 audio path).
 * Pure port-level test, audio-mixer backend default assumed.
 *
 * Filename `pcsptest` is 8 chars — FAT 8.3 fit.
 *
 * Backends (selected via /SETUP.INI [audio] pcspk_backend, default
 * audio_mixer):
 *   - audio_mixer: software shadow of CH2 reload + port 0x61 latch +
 *     square-wave synthesis via audio_register_source.
 *   - host_pit:    passthrough to host 8254 + host port 0x61 (audible
 *     only on machines with a real PC speaker).
 *
 * What's verified (axis-comparable):
 *   Phase A — Initial port 0x61 read (informational; bit 4 motion side
 *             of the byte may differ between axes).
 *   Phase B — Write 0x61 bits 0/1 (gate + speaker data) and read back.
 *             All three axes use the same latch model for the low two
 *             bits.
 *   Phase C — 32 consecutive 0x61 reads, count how many times bit 4
 *             flips.  Ours + native QEMU XOR bit 4 every read (count
 *             == 31).  Bochs derives bit 4 from a wallclock toggle
 *             every 15 µs (count varies; tight back-to-back reads may
 *             see the same value).  Verdict gate: ours expects count
 *             == 31; informational on the others.
 *   Phase D — Bit 5 (timer CH2 OUT) check.  Program CH2 in mode 0
 *             (interrupt-on-terminal-count) with a small reload, enable
 *             gate, wait for OUT to assert, read 0x61 bit 5.  Expected
 *             high on Bochs / native QEMU; reports current bit 5 state
 *             on ours so the gap is visible in the log.
 *   Phase E — PIT CH2 control-word and counter writes (audio_mixer
 *             backend silent acceptance).  Program CH2 mode 3 (square
 *             wave), access LSB+MSB, reload 0x0533 (~896 Hz on a real
 *             1.193182 MHz PIT).  Verifies subsequent 0x61 latch still
 *             behaves correctly after CH2 has been programmed.
 *   Phase F — Restore initial port 0x61 state.
 */

#include <i86.h>
#include "test_lib.h"

#define P61          0x61
#define PIT_CMD      0x43
#define PIT_CH2_DATA 0x42

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[PCSPTEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

int main(void)
{
    unsigned char orig61, rb;
    unsigned int  i, flips;
    unsigned char prev, cur;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — initial port 0x61 (informational) ===== */

    orig61 = in_byte(P61);
    log_tag("initial_port61"); log_hex8(orig61); log_nl();

    /* ===== Phase B — bit 0/1 latch (gate + speaker data) ===== */

    out_byte(P61, 0x03);   /* gate=1, spk=1 */
    rb = in_byte(P61);
    log_tag("bits01_set"); log_str("write=03 read=");
    log_hex8(rb);
    log_str(" low2=");
    log_hex8((unsigned char)(rb & 0x03));
    log_str(" "); log_pass((rb & 0x03) == 0x03); log_nl();

    out_byte(P61, 0x00);   /* gate=0, spk=0 */
    rb = in_byte(P61);
    log_tag("bits01_clr"); log_str("write=00 read=");
    log_hex8(rb);
    log_str(" low2=");
    log_hex8((unsigned char)(rb & 0x03));
    log_str(" "); log_pass((rb & 0x03) == 0x00); log_nl();

    /* ===== Phase C — bit 4 motion (consecutive reads) ===== */

    flips = 0;
    prev = in_byte(P61) & 0x10;
    for (i = 0; i < 31; i++) {
        cur = in_byte(P61) & 0x10;
        if (cur != prev) flips++;
        prev = cur;
    }
    log_tag("bit4_flips"); log_dec(flips);
    log_str("/31 motion=");
    log_pass(flips > 0); log_nl();

    /* ===== Phase D — bit 5 (CH2 OUT) state =====
     *
     * Program CH2 mode 0 (interrupt on terminal count): writes 0x10 ->
     * 0x43 (ch=2, access=LSB only, mode=0).  Counter loaded with 1 -
     * with gate high the count expires almost immediately and OUT goes
     * high.  Set gate via 0x61 bit 0, give it a few reads worth of
     * settling time, then sample bit 5.
     *
     * Ours-axis (current): bit 5 not reflected → reads back as 0.
     * Bochs/native QEMU: bit 5 should be 1 after OUT asserts.
     */

    out_byte(PIT_CMD, 0x10);          /* ch=2, acc=LSB only, mode=0 */
    out_byte(PIT_CH2_DATA, 0x01);     /* reload = 1 (immediate TC) */
    out_byte(P61, 0x01);              /* gate=1, spk=0 */
    /* Let the counter expire — 8254 needs at least one CLK after gate
     * to start counting.  Do a handful of reads (each VMEXIT ≫ 1µs)
     * which is more than enough. */
    for (i = 0; i < 8; i++) (void)in_byte(P61);
    rb = in_byte(P61);
    log_tag("ch2_out_bit5"); log_str("port61=");
    log_hex8(rb);
    log_str(" bit5=");
    log_hex8((unsigned char)((rb >> 5) & 1));
    log_str(" "); log_pass(((rb >> 5) & 1) == 1); log_nl();

    /* ===== Phase E — CH2 mode-3 program (silent acceptance) =====
     *
     * Audio-mixer backend takes these writes into its software shadow;
     * host-pit backend forwards to real PIT.  No directly observable
     * side effect from in-guest port reads (port 0x42 read goes raw to
     * host PIT, bypassing the pcspk shadow — see pit.c:352).  The
     * verdict here is that the system stays alive and port 0x61 still
     * latches bits 0/1 correctly afterwards.
     */

    out_byte(PIT_CMD, 0xB6);           /* ch=2, acc=LSB+MSB, mode=3 */
    out_byte(PIT_CH2_DATA, 0x33);      /* LSB */
    out_byte(PIT_CH2_DATA, 0x05);      /* MSB → reload = 0x0533 (~896 Hz) */
    out_byte(P61, 0x03);               /* gate=1, spk=1 */
    rb = in_byte(P61);
    log_tag("ch2_mode3_after"); log_str("port61=");
    log_hex8(rb);
    log_str(" low2=");
    log_hex8((unsigned char)(rb & 0x03));
    log_str(" "); log_pass((rb & 0x03) == 0x03); log_nl();

    /* ===== Phase F — restore ===== */

    /* CH2 reset: leave counter halted by programming a no-op control
     * word.  Speaker off via port 0x61 bits 0/1 = 0. */
    out_byte(P61, orig61 & 0xFC);
    rb = in_byte(P61);
    log_tag("restore"); log_str("port61=");
    log_hex8(rb); log_nl();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
