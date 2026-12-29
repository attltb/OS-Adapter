#ifndef DEV_I8042_H
#define DEV_I8042_H

#include <efi.h>

/* ================================================================== */
/* Virtual i8042 PS/2 controller + keyboard device (guest-facing)      */
/*                                                                     */
/* Internal state is private to i8042.c.  All guest interaction goes   */
/* through I/O ports 0x60 and 0x64 (registered via ioport_register).  */
/*                                                                     */
/* Scancodes arrive via kbd_dev notify callback (event-driven).        */
/* Typematic repeat is driven by a self-contained BSP timer.           */
/* ================================================================== */

/* Initialize virtual i8042 + keyboard device state */
void i8042_emu_init(void);

/* Register i8042 ports (0x60, 0x64) with the I/O dispatcher,
 * set up kbd_dev notify callback and typematic timer. */
void i8042_ioport_init(void);

/* Host-side read: check if output buffer has data / dequeue one byte.
 * These bypass the I/O port dispatch and are intended for pre-VM
 * test loops that need to read back scancodes from the virtual i8042. */
BOOLEAN i8042_has_data(void);
BOOLEAN i8042_get_data(UINT8 *out);

/* --- UI pause boundary helpers --- */

/* Drop every byte sitting in the keyboard output FIFO without letting
 * guest read it.  Used on UI entry so stale scancodes (the hotkey
 * burst, partially-drained keys) can't leak to guest on resume. */
void i8042_flush_kbd_outq(void);

/* Same for the mouse (aux) output FIFO. */
void i8042_flush_aux_outq(void);

/* Push a raw scancode byte directly into the keyboard output FIFO,
 * bypassing typematic tracking.  Used on UI exit to inject synthetic
 * make/break bytes derived from the real held-key bitmap so guest's
 * modifier state stays consistent with physical reality.  Does NOT
 * raise IRQ; call i8042_raise_kbd_irq_now() once after a batch. */
void i8042_inject_kbd_byte(UINT8 sc);

/* Raise IRQ1 if kbd IRQ is enabled and outq is non-empty.  Public
 * entry so ui.c can trigger guest delivery after a batched inject. */
void i8042_raise_kbd_irq_now(void);

/* Dump the in-memory diagnostic event ring (port traffic + queue
 * movements) and a live state summary to serial.  Debug-only consumer:
 * chk-cmd i8042-ring (ps2_recvbyte timeout hunt). */
void i8042_ring_dump(void);

/* Same ring, dumped as a binary blob (header + raw ring) to the META
 * partition instead of serial — the 32k-entry ring is impractical to scrape
 * off the console.  Decoded by tools/decode-i8042.py.  Console: `i8042`
 * (default) writes /I8042.BIN; `i8042 serial` keeps the old serial dump. */
void i8042_ring_dump_file(void);
void i8042_ring_dump_file_path(const char *path);

/* Arm a one-shot auto-dump of the ring: it fires i8042_ring_dump() the
 * instant a mouse-channel PS/2 packet-phase desync signature appears
 * (stale/misrouted read while aux data is queued, or an auxq overflow).
 * Catches the working→broken transition the ~1 s ring can't hold for a
 * manual dump.  Console: `i8042 arm`. */
void i8042_ring_arm(void);

/* Injection-side note: call at the moment a vector is injected into the guest
 * (command.c try_irq_dispatch).  Records mouse-IRQ12 injections + the OBF state
 * into the ring so a dump exposes the inject-vs-byte race behind the teleport. */
void i8042_note_irq_inject(UINT8 vec);

/* Re-assert the INT line implied by a full output buffer.  Resume path only —
 * the ordinary spark is swallowed there by the snapshot-load freeze.  See the
 * definition in i8042.c. */
void i8042_reassert_obf_irq(void);

/* Replay, on the resume path, the key releases the saving host still owed its
 * guest.  Puts them ahead of everything pending — including a byte already
 * staged in the OBF (where `keysnap` parks its baked key) — then pumps and
 * re-asserts the interrupt.  See i8042.c for why each of those is required. */
void i8042_replay_release_batch(const UINT8 *sc, UINTN n);

/* Snapshot save/load is handled internally via snapshot_register().    *
 * Module owns the wire format — no public buffer API.                  */


#endif /* DEV_I8042_H */
