/*
 * monitor_model.h — the guest monitor's model: what its DDC pins answer (EDID) (2026-12-06 user · §mon-model).
 *
 * A guest monitor is a period monitor like the cards are period cards: a 486 had a 14" VGA monitor with
 * no DDC (DDC is VESA 1994), a PII a 17" PnP CRT, a P4 a 17" LCD.  SETUP.INI [video] monitor_edid (Guest
 * Monitor-1) · monitor2_edid (Guest Monitor-2 · empty = the same as Monitor-1) hold a model name from the
 * table below, `none`, or an EDID file.  Empty = the 17" CRT (1997) — the built-in monitor every machine
 * had before the models, kept byte for byte so an installed OS finds no new monitor.
 *
 * New Machine writes its class's model (tools/devspec.py CLASSES monitor).  Changing the machine keeps it.
 *
 * `host` (§host-mon, 12-06 user): the host monitor that guest monitor is shown on, fitted to the card —
 * its maker · product · serial · name · size · colours, and as the preferred size its native size, or
 * when the card cannot show that, the largest size the card can at the panel's aspect.  The EDID is
 * built when the machine starts and goes into the snapshot, so a load keeps the monitor it was saved with.
 */
#ifndef CONFIG_MONITOR_MODEL_H
#define CONFIG_MONITOR_MODEL_H
#ifndef OSA_EDID_TOOL
#include <efi.h>
#endif

#define MONITOR_MODEL_DEFAULT "crt17-1997"
#define MONITOR_HOST          "host"
#define MONITOR_FIND_FILE     (-1)
#define MONITOR_FIND_HOST     (-2)

typedef struct {
    const char *name;           /* SETUP.INI spelling */
    const char *label;          /* Setup's value (≤ 17 characters) — its list adds the year */
    UINT16      year;           /* 0 = none shown */
    UINT16      pref_w, pref_h; /* its preferred timing (EDID's first detailed timing) · 0 = no DDC */
} monitor_model_info_t;

UINT32 monitor_model_count(void);                       /* `none` is entry 0 */
const monitor_model_info_t *monitor_model_at(UINT32 i);
/* The entry a SETUP.INI value names: empty = the default model · MONITOR_FIND_HOST = `host` ·
 * MONITOR_FIND_FILE = not a model (an EDID file) */
INT32  monitor_model_find(const char *value);
/* Its EDID (128 bytes, checksum filled) · FALSE for `none` */
BOOLEAN monitor_model_edid(UINT32 i, UINT8 out[128]);
/* §host-mon — a host monitor's EDID (its first block) fitted to a card that shows at most max_w × max_h:
 * FALSE when the block is not an EDID with a preferred timing.  The preferred size is written to *w · *h. */
BOOLEAN monitor_fit_edid(const UINT8 host[128], UINT16 max_w, UINT16 max_h, UINT8 out[128], UINT16 *w, UINT16 *h);

#endif
