#ifndef UI_TERM_H
#define UI_TERM_H

#include "render/surface.h"

/*
 * ui_term.h — §mgr-term: a Linux shell in a black box over OS Adapter Manager (Ctrl+T on the list · 2026-12-25 user).
 *
 * For who knows it: a host device may need something done by hand (a module, a firmware file) that no menu can foresee.
 * Bare metal only — on someone's OS there is a terminal already.  It looks like a terminal window, not like the Manager:
 * a title bar with a close button, black inside.  One at a time; it is modal while it is open.
 *
 * Everything runs on the present worker, as the Manager does (ui_manager.c drives it).
 */

BOOLEAN ui_term_offered(void);                 /* this is the appliance (our own Linux) */
BOOLEAN ui_term_is_open(void);

/* Start the shell in a box centred on a w × h screen, text at scale k.  On failure FALSE and why (err). */
BOOLEAN ui_term_open(UINT32 w, UINT32 h, UINT32 k, char *err, UINTN cap);

/* A key, down or up.  ch = what it types on this layout (0 = none) · mods = HOTKEY_MOD_* held. */
void    ui_term_key(UINT16 key, BOOLEAN down, char ch, UINT8 mods);
void    ui_term_wheel(INT8 delta);             /* + = back in the scrollback */
/* The pointer moved here: the close button lights up, a box held by its title bar follows.  TRUE = the box moved (redraw the page too). */
BOOLEAN ui_term_pointer(INT32 x, INT32 y);
void    ui_term_press(INT32 x, INT32 y);       /* left button down: the close button · the title bar (hold it) */
BOOLEAN ui_term_release(INT32 x, INT32 y);     /* … and up; TRUE as above */

/* Take the shell's output, notice its end.  TRUE = the box has just closed (the Manager redraws). */
BOOLEAN ui_term_tick(void);
/* Paint the box and mark its rectangle dirty — when it changed, or always (the page under it was redrawn). */
void    ui_term_draw(surface_t *s, BOOLEAN always);

#endif /* UI_TERM_H */
