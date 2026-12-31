/*
 * hotkey.c — bindable-key name table + display/INI parse/format.
 * See driver/hotkey.h for the policy summary.
 */

#include "driver/hotkey.h"
#include "config/host_cfg.h"      /* host_vol_ours */
#include "host/seat.h"            /* seat_on — Switch Machine */
#include "tools/debug/config.h"   /* DEBUG_MODE — Power Off is debug-build only */

/* The action table (hotkey.h).  INI keys are stable strings — changing one
 * breaks saved SETUP.INI files. */
#define A(id, ini, label, help, cat) [HOTKEY_ACTION_##id] = { ini, label, help, HOTKEY_CAT_##cat }
const hotkey_action_info_t hotkey_actions[HOTKEY_ACTION_COUNT] = {
    /* open_setup / open_console became setup / debug_console when they got default
     * bindings (11-18): a saved "open_console = none" meant «nothing besides the fixed
     * Ctrl+Alt+B», and read under the new rule it would have unbound the console. */
    A(OPEN_MENU,    "menu",         "Open Menu",               "Open or close the OS Adapter menu.", GENERAL),
    A(OPEN_SETUP,   "setup",        "Open Setup",              "Open this Setup directly, without the menu.", GENERAL),
    A(OPEN_CONSOLE, "debug_console","Open Debug Console",      "Open the debug console.", GENERAL),
    A(PAUSE,        "pause",        "Pause / Resume",          "Pause the PC, or let a paused PC run again.", GENERAL),
    A(POWER_OFF,    "power_off",    "Power Off",               "Turn the PC off at once.  Unsaved work in the guest is lost.", GENERAL),
    A(SNAPSHOT_MGR, "snapshot_mgr", "Open Snapshot Manager",   "Open the Snapshot Manager directly.", CAPTURE),
    A(QUICK_SAVE,   "quick_save",   "Quick Save",              "Save to the Quick slot, replacing what was there.", CAPTURE),
    A(QUICK_LOAD,   "quick_load",   "Quick Load",              "Load the Quick slot.", CAPTURE),
    A(TAKE_SHOT,    "take_shot",    "Take Screenshot",         "Capture the current screen as a PNG image.", CAPTURE),
    A(OPEN_GALLERY, "open_gallery", "Open Screenshot Gallery", "Open the Screenshot Gallery directly.", CAPTURE),
    A(VIDEO_CAPTURE,"video_capture","Start/Stop Video Capture", "Start or stop recording the PC's screen and sound to a video.", CAPTURE),
    A(OPEN_VIDEO_FOLDER,"open_video_folder","Open Video Folder", "Open the list of recordings directly.", CAPTURE),
    A(OPEN_HOSTLOG, "open_hostlog", "Open Host Log",           "Open the Host Log viewer directly.", INSPECTION),
    A(OPEN_EXEC,    "open_exec",    "Open Execution State",    "Open the CPU state viewer (disassembly, registers, stack) directly.", INSPECTION),
    A(OPEN_MEMVIEW, "open_memview", "Open Memory Viewer",      "Open the guest memory viewer directly.", INSPECTION),
    A(MENU_PERF,    "perf_menu",    "Open Performance Menu",   "A small menu for Engine, Fast Forward and CPU Speed.", PERFORMANCE),
    A(FAST_FORWARD, "fast_forward", "Fast Forward On/Off",     "Turn Fast Forward on or off at the last picked rate.", PERFORMANCE),
    A(FF_X1,        "ff_x1",        "Fast Forward Off (x1)",   "Back to normal speed.", PERFORMANCE),
    A(FF_X2,        "ff_x2",        "Fast Forward x2",         "Fast Forward at x2.", PERFORMANCE),
    A(FF_X4,        "ff_x4",        "Fast Forward x4",         "Fast Forward at x4.", PERFORMANCE),
    A(FF_X8,        "ff_x8",        "Fast Forward x8",         "Fast Forward at x8.", PERFORMANCE),
    A(CPU_SPEED,    "cpu_speed",    "CPU Speed (Real-time/Max)", "Switch CPU Speed between Real-time and Max; a slower speed (1/2 - 1/64) goes back to Real-time.  JIT engine only.", PERFORMANCE),
    A(ENGINE_JIT,   "engine_jit",   "JIT (Translated)", "Run the PC on the JIT engine from now on.", PERFORMANCE),
    A(ENGINE_HV,    "engine_hv",    "Host CPU (Direct)", "Run the PC directly on the host CPU from now on.", PERFORMANCE),
    A(ENGINE_HYBRID,"engine_hybrid","Hybrid (Host CPU + JIT)", "Run the PC on Hybrid.  Starts at the next boot unless this boot is already Hybrid.", PERFORMANCE),
    A(MENU_DISPLAY, "menu_display", "Open Display Menu",       "A small menu for stretch mode, anti-aliasing and CRT effects.", DISPLAY),
    A(STRETCH,      "stretch",      "Stretch Mode (cycle)",    "Next stretch mode: Integer, Fit, Stretch.", DISPLAY),
    A(SCALE_CAP,    "scale_cap",    "Scale Cap (cycle)",       "Next integer scale cap: (auto), 1x .. 4x.", DISPLAY),
    A(AA,           "aa",           "Anti-aliasing On/Off",    "Turn anti-aliasing on or off.", DISPLAY),
    A(CRT,          "crt",          "CRT Effect On/Off",       "Turn the CRT effect on or off.", DISPLAY),
    A(SCANLINE,     "scanline",     "Scanline (cycle)",        "Next scanline strength: Off, Light, Medium, Strong.", DISPLAY),
    A(RGB_MASK,     "rgb_mask",     "RGB Mask (cycle)",        "Next RGB mask strength: Off, Light, Medium, Strong.", DISPLAY),
    A(SWITCH_MONITOR, "switch_monitor", "Switch Guest Monitor", "With a second video card: show the other guest monitor on this screen.", DISPLAY),
#define CDN_HELP " CDs are counted in IDE order."
    A(MENU_MEDIA,   "media_menu",   "Open Media Menu",         "A small menu to change or eject any floppy or CD.", MEDIA),
    A(MEDIA_CD1,    "media_cd1",    "Change CD 1",             "Open the Picker for CD 1's disc." CDN_HELP, MEDIA),
    A(MEDIA_CD2,    "media_cd2",    "Change CD 2",             "Open the Picker for CD 2's disc." CDN_HELP, MEDIA),
    A(MEDIA_CD3,    "media_cd3",    "Change CD 3",             "Open the Picker for CD 3's disc." CDN_HELP, MEDIA),
    A(MEDIA_CD4,    "media_cd4",    "Change CD 4",             "Open the Picker for CD 4's disc." CDN_HELP, MEDIA),
    A(MEDIA_FDA,    "media_fda",    "Change Floppy A",         "Open the Picker for floppy drive A.", MEDIA),
    A(MEDIA_FDB,    "media_fdb",    "Change Floppy B",         "Open the Picker for floppy drive B.", MEDIA),
    A(EJECT_CD1,    "eject_cd1",    "Eject CD 1",              "Take the disc out of CD 1." CDN_HELP, MEDIA),
    A(EJECT_CD2,    "eject_cd2",    "Eject CD 2",              "Take the disc out of CD 2." CDN_HELP, MEDIA),
    A(EJECT_CD3,    "eject_cd3",    "Eject CD 3",              "Take the disc out of CD 3." CDN_HELP, MEDIA),
    A(EJECT_CD4,    "eject_cd4",    "Eject CD 4",              "Take the disc out of CD 4." CDN_HELP, MEDIA),
    A(EJECT_FDA,    "eject_fda",    "Eject Floppy A",          "Take the disk out of floppy drive A.", MEDIA),
    A(EJECT_FDB,    "eject_fdb",    "Eject Floppy B",          "Take the disk out of floppy drive B.", MEDIA),
#undef CDN_HELP
    A(MOUSE_RELEASE,"mouse_release","Release Mouse / Key Grab", "Give the captured mouse and keyboard back to the desktop.  When they are not captured: capture them (as a click in the window does).", WINDOW),
    A(FULLSCREEN,   "fullscreen",   "Full Screen On/Off",      "Fill the screen, or go back to the window.", WINDOW),
    A(VOL_UP,       "volume_up",    "Volume Up",               "Turn this computer's sound up a step.", GENERAL),
    A(VOL_DOWN,     "volume_down",  "Volume Down",             "Turn this computer's sound down a step.", GENERAL),
    A(VOL_MUTE,     "volume_mute",  "Mute On/Off",             "Turn this computer's sound off, or on again.", GENERAL),
    A(MACRO_STOP,   "macro_stop",   "Stop / Resume Macros",    "Stop every macro at once: what is running ends and nothing new starts.  Press again to let them run.", MACRO),
    A(MACRO_APP,    "macro_app",    "Open Macro Editor",       "Pause the guest and open Input & Output Macro: the machine's macro scripts, to read and change.", MACRO),
    A(SWITCHER,     "switch_machine", "Switch Machine",        "Show everything that runs on this computer: go to another machine, start one more, or turn the computer off.", GENERAL),
};
#undef A

BOOLEAN hotkey_available(hotkey_action_t act)
{
    if (act == HOTKEY_ACTION_SWITCHER) return seat_on();
    return (act != HOTKEY_ACTION_VOL_UP && act != HOTKEY_ACTION_VOL_DOWN && act != HOTKEY_ACTION_VOL_MUTE) || host_vol_ours();
}

/* 핫키 페이지의 섹션 (사용자 11-22) — 그 설정이 사는 Setup 페이지의 소제목 · 들여 쓴 하위 행 그대로.
 *   sec = 이 행에서 새 소제목 (NULL = 앞 섹션에 이어서) · label = 페이지에서만 바꿔 쓰는 이름 (NULL = 핫키 이름).
 *   표에 없는 묶음은 섹션 없이 enum 순서. */
const hotkey_row_t hotkey_rows[] = {
    { HOTKEY_ACTION_SNAPSHOT_MGR,  "Snapshot",       NULL },   /* Tools ▶ Snapshots · Screenshots · Video Capture 와 같은 묶음 */
    { HOTKEY_ACTION_QUICK_SAVE,    NULL,             NULL },
    { HOTKEY_ACTION_QUICK_LOAD,    NULL,             NULL },
    { HOTKEY_ACTION_TAKE_SHOT,     "Screenshot",     NULL },
    { HOTKEY_ACTION_OPEN_GALLERY,  NULL,             NULL },
    { HOTKEY_ACTION_VIDEO_CAPTURE, "Video Capture",  NULL },
    { HOTKEY_ACTION_OPEN_VIDEO_FOLDER, NULL,         NULL },
    { HOTKEY_ACTION_MENU_PERF,     "Menu",           NULL },
    { HOTKEY_ACTION_ENGINE_JIT,    "Execution Engine", NULL },
    { HOTKEY_ACTION_CPU_SPEED,     NULL,             "  CPU Speed (cycle)" },   /* Main ▶ Execution Engine 의 들여 쓴 행 — JIT 의 하위 옵션 */
    { HOTKEY_ACTION_ENGINE_HV,     NULL,             NULL },
    { HOTKEY_ACTION_ENGINE_HYBRID, NULL,             NULL },
    { HOTKEY_ACTION_FAST_FORWARD,  "Fast Forward",   NULL },
    { HOTKEY_ACTION_FF_X1,         NULL,             NULL },
    { HOTKEY_ACTION_FF_X2,         NULL,             NULL },
    { HOTKEY_ACTION_FF_X4,         NULL,             NULL },
    { HOTKEY_ACTION_FF_X8,         NULL,             NULL },
    { HOTKEY_ACTION_MENU_DISPLAY,  "Menu",           NULL },
    { HOTKEY_ACTION_STRETCH,       "Scaling",        NULL },   /* Main ▶ Host Displays ▶ 모니터 페이지의 소제목 · 들여쓰기 */
    { HOTKEY_ACTION_SCALE_CAP,     NULL,             "  Scale Cap (cycle)" },
    { HOTKEY_ACTION_AA,            NULL,             "  Anti-aliasing On/Off" },
    { HOTKEY_ACTION_CRT,           "Effects",        NULL },
    { HOTKEY_ACTION_SCANLINE,      NULL,             "  Scanline (cycle)" },
    { HOTKEY_ACTION_RGB_MASK,      NULL,             "  RGB Mask (cycle)" },
    { HOTKEY_ACTION_SWITCH_MONITOR,"Guest Monitors", NULL },
    { HOTKEY_ACTION_FULLSCREEN,    NULL,             NULL },   /* Windowed Mode — Full Screen first, then the grab */
    { HOTKEY_ACTION_MOUSE_RELEASE, NULL,             NULL },
    { HOTKEY_ACTION_MENU_MEDIA,    "Menu",           NULL },
    { HOTKEY_ACTION_MEDIA_CD1,     "Change Disc",    NULL },
    { HOTKEY_ACTION_MEDIA_CD2,     NULL,             NULL },
    { HOTKEY_ACTION_MEDIA_CD3,     NULL,             NULL },
    { HOTKEY_ACTION_MEDIA_CD4,     NULL,             NULL },
    { HOTKEY_ACTION_MEDIA_FDA,     NULL,             NULL },
    { HOTKEY_ACTION_MEDIA_FDB,     NULL,             NULL },
    { HOTKEY_ACTION_EJECT_CD1,     "Eject Disc",     NULL },
    { HOTKEY_ACTION_EJECT_CD2,     NULL,             NULL },
    { HOTKEY_ACTION_EJECT_CD3,     NULL,             NULL },
    { HOTKEY_ACTION_EJECT_CD4,     NULL,             NULL },
    { HOTKEY_ACTION_EJECT_FDA,     NULL,             NULL },
    { HOTKEY_ACTION_EJECT_FDB,     NULL,             NULL },
};
const UINTN hotkey_row_count = sizeof hotkey_rows / sizeof hotkey_rows[0];

const char *const hotkey_cat_labels[HOTKEY_CAT_COUNT] = {
    "General", "Snapshot, Screenshot & Video", "Inspection Tools",
    "Performance & Fast Forward", "Display Scaling & Effects", "Floppy & CD Media",
    "Input & Output Macro", "Windowed Mode",
};
const char *const hotkey_cat_help[HOTKEY_CAT_COUNT] = {
    "Open the menu, Setup or the debug console; pause or power off the PC.",
    "Snapshots, screenshots and video recording.",
    "Host Log, CPU state and memory viewers.",
    "The Performance Menu, Fast Forward and CPU Speed.",
    "The Display Menu, scaling and CRT effects.",
    "The Media Menu; change or eject a floppy or CD.",
    "Stop every macro at once, or let them run again.",
    "Only when the machine runs in a window on a desktop: full screen and the mouse / keyboard grab.",
};

/* Defaults (2026-11-18 user): the menu keeps the Ctrl+Alt+Pause it had when it was
 * fixed; Setup and the debug console get a key out of the box — the console's is the
 * Ctrl+Alt+B it always had; power-off keeps Ctrl+Alt+End (§quit-chord, 11-01).
 * 2026-11-26 user: the mouse release keeps the fixed Ctrl+Alt+G it was; the Performance and Media menus
 * (used often) get P and M — their INI keys were renamed for it (hotkey_action_from_ini).
 * Everything else starts unbound. */
hotkey_binding_t hotkey_default_binding(hotkey_action_t act)
{
    hotkey_binding_t b = { 0, 0 };
    UINT8 ca = HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT;
    switch (act) {
    case HOTKEY_ACTION_OPEN_MENU:    b.mods = ca; b.key = KBD_KEY_PAUSE;    break;   /* Pause */
    case HOTKEY_ACTION_OPEN_SETUP:   b.mods = ca; b.key = 0x1F;             break;   /* S */
    case HOTKEY_ACTION_OPEN_CONSOLE: b.mods = ca; b.key = 0x30;             break;   /* B */
    case HOTKEY_ACTION_MOUSE_RELEASE: b.mods = ca; b.key = 0x22;            break;   /* G — the fixed chord it was (QEMU's) */
    case HOTKEY_ACTION_FULLSCREEN:   b.mods = ca; b.key = 0x21;             break;   /* F — QEMU's */
    case HOTKEY_ACTION_MENU_PERF:    b.mods = ca; b.key = 0x19;             break;   /* P (11-26 user: used often) */
    case HOTKEY_ACTION_MENU_MEDIA:   b.mods = ca; b.key = 0x32;             break;   /* M */
    case HOTKEY_ACTION_VOL_UP:       b.mods = ca; b.key = KBD_KEY_E0(0x48); break;   /* Up */
    case HOTKEY_ACTION_VOL_DOWN:     b.mods = ca; b.key = KBD_KEY_E0(0x50); break;   /* Down */
#if DEBUG_MODE >= 1
    case HOTKEY_ACTION_POWER_OFF:    b.mods = ca; b.key = KBD_KEY_E0(0x4F); break;   /* End */
#endif
    case HOTKEY_ACTION_SWITCHER:     b.mods = ca; b.key = KBD_KEY_E0(0x47); break;   /* Home */
    default: break;
    }
    return b;
}

const char *hotkey_action_ini_key(hotkey_action_t act)
{
    if ((UINT32)act >= HOTKEY_ACTION_COUNT) return NULL;
    return hotkey_actions[act].ini;
}

/* Bindable key table.  Lowercase names round-trip to INI; display
 * form is computed (single letter → upper, else first-char upper).
 *
 * Modifier keys (Ctrl/Alt/Shift) are deliberately absent — they're
 * not bindable as the trigger key. */
typedef struct { const char *name; UINT16 key; } keyname_t;

static const keyname_t names[] = {
    /* Letters */
    { "a", 0x1E }, { "b", 0x30 }, { "c", 0x2E }, { "d", 0x20 },
    { "e", 0x12 }, { "f", 0x21 }, { "g", 0x22 }, { "h", 0x23 },
    { "i", 0x17 }, { "j", 0x24 }, { "k", 0x25 }, { "l", 0x26 },
    { "m", 0x32 }, { "n", 0x31 }, { "o", 0x18 }, { "p", 0x19 },
    { "q", 0x10 }, { "r", 0x13 }, { "s", 0x1F }, { "t", 0x14 },
    { "u", 0x16 }, { "v", 0x2F }, { "w", 0x11 }, { "x", 0x2D },
    { "y", 0x15 }, { "z", 0x2C },

    /* Number row (top of keyboard) */
    { "1", 0x02 }, { "2", 0x03 }, { "3", 0x04 }, { "4", 0x05 },
    { "5", 0x06 }, { "6", 0x07 }, { "7", 0x08 }, { "8", 0x09 },
    { "9", 0x0A }, { "0", 0x0B },

    /* Function keys */
    { "f1",  0x3B }, { "f2",  0x3C }, { "f3",  0x3D }, { "f4",  0x3E },
    { "f5",  0x3F }, { "f6",  0x40 }, { "f7",  0x41 }, { "f8",  0x42 },
    { "f9",  0x43 }, { "f10", 0x44 }, { "f11", 0x57 }, { "f12", 0x58 },

    /* Navigation / editing (E0-prefixed) */
    { "ins",   KBD_KEY_E0(0x52) },
    { "del",   KBD_KEY_E0(0x53) },
    { "home",  KBD_KEY_E0(0x47) },
    { "end",   KBD_KEY_E0(0x4F) },
    { "pgup",  KBD_KEY_E0(0x49) },
    { "pgdn",  KBD_KEY_E0(0x51) },
    { "up",    KBD_KEY_E0(0x48) },
    { "down",  KBD_KEY_E0(0x50) },
    { "left",  KBD_KEY_E0(0x4B) },
    { "right", KBD_KEY_E0(0x4D) },

    /* Whitespace / common others */
    { "space",     0x39 },
    { "backspace", 0x0E },
    { "tab",       0x0F },
    { "enter",     0x1C },
    { "pause",     KBD_KEY_PAUSE },
};
#define NAMES_COUNT (sizeof(names) / sizeof(names[0]))

/* ------------------------------------------------------------------ */
/* Small string helpers (avoid pulling config/ini.h into driver layer).    */

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static BOOLEAN ieq(const char *a, const char *b)
{
    if (!a || !b) return FALSE;
    while (*a && *b) {
        if (lc(*a) != lc(*b)) return FALSE;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static UINTN scopy(char *dst, UINTN cap, UINTN n, const char *s)
{
    while (s && *s && n + 1 < cap) dst[n++] = *s++;
    return n;
}

/* ------------------------------------------------------------------ */

const char *hotkey_keyname(UINT16 key)
{
    if (key == 0) return NULL;
    for (UINTN i = 0; i < NAMES_COUNT; i++)
        if (names[i].key == key) return names[i].name;
    return NULL;
}

UINT16 hotkey_keyname_lookup(const char *name)
{
    if (!name || !*name) return 0;
    for (UINTN i = 0; i < NAMES_COUNT; i++)
        if (ieq(names[i].name, name)) return names[i].key;
    return 0;
}

BOOLEAN hotkey_key_is_modifier(UINT16 key)
{
    return key == 0x1D                  /* L Ctrl  */
        || key == KBD_KEY_E0(0x1D)      /* R Ctrl  */
        || key == 0x38                  /* L Alt   */
        || key == KBD_KEY_E0(0x38)      /* R Alt   */
        || key == 0x2A                  /* L Shift */
        || key == 0x36;                 /* R Shift */
}

/* Format helpers.  display_form=TRUE → "Ctrl+Alt+Ins" with mod and key
 * caps; display_form=FALSE → "ctrl+alt+ins" lowercase for INI.        */
static void format_chord(const hotkey_binding_t *b, BOOLEAN display_form,
                         char *out, UINTN cap)
{
    if (cap == 0) return;
    out[0] = 0;
    if (b && hotkey_is_auto(b)) {
        UINTN n = scopy(out, cap, 0, display_form ? "(auto)" : "auto");
        out[n] = 0;
        return;
    }
    if (!b || b->key == 0) {
        /* 표시 = "(none)" (Setup 의 다른 빈 슬롯 컨벤션과 일치).
         * INI = "none" (parser 는 "(none)" / "(unbound)" 도 호환). */
        const char *empty = display_form ? "(none)" : "none";
        UINTN n = scopy(out, cap, 0, empty);
        out[n] = 0;
        return;
    }

    UINTN n = 0;
    if (b->mods & HOTKEY_MOD_CTRL)
        n = scopy(out, cap, n, display_form ? "Ctrl+"  : "ctrl+");
    if (b->mods & HOTKEY_MOD_ALT)
        n = scopy(out, cap, n, display_form ? "Alt+"   : "alt+");
    if (b->mods & HOTKEY_MOD_SHIFT)
        n = scopy(out, cap, n, display_form ? "Shift+" : "shift+");

    const char *kn = hotkey_keyname(b->key);
    if (!kn) {
        /* Encoding lost its name table entry (shouldn't happen for
         * data written by us — parser rejects unknowns).  Render the
         * raw hex so the user sees something rather than a blank. */
        const char *hex = "0123456789ABCDEF";
        if (n + 5 < cap) {
            out[n++] = '0'; out[n++] = 'x';
            out[n++] = hex[(b->key >> 12) & 0xF];
            out[n++] = hex[(b->key >> 8)  & 0xF];
            out[n++] = hex[(b->key >> 4)  & 0xF];
            out[n++] = hex[ b->key        & 0xF];
        }
    } else if (display_form) {
        /* Single letter → uppercase whole; else first-char upper. */
        if (kn[0] && !kn[1] && kn[0] >= 'a' && kn[0] <= 'z') {
            if (n + 1 < cap) out[n++] = (char)(kn[0] - 32);
        } else {
            if (kn[0] && n + 1 < cap)
                out[n++] = (kn[0] >= 'a' && kn[0] <= 'z')
                           ? (char)(kn[0] - 32) : kn[0];
            for (const char *p = kn + 1; *p && n + 1 < cap; p++)
                out[n++] = *p;
        }
    } else {
        n = scopy(out, cap, n, kn);
    }
    out[n] = 0;
}

void hotkey_format_display(const hotkey_binding_t *b, char *out, UINTN cap)
{
    format_chord(b, TRUE, out, cap);
}

void hotkey_format_ini(const hotkey_binding_t *b, char *out, UINTN cap)
{
    format_chord(b, FALSE, out, cap);
}

/* Parse "ctrl+alt+ins" / "none" / "" / "(unbound)" → binding.  No
 * allocation — uses a small fixed buffer for token splitting. */
BOOLEAN hotkey_parse(const char *s, hotkey_binding_t *out)
{
    if (!out) return FALSE;
    out->mods = 0;
    out->key  = 0;

    if (!s) return TRUE;
    /* Skip leading whitespace */
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return TRUE;
    if (ieq(s, "none") || ieq(s, "(none)") || ieq(s, "(unbound)")) return TRUE;
    if (ieq(s, "auto") || ieq(s, "(auto)")) { *out = hotkey_auto(); return TRUE; }

    UINT8  mods = 0;
    UINT16 key  = 0;
    char tok[16];
    UINTN tn = 0;

    for (;;) {
        char c = *s;
        if (c == '+' || c == 0 || c == ' ' || c == '\t') {
            if (tn == 0) {
                if (c == 0) break;
                s++;
                continue;
            }
            tok[tn] = 0;
            tn = 0;
            if      (ieq(tok, "ctrl"))  mods |= HOTKEY_MOD_CTRL;
            else if (ieq(tok, "alt"))   mods |= HOTKEY_MOD_ALT;
            else if (ieq(tok, "shift")) mods |= HOTKEY_MOD_SHIFT;
            else {
                if (key) { out->mods = 0; out->key = 0; return FALSE; }
                key = hotkey_keyname_lookup(tok);
                if (!key) { out->mods = 0; out->key = 0; return FALSE; }
            }
            if (c == 0) break;
            s++;
            continue;
        }
        if (tn + 1 >= sizeof(tok)) { out->mods = 0; out->key = 0; return FALSE; }
        tok[tn++] = c;
        s++;
    }

    if (!key) { out->mods = 0; out->key = 0; return FALSE; }

    /* Policy: at least one of Ctrl/Alt required. */
    if (!(mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT))) {
        out->mods = 0; out->key = 0; return FALSE;
    }

    out->mods = mods;
    out->key  = key;
    return TRUE;
}

/* INI key → action.  menu_perf → perf_menu and menu_media → media_menu (renamed 11-26 when they got default
 * bindings) are still read under the old name, as *legacy: a file written before says «none» for every action that had no default then, which is not the user
 * unbinding it — the caller drops a legacy «none» and keeps a real chord the user had put there. */
int hotkey_action_from_ini(const char *key, BOOLEAN *legacy)
{
    static const struct { const char *old; hotkey_action_t a; } renamed[] = {
        { "menu_perf",  HOTKEY_ACTION_MENU_PERF  },
        { "menu_media", HOTKEY_ACTION_MENU_MEDIA },
    };
    *legacy = FALSE;
    for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++)
        if (hotkey_actions[i].ini && ieq(key, hotkey_actions[i].ini)) return (int)i;
    for (UINT32 i = 0; i < sizeof renamed / sizeof renamed[0]; i++)
        if (ieq(key, renamed[i].old)) { *legacy = TRUE; return (int)renamed[i].a; }
    return -1;
}
