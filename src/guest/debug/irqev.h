#ifndef GUEST_DEBUG_IRQEV_H
#define GUEST_DEBUG_IRQEV_H

#include <efi.h>
#include "tools/debug/config.h"

/*
 * irqev — comprehensive IRQ / PIC / ISR event ring.
 *
 * Records EVERY PIC state transition (IRR/ISR/IMR raise/drop/lower/inject/eoi/
 * mask) AND every IRQ delivery / IRET (from->to CS:IP + guest FLAGS) into ONE
 * timeline, each entry carrying the full PIC 6-byte state at that instant.  The
 * whole ring dumps to a META file (/IRQEV.BIN) — in full, not a few serial
 * lines — and the BSP dumps it ITSELF when it detects a wedge (so it survives a
 * host freeze, where the Ctrl+Alt+A path is dead).
 *
 * Built for the V86 keyboard-wedge / busy-loop hunt: the old split tools
 * ([irqdbg] = V86 IRET only; devlog = 16 B) could not show the ISR up/down flow
 * across a nested IRQ, and the host froze before a full capture was possible.
 *
 * Cost: one event per PIC op / delivery / IRET (NOT per instruction), lock-free
 * slot, no per-event serial — well under the 2x budget.
 */

enum {                  /* record kind */
    IRQEV_RAISE = 0,    /* IRR bit set (pic_spark / pic_raise)          vec=irq */
    IRQEV_DROP,         /* coalesce edge dropped (already in-service)   vec=irq */
    IRQEV_LOWER,        /* IRR bit cleared (line lower)                 vec=irq */
    IRQEV_INJECT,       /* IRR->ISR move (get_pending / deferred ack)   vec=irq */
    IRQEV_EOI,          /* ISR bit cleared                              vec=cleared bit */
    IRQEV_MASK,         /* IMR write                                    vec=chip(0=M,1=S) */
    IRQEV_DLV_RM,       /* delivered to real-mode IVT handler */
    IRQEV_DLV_PM,       /* delivered to PM IDT handler (same/inter-priv) */
    IRQEV_DLV_V86,      /* delivered to V86 guest (ring0 via TSS) */
    IRQEV_IRET_SAME,    /* PM IRET, same privilege */
    IRQEV_IRET_OUTER,   /* PM IRET, return to outer ring */
    IRQEV_IRET_V86,     /* IRETD returning to V86 */
    IRQEV_IRET_RM,      /* real-mode / V86(IOPL3) IRET */
    IRQEV_KIND_MAX
};

#if DEBUG_MODE >= 1 && DEBUG_IRQEV

/* PIC-side event.  Caller (pic.c) is holding the pic lock and passes the
 * post-transition state directly — MUST NOT re-read the PIC here (would re-take
 * the now-held pic lock). */
void   irqev_pic(UINT8 kind, UINT8 vec,
                 UINT8 mirr, UINT8 misr, UINT8 mimr,
                 UINT8 sirr, UINT8 sisr, UINT8 simr);

/* Delivery / IRET event.  Caller is NOT holding the pic lock; this snapshots the
 * PIC state itself (pic_debug_state). */
void   irqev_dlv(UINT8 kind, UINT8 vec, UINT16 flags,
                 UINT16 from_cs, UINT32 from_ip, UINT16 to_cs, UINT32 to_ip);

/* Lifetime INJECT count — the BSP wedge detector reads it as a forward-progress
 * signal (a real wedge injects nothing; a legit IF=1 wait keeps getting timer
 * injects). */
UINT64 irqev_inject_count(void);

/* Freeze/thaw recording.  The BSP detector freezes at loop-onset so the busy
 * loop's own repeating events cannot overwrite the pre-loop onset, then thaws
 * if forward progress resumes. */
void   irqev_set_frozen(BOOLEAN on);

/* Dump the entire ring to /IRQEV.BIN (META).  Safe to call from the BSP while
 * the host is wedged. */
void   irqev_dump_file(void);
void   irqev_dump_file_path(const char *path);   /* same, to a caller-chosen META path */

#else
/* ★The count of injects is NOT part of the ring: vcpu.c's no-progress detectors live on it, and with the ring compiled out it
 *   read 0 for good — every guest looked stuck to them (2027-01-01: a healthy Win98 was halted as a «strand»). */
extern UINT64 g_irqev_inj;
static inline void   irqev_pic(UINT8 k,UINT8 v,UINT8 a,UINT8 b,UINT8 c,UINT8 d,UINT8 e,UINT8 f)
                     {if (k == IRQEV_INJECT) __atomic_fetch_add(&g_irqev_inj, 1, __ATOMIC_RELAXED); (void)v;(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;}
static inline void   irqev_dlv(UINT8 k,UINT8 v,UINT16 fl,UINT16 fc,UINT32 fi,UINT16 tc,UINT32 ti)
                     {(void)k;(void)v;(void)fl;(void)fc;(void)fi;(void)tc;(void)ti;}
static inline UINT64 irqev_inject_count(void){return __atomic_load_n(&g_irqev_inj, __ATOMIC_RELAXED);}
static inline void   irqev_set_frozen(BOOLEAN on){(void)on;}
static inline void   irqev_dump_file(void){}
static inline void   irqev_dump_file_path(const char *p){(void)p;}
#endif

#endif /* GUEST_DEBUG_IRQEV_H */
