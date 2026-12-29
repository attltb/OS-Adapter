#ifndef HOST_AUDIO_H
#define HOST_AUDIO_H

#include <efi.h>

/*
 * Host audio output seam.
 *
 * The boundary between the guest audio mix (audio.c, fed by sb16/OPL/pcspk/cdda)
 * and the host playback backend (host/alsa.c, over libasound).  An earlier
 * revision pushed the mix to a real Intel HD Audio controller, which is why the
 * symbols were once named hda_*.
 */

/* TRUE once the host audio backend is up. */
extern BOOLEAN host_audio_found;

/* Configure the output stream.  sample_rate in Hz; bits 8 or 16; channels 1-2.
 * Stops any running stream first.  Returns TRUE on success. */
BOOLEAN host_audio_setup_output(UINT32 sample_rate, UINT8 bits, UINT8 channels);

/* The device the last host_audio_setup_output opened: its id as in host_audio_devices, "" = the default route or none.
 * §out-live: a second host_audio_setup_output closes the stream and opens what Host Audio says NOW — AUDIO_DEVICE
 * (tests) names only the first one, so a pick made in Setup is not overruled by it.  Not while audio_tick runs. */
const char *host_audio_output_id(void);
/* The ALSA card the output is on — -1 = none in particular (a sound server) · -2 = no output is open. */
int host_audio_output_card(void);

/* Start playback on the output stream (after data has been written). */
void host_audio_start_output(void);

/* Current hardware playback position (byte offset in the ring buffer). */
UINT32 host_audio_get_play_pos(void);

/* Total ring buffer size in bytes. */
UINT32 host_audio_get_buf_size(void);

/* Write PCM samples into the ring buffer; returns bytes actually written. */
UINT32 host_audio_write(const void *data, UINT32 size);

/* Wipe the ring to silence and reposition write_pos `lead_bytes` ahead of the
 * current play_pos — recovers when stale buffered data can no longer be
 * overwritten in normal cadence.  `lead_bytes` must stay under the caller's
 * "too much buffered" threshold, or the next tick flushes again forever.
 * Returns the new write_pos so the caller can resync its shadow counter. */
UINT32 host_audio_flush_silence(UINT32 lead_bytes);

/* One-shot flag: TRUE once after the backend recovered from an XRUN and zeroed
 * its frame counter.  The caller (audio.c) must then resync its write_pos to 0 so
 * the synthetic play_pos (derived from that counter) and write_pos stay congruent
 * — otherwise the post-recover buffered level is garbage and pacing can stall. */
int host_audio_consume_xrun_reset(void);

/* Set output volume: 0 = mute, 127 = max. */
void host_audio_set_volume(UINT8 vol);

/* Main ▶ Host Audio — the sound devices this computer has, for the Output /
 * Input Device lists.  id = the ALSA name the backend opens ("plughw:CARD=<id>,
 * DEV=<n>" — by card id, so it survives a change of card order), label = what
 * the user reads ("HDA Intel PCH: ALC892 Analog").  Returns the count. */
typedef struct { char id[64]; char label[64]; } host_audio_dev_t;
int host_audio_devices(int capture, host_audio_dev_t *out, int max);

/* ---- §audio-in — host sound input, one stream per card input JACK ------ *
 * A jack (the card's Mic In, Line In) is plugged into a host capture device by
 * host_audio_in_config: "auto" (Mic In only — env AUDIO_IN_DEVICE, else Host
 * Audio ▶ Microphone: the machine's, then this computer's, else the desktop's
 * session "default", else the first sound card that can record), "none", or the
 * device's ALSA name.  A device is opened ONLY while the guest records from a
 * jack on it: the guest calls host_audio_in_want(jack) on every pull, and ~1.5 s
 * after the last call it is closed again (no microphone held open behind the
 * user's back).  Two jacks on one device share one open stream.  Frames are
 * 48 kHz S16 stereo (the guest side mixes the mic down to mono).
 *
 * One host thread (host_audio_in_init, from audio_init) runs every device.  The
 * guest side (vCPU thread) makes NO syscall here: want/read are atomics and a
 * lock-free single-producer / single-consumer ring per jack. */
#define HOST_AUDIO_IN_RATE 48000u
enum { HOST_IN_MIC = 0, HOST_IN_LINE = 1, HOST_IN_JACKS = 2 };
void    host_audio_in_init(void);
void    host_audio_in_rescan(void);                        /* Host Audio ▶ Microphone changed: open jacks take it now */
void    host_audio_in_config(int jack, const char *dev);   /* NULL = "none" */
BOOLEAN host_audio_in_plugged(int jack);                   /* something other than "none" */
void    host_audio_in_want(int jack);
/* Take up to `frames` stereo frames (L,R interleaved) from a jack.  Returns how
 * many it took; fewer = the device has not delivered them (not open yet, absent,
 * underrun) and the caller records silence for the rest. */
UINT32  host_audio_in_read(int jack, INT16 *lr, UINT32 frames);


/* ---- Diagnostic snapshot of the host-audio backend state ----------- *
 * Read-only capture for the Ctrl+Alt+A audio-diag hotkey (audio.c
 * audio_diag_capture).  All ALSA queries go through snd_pcm_status so they
 * do NOT perturb the stream we are trying to diagnose. */
typedef struct __attribute__((packed)) {
    UINT64 written_frames;   /* g_written_frames (since last (re)prepare)   */
    UINT32 started;          /* g_started — DAC running                     */
    UINT32 target_frames;    /* cushion target audio.c is steered to        */
    UINT32 buf_frames;       /* ALSA ring size                              */
    UINT64 xruns, eagains, flushes, writes;   /* lifetime counters          */
    INT32  pcm_state;        /* snd_pcm_state_t (-1 = no PCM open)           */
    INT64  pcm_avail;        /* frames the app may write now                */
    INT64  pcm_delay;        /* frames queued ahead of the DAC              */
} host_audio_diag_t;
void host_audio_get_diag(host_audio_diag_t *out);

#endif /* HOST_AUDIO_H */
