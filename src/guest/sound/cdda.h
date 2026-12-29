#ifndef CDDA_H
#define CDDA_H

/*
 * cdda.h — CD Digital Audio playback bridge.
 *
 * Owns the play-state machine (IDLE / PLAYING / PAUSED), pulls raw 2352-
 * byte audio frames from the active cd_backend at 75 Hz worth of data,
 * resamples 44.1 kHz → 48 kHz, and pushes stereo INT16 samples into the
 * shared host mixer (audio.h) as a registered source.
 *
 * Driven by ATAPI PLAY_AUDIO_(MSF|10) / PAUSE_RESUME / STOP commands
 * coming from the guest.  Single-stream — one CD plays at a time, which
 * matches every 1990s game we're aware of (CD-DA was always the BGM
 * channel, never a mix).
 */

#include <efi.h>
#include "guest/disk/cd_backend.h"

/* Initialize the CDDA bridge — registers as an audio source.  Call once
 * after audio_init().  Idempotent on repeat calls. */
void cdda_init(void);

/* Start playback from `start_lba` (inclusive, disc-relative) up to but
 * not including `end_lba`.  Replaces any in-flight playback.  Returns
 * FALSE if `cd` is NULL, the LBA range is empty, or the backend lacks
 * a raw-frame reader (read_raw == NULL — typical for ISO/optical/MODE1
 * 2048 cue sheets that don't carry audio data on disc). */
BOOLEAN cdda_play(cd_backend_t *cd, UINT32 start_lba, UINT32 end_lba);

/* PAUSE_RESUME: paused=TRUE freezes the current position; FALSE resumes
 * from there.  No-op if not currently playing. */
void cdda_pause(BOOLEAN paused);

/* STOP / abort.  Drops any pending data; next render returns silence. */
void cdda_stop(void);

/* Current playback position in disc-relative LBA.  Used by ATAPI
 * READ_SUBCHANNEL to report the running track / sector. */
UINT32  cdda_current_lba(void);
BOOLEAN cdda_is_playing(void);
BOOLEAN cdda_is_paused(void);

/* TRUE once a play ran to the end of its range on its own, until the next
 * cdda_play().  READ SUB-CHANNEL turns this into audio status 0x13 ("play
 * operation successfully completed"), which is how MCI CDAudio detects that
 * a BGM track ended.  Stop / eject do NOT set it, and clear it (86Box
 * cdrom_stop turns PLAYING_COMPLETED into STOPPED). */
BOOLEAN cdda_play_completed(void);

/* Currently-attached backend pointer — used by media-eject paths to
 * decide whether they need to stop playback before the backend goes
 * away.  Returns NULL when nothing is playing. */
cd_backend_t *cdda_current_backend(void);

/* Register the CD-DA play state as a snapshot module ('CDDA').  Call once,
 * alongside cdda_init().
 *
 * ★Why this exists (2026-08-08).  The play state used to be carried by nothing
 * at all, so a load could not STOP what the pre-load guest had started: load a
 * DOS snapshot on top of a Windows game that was playing a CD-DA track and the
 * music kept going forever, because the incoming guest never touches the CD and
 * nothing else was going to turn it off.  Same shape as the PC speaker
 * (§pcspk-snap) — the bug is in what the load fails to STOP, not in what it
 * fails to restore. */
void cdda_snap_register(void);

/* Media eject/swap: atomically stop playback against `old` and clear the
 * attached-backend pointer, then wait for any in-flight render to finish.
 * MUST be called before cd_backend_destroy(old) — after it returns no render
 * references `old`, closing the use-after-free.  No-op if `old` isn't the
 * attached backend (or is NULL). */
void cdda_detach_backend(cd_backend_t *old);

/* CD audio output ports, from the drive's audio control mode page 0E (set by
 * MODE SELECT): port 0 = left, 1 = right.  `chsel` picks the disc channels fed
 * to the port (bit 0 = left, bit 1 = right, 0 = muted), `vol` 0..255 is the
 * port volume.  Power-on value = (1, 255, 2, 255), which passes the disc
 * through unchanged.  86Box sound.c sound_cd_thread applies the same. */
void cdda_set_output(UINT8 chsel0, UINT8 vol0, UINT8 chsel1, UINT8 vol1);

#endif /* CDDA_H */
