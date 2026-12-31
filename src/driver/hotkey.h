#ifndef DRIVER_HOTKEY_H
#define DRIVER_HOTKEY_H

#include <efi.h>
#include "driver/kbd_dev.h"

/*
 * Hotkey bindings — user-configurable hypervisor shortcut keys.
 *
 * Stored in setup_cfg.hotkeys[].  Edited via Setup > Tools > Hotkey
 * Bindings.  Dispatched from driver/input_router on a chord rising
 * edge while a guest is running.
 *
 * Every hotkey is an action below — the menu's Ctrl+Alt+Pause too, which was
 * fixed until 2026-11-18 (user: the install default, rebindable; Del at POST
 * always reaches Setup, so the menu's key may even be unbound).  The debug
 * console's Ctrl+Alt+B and power-off's Ctrl+Alt+End are defaults the same way.
 *
 * Policy: at least one of Ctrl/Alt is required on a bound key —
 * modifier-less bindings would steal keystrokes from the guest.
 * Bare modifiers themselves (Ctrl/Alt/Shift) are non-bindable;
 * hotkey_keyname returns NULL for them.
 */

/* Every bindable action.  The table that names them (INI key, label, help,
 * category) is hotkey.c's hotkey_actions[] — Setup's pages, the SETUP.INI
 * [hotkeys] section and input_router's dispatch all follow it
 * (docs/host/DESIGN-SETUP-LAYOUT.md §3.7).  Order = order on the pages. */
typedef enum {
    /* General */
    HOTKEY_ACTION_OPEN_MENU = 0,       /* default Ctrl+Alt+Pause — the OS Adapter menu (ui_toggle) */
    HOTKEY_ACTION_OPEN_SETUP,          /* default Ctrl+Alt+S */
    HOTKEY_ACTION_OPEN_CONSOLE,        /* default Ctrl+Alt+B */
    HOTKEY_ACTION_PAUSE,
    HOTKEY_ACTION_POWER_OFF,           /* default Ctrl+Alt+End */
    /* Snapshot */
    HOTKEY_ACTION_SNAPSHOT_MGR,        /* open Snapshot Manager */
    HOTKEY_ACTION_QUICK_SAVE,          /* save to the Quick slot */
    HOTKEY_ACTION_QUICK_LOAD,          /* load the Quick slot */
    /* Screenshot · Video Capture (same category as Snapshot — HOTKEY_CAT_CAPTURE) */
    HOTKEY_ACTION_TAKE_SHOT,           /* immediate PNG capture */
    HOTKEY_ACTION_OPEN_GALLERY,        /* open Screenshot Gallery */
    HOTKEY_ACTION_VIDEO_CAPTURE,       /* §vidcap — start / stop a recording (no default) */
    HOTKEY_ACTION_OPEN_VIDEO_FOLDER,   /* §vidcap — the gallery screen over VIDEO/ */
    /* Inspection */
    HOTKEY_ACTION_OPEN_HOSTLOG,
    HOTKEY_ACTION_OPEN_EXEC,
    HOTKEY_ACTION_OPEN_MEMVIEW,
    /* Performance */
    HOTKEY_ACTION_MENU_PERF,           /* quick menu — Engine · Fast Forward · CPU Speed */
    HOTKEY_ACTION_FAST_FORWARD,        /* on/off at the Setup rate (ff_rate) */
    HOTKEY_ACTION_FF_X1,
    HOTKEY_ACTION_FF_X2,
    HOTKEY_ACTION_FF_X4,
    HOTKEY_ACTION_FF_X8,
    HOTKEY_ACTION_CPU_SPEED,           /* Real-time <-> Max */
    HOTKEY_ACTION_ENGINE_JIT,          /* §hybrid — Main > Execution Engine, live (ff_x* 와 같은 «값 바로 고르기» 꼴) */
    HOTKEY_ACTION_ENGINE_HV,
    HOTKEY_ACTION_ENGINE_HYBRID,
    /* Display (Main > Host Displays) */
    HOTKEY_ACTION_MENU_DISPLAY,        /* quick menu — stretch · effects */
    HOTKEY_ACTION_STRETCH,             /* cycle Integer -> Fit -> Stretch */
    HOTKEY_ACTION_SCALE_CAP,           /* cycle */
    HOTKEY_ACTION_AA,                  /* toggle */
    HOTKEY_ACTION_CRT,                 /* toggle */
    HOTKEY_ACTION_SCANLINE,            /* cycle */
    HOTKEY_ACTION_RGB_MASK,            /* cycle */
    HOTKEY_ACTION_SWITCH_MONITOR,      /* §dual-head — show the other guest monitor (one host output) */
    /* Media — Change opens the Picker for that drive; Eject empties it.  CD n =
     * the n-th CD-ROM drive in IDE order (PM, PS, SM, SS), not an IDE position:
     * with CDs on Primary Slave and Secondary Master those are CD 1 and CD 2.
     * Order inside each group = the `which` of ui_request_media_picker
     * (0..3 = CD 1..4, 4/5 = floppy A/B). */
    HOTKEY_ACTION_MENU_MEDIA,          /* quick menu — change / eject any drive */
    HOTKEY_ACTION_MEDIA_CD1, HOTKEY_ACTION_MEDIA_CD2, HOTKEY_ACTION_MEDIA_CD3, HOTKEY_ACTION_MEDIA_CD4,
    HOTKEY_ACTION_MEDIA_FDA, HOTKEY_ACTION_MEDIA_FDB,
    HOTKEY_ACTION_EJECT_CD1, HOTKEY_ACTION_EJECT_CD2, HOTKEY_ACTION_EJECT_CD3, HOTKEY_ACTION_EJECT_CD4,
    HOTKEY_ACTION_EJECT_FDA, HOTKEY_ACTION_EJECT_FDB,
    /* General, added after the table above (enum order = the General page order: it lists last there) */
    HOTKEY_ACTION_MOUSE_RELEASE,       /* default Ctrl+Alt+G — release the captured mouse, else keyboard grab on/off (§mouse-capture · §kbd-grab) */
    HOTKEY_ACTION_FULLSCREEN,          /* default Ctrl+Alt+F — the desktop window full screen on/off (§win-size · a monitor's picture on bare metal) */
    HOTKEY_ACTION_VOL_UP,              /* default Ctrl+Alt+Up / Down — §host-vol, bare metal only (hotkey_available) */
    HOTKEY_ACTION_VOL_DOWN,
    HOTKEY_ACTION_VOL_MUTE,
    /* Macro (Tools ▶ Input & Output Macro · docs/host/DESIGN-MACRO.md §7) */
    HOTKEY_ACTION_MACRO_STOP,          /* the kill switch — stop every macro / let them run again (no default) */
    HOTKEY_ACTION_MACRO_APP,           /* the macro app (Layer 3 · DESIGN-MACRO §11) straight from the guest (no default) */
    HOTKEY_ACTION_SWITCHER,            /* default Ctrl+Alt+Home — §multi, bare metal only: the switcher between running machines (ui/ui_switcher.h) */
    HOTKEY_ACTION_COUNT,
} hotkey_action_t;

typedef enum {
    HOTKEY_CAT_GENERAL = 0,
    HOTKEY_CAT_CAPTURE,                /* Snapshots · Screenshots · Video Capture — one page, a section each */
    HOTKEY_CAT_INSPECTION,
    HOTKEY_CAT_PERFORMANCE,
    HOTKEY_CAT_DISPLAY,
    HOTKEY_CAT_MEDIA,
    HOTKEY_CAT_MACRO,                  /* Tools ▶ Input & Output Macro — the kill switch */
    HOTKEY_CAT_WINDOW,                 /* box mode only — a window on a desktop (2026-12-08 user: grouped apart) */
    HOTKEY_CAT_COUNT,
} hotkey_cat_t;

typedef struct {
    const char *ini;      /* SETUP.INI [hotkeys] key — stable, saved files use it */
    const char *label;    /* Setup row */
    const char *help;     /* Setup right panel */
    UINT8       cat;      /* hotkey_cat_t */
} hotkey_action_info_t;

extern const hotkey_action_info_t hotkey_actions[HOTKEY_ACTION_COUNT];
extern const char *const          hotkey_cat_labels[HOTKEY_CAT_COUNT];
extern const char *const          hotkey_cat_help[HOTKEY_CAT_COUNT];

/* A category page's sections (Setup ▶ Hotkey Bindings and Manager ▶ Settings ▶ Hotkey
 * Bindings — one table): sec = a new subtitle at this row (NULL = goes on) · label = the
 * name on that page (NULL = hotkey_actions[a].label).  Actions not here: enum order, no
 * sections. */
typedef struct { hotkey_action_t a; const char *sec, *label; } hotkey_row_t;
extern const hotkey_row_t hotkey_rows[];
extern const UINTN        hotkey_row_count;

#define HOTKEY_MOD_CTRL   0x01
#define HOTKEY_MOD_ALT    0x02
#define HOTKEY_MOD_SHIFT  0x04

/* key uses the kbd_dev UINT16 encoding (raw scancode or KBD_KEY_E0).
 * key == 0 = unbound (mods ignored). */
typedef struct {
    UINT8  mods;
    UINT16 key;
} hotkey_binding_t;

/* (auto) — a MACHINE's binding that takes the user's own (OS Adapter Manager ▶
 * Settings ▶ Hotkey Bindings · config/pref_cfg.h · DESIGN-SETUP-LAYOUT §4.2).
 * key 0 with these mods; never a live chord — setup_cfg_hotkey() resolves it.
 * The user layer itself has no (auto). */
#define HOTKEY_MODS_AUTO  0xFF
static inline hotkey_binding_t hotkey_auto(void) { hotkey_binding_t b = { HOTKEY_MODS_AUTO, 0 }; return b; }
static inline BOOLEAN hotkey_is_auto(const hotkey_binding_t *b) { return b->key == 0 && b->mods == HOTKEY_MODS_AUTO; }
static inline BOOLEAN hotkey_same(const hotkey_binding_t *a, const hotkey_binding_t *b)
{ return a->key ? (a->key == b->key && a->mods == b->mods) : (!b->key && hotkey_is_auto(a) == hotkey_is_auto(b)); }

/* FALSE = this run does not have the action: no row on the pages, and its chord is left alone — the volume in a
 * window on a desktop (the desktop's own). */
/* The way back to the host and the one to the other machines: they can be changed, not turned off. */
static inline BOOLEAN hotkey_never_none(int act) { return act == HOTKEY_ACTION_OPEN_MENU || act == HOTKEY_ACTION_SWITCHER; }
/* Not the machine's: one key for all of them, set in OS Adapter Manager ▶ Settings only (2026-12-31 user). */
static inline BOOLEAN hotkey_app_wide(int act) { return act == HOTKEY_ACTION_SWITCHER; }
BOOLEAN hotkey_available(hotkey_action_t act);

/* The build's default binding for an action (key 0 = unbound) — the user layer's
 * factory value. */
hotkey_binding_t hotkey_default_binding(hotkey_action_t act);

/* Cap for both display and INI forms — fits "Ctrl+Alt+Shift+Backspace". */
#define HOTKEY_STR_MAX  32

/* INI key name for a given action ("snapshot_mgr", "quick_save", ...). */
const char *hotkey_action_ini_key(hotkey_action_t act);

/* INI key → action (-1 = unknown).  *legacy = TRUE for a name the action had BEFORE it got a default binding — the
 * caller takes only a real chord from it: that file's «none» meant «no default then», not «the user unbound it». */
int hotkey_action_from_ini(const char *key, BOOLEAN *legacy);

/* Lowercase canonical name for `key` ("ins", "f1", "a"), or NULL if
 * `key` is non-bindable (modifier itself, unmapped). */
const char *hotkey_keyname(UINT16 key);

/* Reverse — returns key encoding or 0 if `name` is unknown.  CI. */
UINT16 hotkey_keyname_lookup(const char *name);

/* "Ctrl+Alt+Ins" / "(none)" / "(auto)" — for the Setup value cell. */
void hotkey_format_display(const hotkey_binding_t *b, char *out, UINTN cap);

/* "ctrl+alt+ins" / "none" / "auto" — for the INI file. */
void hotkey_format_ini(const hotkey_binding_t *b, char *out, UINTN cap);

/* Parse INI text into *out.  Accepts "auto" / "(auto)" (hotkey_auto), "none", "(unbound)", empty
 * string, or "<mods+>+<key>" (case-insensitive, +-separated).
 * Returns FALSE on unknown key or missing Ctrl/Alt modifier.
 * On FALSE *out is zeroed. */
BOOLEAN hotkey_parse(const char *s, hotkey_binding_t *out);

/* TRUE if `key` is a bare modifier scancode (LCtrl/RCtrl/LAlt/RAlt/
 * LShift/RShift).  The Setup capture UI uses this to accumulate
 * modifier display without committing the binding. */
BOOLEAN hotkey_key_is_modifier(UINT16 key);

#endif /* DRIVER_HOTKEY_H */
