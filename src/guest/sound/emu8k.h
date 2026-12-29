#ifndef EMU8K_H
#define EMU8K_H

#include <efi.h>

/*
 * emu8k.h — the EMU8000 of a Sound Blaster AWE32 / AWE64.
 *
 * base: 0x620 · 0x640 · 0x660 · 0x680 (three windows at base, +0x400, +0x800, 4 ports each).
 * ram_kb: 0 … 28672.  The 1 MB sample ROM is not ours to ship: $AWE_ROM_FILE · META
 * /MIDI/ROMS/awe32.raw · tools/86box/roms/sound/creative/awe32.raw.  With no ROM the chip still
 * answers but the General MIDI bank plays silence.
 *
 * Call after sb16_init(), with an AWE model selected.
 */
void emu8k_init(UINT16 base, UINT16 ram_kb);

#endif /* EMU8K_H */
