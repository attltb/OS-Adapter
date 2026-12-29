#ifndef GUEST_OPL3_H
#define GUEST_OPL3_H

#include <efi.h>

/*
 * opl3.h — OPL3 FM synthesis emulation wrapper.
 *
 * Wraps the Nuked OPL3 library (nuked_opl3.c/h) and adds:
 *   - I/O port dispatch (index/data register pairs)
 *   - OPL timer 1/2 emulation (chip detection)
 *   - Rendering interface at 48 kHz stereo for the audio layer
 *
 * I/O port routing is handled by the SB16 module — this module does
 * not register ports directly.  SB16 calls opl3_write()/opl3_read()
 * with the port offset (0-3).
 */

/*
 * OPL3 native sample rate.
 * Nuked OPL3's built-in resampler converts this to the rate passed
 * to OPL3_Reset().
 */
#define OPL3_NATIVE_RATE  49716

/* Initialize OPL3 chip state.
 * output_rate: desired output sample rate (e.g. 48000). */
void opl3_init(UINT32 output_rate);

/*
 * Write to an OPL3 register via I/O port.
 *   port_offset: 0 = Primary Index, 1 = Primary Data,
 *                2 = Secondary Index, 3 = Secondary Data
 */
void opl3_write(UINT8 port_offset, UINT8 val);

/*
 * Read OPL3 status register.
 *   port_offset: 0 = Status (only valid read)
 * Returns status byte (timer flags in bits 7-5).
 */
UINT8 opl3_read(UINT8 port_offset);

/*
 * Render stereo samples at the configured output rate.
 *   buf:    output buffer, interleaved INT16 (L, R, L, R, …)
 *   frames: number of stereo frames to produce
 *
 * LOCK-FREE: drains the guest's queued register writes and synthesizes
 * on the Nuked chip, which is owned exclusively by this consumer side —
 * call WITHOUT the global lock (the whole point: the synthesis used to
 * hold it avg 224 µs / max 13 ms, stalling the guest's port accesses).
 */
void opl3_render(INT16 *buf, UINT32 frames);

/*
 * Per-render OPL timer advance.  Wrapper timer state is guest-visible
 * (status reads / control writes), so this stays under the global lock —
 * sb16_render calls it from its LOCKED section, once per render with the
 * same frame count.
 */
void opl3_timers_tick(UINT32 frames);

/*
 * Render fence for chip-rebuilding serializers (reset, snapshot load):
 * freeze stops the render (zero-fill while frozen) and waits out an
 * in-flight pass; unfreeze resumes.  Internal users discard the write
 * queue between the two.
 */
void opl3_freeze(void);
void opl3_unfreeze(void);

#endif /* GUEST_OPL3_H */
