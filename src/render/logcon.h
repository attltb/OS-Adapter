/* logcon.h — the Host Log as a scrolling text console, drawn into a pixel buffer.
 *
 * What a spare monitor shows (Host Displays ▶ Log on Spare Monitors, host/drm_spare.c) and the main one while the
 * debug console is open (render/logscreen.h):
 * the tail of the log ring (tools/serial.h), laid out the way the Linux framebuffer
 * console laid it out before we stopped feeding it (2026-07, fc8d34c) — light grey (the
 * log's sources in the Host Log app's colours) on black, filling from the top and scrolling once full, long lines wrapped.  The font
 * is Terminus (third_party/terminus), the console font of a current Linux, not the
 * VGA one: this screen is the host's, not part of the emulated machine.  8x16 …
 * 16x32, by the monitor's physical size; code points Terminus lacks come from Unifont.
 *
 * The last row is the debug console's prompt, the same on every log screen: what is being
 * typed, or — the console is closed, the keys go to the guest — how to open it.
 *
 * Backend-neutral: the caller owns the pixels and gets them a row at a time. */
#ifndef RENDER_LOGCON_H
#define RENDER_LOGCON_H

#include <efi.h>

typedef struct logcon logcon_t;

/* A console for a w x h XRGB8888 screen whose picture is mm_w millimetres wide
 * (0 = unknown → 96 dpi); the font size makes lines about 5.5 mm tall.  NULL on OOM. */
logcon_t *logcon_new(UINT32 w, UINT32 h, UINT32 mm_w);
void      logcon_free(logcon_t *c);

/* Cell geometry, for the log line that announces the console. */
void logcon_geometry(const logcon_t *c, UINT32 *cols, UINT32 *rows, UINT32 *cell_w, UINT32 *cell_h);

/* The prompt row's text; focus = the debug console is open (bright, with a cursor).  Any thread. */
#define LOGCON_PROMPT_MAX 127
void   logcon_prompt_set(BOOLEAN focus, const char *text);
UINT32 logcon_prompt_gen(void);

/* Pages back into the log (< 0 = towards the newest line); 0 = the newest line.  The view stands still while it is
 * back: it is laid out from a copy of the log.  The caller of logcon_update only. */
void logcon_scroll(logcon_t *c, INT32 pages);

/* Lay out the log ring's tail again if it changed, and hand every pixel row whose
 * content changed to row_out (y, w pixels).  The first call draws everything.
 * Returns the number of pixel rows emitted (0 = nothing new). */
typedef void (*logcon_row_fn)(void *ctx, UINT32 y, const UINT32 *row, UINT32 w);
UINT32 logcon_update(logcon_t *c, logcon_row_fn row_out, void *ctx);

#endif /* RENDER_LOGCON_H */
