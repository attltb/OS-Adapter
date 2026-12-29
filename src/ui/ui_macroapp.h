#ifndef UI_MACROAPP_H
#define UI_MACROAPP_H

#include <efi.h>

/*
 * ui_macroapp.h — Layer 3: «Input & Output Macro», the macro app (docs/host/DESIGN-MACRO.md §11 · §mac-app).
 *
 * Step 1 of §11.7: the app shell and the Scripts view — the machine's MACRO/ *.LUA on the left, a text editor on the
 * right.  Saving a file reads the macros again (macro_reload) and marks the lines the engine reported errors on.
 * The guest is paused while the app is open (as in Setup).
 *
 * Mode changes (ui.c):
 *   SETUP (Tools ▶ Input & Output Macro ▶ Open Macro Editor) ──► MACROAPP
 *   hotkey macro_app (from the guest)                          ──► MACROAPP
 *   MACROAPP Esc (after asking about unsaved changes)          ──► where it came from
 *   MACROAPP F9 «Save & Return to Guest»                       ──► the guest (Setup closes too)
 *   MACROAPP F2 Insert ▶ Image from Screen...                 ──► MSCREEN ──► MACROAPP (Insert Code box)
 */

void    ui_macroapp_enter(void);
void    ui_macroapp_leave(void);
void    ui_macroapp_handle_key(UINT16 key, BOOLEAN down, BOOLEAN shift);   /* shift = held when the key came */
BOOLEAN ui_macroapp_handle_escape(void);        /* TRUE = taken (a menu closed, or it asks first) */
void    ui_macroapp_tick(void);
void    ui_macroapp_handle_hover(INT32 px, INT32 py);
BOOLEAN ui_macroapp_handle_click(INT32 px, INT32 py, UINT8 button);
void    ui_macroapp_handle_wheel(INT32 notches);

typedef enum {
    UI_MACROAPP_EXIT_NONE = 0,
    UI_MACROAPP_EXIT_BACK,                      /* to Setup, or to the guest when the hotkey opened it */
    UI_MACROAPP_EXIT_GUEST,                     /* F9 — to the guest, Setup closes too */
    UI_MACROAPP_EXIT_PICK,                      /* Insert ▶ Image from Screen (ui_mscreen.c), then ui_macroapp_pick_done */
    UI_MACROAPP_EXIT_RECORD,                    /* Insert ▶ Record Input — the guest runs, recorded (§11.14) */
} ui_macroapp_exit_t;
ui_macroapp_exit_t ui_macroapp_consume_exit_request(void);

/* Image from Screen (§11.4) is over: the app shows its code in the Insert Code box — Insert puts it in at the caret
 * (or over the image{…} picked again) · Back opens the helper again · Cancel drops it. */
void    ui_macroapp_pick_done(void);
/* Recording input ended (the menu hotkey, ui.c): the next enter goes back to that script and shows the lines in the
 * Insert Code box (Insert · Again · Cancel). */
void    ui_macroapp_record_ended(void);

#endif /* UI_MACROAPP_H */
