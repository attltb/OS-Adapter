#ifndef UI_MACROINS_H
#define UI_MACROINS_H
/*
 * ui_macroins.h — the macro editor's Insert window (DESIGN-MACRO.md §11.11 · §11.15 · §mac-ins).  F2: five groups —
 * Rules · Triggers · Conditions · Actions · Data — and the code each item puts in.  What a piece needs from another group stays a
 * blank, <trigger> · <condition> · <action> · <image> · <event>, which is not Lua (a file with one does not run); F2 on a
 * blank opens this window where its items are and the item chosen takes the blank's place.
 *
 * The window only chooses.  The editor (ui_macroapp.c) asks the values an item has ({1} · {2} in its code), shows the
 * Insert Code box and puts the code in.
 */
#include <efi.h>
#include "render/surface.h"

/* what a piece of code is — the blank it fills (an item of a kind fills only that kind's blank) */
typedef enum { MI_RULE, MI_TRIGGER, MI_COND, MI_ACTION, MI_IMAGE, MI_EVENT, MI_KEY, MI_VALUE, MI_KINDS } mins_kind_t;   /* MI_VALUE: fills no blank (ev.x …) */
/* what the editor does instead of code */
typedef enum { MS_CODE, MS_PICK, MS_RECORD } mins_special_t;
/* how a value is written: a Lua string ("…", the text escaped) · a number · a name (letters, digits, _) · as typed */
typedef enum { MA_STR, MA_TEXT, MA_NUM, MA_NAME, MA_RAW, MA_HOTKEY, MA_KEY } mins_ask_t;   /* MA_KEY: pressed, not typed */

typedef struct {
    UINT8       cat;            /* 0 Rules · 1 Triggers · 2 Conditions · 3 Actions · 4 Data */
    const char *group;          /* its heading in the list (NULL = under the one before) */
    const char *label;
    const char *desc;           /* one or two lines for people */
    const char *code;           /* the code: {1} {2} = the values asked · <blank>s · '\n' = a new line (indented as the caret's) */
    UINT8       kind;           /* mins_kind_t */
    UINT8       special;        /* mins_special_t */
    const char *ask[2];         /* the questions for {1} · {2} (NULL = none) */
    const char *def[2];         /* their first values */
    UINT8       how[2];         /* mins_ask_t */
} mins_item_t;

/* the blank's name ("trigger" …) → its kind · MI_KINDS = not a blank of ours */
mins_kind_t ui_macroins_blank_kind(const char *name, UINT32 n);
const char *ui_macroins_blank_name(mins_kind_t k);
void        ui_macroins_pick_label(BOOLEAN again);   /* on an image(...) / image{...}: «edit this one» */

/* Open on the item last chosen, or — `blank` < MI_KINDS — where that blank's items are (the others are dimmed). */
void    ui_macroins_open(mins_kind_t blank);
BOOLEAN ui_macroins_is_open(void);
void    ui_macroins_close(void);
BOOLEAN ui_macroins_comment(void);                  /* the window's «With a comment line» */

void    ui_macroins_key(UINT16 key, BOOLEAN shift);
void    ui_macroins_click(INT32 col, INT32 row);
void    ui_macroins_hover(INT32 col, INT32 row);
void    ui_macroins_wheel(INT32 notches);
void    ui_macroins_draw(surface_t *s);             /* the box (the editor draws the bottom bar: ui_macroins_botbar) */
void    ui_macroins_botbar(surface_t *s);

/* The item chosen (Enter · a click on the chosen one) — once; NULL = none yet / the window was closed. */
const mins_item_t *ui_macroins_take(void);

#endif /* UI_MACROINS_H */
