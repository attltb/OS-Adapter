#ifndef HOST_DISPLAY_PREF_H
#define HOST_DISPLAY_PREF_H

#include <stddef.h>

/*
 * Which host monitor shows the guest — stored as a PREFERENCE, not a fixed
 * output, because a machine folder travels (boot USB) between computers whose
 * monitors and connector names differ (docs/host/DESIGN-SETUP-LAYOUT.md §3.4).
 *
 * Spec (SETUP.INI [monitor1] host · env GUEST_DISPLAY): comma-separated
 * alternatives, tried in order, then Auto (the first connected monitor):
 *
 *     edid:DEL-A0B4-3141504C,conn:HDMI-A-1
 *
 *   edid:<id>   that very monitor, wherever it is plugged in — from its EDID:
 *               manufacturer (3 letters) - product (hex) - serial (hex, or the
 *               serial-string descriptor when the number is 0)
 *   conn:<name> the connector ("HDMI-A-1" / "DP-2"), whatever is on it
 *   <name>      a bare token = conn:<name> (files written before the spec)
 *   ""          Auto
 *
 * Pure code — no DRM — so the matching is testable on its own.
 */

typedef struct {
    char conn[32];      /* connector name, e.g. "HDMI-A-1" */
    char id[40];        /* EDID identity ("" when the output has no EDID) */
    char name[16];      /* EDID monitor name descriptor, e.g. "U2412M" ("" if none) */
} display_cand_t;

/* EDID (≥ 128 bytes) → identity + monitor name.  Leaves both "" on a bad block. */
void display_edid_identity(const unsigned char *edid, size_t len,
                           char *id, size_t id_cap, char *name, size_t name_cap);

/* The candidate the spec asks for, or -1 (no alternative matched → Auto). */
int  display_pref_pick(const char *spec, const display_cand_t *c, int n);

/* Where a guest monitor goes whose own host monitor is not here (or is Auto): the first candidate the OTHER guest
 * monitor does not ask for (`other` = its spec, "" / "none" = it asks for none), else the first.  -1 = no candidate. */
int  display_pref_fallback(const char *other, const display_cand_t *c, int n);

/* The spec Setup stores when the user picks `c`: edid first (survives a change
 * of connector or computer), the connector as the second choice. */
void display_pref_make(char *out, size_t cap, const display_cand_t *c);

/* Short human label for a stored spec: the monitor name/connector it names
 * when it matches a candidate, else the connector it mentions, else "Auto". */
void display_pref_label(const char *spec, const display_cand_t *c, int n, char *out, size_t cap);

#endif
