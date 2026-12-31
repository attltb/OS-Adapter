/* logscreen.h — the Host Log on the machine's own screen, while the debug console is open.
 *
 * (2026-12-30 user) Ctrl+Alt+B turns the main monitor into what a spare log monitor shows (render/logcon.h): the same
 * font, the same colours, the display's own pixels.  The machine's renderer is off meanwhile — no compositor, no
 * scaling, no AA, no CRT, no overlays; present.c asks logscreen_active() before anything else and hands the frame to
 * logscreen_present().  Closing the console gives the screen back.
 *
 * open/close/scroll may come from any thread; the buffers belong to the presenter. */
#ifndef RENDER_LOGSCREEN_H
#define RENDER_LOGSCREEN_H

#include <efi.h>
#include "render/surface.h"

void    logscreen_open(void);
void    logscreen_close(void);
BOOLEAN logscreen_active(void);

/* Pages back into the log (> 0) or towards the newest line (< 0); logscreen_live() = the newest line again. */
void    logscreen_scroll(INT32 pages);
void    logscreen_live(void);

/* Changes when there is something new to show (the presenter's «anything new?» gate). */
UINT64  logscreen_token(void);

/* Draw into the framebuffer (or the GL surface, its context current).  FALSE = no memory: draw the machine's frame. */
BOOLEAN logscreen_present(void);

/* The console is closed: free the buffers.  TRUE = the screen still shows the log, so everything on it is drawn again. */
BOOLEAN logscreen_retire(void);

/* What is on the screen, for screenshots; NULL when the log is not shown. */
surface_t *logscreen_surface(void);

void    logscreen_redraw(void);               /* something else was on the screen: all of it again next time */

/* A whole picture of the display's size onto the framebuffer or the GL surface (the switcher, ui/ui_switcher.c). */
void    logscreen_put(surface_t *s);

/* The width of the picture on the monitor in mm, 0 = unknown (the display backend; weak default 0). */
UINT32  fb_display_width_mm(void);

#endif /* RENDER_LOGSCREEN_H */
