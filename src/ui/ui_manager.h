#ifndef UI_MANAGER_H
#define UI_MANAGER_H

#include <efi.h>
#include "render/surface.h"

/*
 * ui_manager.h — OS Adapter Manager: the screen that comes up with no machine
 * (GRUB's Manager entry, `osa.machine` empty — DESIGN-INSTALL-LAYOUT.md stage 4).
 * Lists the install folder's machines and starts one.
 *
 * Drawn with ui_gfx at the monitor's own resolution, not the 720×400 Setup grid:
 * it sits above every machine, so it does not wear any machine's period look.
 * The floor is a SYSLINUX-vesamenu screen (wallpaper · shadowed text · a box the
 * wallpaper shows through · translucent selection bar).
 */

/* Scan <install>/machines/, load the wallpaper (<assets>/ASSETS/MANAGER.PNG, a
 * placeholder when absent) and size everything to the surface (w × h). */
void ui_manager_init(const char *install_dir, UINT32 w, UINT32 h);

/* osa-install: next to this program (the dev-box's build/), else the package's.  NULL = missing.  (Linux) */
const char *osa_install_path(void);

/* UI_MODE_MANAGER input (ui_tick drains the queue into it). */
void ui_manager_handle_key(UINT16 key, BOOLEAN down, BOOLEAN shift);   /* shift: held at the event */
/* Settings ▶ Hotkey Bindings is taking a chord: the hotkeys themselves stay quiet. */
BOOLEAN ui_manager_hotkey_capturing(void);

/* §mgr-mouse — the Setup rules: the pointer over a row selects it, a left click =
 * Enter (on a machine's «>» = its menu), a right click = Esc, the wheel = ↑↓.
 * The router integrates the motion into the cursor (bounds = the screen, set by
 * ui_manager_init); the tick polls it for hover. */
void ui_manager_handle_button(UINT8 button, BOOLEAN down);          /* 0 left · 1 right · 2 middle */
void ui_manager_handle_wheel(INT8 delta);                           /* + = away from the user (up) */

/* The pointer, onto the presenter's output at (ox, oy) = where the Manager surface
 * sits in it.  Not drawn until the mouse has moved (a keyboard-only screen shows no
 * stray arrow).  The token changes whenever the drawn pointer would. */
rect_t ui_manager_pointer_onto(surface_t *out, INT32 ox, INT32 oy);
UINT64 ui_manager_pointer_token(void);

/* Redraw when something changed; carry out a chosen action (start = re-exec). */
void ui_manager_tick(void);

/* §multi on bare metal (host/seat.h) — for the switcher (ui_switcher.c) in whichever program has the screen, the Manager or a
 * machine.  All on the presenter; `why` = the refusal.  On success the screen is the new program's from that moment. */
typedef struct { char name[64], info[48]; } mgr_off_t;
int     ui_manager_off_machines(mgr_off_t *out, int cap);                     /* the machines that do not run */
enum { MGR_START_NO = 0, MGR_START_YES, MGR_START_ASK };                        /* ASK = no processor core is free for it (why = the question's text) */
int     ui_manager_start_beside(const char *machine, BOOLEAN anyway, char *why, UINTN cap);
BOOLEAN ui_manager_open_beside(char *why, UINTN cap);                         /* the Manager itself */
void    ui_manager_say(const char *say, BOOLEAN bad);                         /* the Manager's status line */

#endif /* UI_MANAGER_H */
