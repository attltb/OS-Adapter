#ifndef PREF_CFG_H
#define PREF_CFG_H

#include <efi.h>
#include "config/setup_cfg.h"   /* vcap_cfg_t · crt_strength_t · hotkey_binding_t */

/*
 * pref_cfg.h — the USER layer (docs/host/DESIGN-SETUP-LAYOUT.md §4.2): the user's
 * habits and taste — the same on every computer and, as a rule, on every machine.
 *
 *   - Hotkey Bindings: a machine's (auto) hotkey (hotkey_auto) means the one here.
 *   - Video Capture: a machine's (auto) field (VCAP_AUTO) means the one here.
 *   - Pause Dimming: only here (a machine does not have it).
 *   - Time Zone · Internet Time: only here (config/host_clock.h).
 *
 * No (auto) inside this layer — every value is concrete; the factory values are the
 * code's (hotkey_default_binding · vcap_cfg_defaults).  One file for the install
 * folder, <install>/manager/settings.ini — it travels with a boot USB from computer
 * to computer (unlike manager/hosts/<id>.ini, host_cfg.h).  The install folder is
 * $OSA_INSTALL; without one (a plain dev-box machine run) there is no file and the
 * factory values hold.  OS Adapter Manager ▶ Settings edits it.
 */

typedef struct {
    hotkey_binding_t hotkeys[HOTKEY_ACTION_COUNT];
    vcap_cfg_t       vcap;
    crt_strength_t   pause_dim;
    char             timezone[64];    /* POSIX TZ string ("KST-9") · "" = not chosen */
    BOOLEAN          net_time;        /* ask an internet time server at the start */
} pref_cfg_t;

void              pref_cfg_set_defaults(pref_cfg_t *c);

/* The user's values (loaded on first use; factory values when there is no file). */
const pref_cfg_t *pref_cfg_get(void);

/* §multi — the Manager is open next to running machines: TRUE = it saved something since the last call, and pref_cfg_get() has it
 * now.  UI thread, every tick (no file is touched until then). */
BOOLEAN           pref_cfg_poll(void);

/* Write c as the file and make it current.  EFI_NOT_FOUND = no install folder;
 * EFI_ACCESS_DENIED = could not write (read-only volume). */
EFI_STATUS        pref_cfg_save(const pref_cfg_t *c);

BOOLEAN           pref_cfg_has_home(void);

#endif /* PREF_CFG_H */
