/*
 * tools/tests/pcsptone.c
 *
 * OS Adapter Layer 2 scenario S31 — PC Speaker audio synthesis check.
 *
 * Filename `pcsptone` is 8 chars — FAT 8.3 fit.
 *
 * Programs PIT CH2 mode 3 (square wave) at ~1000 Hz reload (1193
 * gives 1000.15 Hz on a real 1.193182 MHz PIT), opens the gate +
 * speaker bits, waits ~1 second by polling BDA 0x40:0x6C (BIOS tick,
 * 18.2 Hz), then issues iodebug 0x8AE2 to dump the audio_capture
 * ring as /AUDIO.WAV on the meta partition.
 *
 * The hypervisor's audio_capture.c records the audio_mixer backend's
 * synthesized square wave for the duration of the test.  After halt,
 * the test runner extracts /AUDIO.WAV and feeds it to
 * tools/audio-analyze.py, which asserts the fundamental frequency is
 * within 5% of 1000 Hz and the per-channel RMS is non-trivial.
 *
 * Note: this is an ours-only test for now — the iodebug 0x8AE2
 * hypercall + audio_capture ring are OS Adapter extensions.  Bochs
 * wav-mode + native QEMU wavcapture monitor command are separate
 * follow-up work.
 */

#include <i86.h>
#include "test_lib.h"

#define P61          0x61
#define PIT_CMD      0x43
#define PIT_CH2_DATA 0x42

/* 1193182 / 1193 ≈ 1000.15 Hz square wave. */
#define TONE_RELOAD  1193

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[PCSPTONE] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Spin-wait via in_byte(0x80) POST port reads.  Each read is a
 * VMEXIT (~1 µs on KVM), so ~1_200_000 loops ≈ 1.2 seconds.  Coarse
 * but adequate — audio_capture's BSP-timer tick fills the ring at
 * its own cadence independent of guest wall time. */
static void coarse_spin(unsigned long iters)
{
    unsigned long i;
    for (i = 0; i < iters; i++) (void)in_byte(0x80);
}

int main(void)
{
    log_str(TAG); log_str("begin\n");

    /* Program CH2 mode 3 (square wave), access LSB+MSB, binary. */
    out_byte(PIT_CMD, 0xB6);
    out_byte(PIT_CH2_DATA, (unsigned char)(TONE_RELOAD & 0xFF));
    out_byte(PIT_CH2_DATA, (unsigned char)((TONE_RELOAD >> 8) & 0xFF));

    /* Gate on + speaker on. */
    out_byte(P61, (unsigned char)((in_byte(P61) & 0xFC) | 0x03));

    log_tag("playing_started"); log_str("OK"); log_nl();

    /* Coarse 1.2 s wait — gives audio_capture ring (5 s @ 48 kHz
     * stereo, BSP-tick filled) ~1.1 seconds of real sample data. */
    coarse_spin(1200000UL);

    /* Gate + speaker off (silence the tail). */
    out_byte(P61, (unsigned char)(in_byte(P61) & 0xFC));

    log_tag("playing_stopped"); log_str("OK"); log_nl();

    /* Dump audio_capture ring to /AUDIO.WAV (iodebug 0x8AE2). */
    out_word(0x8A00, 0x8AE2);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
