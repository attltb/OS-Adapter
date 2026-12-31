#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H
/*
 * audio_out.h — §g-mix: the mixer's guest-time half meets the host's wall-clock half.
 *
 * The mixer renders every source on GUEST time (G): a tick makes ΔG × AUDIO_RATE frames,
 * so the sources' own G cursors, SB16's DMA cushion and the CD position advance exactly as
 * the guest's clocks do — Fast Forward included.  That stream (the «G mix») is what a
 * recording takes (docs/host/DESIGN-VIDEO-CAPTURE.md §5).
 *
 * The host speaker plays on the wall clock.  This stage sits between the two: a FIFO of G
 * frames drained at wall rate.
 *   - G ≈ wall (the usual case): a linear resample leaning at most ±0.5 % on the FIFO level —
 *     absorbs the crystal drift and the jitter of G between ticks, inaudible.
 *   - G clearly ahead (Fast Forward · turbo): pitch-preserving time compression (WSOLA).
 *     Squeezing ×N by resampling raises the pitch ×N (×8 = three octaves up), so it is not used.
 * There is no «mute» path.
 */
#include <efi.h>

void aout_init(void);

/* Append `frames` G-domain stereo frames (interleaved INT16). */
void aout_push(const INT16 *buf, UINT32 frames);

/* Produce exactly `frames` wall-clock frames.  `g_frames` / `w_frames` = this tick's ΔG and
 * Δwall in frames (the ratio estimate); the call pads silence only when the FIFO is empty. */
void aout_pull(INT16 *out, UINT32 frames, UINT32 g_frames, UINT32 w_frames);

/* §late-tick — the tick came late: up to `n` frames of what the guest made meanwhile (never below the usual level) → frames made. */
UINT32 aout_backlog(INT16 *out, UINT32 n);

/* Drop everything buffered (snapshot load · reset of the timeline). */
void aout_reset(void);

#endif
