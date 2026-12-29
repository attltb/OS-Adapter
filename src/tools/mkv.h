#ifndef TOOLS_MKV_H
#define TOOLS_MKV_H
/*
 * mkv.h — a small Matroska writer for video capture (docs/host/DESIGN-VIDEO-CAPTURE.md §6).
 *
 * Only what a recording needs: EBML header · Segment · SeekHead · Info · Tracks · Clusters of
 * SimpleBlocks · Cues.  Timestamps are milliseconds (TimestampScale 1 ms) — the stream is VFR,
 * every block carries its own presentation time.
 *
 * Crash survival (§6.2): a cluster is assembled in memory and written whole, about once a
 * second; the Segment starts with an «unknown» size and Duration 0.  A file that never reached
 * mkv_finish still plays from the start (seeking is slow — no Cues).  mkv_finish writes the
 * Cues and patches Segment size · Duration · SeekHead in place.
 *
 * Single-threaded: one writer thread owns the handle.
 */
#include <efi.h>

typedef struct mkv mkv_t;

/* Create the file (O_EXCL — never overwrites).  NULL on failure (errno kept). */
mkv_t *mkv_create(const char *host_path, const char *title);

/* Tracks — all before mkv_begin.  Return the track number (1…). */
UINT32 mkv_add_video_avc(mkv_t *m, UINT32 w, UINT32 h, const UINT8 *avcc, UINT32 avcc_len);
UINT32 mkv_add_audio(mkv_t *m, const char *codec_id, UINT32 rate, UINT32 channels, UINT32 bits,
                     const UINT8 *priv, UINT32 priv_len);

/* Writes the header and track list.  FALSE on an I/O error. */
BOOLEAN mkv_begin(mkv_t *m);

/* One frame.  `pts_ms` = presentation time (any order the codec emits — decode order).
 * A video keyframe ≥ 1 s into the current cluster starts a new one.  FALSE on an I/O error. */
BOOLEAN mkv_block(mkv_t *m, UINT32 track, INT64 pts_ms, BOOLEAN key, const UINT8 *data, UINT32 len);

/* Flush the open cluster, write Cues, patch Duration (`duration_ms`) · sizes · SeekHead, close.
 * Frees `m` even on error.  FALSE on an I/O error. */
BOOLEAN mkv_finish(mkv_t *m, INT64 duration_ms);

/* Close without the Cues pass (error path) — what is on disk stays playable. */
void mkv_abort(mkv_t *m);

UINT64 mkv_bytes(const mkv_t *m);   /* bytes written so far (incl. the open cluster) */
int    mkv_errno(const mkv_t *m);   /* errno of the first write failure (ENOSPC …) · 0 = none */

#endif
