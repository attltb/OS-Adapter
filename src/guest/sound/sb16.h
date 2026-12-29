#ifndef SB16_H
#define SB16_H

#include <efi.h>

/*
 * sb16.h — Sound Blaster 16 guest device emulation.
 *
 * Emulates the CT1745 mixer, DSP v4.05, and DMA audio of a real SB16.
 * OPL3 FM synthesis is provided by the separate opl3 module (Nuked OPL3).
 * Audio output goes through the common audio layer (audio.c).
 *
 * The same device is also the Sound Blaster Pro 2 (DSP 3.0x, CT1345 mixer, 8-bit
 * only, stereo through mixer 0Eh bit 1, no MPU-401) — sb_card_cfg_t.model.
 *
 * Reference: Bochs iodev/sound/sb16.cc, SB16 hardware programming guide.
 */

/* ================================================================== */
/* Hardware constants                                                  */
/* ================================================================== */

#define SB16_BASE        0x0220   /* DSP/Mixer base I/O address */
#define SB16_ADLIB_BASE  0x0388   /* AdLib-compatible OPL3 ports */
#define SB16_IRQ_DEFAULT 5
#define SB16_DMA8_DEFAULT 1
#define SB16_DMA16_DEFAULT 5

/* DSP version: 4.05 (SB16) */
#define SB16_DSP_VER_MAJOR 4
#define SB16_DSP_VER_MINOR 5

/* ================================================================== */
/* API                                                                 */
/* ================================================================== */

typedef enum {
    SB_MODEL_SB16   = 0,   /* DSP 4.05 · CT1745 */
    SB_MODEL_SBPRO2 = 1,   /* DSP 3.01/3.02 · CT1345 · OPL3 (86Box `sbprov2`) */
    SB_MODEL_AWE32  = 2,   /* an SB16 with DSP 4.12 and an EMU8000 (emu8k.h · 86Box `sbawe32`) */
    SB_MODEL_AWE64  = 3,   /* the same with DSP 4.13.  No ISA PnP here: jumpers, like the AWE32 */
} sb_model_t;

/*
 * The card and its jumpers, from setup_cfg.
 *   enabled : register base..base+0xF, the DMA channels, the audio source and the
 *             reset/snapshot ops.  Guest sees a working card.
 *   adlib   : register 0x388-0x38B for FM access.  OPL3 internal state is
 *             initialized whenever the card or this is on — the mirror at base+8
 *             also reaches it, so card-on + AdLib-off matches a real card with
 *             the AdLib I/O jumper off.
 *   opl     : the FM chip on the card.  OFF = no FM port answers, 0x388 included.
 *   mpu401  : the card's MPU-401 MIDI block (mpu401.c).  It is a block ON the
 *             SB16 — it shares the card's IRQ and is addressed through mixer
 *             register 0x84 — so it only exists with an SB16, and FALSE here is
 *             the card's own "MPU-401: Disabled" setting.
 *   irq     : 0 = the model's default (SB16 5 · Pro 7).
 *   dma16   : 5 · 6 · 7, or 4 = none.  Ignored on the Pro.
 * Everything off → no-op; the guest sees nothing at any sound port.
 *
 * Call after audio_init(), dma_dev_init(), pic_init().
 */
typedef struct {
    BOOLEAN    enabled, adlib, opl, mpu401;
    sb_model_t model;
    UINT16     base, mpu401_base;
    UINT8      irq, dma8, dma16, dsp_minor;
    /* §audio-in — the input jacks: "auto" (mic only) · "none" · a host capture
     * device (host/audio.h host_audio_in_config).  NULL = "none". */
    const char *mic_in, *line_in;
} sb_card_cfg_t;

void sb16_init(const sb_card_cfg_t *cfg);

/* §rec-tap — the card's internal sources the input mixer can record: the CD input
 * (cdda.c, after the drive's page 0E, before the card's CD volume) and FM («MIDI»
 * on the CT1745: the OPL, before the FM volume).  48 kHz stereo frames from the
 * audio worker; taken only while the guest records (cheap no-op otherwise). */
enum { SB_TAP_CD = 0, SB_TAP_FM = 1, SB_TAPS = 2 };
void sb16_rec_tap_push(int tap, const INT16 *lr, UINT32 frames);
/* The other end (§ct5880 — the on-board CT5880 when no Blaster has the cable): frames taken, 0 = dry. */
UINT32 sb16_rec_tap_take(int tap, INT16 *lr, UINT32 frames);

/* CD-DA gain the card's CT1745 applies to its CD input — CD volume × output
 * switch × master, 16.16 per channel (L, R).  Unity when there is no SB16. */
void sb16_cd_gain_q16(UINT32 out[2]);

/* What the CT1745 does to the wavetable (86Box sb_get_wavetable_buffer_sb16_awe32): the FM volume
 * and master, 16.16 per channel, without the card's output stage. */
void sb16_fm_master_gain_q16(UINT32 out[2]);

/*
 * The MPU-401 block asking the card to assert (or drop) its interrupt.
 * 86Box sb_dsp_irq_update → sb_update_status(dsp, 2, set): the request is
 * latched in mixer register 0x82 bit 2 whether or not it is masked, and
 * only an unmasked request reaches the PIC.  Called from mpu401.c; takes
 * the SB16 lock itself, so the caller must not hold it.
 */
void sb16_mpu_irq_update(BOOLEAN set);


/* Diagnostic snapshot: {dsp-cmd count, dma-start count, IRQ-raise count,
 * IRQ-ack count, dma.mode, dma.active, dma.count, sample_rate} (racy read). */
void sb16_debug_snap(UINT32 out[8]);

/* 지금 재생이 걸려 있는 8237 채널 — §dma-geom 이 링 기하를 물을 때 쓴다. */
UINT8 sb16_active_dma_channel(void);

/* Copy the raw `sb16` device struct (DSP/DMA/mixer/pcm_buf/resampler state) into
 * `dst` for the Ctrl+Alt+A audio-diag dump.  This is the live struct, NOT the
 * snapshot payload — those diverged when the SB16 module went to the v2
 * programming-model layout.  Returns bytes copied (min(sizeof sb16, cap)). */
UINT32 sb16_copy_state(void *dst, UINT32 cap);
/* Copy the guest DMA buffer the active SB16 channel is cycling (audio-diag).
 * Returns bytes copied; out_phys/out_len = the channel's base region. */
UINT32 sb16_copy_dma_buffer(void *dst, UINT32 cap, UINT32 *out_phys, UINT32 *out_len);

#endif /* SB16_H */
