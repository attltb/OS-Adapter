#ifndef GUEST_DEBUG_FREEZE_H
#define GUEST_DEBUG_FREEZE_H

#include <efi.h>
#include "tools/debug/config.h"

/*
 * freeze — one comprehensive "capture everything for analysis" bundle, taken
 * by the BSP while the guest is stopped (so the snapshot is consistent).
 *
 * The bundle written to the META partition:
 *   /SNAPSHOT/SNAPDBG.BIN   full guest VM state at the freeze instant (load it
 *                           into the analyzer / Snapshot UI to inspect memory,
 *                           handlers and CPU regs exactly as they were)
 *   /IRQEV.BIN              comprehensive IRQ/PIC/ISR timeline leading up to it
 *   /AUDIODBG.BIN /AUDIORING.BIN /AUDIO.WAV   audio + device-event lead-up
 * All share the freeze instant and the reason tag (printed to serial), so the
 * snapshot and the timelines are analyzable together.
 *
 * Any thread may REQUEST a bundle (it only stashes a flag — safe to call while
 * holding a device lock); the BSP services it at the top of the vcpu run loop,
 * where the guest is stopped.  This is also why the manual Ctrl+Alt+A hotkey
 * (handled on a worker thread) routes through here: the worker can't take a
 * consistent snapshot, but the BSP can.  freeze=TRUE additionally halts the
 * emulator after the dump (for a wedge / dropped-break post-mortem); FALSE
 * dumps and keeps running (the manual capture).
 */

#if DEBUG_MODE >= 1 && DEBUG_FREEZE

/* Any thread: request a bundle serviced by the BSP at the next run-loop top. */
void    debug_freeze_request(const char *reason, BOOLEAN freeze);

/* BSP only: if a request is pending, consume it and return TRUE (+ reason/freeze). */
BOOLEAN debug_freeze_take(char *reason_out, int cap, BOOLEAN *freeze_out);

/* BSP only, guest stopped: write the full bundle; if freeze, spin afterwards. */
void    debug_freeze_service(const char *reason, BOOLEAN freeze);
/* BSP only, guest stopped: a detector thinks the guest is stuck — one bundle a run, the guest goes on (FREEZE_HALT=1 stops it). */
void    debug_freeze_suspect(const char *reason);

/* Arm the off-BSP heartbeat watchdog (call once at VM init). */
void    debug_freeze_init(void);

#else
static inline void    debug_freeze_request(const char *r, BOOLEAN f) { (void)r; (void)f; }
static inline BOOLEAN debug_freeze_take(char *r, int c, BOOLEAN *f)  { (void)r; (void)c; (void)f; return FALSE; }
static inline void    debug_freeze_service(const char *r, BOOLEAN f) { (void)r; (void)f; }
static inline void    debug_freeze_suspect(const char *r) { (void)r; }
static inline void    debug_freeze_init(void) { }
#endif

#endif /* GUEST_DEBUG_FREEZE_H */
