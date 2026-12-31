#ifndef UI_SWITCHER_H
#define UI_SWITCHER_H
/*
 * ui_switcher.h — §multi on bare metal: the switcher (docs/host/DESIGN-MULTI-MACHINE.md §3).
 *
 * Ctrl+Alt+Home: everything that runs, as cards over the blurred screen; [+] starts another machine.  The program that has
 * the screen draws it, in the monitor's own pixels and in the Manager's look, instead of its own picture (as the debug
 * console's log does — render/logscreen.h).  The guest runs on meanwhile and gets no input.
 * Keys and the mouse come from the input thread into a queue; everything else happens on the presenter.
 */
#include <efi.h>

void    ui_switcher_toggle(void);                        /* the hotkey (any thread) */
void    ui_switcher_open(const char *say, BOOLEAN bad);  /* the presenter · say = why it opens (NULL / "" = nothing) */
void    ui_switcher_drop(void);                          /* the presenter: the screen is another program's now */
BOOLEAN ui_switcher_active(void);
UINT32  ui_switcher_closed(void);                        /* how often it closed: keys let go of meanwhile were seen by nobody else */

void    ui_switcher_key(UINT16 key, BOOLEAN down);       /* the input thread */
void    ui_switcher_mouse(INT32 dx, INT32 dy, INT32 dz, UINT8 buttons);

void    ui_switcher_tick(void);                          /* the presenter, every poke */
UINT64  ui_switcher_token(void);                         /* changes when there is something new to show */
BOOLEAN ui_switcher_present(void);                       /* onto the display; FALSE = no memory: the machine's own picture */
BOOLEAN ui_switcher_retire(void);                        /* closed: TRUE once = the screen still shows it, draw everything */
#endif
