#ifndef INPUT_ROUTER_H
#define INPUT_ROUTER_H

#include <efi.h>
#include "driver/kbd_dev.h"

/*
 * input_router — Policy layer sitting between the host input buses
 * (kbd_dev, mouse_dev) and their consumers (guest i8042 frontend,
 * future hypervisor UI).
 *
 *   ps2_kbd ─┐                       ┌── UI key queue   (ui_active)
 *   usb_kbd ─┼─► kbd_dev ──notify──►┤
 *                                    └── i8042 kbd drain (!ui_active)
 *
 *   usb_mouse ─► mouse_dev ─notify─►┤
 *                                    └── ...
 *
 * Responsibilities:
 *   - Single subscriber to kbd_dev/mouse_dev notifies.
 *   - Hotkey detection per docs/host/DESIGN-HYPERVISOR-UI.md (Ctrl+Alt+Pause,
 *     Ctrl+Alt+F12, later custom bindings).
 *   - Mode switch between "forward to guest" and "consume for UI"
 *     based on whether the hypervisor UI is active.
 *
 * Call order:
 *   1. kbd_dev_init(), mouse_dev_init()   (host_init)
 *   2. input_router_init()                (host_init)
 *   3. input_router_set_guest_drains(...) (guest setup, before first
 *                                          user input can arrive)
 */

/* Register router as the sole consumer of kbd_dev/mouse_dev notifies
 * and clear state.  Must be called once, after kbd_dev/mouse_dev are
 * initialized. */
void input_router_init(void);

/* Register guest-path drain functions used while UI is inactive.
 * When a kbd_dev notify arrives and no UI layer is active, the router
 * calls kbd_drain; similarly mouse_service for mouse_dev. */
void input_router_set_guest_drains(void (*kbd_drain)(void),
                                   void (*mouse_service)(void));

/* One channel at a time — the guest's USB keyboard / mouse (guest/usb/usb_hid.c)
 * takes over the host keyboard or mouse while the other stays on PS/2. */
/* §in-sink — the guest's USB keyboards / mice, served after the i8042 drains
 * (each reads its own sink queue — driver/input_sink.h). */
void input_router_set_guest_usb_input(void (*kbd)(void), void (*mouse)(void));
/* §hid-release — release-on-return for a guest keyboard / mouse that is NOT the
 * i8042 (the USB HID devices): the UI's exit path (ui.c exit_pause_to_running)
 * pays back what the guest believes is held to the i8042 through kbd_dev's
 * ledger, and through this hook to the device that took the input channel.
 * NULL = none.  Kept outside the snapshotted router block (host pointer). */
void input_router_set_guest_release_held(void (*release)(void));
void input_router_guest_release_held(void);

/* UI active 상태 질의는 ui.c 의 ui_is_active() 가 single source —
 * router 는 거기를 읽는다.  별도 set/get API 는 제공하지 않는다. */

/* ================================================================== */
/* UI event queue                                                      */
/* ================================================================== */
/*
 * While ui_is_active() is TRUE, the router captures high-level input
 * events and enqueues them here instead of forwarding to the guest.
 * The UI drains this queue via input_router_poll_ui_event().
 *
 * Hotkey chord trigger keys (Pause, F12) are intentionally filtered out
 * — they belong to the hypervisor, not to the UI, so the menu never
 * sees them as navigation input.  Modifiers (Ctrl/Alt/Shift) ARE
 * delivered; the UI decides whether to care about them.
 *
 * Mouse: button transitions and wheel notches are queued here; motion is
 * integrated into the polled cursor below (no MOVE events).
 */

typedef enum {
    UI_EVENT_KEY,            /* key press or release */
    UI_EVENT_MOUSE_MOVE,     /* never queued — motion is the polled cursor */
    UI_EVENT_MOUSE_BUTTON,   /* a button down / up (0 left · 1 right · 2 middle) */
    UI_EVENT_MOUSE_WHEEL,    /* one wheel notch (+ = up) */
} ui_event_type_t;

typedef struct {
    ui_event_type_t type;
    union {
        /* shift = a Shift key was held WHEN this event happened.  The UI drains the
         * queue a tick later, by which time a quick Shift+letter has let go of
         * Shift — so a text field must use this, not kbd_dev_is_pressed() at drain
         * time (the Manager's name field typed «my dos» for «My DOS»). */
        struct { UINT16 key; BOOLEAN down; BOOLEAN shift; } key;
        struct { INT16 dx, dy; } move;
        struct { UINT8 button; BOOLEAN down; } button;
        struct { INT8 delta; } wheel;
    };
} ui_event_t;

/* Pull the oldest event from the UI event queue.  Returns TRUE and
 * writes to *out if one was available, FALSE and leaves *out untouched
 * otherwise.  Safe to call regardless of ui_is_active(). */
BOOLEAN input_router_poll_ui_event(ui_event_t *out);

/* ================================================================== */
/* Absolute cursor position (for UI rendering / hit-test)              */
/* ================================================================== */
/*
 * While ACTIVE, router integrates mouse_dev delta into an absolute
 * position inside the hypervisor_surface coordinate space (720×400 per
 * DESIGN-HYPERVISOR-UI).  Clamped to bounds.  Polled by the UI on each
 * present_tick rather than queued to avoid overflow under high-rate
 * mouse reports.
 *
 * Buttons flow through the UI event queue (UI_EVENT_MOUSE_BUTTON); only
 * movement uses this polled channel.
 */

/* Fetch current cursor position.  Safe at any time. */
void input_router_get_cursor(INT32 *x, INT32 *y);

/* Set cursor position (used by UI on ACTIVE entry to place cursor at
 * a known location, e.g. last-seen or screen center).  Clamps to
 * configured bounds. */
void input_router_set_cursor(INT32 x, INT32 y);

/* Configure clamp bounds.  Call from UI init once hypervisor_surface
 * dimensions are known.  (0, 0) means no bounds configured yet and
 * cursor stays at (0, 0). */
void input_router_set_cursor_bounds(UINT32 w, UINT32 h);

/* Polled button state.  button index 0=left, 1=right, 2=middle.  Used
 * by drag-style interactions (e.g. screenshot gallery's 1:1 pan) that
 * need to know whether a button is still held between discrete
 * down/up events. */
BOOLEAN input_router_button_held(UINT8 button);

#endif /* INPUT_ROUTER_H */
