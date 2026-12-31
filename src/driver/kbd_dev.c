/*
 * kbd_dev.c — Host-side keyboard abstraction layer.
 *
 * Unified entry point for all keyboard input (USB, PS/2, etc.).
 * All physical drivers report key events via key_down/key_up.
 * Tracks key state and buffers PS/2 Set 1 scancodes.
 *
 * This module has NO dependency on guest devices.  Scancodes are
 * placed in an internal buffer; the guest device (i8042) pulls
 * from it via kbd_dev_get_scancode().
 */

#include "tools/macro.h"   /* Record Input (§mac-rec) */
#include <pthread.h>
#include "driver/kbd_dev.h"
#include "tools/snapshot.h"   /* pending-release set travels with the machine */
#include "driver/input_sink.h"

/* ================================================================== */
/* Key state bitmap                                                    */
/*                                                                     */
/* 256 normal + 256 E0-prefixed + 1 Pause sentinel = 513 bits.         */
/* Bitmap index layout:                                                */
/*   0..255    normal keys      (KBD_KEY_CODE(key), !IS_E0)            */
/*   256..511  E0-prefixed keys (KBD_KEY_CODE(key), IS_E0)             */
/*   512       Pause            (KBD_KEY_PAUSE)                        */
/* ================================================================== */

#define KEY_BITMAP_SIZE  65   /* 520 bits — covers index 0..512 */
#define PAUSE_BITMAP_IDX 512

static UINT8 key_state[KEY_BITMAP_SIZE];

/* ★LEDGER — what the GUEST believes is held.
 *
 * Maintained from the one fact that actually decides it: the scancodes the guest
 * has READ out of the KBC.  Nothing else is consulted — not the host's key
 * bitmap (which diverges the moment a host UI takes over and the user starts
 * typing AT the UI), and not the guest's own RAM (BDA 0040:0017 is only true
 * while a BIOS owns the keyboard).
 *
 * This replaced a capture-at-a-moment scheme.  That scheme needed every path
 * that freezes the guest to REMEMBER to capture, needed ~20 force_release calls
 * to keep keys the guest never saw out of the capture, needed a special case for
 * the one save path that skips the freeze (Quick Save), and still could not tell
 * that a queued make had been destroyed by the UI-entry flush before the guest
 * read it.  A ledger fed by actual reads has none of those: a byte the guest
 * never consumed simply never enters it.
 *
 * Reconciliation rule, one for every resume — UI return and snapshot load alike:
 * the physical keyboard's real state at that instant is not the guest's belief
 * (the user's release happened while it was frozen, or in another session
 * entirely), so release everything the ledger says is held.  The releases are
 * themselves scancodes, so the guest consuming them empties the ledger; nothing
 * has to remember to clear it. */
static UINT8   guest_held[KEY_BITMAP_SIZE];
static BOOLEAN guest_in_e0;
static UINT8   guest_skip;   /* remaining bytes of a Pause burst to ignore */

static inline UINT16 key_index(UINT16 key)
{
    if (key == KBD_KEY_PAUSE)
        return PAUSE_BITMAP_IDX;
    return (KBD_KEY_IS_E0(key) ? 256 : 0) + KBD_KEY_CODE(key);
}

static inline BOOLEAN bitmap_test(UINT16 key)
{
    UINT16 idx = key_index(key);
    return (key_state[idx / 8] >> (idx % 8)) & 1;
}

static inline void bitmap_set(UINT16 key)
{
    UINT16 idx = key_index(key);
    key_state[idx / 8] |= (1 << (idx % 8));
}

static inline void bitmap_clear(UINT16 key)
{
    UINT16 idx = key_index(key);
    key_state[idx / 8] &= ~(1 << (idx % 8));
}

/* ================================================================== */
/* Scancode output buffer                                              */
/* ================================================================== */

#define SC_QUEUE_SIZE  64

/* §in-sink — one queue per guest keyboard (PS/2 · USB ports 1-4).
 * The PS/2 one is what the i8042 reads (kbd_dev_get_scancode). */
typedef struct {
    UINT8 buf[SC_QUEUE_SIZE];
    UINT8 head;
    UINT8 tail;
    UINT8 count;
} sc_queue_t;
static sc_queue_t sc_q[INPUT_SINKS];

/* The sink of the keys being reported now: the evdev thread sets it per device
 * (kbd_dev_set_sink) and puts the default back; every other source (SDL window,
 * test harness) reports into the default = the (auto) keyboard's owner. */
static volatile UINT8 g_sink_default = INPUT_SINK_PS2;
static volatile UINT8 g_sink = INPUT_SINK_PS2;
void kbd_dev_set_default_sink(UINT8 s) { g_sink_default = s; g_sink = s; }
void kbd_dev_set_sink(UINT8 s)         { g_sink = s; }
void kbd_dev_reset_sink(void)          { g_sink = g_sink_default; }
void kbd_dev_set_host_only(BOOLEAN on) { g_sink = on ? INPUT_SINK_HOST : g_sink_default; }
static volatile BOOLEAN g_guest_blocked;
void kbd_dev_set_guest_blocked(BOOLEAN on) { g_guest_blocked = on; }
BOOLEAN kbd_dev_guest_blocked(void) { return g_guest_blocked; }

static void sc_push_seq_to(UINT8 sink, const UINT8 *seq, int n, BOOLEAN is_break);
/* §mac-input — the macro thread is a second producer next to the host input thread: the pushes take turns. */
static pthread_mutex_t g_sc_push_mtx = PTHREAD_MUTEX_INITIALIZER;
static void sc_push_seq_to(UINT8 sink, const UINT8 *seq, int n, BOOLEAN is_break)
{
    if (sink >= INPUT_SINKS || g_guest_blocked) return;   /* not the guest's keyboard — host UI only */
    pthread_mutex_lock(&g_sc_push_mtx);
    sc_queue_t *q = &sc_q[sink];
    int freeslots = (int)SC_QUEUE_SIZE - (int)q->count;
    if (freeslots < n) {
        if (!is_break) {
            pthread_mutex_unlock(&g_sc_push_mtx);
            return;                                  /* make: drop the whole sequence */
        }
        for (int drop = n - freeslots; drop > 0; drop--) {   /* break: evict oldest to fit */
            q->head = (UINT8)((q->head + 1) % SC_QUEUE_SIZE);
            q->count--;
        }
    }
    for (int i = 0; i < n; i++) {
        q->buf[q->tail] = seq[i];
        q->tail = (UINT8)((q->tail + 1) % SC_QUEUE_SIZE);
        q->count++;
    }
    pthread_mutex_unlock(&g_sc_push_mtx);
}

/* ================================================================== */
/* Scancode emission (into buffer, not into guest)                     */
/* ================================================================== */

static inline BOOLEAN one_byte_key(UINT16 key) { return key == KBD_KEY_HANGUL || key == KBD_KEY_HANJA; }   /* §kbd-korean */

static void emit_make_to(UINT8 sink, UINT16 key);
static void emit_make(UINT16 key) { emit_make_to(g_sink, key); }
static void emit_make_to(UINT8 sink, UINT16 key)
{
    if (key == KBD_KEY_PAUSE) {
        /* Real-hardware Pause sequence (AT keyboard spec): E1 1D 45
         * E1 9D C5.  One atomic burst on press, no separate break. */
        static const UINT8 pause[6] = { 0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5 };
        sc_push_seq_to(sink, pause, 6, FALSE);
        return;
    }

    UINT8 code = KBD_KEY_CODE(key);
    if (code == 0) return;
    if (sink == INPUT_SINK_PS2 && one_byte_key(key)) code |= 0x80;      /* F2 · F1 */

    UINT8 seq[2]; int n = 0;
    if (KBD_KEY_IS_E0(key)) seq[n++] = 0xE0;
    seq[n++] = code;
    sc_push_seq_to(sink, seq, n, FALSE);
}

static void emit_break_to(UINT8 sink, UINT16 key);
static void emit_break(UINT16 key) { emit_break_to(g_sink, key); }
static void emit_break_to(UINT8 sink, UINT16 key)
{
    if (key == KBD_KEY_PAUSE) {
        /* Pause has no break scancode on real hardware — key_up only
         * clears the bitmap bit so hotkey/modifier queries track
         * state correctly; nothing reaches the guest. */
        return;
    }

    UINT8 code = KBD_KEY_CODE(key);
    if (code == 0 || (sink == INPUT_SINK_PS2 && one_byte_key(key))) return;

    /* Break = key-UP → delivered with priority (never dropped: a lost break is a
     * stuck key), and the E0-extended sequence is pushed ATOMICALLY. */
    UINT8 seq[2]; int n = 0;
    if (KBD_KEY_IS_E0(key)) seq[n++] = 0xE0;
    seq[n++] = (UINT8)(code | 0x80);
    sc_push_seq_to(sink, seq, n, TRUE);
}

/* ================================================================== */
/* Notify callback (consumer drain signal)                             */
/* ================================================================== */

static void (*notify_cb)(void);
static void (*key_event_cb)(UINT16 key, BOOLEAN down);

void kbd_dev_set_notify(void (*cb)(void))
{
    notify_cb = cb;
}

void kbd_dev_set_key_event_cb(void (*cb)(UINT16 key, BOOLEAN down))
{
    key_event_cb = cb;
}

static inline void fire_notify(void)
{
    if (notify_cb)
        notify_cb();
}

static inline void fire_key_event(UINT16 key, BOOLEAN down)
{
    if (key_event_cb)
        key_event_cb(key, down);
}

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

static snapshot_device_ops_t kbdrel_snap_ops;   /* defined below */

void kbd_dev_init(void)
{
    for (int i = 0; i < KEY_BITMAP_SIZE; i++) {
        key_state[i]  = 0;
        guest_held[i] = 0;
    }

    kbd_dev_clear_scancode_queue();

    notify_cb    = NULL;
    key_event_cb = NULL;

    snapshot_register(&kbdrel_snap_ops);
}

/* ================================================================== */
/* Key events (unified interface for all input sources)                */
/* ================================================================== */

/* §11.19 — keys a macro trigger (key(…, { take = true })) kept from the guest: their release is kept too */
static UINT8 macro_taken[KEY_BITMAP_SIZE];

void kbd_dev_key_down(UINT16 key)
{
    if (one_byte_key(key) && bitmap_test(key)) return;       /* held down: it would switch back and forth */
    if (__builtin_expect(g_macro_rec_on, 0) && g_sink < INPUT_SINKS && !g_guest_blocked) macro_rec_key(key, TRUE);
    const UINT16 ix = key_index(key);
    if (__builtin_expect(g_macro_in_n, 0) && g_sink < INPUT_SINKS && !g_guest_blocked && !bitmap_test(key)) {  /* not a repeat */
        if (macro_in_key(key, TRUE, kbd_dev_is_pressed)) macro_taken[ix / 8] |= (UINT8)(1 << (ix % 8));
    }
    bitmap_set(key);
    if (!((macro_taken[ix / 8] >> (ix % 8)) & 1)) emit_make(key);
    fire_notify();
    fire_key_event(key, TRUE);
}

void kbd_dev_key_up(UINT16 key)
{
    if (__builtin_expect(g_macro_rec_on, 0) && g_sink < INPUT_SINKS && !g_guest_blocked) macro_rec_key(key, FALSE);
    bitmap_clear(key);
    if (__builtin_expect(g_macro_in_n, 0) && g_sink < INPUT_SINKS && !g_guest_blocked) (void)macro_in_key(key, FALSE, kbd_dev_is_pressed);
    const UINT16 ix = key_index(key);
    if ((macro_taken[ix / 8] >> (ix % 8)) & 1) macro_taken[ix / 8] &= (UINT8)~(1 << (ix % 8));   /* the guest never had it */
    else emit_break(key);
    fire_notify();
    fire_key_event(key, FALSE);
}

/* §mac-input (DESIGN-MACRO §6) — a key the macro engine presses: the scancodes go to the guest's keyboard (the
 * default sink) and the guest drain runs, but the host's held-key bitmap and the UI key event are left alone — so a
 * macro's Ctrl+Alt+… is the guest's and never one of our hotkeys, and the user's own held keys stay theirs. */
void kbd_dev_inject(UINT16 key, BOOLEAN down)
{
    const UINT8 sink = g_sink_default;
    if (down) emit_make_to(sink, key); else emit_break_to(sink, key);
    fire_notify();
}

BOOLEAN kbd_dev_is_pressed(UINT16 key)
{
    return bitmap_test(key);
}

/* ================================================================== */
/* Scancode buffer access (called by guest device)                     */
/* ================================================================== */

BOOLEAN kbd_dev_get_scancode_sink(UINT8 sink, UINT8 *out)
{
    if (sink >= INPUT_SINKS) return FALSE;
    sc_queue_t *q = &sc_q[sink];
    if (q->count == 0)
        return FALSE;
    *out = q->buf[q->head];
    q->head = (UINT8)((q->head + 1) % SC_QUEUE_SIZE);
    q->count--;
    return TRUE;
}

BOOLEAN kbd_dev_get_scancode(UINT8 *out) { return kbd_dev_get_scancode_sink(INPUT_SINK_PS2, out); }

BOOLEAN kbd_dev_has_scancode(void)
{
    return sc_q[INPUT_SINK_PS2].count > 0;
}

/* ================================================================== */
/* UI pause boundary helpers                                           */
/* ================================================================== */

void kbd_dev_clear_scancode_queue(void)
{
    for (int i = 0; i < INPUT_SINKS; i++) {
        sc_q[i].head  = 0;
        sc_q[i].tail  = 0;
        sc_q[i].count = 0;
    }
}

/* Iterate a key bitmap; for each set bit, reconstruct the original UINT16 key
 * code, translate to its PS/2 Set 1 BREAK bytes, and feed them to the consumer.
 * Mirrors emit_break but targets an external sink instead of sc_queue.
 * KBD_KEY_PAUSE is intentionally skipped — real HW has no Pause release, and we
 * swallow the Pause hotkey burst so the guest never saw the make either. */
static void emit_breaks_from(const UINT8 *bm, void (*consumer)(UINT8))
{
    if (!consumer) return;

    /* Walk 0..255 normal and 256..511 E0-prefixed.  Skip bit 512 (Pause). */
    for (UINT32 idx = 0; idx < 512; idx++) {
        if (!((bm[idx / 8] >> (idx % 8)) & 1))
            continue;

        BOOLEAN is_e0 = (idx >= 256);
        UINT8   code  = (UINT8)(idx & 0xFF);
        if (code == 0) continue;

        if (is_e0)
            consumer(0xE0);
        consumer((UINT8)(code | 0x80));
    }
}

/* Called by the i8042 for every byte the guest reads out of the OUTPUT BUFFER
 * that the controller tagged as keyboard SCANCODE data.  The tag matters: device
 * and controller responses ride the same wire (0xFA ACK, 0xAA BAT-complete —
 * which is also L Shift's break code, 0xAB 0x83 keyboard ID), so decoding every
 * byte read at 0x60 would corrupt the ledger. */
void kbd_dev_note_guest_scancode(UINT8 sc)
{
    if (guest_skip) { guest_skip--; return; }        /* inside a Pause burst */
    if (sc == 0xE0) { guest_in_e0 = TRUE;  return; }
    if (sc == 0xE1) { guest_skip = 5; guest_in_e0 = FALSE; return; }  /* Pause: E1 1D 45 E1 9D C5 */

    BOOLEAN is_break = (sc & 0x80) != 0;
    UINT8   code     = (UINT8)(sc & 0x7F);
    UINT16  idx      = (UINT16)((guest_in_e0 ? 256 : 0) + code);
    guest_in_e0 = FALSE;
    if (code == 0) return;

    if (is_break) guest_held[idx / 8] &= (UINT8)~(1u << (idx % 8));
    else          guest_held[idx / 8] |= (UINT8) (1u << (idx % 8));
}

/* Emit a BREAK for everything the guest believes is held.  The ledger is NOT
 * cleared here — it clears itself as the guest reads the bytes back, so a batch
 * that never gets consumed is simply re-offered at the next resume instead of
 * being silently forgotten. */
void kbd_dev_emit_guest_held_breaks(void (*sc_consumer)(UINT8))
{
    emit_breaks_from(guest_held, sc_consumer);
}

/* The same while the guest runs on (§multi, the switcher): also what is down right now.  Its make may still be on the way —
 * in the controller, unread, so not in the ledger; Ctrl and Alt then stayed down for that guest (2026-12-31).  The break
 * goes behind it; one the guest did not need does nothing. */
void kbd_dev_emit_all_breaks(void (*sc_consumer)(UINT8))
{
    UINT8 all[KEY_BITMAP_SIZE];
    for (int i = 0; i < KEY_BITMAP_SIZE; i++) all[i] = guest_held[i] | key_state[i];
    emit_breaks_from(all, sc_consumer);
}

BOOLEAN kbd_dev_guest_holds_any(void)
{
    for (int i = 0; i < KEY_BITMAP_SIZE; i++)
        if (guest_held[i]) return TRUE;
    return FALSE;
}

/* ================================================================== */
/* Snapshot module — the pending-release set only                      */
/*                                                                     */
/* Deliberately its own module rather than a field bolted onto an      */
/* existing one: snapshot.c skips a module whose magic is unknown or   */
/* whose version differs (loudly), so a NEW module leaves every        */
/* existing asset loadable — they simply carry no obligation, which is */
/* exactly their old behaviour.  Bumping an existing module's version  */
/* would instead make old files skip that module's whole payload.      */
/* ================================================================== */

static UINT32 kbdrel_snap_size(void) { return (UINT32)KEY_BITMAP_SIZE; }

/* ★The set is what the FROZEN GUEST believes is held — never "what the host has
 * down right now".  Those two are the same thing only while the guest is
 * RUNNING; the moment a host UI takes over they diverge completely, because the
 * user then types AT the UI (console commands, menu navigation) and the guest,
 * being stopped with its drain switched off, never sees any of it.  OR-ing the
 * live bitmap in here would have shipped every one of those keystrokes as a
 * release the guest is owed — and since the replay is inserted at the FRONT of
 * the queue, that noise would be delivered ahead of a `keysnap`-baked key.
 *
 * So this writes the obligation and nothing else.  It is captured at the exact
 * ledger, which is maintained continuously from the guest's own reads — so there
 * is no capture moment for any save path to miss, Quick Save included. */
static void kbdrel_snap_save(void *buf)
{
    UINT8 *p = (UINT8 *)buf;
    for (int i = 0; i < KEY_BITMAP_SIZE; i++) p[i] = guest_held[i];
}

static EFI_STATUS kbdrel_snap_load(const void *buf, UINT32 size)
{
    if (size != (UINT32)KEY_BITMAP_SIZE) return EFI_COMPROMISED_DATA;
    const UINT8 *p = (const UINT8 *)buf;
    for (int i = 0; i < KEY_BITMAP_SIZE; i++) guest_held[i] = p[i];
    guest_in_e0 = FALSE;
    guest_skip  = 0;
    return EFI_SUCCESS;
}

static snapshot_device_ops_t kbdrel_snap_ops = {
    .name        = "kbdrel",
    .magic       = 0x4C52424BU,   /* 'KBRL' */
    .version     = 1,
    .size        = kbdrel_snap_size,
    .fingerprint = NULL,
    .save        = kbdrel_snap_save,
    .load        = kbdrel_snap_load,
};

void kbd_dev_force_release(UINT16 key)
{
    bitmap_clear(key);
}
