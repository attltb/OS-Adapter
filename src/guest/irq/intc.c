/*
 * The interrupt the CPU takes next — see intc.h.
 *
 * Priority between the two sources: the 8259 first.  ExtINT does not go through IRR / PPR on the APIC (the
 * vector comes from the INTA cycle), so there is no architectural order to copy; first keeps the 8259 machine's
 * behaviour wherever the APIC holds nothing, which is every guest that never programs it.
 */
#include "guest/irq/intc.h"
#include "guest/irq/lapic.h"
#include "guest/pic/pic.h"
#include "tools/snapshot.h"

static int     g_last_vec = -1;     /* the vector last handed out by peek/get */
static BOOLEAN g_last_apic;         /* …and whether the local APIC gave it */

#include "guest/irq/apic_bus.h"
/* §split-irqchip — while the kernel holds the local APIC its fixed vectors never come through here (only the 8259 does). */
static BOOLEAN apic_path(void) { return lapic_present() && lapic_active() && !apic_bus_kernel(); }

BOOLEAN intc_has_pending(void)
{
    if (!apic_path()) return pic_has_pending();
    return (lapic_takes_pic() && pic_has_pending()) || lapic_peek_fixed(-1) >= 0;
}

BOOLEAN intc_has_pending_except(int vec)
{
    if (!apic_path()) return pic_has_pending_except(vec);
    BOOLEAN apic_in_flight = g_last_apic && g_last_vec == vec;
    if (lapic_takes_pic() && (apic_in_flight ? pic_has_pending() : pic_has_pending_except(vec))) return TRUE;
    return lapic_peek_fixed(apic_in_flight ? vec : -1) >= 0;
}

int intc_peek_pending_vector(void)
{
    if (!apic_path()) { g_last_apic = FALSE; return g_last_vec = pic_peek_pending_vector(); }
    if (lapic_takes_pic()) {
        int p = pic_peek_pending_vector();
        if (p >= 0) { g_last_apic = FALSE; return g_last_vec = p; }
    }
    int v = lapic_peek_fixed(-1);
    g_last_apic = v >= 0;
    return g_last_vec = v;
}

void intc_ack_vector(int vec)
{
    if (vec < 0) return;
    BOOLEAN apic = (vec == g_last_vec) ? g_last_apic : (lapic_present() && lapic_irr_has((UINT8)vec));
    lapic_irqlog('a', vec, (int)(apic | ((vec == g_last_vec) << 1)));
    if (apic) lapic_ack_fixed((UINT8)vec);
    else { pic_ack_vector(vec); if (lapic_present()) lapic_extint_taken(); }
}

int intc_get_pending_vector(void)
{
    if (!apic_path()) { g_last_apic = FALSE; return g_last_vec = pic_get_pending_vector(); }
    int v = intc_peek_pending_vector();
    if (v >= 0) {
        lapic_irqlog('g', v, g_last_apic);
        if (g_last_apic) lapic_ack_fixed((UINT8)v);
        else { int g = pic_get_pending_vector(); (void)g; lapic_extint_taken(); }
    }
    return v;
}

void intc_unget_vector(int vec)
{
    if (vec < 0) return;
    if (vec == g_last_vec && g_last_apic) lapic_unget_fixed((UINT8)vec);
    else pic_unget_vector(vec);
}

/* ------------------------------------------------------------------ */
/* Snapshot 'INTC' v1 (A6)                                             */
/* ------------------------------------------------------------------ */
/* Which source gave the vector last handed out.  A deferred-ACK backend (kvm.c) acknowledges at the next exit, and
 * a snapshot can fall between: without this the load-side ACK guessed from IRR, which picks the wrong chip when the
 * 8259 and the local APIC hold the same vector number.  Registered on APIC machines only (lapic_init) — elsewhere
 * the 8259 is the only source and the module would carry nothing. */
typedef struct { INT32 last_vec; UINT8 last_apic; UINT8 pad[3]; } intc_snap_t;

static UINT32 intc_snap_size(void) { return (UINT32)sizeof(intc_snap_t); }
static void intc_snap_save(void *buf)
{
    intc_snap_t *o = (intc_snap_t *)buf;
    o->last_vec = g_last_vec; o->last_apic = g_last_apic ? 1u : 0u; o->pad[0] = o->pad[1] = o->pad[2] = 0;
}
static EFI_STATUS intc_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(intc_snap_t)) return EFI_COMPROMISED_DATA;
    const intc_snap_t *in = (const intc_snap_t *)buf;
    g_last_vec = in->last_vec; g_last_apic = in->last_apic != 0;
    return EFI_SUCCESS;
}
static snapshot_device_ops_t intc_snap_ops = {
    .name        = "intc",
    .magic       = 0x43544E49U,    /* 'INTC' */
    .version     = 1,
    .size        = intc_snap_size,
    .fingerprint = NULL,
    .save        = intc_snap_save,
    .load        = intc_snap_load,
};
void intc_snap_register(void) { snapshot_register(&intc_snap_ops); }
