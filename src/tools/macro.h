#ifndef TOOLS_MACRO_H
#define TOOLS_MACRO_H

#include <efi.h>
#include <stddef.h>

/*
 * macro.h — Tools ▶ Input & Output Macro: the rule engine (docs/host/DESIGN-MACRO.md).
 *
 * Rules are Lua files in the machine folder's MACRO folder (.LUA files, read in name order into one Lua state).  A rule =
 * trigger(s) + optional condition + an action run as a coroutine, so `sleep` · `wait_text` · `press` wait
 * without blocking anything.  Every wait and timer is in GUEST time (§mac-gtime): a paused guest pauses the macros.
 * Macro state is not part of a snapshot (§mac-snap).
 *
 * One engine thread runs all the Lua; the rest of the VMM only posts to it (hotkeys, machine events) or reads the
 * rule table it publishes (Setup).  A machine with no .LUA file in MACRO starts no thread and costs nothing
 * (§absent-dev).  Phase 1 (§9): hotkey · timer · machine · text-screen triggers; key / mouse input, log, toast,
 * sound and screenshot actions.
 */

/* vmm_main, once the machine is built and before the guest's first instruction: read MACRO/ and start the engine
 * when there is a rule.  loaded_from_snapshot — the run resumes a snapshot (machine("start") still fires). */
void macro_init(BOOLEAN loaded_from_snapshot);

/* A machine event for machine("…") triggers — "snapshot_loaded" (snapshot.c).  Any thread. */
void macro_post_machine(const char *what);

/* input_router, on the input thread, while a guest hotkey could fire (RUNNING / PAUSED_NO_UI): the rules' own
 * hotkey("Ctrl+Alt+…") chords.  mods = HOTKEY_MOD_* held now · taken = a bound hotkey fired on this key event
 * (it wins: the rule's chord only updates its edge).  TRUE = one fired; *release = its key, to be taken out of the
 * guest's view as the bound hotkeys' keys are. */
BOOLEAN macro_hotkey_poll(UINT8 mods, BOOLEAN taken, BOOLEAN (*pressed)(UINT16 key), UINT16 *release);

/* The kill switch (hotkey macro_stop): running actions end, nothing new starts — again: macros run again. */
void macro_kill_toggle(void);

/* Setup ▶ Tools ▶ Input & Output Macro ------------------------------------------------------------------------ */

BOOLEAN macro_engine_up(void);          /* FALSE before a machine runs (pre-VM Setup) */
BOOLEAN macro_enabled(void);            /* Run Macros (the setting, or the kill switch since) */
void    macro_set_enabled(BOOLEAN on);
/* Read MACRO/ again (running actions end).  Waits for the engine (up to a second); starts it if it was not up.
 * FALSE = it did not answer in time. */
BOOLEAN macro_reload(void);

/* A screen condition was saved, changed or deleted (MACRO/SCREEN/ — the editor, Setup): the engine reads the ones it
 * uses again, keeping the rules and what runs. */
void    macro_screen_changed(void);
void    macro_frame_published(void);       /* a guest picture was published — its thread (§11.31) */
void    macro_stop_actions(void);       /* end what is running; the rules stay as they are */

/* Run a rule now (Setup's Run Now) — as invoke(name) would, when the guest runs next. */
void    macro_rule_run(UINT32 i);

/* key() · mouse_btn() · wheel() triggers (§11.19) — the input threads ask before the guest gets the input.
 * g_macro_in_n = 0: no such trigger (the hooks cost a load).  macro_in_key → TRUE = keep it from the guest;
 * macro_in_mouse → the buttons the guest gets (*dz = 0: the wheel kept). */
extern volatile int g_macro_in_n;
BOOLEAN macro_in_key(UINT16 key, BOOLEAN down, BOOLEAN (*pressed)(UINT16 key));
UINT8   macro_in_mouse(UINT8 buttons, INT8 *dz);

/* Record Input (§mac-rec · §11.14 · macro_rec.c) — the editor's Insert ▶ Record Input: ui.c's recording mode ---- */
extern volatile BOOLEAN g_macro_rec_on;
extern __thread BOOLEAN g_macro_rec_self;       /* set on the macro engine's thread */
void    macro_rec_key(UINT16 key, BOOLEAN down);                     /* kbd_dev, while the key goes to the guest */
void    macro_rec_mouse(INT16 dx, INT16 dy, INT8 dz, UINT8 buttons);  /* mouse_dev, while the guest has the mouse */
BOOLEAN macro_rec_active(void);
void    macro_rec_start(void);                                        /* running actions end; no rule starts until … */
void    macro_rec_end(void);                                          /* … the menu hotkey: no more notes */
char   *macro_rec_finish(char *why, size_t wcap);                     /* the lines (malloc · free them) · NULL = none: why */
void    macro_rec_hotkey_taken(UINT16 key);                           /* a guest hotkey ignored while recording: left out */
const char *macro_key_name(UINT16 key);         /* the engine's name for a key (NULL = a character key) */
int     macro_key_char(UINT16 key, BOOLEAN shift);   /* the ASCII it types (US) · 0 = none */

/* The macro app (§mac-app) --------------------------------------------------------------------------------- */
const char *macro_api_name(UINT32 i);           /* the i-th name a script can call · NULL past the end */
BOOLEAN macro_file_on(const char *name);        /* a script's switch (OFF.TXT "file NAME.LUA") — off: not read */
BOOLEAN macro_file_set_on(const char *name, BOOLEAN on);   /* writes OFF.TXT and reads the macros again */

#define MACRO_MAX_RULES  64
typedef struct {
    char    name[48];
    char    file[48];
    char    error[240];                 /* the last error ("" = none) */
    char    trigger[64];                /* what starts it, in words */
    UINT32  line;                       /* where its rule{ is in the file (0 = not known · a file error) */
    UINT32  fires;
    UINT32  last_ms;                    /* guest ms since the engine started, at the last start (0 = never) */
    BOOLEAN on;                         /* FALSE = off = true in its rule{} (it starts only by invoke · Run Now) */
    BOOLEAN running;
    BOOLEAN file_error;                 /* not a rule: a file that did not load */
} macro_rule_info_t;
UINT32  macro_rule_count(void);
BOOLEAN macro_rule_info(UINT32 i, macro_rule_info_t *out);

/* The macro log (the app's Log view · §11.5) — log() / print() · rules starting · errors · the engine's own lines ·
 * recording.  The last MACRO_LOG_N lines, for as long as the machine runs (reloads keep it).  Lines are numbered from
 * 0: macro_log_seq = how many were ever added · macro_log_get(seq) = FALSE once it has rolled out. */
#define MACRO_LOG_N  2000
enum { MACRO_LOG_INFO, MACRO_LOG_MSG, MACRO_LOG_FIRE, MACRO_LOG_ERROR };
typedef struct {
    UINT32  ms;                         /* guest ms since the engine started */
    UINT8   kind;                       /* MACRO_LOG_* */
    char    who[48];                    /* a rule · a file · "" (the engine) */
    char    text[240];
} macro_log_t;
UINT32  macro_log_seq(void);
BOOLEAN macro_log_get(UINT32 seq, macro_log_t *out);
void    macro_log_add(UINT8 kind, const char *who, const char *text);   /* any thread (macro_rec.c) */

#endif /* TOOLS_MACRO_H */
