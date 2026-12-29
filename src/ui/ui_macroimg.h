#ifndef UI_MACROIMG_H
#define UI_MACROIMG_H
/*
 * ui_macroimg.h — the macro editor's File ▶ Images... (DESIGN-MACRO.md §11.6 · §11.16): the pixel files in
 * MACRO/SCREEN — what each holds (its areas, drawn), which script lines use it, and deleting them, one or every unused
 * one.  The window reads the folder and the scripts when it opens (the editor's text for the open script, unsaved
 * changes and all).
 */
#include <efi.h>
#include "render/surface.h"

void    ui_macroimg_open(const char *open_name, const char *open_text, UINT32 open_len);
BOOLEAN ui_macroimg_is_open(void);
void    ui_macroimg_close(void);

void    ui_macroimg_key(UINT16 key, BOOLEAN shift);
void    ui_macroimg_click(INT32 col, INT32 row);
void    ui_macroimg_wheel(INT32 notches);
/* Once a tick while no modal is up (its own confirm boxes' answers): 0 = nothing · 1 = it deleted (draw again) ·
 * 2 = it deleted a file that a script uses (read the macros again too). */
UINT32  ui_macroimg_tick(void);
void    ui_macroimg_draw(surface_t *s);
void    ui_macroimg_botbar(surface_t *s);

/* Enter on a use: the script line to go to — once (the window has closed). */
BOOLEAN ui_macroimg_take_goto(char *file, UINTN cap, UINT32 *line);

#endif /* UI_MACROIMG_H */
