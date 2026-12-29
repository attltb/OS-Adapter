/*
 * AC'97 codec — the mixer / converter chip on the far side of an AC-link
 * (DESIGN-P4-CLASS §7B · S1).  Controller-independent: the CT5880 (S2) talks to
 * it through its codec-access register; an ICH2 AC'97 controller would reach the
 * same model through NAMBAR.  One instance per codec.
 *
 * Reference: Intel Audio Codec '97 rev 2.2 (2000-09, docs/ref/datasheets/
 * Intel-AC97-Spec-r2.2-2000-09) for the register set's meaning; the part's data
 * sheet for which bits exist and their reset values — today one part, SigmaTel
 * STAC9708 (preliminary 1998-10-02, docs/ref/datasheets/SigmaTel-STAC9708-11-*,
 * Table 8 «Programming Registers» and §4.4.1-4.4.14), the codec on the GA-8IRX.
 */
#ifndef GUEST_SOUND_AC97_CODEC_H
#define GUEST_SOUND_AC97_CODEC_H

#include <efi.h>

typedef enum {
    AC97_CODEC_STAC9708 = 0,
} ac97_codec_model_t;

#define AC97_REGS 64                  /* index 00h-7Eh, 16-bit registers at even indexes */

typedef struct ac97_codec {
    ac97_codec_model_t model;
    UINT16 reg[AC97_REGS];            /* the register file as written (masked), by index/2 */
} ac97_codec_t;

void   ac97_codec_init(ac97_codec_t *c, ac97_codec_model_t model);
void   ac97_codec_reset(ac97_codec_t *c);                 /* cold / AC-link reset: every register to its default */
UINT16 ac97_codec_read(const ac97_codec_t *c, UINT8 index);
void   ac97_codec_write(ac97_codec_t *c, UINT8 index, UINT16 val);

/* The analog paths the controller's mixer applies, as linear gains in Q16 (65536 = 0 dB, 0 = muted).
 * Output side: LINE_OUT = master (02h) · the PCM DAC into the mix (18h) · surround DAC_OUT (38h). */
typedef enum {
    AC97_GAIN_MASTER,      /* 02h — LINE_OUT */
    AC97_GAIN_PCM,         /* 18h — PCM out into the mix */
    AC97_GAIN_SURROUND,    /* 38h — DAC_OUT (surround DACs) */
    AC97_GAIN_CD,          /* 12h */
    AC97_GAIN_LINE,        /* 10h */
    AC97_GAIN_AUX,         /* 16h */
    AC97_GAIN_MIC,         /* 0Eh (mono · +20 dB boost bit) */
    AC97_GAIN_RECORD,      /* 1Ch — ADC record gain */
} ac97_gain_t;
void   ac97_codec_gain(const ac97_codec_t *c, ac97_gain_t which, UINT32 *left_q16, UINT32 *right_q16);

/* Record source per side (1Ah): 0 mic · 1 CD · 2 video · 3 aux · 4 line · 5 stereo mix · 6 mono mix · 7 phone. */
void   ac97_codec_record_select(const ac97_codec_t *c, UINT8 *left, UINT8 *right);

/* The front DAC / ADC rate in Hz: 48000 on a part without VRA (the STAC9708 has none — Extended Audio ID 28h
 * carries only SDAC; the controller's own sample-rate converter makes other rates). */
UINT32 ac97_codec_dac_rate(const ac97_codec_t *c);

/* Snapshot payload — the register file. */
#define AC97_CODEC_SNAP_BYTES (2 * AC97_REGS)
void       ac97_codec_snap_save(const ac97_codec_t *c, UINT8 *out);
EFI_STATUS ac97_codec_snap_load(ac97_codec_t *c, const UINT8 *in);

/* Debug-build self test ([AC97-SELFTEST] line) — reset values, masks, read-only words, the 6-bit volume rule. */
void   ac97_codec_selftest(void);

#endif
