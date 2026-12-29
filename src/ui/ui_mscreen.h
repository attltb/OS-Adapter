#ifndef UI_MSCREEN_H
#define UI_MSCREEN_H
/*
 * ui_mscreen.h — Image from Screen, a helper of the macro editor's Insert menu (DESIGN-MACRO §11.4 · §5.1).  The guest
 * stays paused; its last picture is shown dimmed, at its own size (the host scales it like the guest), and the user
 * picks areas on it: drag = an area · click = one pixel · click an area = take it away.  Enter: a file
 * (MACRO/SCREEN/NAME.REF · .PNG, tools/macro_screen.h) or, when it is small, the pixels written in the script — either
 * way code, which the editor shows in its Insert Code box first.  Nothing is written before that box says Insert.
 *
 * Drawn as a post-compositor element (render/present.c post_draws), over the guest layer: the picture is ours —
 * a copy taken on entry — so nothing the guest publishes meanwhile shows through.
 */
#include <efi.h>
#include "render/surface.h"
#include "tools/macro_screen.h"

/* What the next ui_mscreen_enter opens (§11.4 Pick Image): `file` = that saved image, on its own picture, to pick it
 * again (saved back under its name — the code stays) · else the guest's picture now, with `area` (an image{…} being
 * picked again) or nothing picked yet. */
void    ui_mscreen_request(const char *file, const mscr_area_t *area, UINT32 narea);

/* What the last session made: TRUE + the code for the script — image("NAME") · image{…} · "" (a file picked again:
 * the code that names it stays) — and `writes`: the file Insert writes ("" = none).  Then one of: */
BOOLEAN ui_mscreen_result(char *code, UINTN cap, char *writes, UINTN wcap);
BOOLEAN ui_mscreen_commit(void);      /* Insert: the file is written (FALSE = it could not be — a toast said so) */
void    ui_mscreen_back(void);        /* Back: the next ui_mscreen_enter opens that session again, as it was */
void    ui_mscreen_drop(void);        /* Cancel: nothing is written */
void    ui_mscreen_abandon(void);     /* before leaving mid-pick for good (the menu hotkey): nothing is made */

/* Take the picture.  FALSE = nothing to open (no guest picture yet · the saved one cannot be read) — a toast said why. */
BOOLEAN ui_mscreen_enter(void);
void    ui_mscreen_leave(void);
void    ui_mscreen_size(UINT32 *w, UINT32 *h);       /* the picture — the cursor's bounds */

void    ui_mscreen_key(UINT16 key, BOOLEAN shift);
void    ui_mscreen_button(UINT8 button, BOOLEAN down);
/* Once a tick, after the events.  FALSE = the editor is done (saved or given up): leave it. */
BOOLEAN ui_mscreen_tick(void);

rect_t  ui_mscreen_draw_onto(surface_t *out);
UINT64  ui_mscreen_state_token(void);

#endif /* UI_MSCREEN_H */
