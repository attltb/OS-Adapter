#ifndef MIDI_FLUID_H
#define MIDI_FLUID_H

#include <efi.h>

/*
 * midi_fluid.h — General MIDI synthesiser module for the MPU-401 port.
 *
 * This is layer ③ of the MIDI stack (mpu401.h): the thing at the other end
 * of the DIN cable.  The port works with or without it; without it the
 * guest's MIDI stream is swallowed in silence, which is what an SB16 with
 * nothing plugged into its MIDI socket actually does.
 *
 * Implementation notes — the two decisions worth knowing before reading
 * midi_fluid.c:
 *   - libfluidsynth is loaded with dlopen, not linked.  Absence is a
 *     supported state, not a build error (same contract as Mesa).
 *   - the SoundFont is data we do not ship in the initramfs; it is found
 *     at runtime (SOUNDFONT, then $META_MOUNT/MIDI/GM.sf3, then the
 *     distro paths).  Absence is again silence, not failure.
 */

/*
 * Try to bring the synth up and plug it into the MIDI wire.
 * `enabled` = FALSE skips it entirely (the negative control).
 *
 * Every failure below is non-fatal and logged with its reason: no library,
 * no SoundFont, no synth.  Call after audio_init() and mpu401_init().
 */
void midi_fluid_init(BOOLEAN enabled);

/* Diagnostic snapshot (racy read):
 *   {library loaded, synth alive, bytes queued, bytes dropped} */
void midi_fluid_debug_snap(UINT32 out[4]);

#endif /* MIDI_FLUID_H */
