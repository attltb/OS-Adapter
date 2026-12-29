#ifndef TOOLS_VIDCAP_H
#define TOOLS_VIDCAP_H
/*
 * vidcap.h — guest-screen video capture on the guest time axis (§vidcap ·
 * docs/host/DESIGN-VIDEO-CAPTURE.md).
 *
 * The render worker hands every published guest frame to vidcap_frame (one atomic load when
 * not recording); the frame is copied at its own resolution into a queue, and an encoder
 * thread scales it onto the canvas, encodes H.264 (libx264) and writes Matroska (tools/mkv.c).
 * Presentation times are the frame's G (the top of its scan-out) — paused stretches vanish, Fast
 * Forward stretches play at the real machine's speed (thinned to 1/N frames, §6.3).
 */
#include <efi.h>
#include "render/surface.h"

/* Start / stop — UI side (L1 menu · hotkey · console · events).  Any thread; serialized inside.
 *   vidcap_start        `msg` = «Recording: VIDEO/VID007.MKV» or why not (FALSE = nothing changed).
 *   vidcap_request_stop no frame or sample after this; the file ends at this G.  Returns at once —
 *                       the encoder drains on its thread and vidcap_poll reports the result.
 *                       `reason` (or NULL) leads the result line («Snapshot loaded»).
 *   vidcap_poll         the UI tick: VIDCAP_POLL_SAVED (toast line) · _FAILED (modal body: the
 *                       encoder or the disk failed — the file keeps what was recorded) · _NONE.
 *   vidcap_stop         request + wait + the result line (the console).
 *   vidcap_shutdown     request + wait, quietly — the process is about to end (power off · re-exec). */
typedef enum { VIDCAP_IDLE = 0, VIDCAP_RECORDING, VIDCAP_FINISHING } vidcap_state_t;
enum { VIDCAP_POLL_NONE = 0, VIDCAP_POLL_SAVED, VIDCAP_POLL_FAILED };
BOOLEAN        vidcap_start(char *msg, UINTN cap);
BOOLEAN        vidcap_request_stop(const char *reason);
int            vidcap_poll(char *msg, UINTN cap);
BOOLEAN        vidcap_stop(char *msg, UINTN cap);
void           vidcap_shutdown(const char *why);
BOOLEAN        vidcap_active(void);
vidcap_state_t vidcap_state(void);
UINT64         vidcap_elapsed_ms(void);
/* Open Video Folder… — a recording's length · first size · "H.264 + FLAC" (libavformat), and
 * whether a file belongs to the recording in progress (not to be deleted). */
BOOLEAN        vidcap_probe(const char *rel, UINT64 *dur_ms, UINT32 *w, UINT32 *h, char *fmt, UINTN cap);
BOOLEAN        vidcap_file_in_use(const char *name);     /* G since the start (the REC indicator) · 0 when not recording */

/* Render worker, right after guest_present_publish(TRUE).  `card` = the publishing card
 * (VGA_CARD_IDX), `pub` = the frame just published, `g` = the G its scan-out began (tsc units),
 * `settling` = the mode-change blank window (not recorded). */
extern volatile int g_vidcap_on;
void vidcap_frame_slow(UINT32 card, const surface_t *pub, UINT64 g, BOOLEAN settling);
static inline void vidcap_frame(UINT32 card, const surface_t *pub, UINT64 g, BOOLEAN settling)
{
    if (__builtin_expect(__atomic_load_n(&g_vidcap_on, __ATOMIC_ACQUIRE), 0))
        vidcap_frame_slow(card, pub, g, settling);
}

/* Audio thread (guest/sound/audio.c audio_tick) — the G-domain mix (DESIGN §5).
 * vidcap_audio_tick once per tick BEFORE that tick's frames are pushed: `g` = the G the tick
 * renders up to, `g_frames` = how many G frames it renders.  The recorder keeps the track on
 * G: a stretch the mixer did not render (no active source · a capped jump) becomes silence. */
void vidcap_audio_tick_slow(UINT64 g, UINT32 g_frames);
void vidcap_audio_slow(const INT16 *buf, UINT32 frames);
static inline void vidcap_audio_tick(UINT64 g, UINT32 g_frames)
{
    if (__builtin_expect(__atomic_load_n(&g_vidcap_on, __ATOMIC_ACQUIRE), 0))
        vidcap_audio_tick_slow(g, g_frames);
}
static inline void vidcap_audio(const INT16 *buf, UINT32 frames)
{
    if (__builtin_expect(__atomic_load_n(&g_vidcap_on, __ATOMIC_ACQUIRE), 0))
        vidcap_audio_slow(buf, frames);
}

#endif
