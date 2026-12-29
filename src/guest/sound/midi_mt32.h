#ifndef MIDI_MT32_H
#define MIDI_MT32_H

#include <efi.h>

/*
 * midi_mt32.h — Roland MT-32 / CM-32L on the MIDI cable (Munt, third_party/munt).
 *
 * The other module for layer ③ of the MIDI stack (mpu401.h); one or the other is plugged in,
 * never both (midi_fluid.h is the GM one).
 *
 * ROMs are not ours to ship.  Search order, first folder holding the pair wins; file names do
 * not matter, Munt identifies each file by checksum:
 *   $MT32_ROM_DIR · $META_MOUNT/MIDI/ROMS · tools/86box/roms/sound/<model> (dev box).
 * No ROM = logged, and the cable has nothing on it: the port works and stays silent.
 *
 *   model: 1 = MT-32 old · 2 = MT-32 new · 3 = CM-32L · 4 = CM-32LN (setup_cfg midi_model)
 *
 * Call after audio_init() and mpu401_init().
 */
void midi_mt32_init(UINT8 model);

#endif /* MIDI_MT32_H */
