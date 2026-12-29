#ifndef AUDIO_H
#define AUDIO_H

#include <efi.h>

/*
 * audio.h — Common audio output layer.
 *
 * Sits between virtual sound devices (SB16, ES1370, …) and the
 * host audio output.  Each device registers as a "source" and provides
 * a render callback.  A host timer tick (4 ms) periodically:
 *
 *   1. Asks each active source to render 48 kHz stereo INT16 samples —
 *      as many as GUEST time advanced since the last tick (§g-mix)
 *   2. Mixes (sums + clips) them into the G mix → audio_out.c
 *   3. Takes the wall-clock share from audio_out.c (resample, or a
 *      pitch-preserving time-stretch under Fast Forward) into the host ring
 *
 * The layer owns the HDA output stream setup and the BSP timer
 * registration, so individual devices never touch the host audio
 * hardware directly.
 */

/* ================================================================== */
/* Output format (fixed — matches HDA output stream)                   */
/* ================================================================== */

#define AUDIO_RATE       48000   /* Hz */
#define AUDIO_BITS       16
#define AUDIO_CHANNELS   2       /* stereo */
#define AUDIO_FRAME_SIZE 4       /* AUDIO_BITS/8 * AUDIO_CHANNELS */

/* ================================================================== */
/* Tick interval                                                       */
/* ================================================================== */

#define AUDIO_TICK_US    4000    /* 4 ms — drives the render loop */

/* Frames per tick at nominal rate (48000 * 4 / 1000 = 192) */
#define AUDIO_FRAMES_PER_TICK  (AUDIO_RATE * AUDIO_TICK_US / 1000000)

/* ================================================================== */
/* Source interface                                                     */
/* ================================================================== */

#define AUDIO_MAX_SOURCES  8

/*
 * Render callback.
 *
 *   ctx    — opaque pointer passed at registration
 *   buf    — output buffer, interleaved INT16 stereo (L, R, L, R, …)
 *   frames — number of stereo frames to produce
 *
 * The callback MUST fill exactly `frames` frames.  If the source has
 * nothing to play it should write silence (zeroes).
 */
typedef void (*audio_render_fn)(void *ctx, INT16 *buf, UINT32 frames);

/* ================================================================== */
/* API                                                                 */
/* ================================================================== */

/*
 * Initialize the audio layer.
 *   - Configures host audio for 48 kHz / 16-bit / stereo
 *   - Registers the BSP timer tick
 *
 * Call once, after the host audio backend is up and timer_init().
 */
void audio_init(void);

/* Per-source gain — Q8.8 fixed point.  Applied in the mixer before
 * summation: out += (src_sample * gain_q8_8) >> 8.  Lets the layer
 * balance loudness between sources whose native amplitudes differ
 * (e.g. PC Speaker square-wave vs OPL3 FM mix).  256 = unity.  Tuning
 * defaults live with each device's registration call. */
#define AUDIO_GAIN_UNITY  256

/*
 * Register a sound source.
 * Returns a handle (>= 0) on success, -1 if full.
 *
 * gain_q8_8 = Q8.8 fixed-point multiplier applied at mixdown.  Use
 * AUDIO_GAIN_UNITY (= 256) for "no change", 512 to double, 128 to
 * halve, etc.
 */
int audio_register_source(audio_render_fn fn, void *ctx, UINT32 gain_q8_8);

/*
 * Unregister a previously registered source.
 */
void audio_unregister_source(int handle);


/* Ctrl+Alt+A audio-diag hotkey: dump the full host-audio pipeline state to the
 * META partition for off-host analysis of the lag-induced sound bug.  Writes
 * /AUDIODBG.BIN (audio.c pacing + host_audio_diag_t + raw sb16 struct) and
 * /AUDIO.WAV (the last AUDIO_CAPTURE_SECONDS of mixed output).  Decoded by
 * tools/decode-audiodbg.py.  Read-only w.r.t. guest + host stream state. */
void audio_diag_capture(void);

/* 경보음 — 다음 `ms` 동안 출력을 최대 음량의 두 음 사각파로 덮는다 (어느 스레드에서 불러도 된다).
 *   직접 방출기가 맡은 옵코드의 유효 인코딩을 못 냈을 때 사람이 알아채게 하려고 쓴다 (jit_fast.inc `jf_scream`). */
void audio_alarm(UINT32 ms);

/* §out-live (2026-12-25 user) — Host Audio ▶ Output Device changed: close the host stream and open what the setting
 * says now, while the machine is up.  The guest has no part in it.  Also starts the output of a machine that found no
 * device at its start.  FALSE = the device asked for did not open (another may have): the caller puts the setting
 * back and calls again. */
BOOLEAN audio_output_switch(void);

#endif /* AUDIO_H */
