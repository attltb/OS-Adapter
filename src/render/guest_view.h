/*
 * guest_view.h — which guest video card the host display shows (§dual-head 3,
 * docs/device/DESIGN-DUAL-HEAD.md §4).
 *
 * With one host output and two guest monitors, the one output shows one guest
 * monitor at a time and a hotkey switches (Display ▶ Switch Guest Monitor) —
 * a KVM switch on one screen.  Card 0 is the primary (`video`), card 1 the
 * secondary (`video2`, the c1_ copy of the card sources).  Everything the host
 * display reads from "the guest card" goes through here so it reads the shown
 * one; with one card it is always card 0, as before.
 */
#ifndef GUEST_VIEW_H
#define GUEST_VIEW_H

#include <efi.h>
#include "render/surface.h"

UINT32  guest_view_card(void);            /* 0 / 1 — the card on screen */
BOOLEAN guest_view_set(UINT32 card);      /* FALSE: no such card, or card 1 has its own host output */

/* Card 1 has a host output of its own (drm_spare.c — Monitor-2's host pick names a
 * second connected output): the main display stays on card 0 and the switch is off.
 * One consumer per card's publish ring, so card 1 is never read by both. */
void    guest_view_set_head2(BOOLEAN on);
BOOLEAN guest_view_head2(void);

/* The shown card's published-frame API (render_ctx.h) and render fence
 * (vga_device.h).  current()/release() pair up on the card current() chose. */
surface_t gv_present_current(void);
void      gv_present_release(void);
UINT32    gv_present_seq(void);
BOOLEAN   gv_mode_settling(void);
BOOLEAN   gv_render_try_lock(void);
void      gv_render_unlock(void);

#endif /* GUEST_VIEW_H */
