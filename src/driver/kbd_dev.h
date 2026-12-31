#ifndef KBD_DEV_H
#define KBD_DEV_H

#include <efi.h>

/*
 * kbd_dev — Host-side keyboard abstraction layer.
 *
 * Unified entry point for all physical keyboard input.  All drivers
 * (USB HID, PS/2, etc.) report events via key_down/key_up.
 * Tracks key state, buffers scancodes, and provides a hook point
 * for hypervisor hotkeys.
 *
 * kbd_dev does NOT call into guest devices.  It produces scancodes
 * into an internal buffer; the guest device (i8042) pulls from it.
 *
 *   [USB HID] ──→ key_down/up ──→ ┌──────────┐
 *                                  │ kbd_dev  │ ──→ [scancode buffer]
 *   [PS/2 hw] ──→ key_down/up ──→ │ key state│          ↑
 *                                  │ hotkeys  │     i8042 pulls
 *                                  └──────────┘
 */

/* ------------------------------------------------------------------ */
/* Key code: PS/2 Set 1 make code.                                     */
/* For E0-prefixed keys, use KBD_KEY_E0(code).                         */
/* For the Pause key (6-byte E1 sequence), use KBD_KEY_PAUSE — kbd_dev */
/* emits the full hardware sequence on make and nothing on break.      */
/* ------------------------------------------------------------------ */

#define KBD_KEY_E0(code)    (0x0100 | (code))
#define KBD_KEY_IS_E0(key)  ((key) & 0x0100)
#define KBD_KEY_CODE(key)   ((key) & 0xFF)

/* Sentinel above the normal/E0 namespace.  Pause is a self-releasing
 * key on real PS/2 hardware (E1 1D 45 E1 9D C5 burst on press, no
 * break byte).  Treat it as a logical key anyway so the bitmap can
 * participate in hotkey detection; emit_make/emit_break special-case
 * it. */
#define KBD_KEY_PAUSE       0x0200

/* §kbd-korean (2026-12-30 user) — the two keys of a Korean 103/106-key keyboard (한/영 · 한자).  Here and on a USB keyboard they
 * are keys like any other; on the PS/2 wire they send one byte when pressed (F2 · F1) and nothing when released. */
#define KBD_KEY_HANGUL      0x0072
#define KBD_KEY_HANJA       0x0071

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

/* Initialize kbd_dev state. Call once at startup. */
void kbd_dev_init(void);

/* Report a key press.  `key` is a PS/2 Set 1 make code,
 * using KBD_KEY_E0() for extended keys. */
void kbd_dev_key_down(UINT16 key);

/* Host-only input (Devices ▶ PS/2 Configuration, 2026-11-18): while set, key
 * events update the held-key state and fire the callbacks — hotkeys, the menus,
 * Setup all see them — but put no scancode into the guest's queue.  A keyboard
 * that is not the guest's is still this app's keyboard. */
void kbd_dev_set_host_only(BOOLEAN on);
/* §in-sink — which guest keyboard the keys reported now go to (driver/input_sink.h):
 * the evdev thread sets it per host device and resets it; the default is the
 * (auto) keyboard's owner, used by every other source.  HOST = host UI only. */
void kbd_dev_set_default_sink(UINT8 sink);
void kbd_dev_set_sink(UINT8 sink);
void kbd_dev_reset_sink(void);
BOOLEAN kbd_dev_get_scancode_sink(UINT8 sink, UINT8 *out);
void kbd_dev_set_guest_blocked(BOOLEAN on);   /* §snap-progress — Quick Save/Load running */
BOOLEAN kbd_dev_guest_blocked(void);

/* Report a key release. */
void kbd_dev_key_up(UINT16 key);

/* §mac-input — a macro's key press / release, straight to the guest keyboard: no hotkey, no UI event, the host's
 * held-key state untouched (driver/kbd_dev.c). */
void kbd_dev_inject(UINT16 key, BOOLEAN down);

/* Returns TRUE if the given key is currently held down. */
BOOLEAN kbd_dev_is_pressed(UINT16 key);

/* --- Scancode buffer (consumed by guest device) --- */

/* Dequeue one scancode from the buffer.
 * Returns TRUE if a scancode was available, FALSE if empty. */
BOOLEAN kbd_dev_get_scancode(UINT8 *out);

/* Returns TRUE if the scancode buffer has data. */
BOOLEAN kbd_dev_has_scancode(void);

/* Register a callback invoked after any kbd_dev state change
 * (key_down, key_up, or push_scancode).  Consumers (e.g. the i8042
 * guest device) use this to drain the scancode buffer and raise
 * guest IRQs.  Single-slot; later calls replace earlier ones. */
void kbd_dev_set_notify(void (*cb)(void));

/* Register a callback invoked once per logical key event (one call
 * for each kbd_dev_key_down/kbd_dev_key_up).  Fires AFTER the scancode
 * notify so hotkey detection in the router runs first; `ui_is_active()`
 * observed in the callback reflects the post-hotkey state.
 *
 * Used by input_router to feed high-level key events to the hypervisor
 * UI event queue without re-parsing PS/2 scancodes.  Single-slot; later
 * calls replace earlier ones.  Pass NULL to clear. */
void kbd_dev_set_key_event_cb(void (*cb)(UINT16 key, BOOLEAN down));

/* --- UI pause boundary helpers --- */

/* Drop every byte currently in the scancode buffer.  Used when
 * transitioning in/out of UI pause so bytes queued during the
 * transition don't leak to the wrong consumer (guest or UI). */
void kbd_dev_clear_scancode_queue(void);

/* ── Guest-held ledger ─────────────────────────────────────────────
 *
 * What the GUEST believes is held, maintained from the scancodes it has actually
 * READ out of the KBC — not from the host bitmap above (which diverges as soon as
 * a host UI takes over and the user types at it) and not from guest RAM.
 * Snapshotted, so it survives save/load and crosses to the oracle axis.
 *
 * One reconciliation rule covers every resume, UI return and snapshot load
 * alike: the real keyboard's state then is not the guest's belief, so release
 * everything the ledger holds.  See kbd_dev.c. */

/* Fed by the i8042 for each byte the guest reads that the controller tagged as
 * keyboard SCANCODE data (ACKs / BAT / keyboard-ID share the wire and must not
 * be decoded — 0xAA is also L Shift's break). */
void kbd_dev_note_guest_scancode(UINT8 sc);

/* Emit a BREAK for everything the ledger holds.  Does not clear it — the ledger
 * empties itself as the guest reads those bytes back. */
void kbd_dev_emit_guest_held_breaks(void (*sc_consumer)(UINT8));
void kbd_dev_emit_all_breaks(void (*sc_consumer)(UINT8));      /* … and for what is down now: the guest runs on */

BOOLEAN kbd_dev_guest_holds_any(void);

/* Silently clear `key` from the held bitmap without pushing a break
 * byte to sc_queue or firing notify.  Used by input_router when a
 * chord-trigger key (e.g. F12 in Ctrl+Alt+F12) must be removed from
 * the bitmap so it stops matching the chord and stops typematic.  This is
 * hotkey/repeat bookkeeping ONLY — it has no part in deciding what the guest is
 * owed, which the read-fed ledger answers by itself.  Subsequent real key_up for
 * the same key does a no-op bitmap_clear but still emits the real break
 * byte through normal channels (either drained to guest when UI is
 * inactive or consumed by the UI event queue). */
void kbd_dev_force_release(UINT16 key);


#endif /* KBD_DEV_H */
