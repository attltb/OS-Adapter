#ifndef MPU401_H
#define MPU401_H

#include <efi.h>

/*
 * mpu401.h — Roland MPU-401 MIDI interface, the UART-only variant that sits
 * on a Sound Blaster 16.
 *
 * TWO PORTS, and that is the whole chip as far as a UART-mode card goes:
 *
 *   base+0  R: read data (the receive queue)   W: write data (→ MIDI out)
 *   base+1  R: status                          W: command
 *
 * Status bits are ACTIVE-LOW — 0 means "ready", which is why a dead port
 * (0xFF from the unclaimed-port sink) reads as "no data, cannot accept"
 * and a probing driver correctly concludes "no MPU here".  That is also
 * why the presence check is not a register read but a REQUEST: reset
 * (command 0xFF) and see whether an ACK (0xFE) turns up in the receive
 * queue.  Same shape as the COM/LPT layer's detection story — the OS asks
 * the device to *act* (feedback_detection_asks_the_device_to_act).
 *
 * WHAT THIS IS NOT: an intelligent-mode MPU-401.  A real Roland MPU-401
 * carries an 8-track sequencer with its own clock, conductor track and
 * play counters; the SB16's on-card block does not, and neither do we.
 * 86Box models the difference with one flag (`intelligent`): a card
 * created with M_UART accepts exactly two commands, 0x3F (enter UART mode)
 * and 0xFF (reset), and drops every other one on the floor
 * (snd_mpu401.c:389).  We are that card, so the flag is a constant here
 * rather than a field.
 *
 * WHERE THE BYTES GO: to whatever module is plugged into the MIDI wire —
 * see the layer ③ seam below.  With nothing attached the port swallows
 * the stream in silence, which is both faithful (a DIN socket with no
 * cable) and exactly what the oracle does with `midi_device = none`, the
 * configuration tools/86run.sh builds.  A guest that selects "MPU-401 /
 * General MIDI" then gets silence, not a hang: the handshake still works.
 *
 * Reference (primary): tools/86box/src/src/sound/snd_mpu401.c — itself a
 * port of the DOSBox MPU-401.  Third axis with a different lineage:
 * Bochs docs/ref/bochs-master/iodev/sound/sb16.cc (its own MPU implementation).
 */

/* ================================================================== */
/* Layer ③ — the module at the other end of the MIDI cable            */
/* ================================================================== */

/*
 * The MPU-401 is a PORT.  On real hardware the sound comes from a
 * synthesiser module plugged into it, and a port with nothing attached is
 * silent — a working, faithful state, not a gap (see mpu401.c).  This is
 * the seam that module attaches through.
 *
 * ★Ops struct, not an argument list.  The COM/LPT design note
 * (DESIGN-SERIAL-LPT §1.1) records why: 86Box grew `serial_attach_ex_2`
 * to add one callback and `lpt_attach_ex` to nine arguments.  Adding a
 * callback here stays source-compatible.
 *
 * The byte stream handed to `write` is raw MIDI exactly as the guest
 * wrote it — running status, real-time bytes interleaved anywhere,
 * SysEx unterminated if the guest abandons it.  A backend must be a
 * stream parser, not a message parser.
 */
typedef struct {
    /* One MIDI byte, port → module. */
    void (*write)(void *priv, UINT8 b);
    /* The MPU was reset: drop any partial message, silence ringing notes.
     * The module has no other way to learn the host gave up mid-stream. */
    void (*reset)(void *priv);
} midi_dev_ops_t;

/* Plug a module in.  Returns FALSE if one is already attached — a DIN
 * cable goes to exactly one device. */
BOOLEAN midi_attach(const midi_dev_ops_t *ops, void *priv);

/* Is anything on the wire?  For diagnostics and for the UI's "MIDI:
 * <backend>" line; the port itself behaves identically either way. */
BOOLEAN midi_is_attached(void);

/* Address selection, as the SB16 mixer register 0x84 encodes it.
 * 0 = decoded nowhere (the card's "MPU disabled" setting). */
#define MPU401_BASE_DEFAULT 0x0330
#define MPU401_BASE_ALT     0x0300

/* Status register bits.  ACTIVE-LOW: the bit is SET when the condition is
 * NOT satisfied. */
#define MPU401_STAT_OUTPUT_NOT_READY 0x40
#define MPU401_STAT_INPUT_NOT_READY  0x80

/*
 * Bring the MPU-401 block up.  `enabled` = FALSE leaves the chip present
 * in memory but decoded nowhere, which is the SB16's own "MPU-401:
 * Disabled" jumper/softconfig state — not a different machine, just a
 * card with its MIDI port switched off.  Called from sb16_init(); the
 * block lives on the SB16 card and shares its IRQ.
 */
void mpu401_init(BOOLEAN enabled, UINT16 base);

/* Move (or remove, addr = 0) the two-port window.  Driven by SB16 mixer
 * register 0x84 — 86Box snd_sb.c:1289. */
void mpu401_set_addr(UINT16 addr);

/* Where the window is right now; 0 = nowhere.  The SB16 mixer READS 0x84
 * back from this rather than from a stored register byte, exactly as the
 * oracle does (snd_sb.c:1495) — the address is the machine's fact and a
 * second copy of it would rot
 * (feedback_a_copy_of_the_machine_rots_silently). */
UINT16 mpu401_get_addr(void);

/* One byte onto the card's MIDI OUT wire from the SB16 DSP side — SB-MIDI
 * (DSP 0x38, and every 0x22C write in UART mode 0x34-0x37).  The SB16 has one
 * MIDI port; the DSP and the MPU-401 block both drive it. */
void mpu401_sb_midi_out(UINT8 b);

/* Diagnostic snapshot (racy read):
 *   {addr, uart_mode, queue_used, midi bytes written} */
void mpu401_debug_snap(UINT32 out[4]);

#endif /* MPU401_H */
