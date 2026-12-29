#ifndef GUEST_SOUND_AUDIO_CAPTURE_H
#define GUEST_SOUND_AUDIO_CAPTURE_H

#include <efi.h>
#include "tools/debug/config.h"

/*
 * audio_capture — ring buffer that mirrors audio.c's mixed output for
 * off-host analysis (RMS, FFT, silence detection).
 *
 * Activated by audio_init() when DEBUG_MODE >= 1.  PMM-backs a buffer
 * sized for AUDIO_CAPTURE_SECONDS at 48 kHz stereo INT16 (~1.9 MB for
 * the 5-second default).  audio_tick() calls audio_capture_push()
 * after the clip16 stage; the buffer wraps continuously so the most
 * recent N seconds are always present.
 *
 * Guest .COM triggers a dump via iodebug command 0x8AE2:
 *   outw(0x8A00, 0x8AE2)
 * which writes /AUDIO.WAV on the meta partition.  qrun.sh extracts
 * it post-session into the session directory for analysis.
 *
 * The dump is a standard 44-byte RIFF/WAVE header (PCM, INT16
 * little-endian, 48000 Hz, 2 channels) followed by the contiguous
 * payload, oldest-sample-first.
 */

/* Capture window in seconds.  Bumping this raises PMM footprint
 * proportionally (48 kHz × 2 ch × 2 byte = 192 KB/s; 8 s = 1.5 MB).
 * S34 needs 8 s to fit a 5-segment waveform-sweep + percussion test. */
#define AUDIO_CAPTURE_SECONDS  8

/* Initialize the capture ring (allocate PMM, register iodebug hook).
 * Must be called after audio_init() / host_audio_setup_output() since it
 * uses AUDIO_RATE / AUDIO_BITS / AUDIO_CHANNELS at init time. */
void audio_capture_init(void);

/* Push `frames` stereo INT16 samples (interleaved L,R,L,R...) into
 * the ring.  Called from audio.c::audio_tick() after clip16.  No-op
 * if init failed or capture is disabled. */
void audio_capture_push(const INT16 *samples, UINT32 frames);

/* Dump the current ring contents to /AUDIO.WAV on the meta partition.
 * Invoked by the iodebug 0x8AE2 handler.  Returns EFI_SUCCESS or the
 * meta_write_file error.  Called once per test by the guest .COM. */
EFI_STATUS audio_capture_dump_wav(void);

#endif /* GUEST_SOUND_AUDIO_CAPTURE_H */
