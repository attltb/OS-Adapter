#ifndef MOUSE_DEV_H
#define MOUSE_DEV_H

#include <efi.h>

/*
 * mouse_dev — Host-side mouse abstraction layer.
 *
 * Unified entry point for all physical mouse input.  All drivers
 * (USB HID, PS/2, etc.) report events via mouse_dev_report().
 * Accumulates movement deltas and button state.
 *
 * mouse_dev does NOT know about PS/2 protocol.  It simply
 * accumulates raw input.  The guest device (i8042 aux port)
 * pulls accumulated data and builds PS/2 packets from it.
 *
 *   [USB HID] ──→ mouse_dev_report() ──→ ┌───────────┐
 *                                         │ mouse_dev │
 *   [PS/2 hw] ──→ mouse_dev_report() ──→ │ dx/dy/dz  │
 *                                         │ buttons   │
 *                                         └───────────┘
 *                                               ↑
 *                                          i8042 pulls via
 *                                          mouse_dev_get_deltas()
 */

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

/* Initialize mouse_dev state. Call once at startup. */
void mouse_dev_init(void);

/* Report a mouse event.  Deltas are accumulated until consumed.
 * buttons: bit 0=left, bit 1=right, bit 2=middle. */
void mouse_dev_report(INT16 dx, INT16 dy, INT8 dz, UINT8 buttons);
UINT8 mouse_dev_buttons(void);                 /* the host mouse's buttons, as last reported */

/* Consume accumulated deltas and current button state.
 * Deltas are reset to zero after this call.
 * Returns TRUE if there was meaningful data (movement or button change). */
BOOLEAN mouse_dev_get_deltas(INT16 *dx, INT16 *dy, INT8 *dz, UINT8 *buttons);
/* §mouse-dpi — the guest device reports the resolution (counts/mm) the guest set */
void mouse_dev_set_guest_cpmm(UINT32 cpmm);

/* Returns TRUE if there is pending data (non-zero deltas or button change). */
BOOLEAN mouse_dev_has_data(void);

/* Register a callback invoked after each mouse_dev_report() call.
 * Consumers (e.g. the i8042 aux channel) use this to service the
 * mouse queue and raise guest IRQ12 promptly.  Single-slot. */
void mouse_dev_set_notify(void (*cb)(void));

/* UI pause boundary helper: drop accumulated deltas and reset button
 * change tracking so nothing from the transition window leaks to the
 * guest on resume. */
void mouse_dev_clear(void);
/* §in-sink — see driver/input_sink.h and kbd_dev's twins. */
void mouse_dev_set_default_sink(UINT8 sink);
void mouse_dev_set_sink(UINT8 sink);
void mouse_dev_reset_sink(void);
BOOLEAN mouse_dev_get_deltas_sink(UINT8 sink, INT16 *dx, INT16 *dy, INT8 *dz, UINT8 *buttons);

#endif /* MOUSE_DEV_H */
