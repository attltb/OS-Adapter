#ifndef TOOLS_MP4_H
#define TOOLS_MP4_H
/*
 * mp4.h — fragmented MP4 for video capture (docs/host/DESIGN-VIDEO-CAPTURE.md §6 · File Format
 * MP4 (H.264 + AAC)) — libavformat's mov muxer (LGPL-2.1+), the same shape as tools/mkv.h.
 *
 * Fragmented (empty moov · a moof+mdat about every second, cut at keyframes when one is due):
 * a file that never reached mp4_finish still plays up to the last fragment on disk (§6.2).
 * Video timestamps are milliseconds; audio's are in samples (its time base = 1 / rate).
 *
 * Single-threaded: one writer thread owns the handle.
 */
#include <efi.h>

typedef struct mp4 mp4_t;

/* Create the file (never overwrites).  NULL on failure (errno kept). */
mp4_t *mp4_create(const char *host_path, const char *title);

/* Tracks — before mp4_begin.  Return the track number (1…) · 0 on failure.
 * `asc` = the AAC AudioSpecificConfig (the encoder's extradata). */
UINT32 mp4_add_video_avc(mp4_t *m, UINT32 w, UINT32 h, const UINT8 *avcc, UINT32 avcc_len);
UINT32 mp4_add_audio_aac(mp4_t *m, UINT32 rate, UINT32 channels, UINT32 bit_rate, INT32 initial_padding,
                         const UINT8 *asc, UINT32 asc_len);

BOOLEAN mp4_begin(mp4_t *m);

/* One packet.  Video: pts/dts in ms.  Audio: pts = dts in samples, `dur` in samples. */
BOOLEAN mp4_packet(mp4_t *m, UINT32 track, INT64 pts, INT64 dts, INT64 dur, BOOLEAN key,
                   const UINT8 *data, UINT32 len);

/* The last fragment + the index (mfra); frees `m` even on error.  FALSE on an I/O error. */
BOOLEAN mp4_finish(mp4_t *m);
/* Close without the trailer — the fragments on disk stay playable. */
void    mp4_abort(mp4_t *m);

UINT64 mp4_bytes(const mp4_t *m);
int    mp4_errno(const mp4_t *m);

#endif
