#ifndef MIDI_SC55_H
#define MIDI_SC55_H

#include <efi.h>

/*
 * midi_sc55.h — Roland Sound Canvas SC-55 on the MIDI cable (Nuked SC-55, third_party/nuked-sc55).
 *
 * Layer ③ of the MIDI stack (mpu401.h), like midi_fluid.h and midi_mt32.h; one is plugged in.
 * A low-level emulation of the module's own MCU and PCM chip, so it runs on its own thread.
 *
 * ROMs are not ours to ship.  Search order, one folder per model under the names the Nuked
 * CLAP plugin's sets use (SC-55-v1.21/sc55_rom1.bin …):
 *   $SC55_ROM_DIR · $META_MOUNT/MIDI/ROMS · tools/sc55-roms (dev box, git-ignored).
 * No ROM = logged, and the cable has nothing on it.
 *
 *   model: 0 = v1.00 · 1 = v1.10 · 2 = v1.20 · 3 = v1.21 · 4 = v2.00 · 5 = mk2 v1.01
 *
 * Call after audio_init() and mpu401_init().
 */
void midi_sc55_init(UINT8 model);

#endif /* MIDI_SC55_H */
