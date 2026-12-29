#ifndef GUS_H
#define GUS_H

#include <efi.h>

/*
 * gus.h — Gravis UltraSound (GF1), classic and rev 3.7 (ICS2101 mixer).
 *
 * 32 voices play samples the guest uploaded to the card's own DRAM.  Everything
 * the guest can see (voice position, ramp, IRQ, timers) runs in guest time G on
 * the BSP; the audio worker only reads finished 48 kHz frames from a ring.
 *
 * Not here: GUS MAX (needs a CS4231), ACE, MIDI input, the game port, and the
 * NMI that SBOS / MEGA-EM use (the machine has no NMI source yet).
 *
 * Reference: tools/86box/src/src/sound/snd_gus.c (primary);
 *            docs/ref/dosbox-staging-master/src/hardware/audio/gus.cpp (other lineage).
 *            Where they differ and why: docs/device/DESIGN-DEVICE-OPTIONS.md §1.1.2.
 */

typedef enum {
    GUS_MODEL_CLASSIC = 0,   /* no mixer: 3X6h reads FFh (86Box `gus`) */
    GUS_MODEL_V37     = 1,   /* ICS2101 mixer: 3X6h reads 06h (86Box `gusv37`) */
} gus_model_t;

/*
 *   base      : 0x210 … 0x260
 *   irq, dma  : what the latches hold at power-on, as if ULTRINIT had run.
 *               The guest can move them through 2X0h/2XBh.
 *   ram_kb    : 256 · 512 · 1024
 *   adlib     : also answer 0x388/0x389 (FALSE while an OPL holds those ports)
 *
 * Call after audio_init(), dma_dev_init(), pic_init().
 */
typedef struct {
    gus_model_t model;
    UINT16      base;
    UINT8       irq, dma;
    UINT16      ram_kb;
    BOOLEAN     adlib;
} gus_card_cfg_t;

void gus_init(const gus_card_cfg_t *cfg);

#endif /* GUS_H */
