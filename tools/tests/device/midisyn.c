/*
 * tools/tests/device/midisyn.c
 *
 * Does the MPU-401 port actually make SOUND?  mpu401t proves the port —
 * this proves the module on the other end of it.
 *
 * ★THE OUTPUT OF THIS TEST IS AUDIO, NOT A PASS LINE.  Everything the
 * guest can observe about a MIDI port stays identical whether a
 * synthesiser is attached or not: the status bits, the ACK, the queue.
 * That is not a limitation of the test, it is what a MIDI OUT socket IS —
 * the guest cannot hear.  So the verdict has to be taken off the host's
 * mixer output and measured, which is what tools/audio-spectral.py is for
 * (same channel that proved the SB16 and OPL3 tones).
 *
 * ★PITCH IS THE PROOF, and it is chosen so a wrong answer cannot look
 * right.  Two sustained notes an octave apart — A4 (MIDI 69, 440 Hz) then
 * A5 (MIDI 81, 880 Hz) — with a gap between them.  A synth that ignored
 * the key number, or a mixer that fed back some other source, cannot
 * produce 440 in the first window and 880 in the second.  A single note
 * would have been satisfied by any tone at all.
 *
 * Timing is on the BIOS tick (55 ms), not a spin count — the two axes and
 * the two host speeds must hold the note for the same WALL time or the
 * capture windows do not line up (feedback_reference_timings_assume_the_
 * reference_clock).
 *
 * Build: 8 chars or fewer (`midisyn`) — DOS 8.3.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[MIDISYN] "

#define MPU_BASE 0x0330u
#define MPU_DATA (MPU_BASE)
#define MPU_STAT (MPU_BASE + 1)
#define MPU_CMD  (MPU_BASE + 1)

#define ST_OUT_NOT_READY 0x40
#define ST_IN_NOT_READY  0x80
#define CMD_UART  0x3F
#define CMD_RESET 0xFF
#define MSG_ACK   0xFE

#define BDA_SEG  0x0040u
#define TICK_OFF 0x006Cu
#define PIC1_DATA 0x21

/* Hold each note ~2.5 s (45 ticks) with ~0.8 s (15 ticks) of silence
 * between, so the analyzer has a clean window per note plus a gap that
 * proves note-off actually stops the voice. */
#define TICKS_NOTE   45u
#define TICKS_GAP    15u

/* ★The 86Box axis has no debug console — OUT 0xE9 is a dead port there — so
 * without this file there is no way to tell "the guest never played" from
 * "the guest played and the synth was silent".  Deleted at entry, written
 * at exit, so its presence means
 * THIS run finished (feedback_our_output_seeds_the_oracle_input). */
#define REPORT_PATH "MIDIREP.TXT"
extern void dos_unlink(const char __near *name);
#pragma aux dos_unlink = "mov ah, 41h" "int 21h" parm [dx] modify [ax];

static char g_rep[1024];
static unsigned int g_replen;

static void rep_str(const char *s)
{
    while (*s && g_replen < sizeof(g_rep) - 1) g_rep[g_replen++] = *s++;
}

static int g_pass = 0, g_fail = 0;

static void chk(const char *what, unsigned int got, unsigned int want)
{
    int ok = (got == want);
    log_str(TAG); log_str(what);
    log_str(" got="); log_hex16(got);
    log_str(" want="); log_hex16(want);
    log_str(" "); log_pass(ok); log_nl();
    if (ok) g_pass++; else g_fail++;

    rep_str(what); rep_str(ok ? " PASS\r\n" : " FAIL\r\n");
}

static void note_str(const char *s)
{
    log_str(TAG); log_str(s); log_nl();
    rep_str(s); rep_str("\r\n");
}

static unsigned int bda_get(unsigned int off)
{
    unsigned int __far *p = MK_FP(BDA_SEG, off);
    return *p;
}

/* ★The guard only stops a run whose tick never advances (IRQ0 dead) from
 * hanging; it must never end a wait that a live tick would end.  It was
 * 60000 reads of port 21h — enough only while each read cost an ISA bus
 * cycle (1.3 µs → 78 ms > 55 ms).  With the PIC ports at zero bus time
 * (§pic-nopace, 86Box pic.c) 60000 reads finished well inside a tick, every
 * wait ended on the guard, and the whole score played in ~1.7 s instead of
 * ~10 s (midisyn-check: one window, FAIL).  Now 4M reads: tens to hundreds of
 * ms at today's cost — still bounded if the tick is dead (186 waits). */
static void wait_ticks(unsigned int n)
{
    while (n--) {
        unsigned int t0 = bda_get(TICK_OFF);
        unsigned long guard = 0;
        while (bda_get(TICK_OFF) == t0 && ++guard < 4000000UL)
            (void)in_byte(PIC1_DATA);
    }
}

/* Write one MIDI byte, respecting the output-ready bit the way a real
 * driver does.  ★Bounded: if the port never reports ready this must not
 * hang the run — a hung test reads as "no sound" and sends the next person
 * looking at the synth instead of at the port. */
static void midi_tx(unsigned char b)
{
    unsigned int guard = 0;
    while ((in_byte(MPU_STAT) & ST_OUT_NOT_READY) && ++guard < 20000U)
        ;
    out_byte(MPU_DATA, b);
}

static void midi3(unsigned char a, unsigned char b, unsigned char c)
{
    midi_tx(a); midi_tx(b); midi_tx(c);
}

int main(void)
{
    unsigned int guard;

    dos_unlink(REPORT_PATH);
    log_str(TAG "begin"); log_nl();

    /* ---- open the port the way a game does ------------------------- */
    out_byte(MPU_CMD, CMD_RESET);
    wait_ticks(2);
    /* Drain whatever the reset produced (an ACK, or nothing if the card
     * was already in UART mode). */
    guard = 0;
    while (!(in_byte(MPU_STAT) & ST_IN_NOT_READY) && ++guard < 64)
        (void)in_byte(MPU_DATA);

    out_byte(MPU_CMD, CMD_UART);
    wait_ticks(2);
    chk("uart.ack", in_byte(MPU_DATA), MSG_ACK);
    chk("port.ready", in_byte(MPU_STAT) & ST_OUT_NOT_READY, 0);

    /* ---- set channel 0 up loud and on a sustaining voice ------------ */
    midi3(0xB0, 0x79, 0x00);   /* CC121 reset all controllers */
    midi3(0xB0, 0x07, 0x7F);   /* CC7  channel volume  max */
    midi3(0xB0, 0x0B, 0x7F);   /* CC11 expression      max */
    /* ★Program Change is a TWO-byte message.  Sending a third byte here
     * is not padding — under running status it reads as another Program
     * Change, to program 0 (a decaying piano, which looks exactly like
     * "the synth cannot sustain"). */
    midi_tx(0xC0); midi_tx(0x30);  /* program 48 = String Ensemble 1 —
                                    * bowed, holds for as long as the key
                                    * is down, fundamental-dominant. */
    wait_ticks(2);

    /* ---- A4 = MIDI 69 = 440 Hz -------------------------------------- */
    note_str("noteon A4 (69) — expect 440 Hz");
    midi3(0x90, 69, 100);
    wait_ticks(TICKS_NOTE);
    midi3(0x80, 69, 0);
    note_str("noteoff A4");
    wait_ticks(TICKS_GAP);

    /* ---- A5 = MIDI 81 = 880 Hz -------------------------------------- */
    note_str("noteon A5 (81) — expect 880 Hz");
    midi3(0x90, 81, 100);
    wait_ticks(TICKS_NOTE);
    midi3(0x80, 81, 0);
    note_str("noteoff A5");
    wait_ticks(TICKS_GAP);

    /* ★Running status: the second phrase sends the 0x90 status ONCE and
     * then bare key/velocity pairs, which is how a period sequencer packs
     * a MIDI stream.  A parser that resets running status after a complete
     * message would drop these silently — and "silently" is the problem,
     * so it gets its own audible window. */
    note_str("running-status chord C-E-G — expect 262/330/392 Hz");
    midi_tx(0x90); midi_tx(60); midi_tx(100);   /* C4 */
    midi_tx(64); midi_tx(100);                  /* E4, running status */
    midi_tx(67); midi_tx(100);                  /* G4, running status */
    wait_ticks(TICKS_NOTE);
    midi_tx(0x90); midi_tx(60); midi_tx(0);     /* note-on vel 0 = note off */
    midi_tx(64); midi_tx(0);
    midi_tx(67); midi_tx(0);
    note_str("chord off (note-on velocity 0)");
    wait_ticks(TICKS_GAP);

    log_str(TAG "end pass="); log_dec((unsigned int)g_pass);
    log_str(" fail=");        log_dec((unsigned int)g_fail);
    log_nl();

    rep_str("end\r\n");
    (void)report_to_file(REPORT_PATH, g_rep, g_replen);

    halt_guest();
    return 0;
}
