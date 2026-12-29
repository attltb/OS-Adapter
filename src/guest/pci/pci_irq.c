/*
 * PCI Interrupt Routing Layer
 *
 * Maps PCI INTx pins to ISA IRQs via the PIIX3 PIRQ routing table.
 * Follows the Bochs pci2isa.cc pattern with irq_level tracking for
 * correct level-triggered IRQ sharing.
 *
 * References:
 *   Intel 82371SB (PIIX3) datasheet, Section 5.2.3
 *   Bochs iodev/pci2isa.cc
 */

#include "guest/pci/pci_irq.h"
#include "guest/pci/pci_emu.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* gsi_pirq_level — the IOAPIC's PIRQ pins (A1) */
#include "tools/snapshot.h"
#include <pthread.h>

/* §pci-irq-lock (12-15) — the sets below are shared by every PCI function's INTx.  Today every caller is the vCPU
 * thread; the lock is for a device that raises its line from another thread (the Windows doorbell thread —
 * DESIGN-WINDOWS-PORT 할 일 1 ⓑ).  Not recursive.  Order: { a device's own lock (virtio …) } → this → { the I/O APIC
 * (gsi_pirq_level) | the PIC (pic_mtx) } — neither calls back here.  The PIRQ routing register is written before
 * its callback runs (pci_emu), so a line moved by another thread in between is reconciled against pirq_src (the
 * route-independent truth) — see move_locked. */
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t pci_irq_snap_ops;

/*
 * irq_level[pirq][irq] — the set of PCI FUNCTIONS asserting this PIRQ on
 * this IRQ, one bit per function: its registry index (§pci-bridge — was (dev, func) on bus 0).
 * When the entire irq_level[*][irq] is empty the IRQ line is low.  This
 * enables correct level-triggered sharing: the IRQ stays asserted as long as
 * any function holds it.
 *
 * ★§irq-func (DESIGN-P4-CLASS U1): it used to be one bit per DEVICE
 * (1 << dev_slot).  Two functions of one device that share a pin — ICH2's two
 * UHCI controllers at 1F.2 / 1F.4 are the case that is coming — then cleared
 * each other's assertion: the first to drop its line lowered the IRQ while the
 * other still held it, and a level interrupt was lost.  A wired-OR is per
 * driver, and a driver is a function.
 */
#define SRC_WORDS  8                                   /* 256 bits */
/* §pci-bridge (P0) — a source is the function's registry index (a bus-0 dev/func pair is no
 * longer unique once functions sit behind bridges).  Snapshots written before this keyed it
 * by SRC_OLD(dev, func); the load converts. */
#define SRC_OLD(dev, func)  ((UINT32)(((func) & 7u) << 5 | ((dev) & 31u)))
typedef struct { UINT32 w[SRC_WORDS]; } src_set_t;
static src_set_t irq_level[PCI_PIRQ_N][16];
/* §pirq-line (A1) — who asserts each PIRQ, whatever its 8259 steering says (irq_level above only records a
 * PIRQ that is routed to an ISA IRQ).  The I/O APIC hears PIRQ A-H on pins 16-23 directly. */
static src_set_t pirq_src[PCI_PIRQ_N];

static BOOLEAN set_empty(const src_set_t *a)
{
    for (int i = 0; i < SRC_WORDS; i++) if (a->w[i]) return FALSE;
    return TRUE;
}
static void set_add(src_set_t *a, UINT32 b) { a->w[b >> 5] |=  (1U << (b & 31)); }
static void set_del(src_set_t *a, UINT32 b) { a->w[b >> 5] &= ~(1U << (b & 31)); }

/*
 * Board-level wiring: (device_slot, pin) → PIRQ index (0-3).
 *
 * ★The EXPANSION SLOTS come from board_slots.inc — the ONE description of the
 * board we model (ASUS P/I-P65UP5).  The firmware side includes the same file
 * (third_party/seabios pciinit.c / pirtable.c), because a $PIR is a
 * DESCRIPTION of this wiring rather than a second opinion about it: when the
 * two drift, the BIOS steers an interrupt down a line the hardware does not
 * use and nothing reports it.  Edit the wiring THERE, never here.
 *
 * Anything OUTSIDE the declared slots keeps the old QEMU/Bochs swizzle
 *     PIRQ = ((dev_slot - 1) + (pin - 1)) & 3
 * (Bochs: pirq = ((devfunc >> 3) + line - 2) & 3).  Today that is reached by
 * exactly one caller: our PIIX4 ACPI at 0:01.3, which is an on-board function
 * with no slot of its own and no counterpart on the oracle's PIIX3.
 */
#define OSA_BOARD_SLOT(dev, nr, a, b, c, d) { (dev), { (a), (b), (c), (d) } },
static const struct { UINT8 dev; UINT8 pirq[4]; } board_slots[] = {
#include "guest/pci/board_slots.inc"
};
#undef OSA_BOARD_SLOT

static UINT8 slot_pin_to_pirq(UINT8 dev_slot, UINT8 pin)
{
    for (UINTN i = 0; i < sizeof(board_slots) / sizeof(board_slots[0]); i++)
        if (board_slots[i].dev == dev_slot)
            return board_slots[i].pirq[(pin - 1) & 0x03];
    return ((dev_slot - 1) + (pin - 1)) & 0x03;
}

/*
 * Read the PIRQ routing register from the PIIX3 config space.
 * Returns the target IRQ (0-15), or a value >= 0x80 if disabled.
 */
static UINT8 piix3_pirq_irq(UINT8 pirq)
{
    pci_device_t *piix3 = pci_find_device(0, 1, 0);
    if (!piix3 || pirq >= 4)
        return 0x80;  /* no PIIX3 (or PIRQ E-H, which it has not) → disabled */
    return piix3->config[0x60 + pirq];
}
static UINT8 (*g_router)(UINT8) = piix3_pirq_irq;
void pci_irq_set_router(UINT8 (*fn)(UINT8)) { g_router = fn ? fn : piix3_pirq_irq; }
static UINT8 get_pirq_irq(UINT8 pirq) { return g_router(pirq); }

/*
 * Check if any PIRQ is still asserting on this IRQ.
 */
static BOOLEAN irq_still_asserted(UINT8 irq)
{
    for (int p = 0; p < PCI_PIRQ_N; p++)
        if (!set_empty(&irq_level[p][irq])) return TRUE;
    return FALSE;
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void pci_irq_init(void)
{
    for (int p = 0; p < PCI_PIRQ_N; p++)
        for (int i = 0; i < 16; i++)
            irq_level[p][i] = (src_set_t){ { 0 } };
    for (int p = 0; p < PCI_PIRQ_N; p++) pirq_src[p] = (src_set_t){ { 0 } };
    snapshot_register(&pci_irq_snap_ops);
}

/* ================================================================== */
/* Snapshot support — saves the per-PIRQ-per-IRQ assertion bitmap so  */
/* level-triggered sharing state is preserved.  Without this, any IRQ */
/* that was asserted at save time would silently de-assert on load.   */
/* ================================================================== */

/* §irq-func: the per-function sets (`v2` layout).  The older payload held
 * one bit per device — loaded as function 0 of that device, which is what
 * every PCI interrupt source was when it was written (VGA, NE2000).  The
 * module version stays 1 (snapshot.c rejects a version mismatch outright);
 * the payload SIZE says which layout it is. */
typedef struct __attribute__((packed)) {
    UINT32 irq_level[4][16];
} pci_irq_snap_v1_t;
typedef struct __attribute__((packed)) {
    UINT32 irq_level[4][16][SRC_WORDS];
} pci_irq_snap_v2_t;

/* §pci-bridge (P0) — 8 PIRQs, sources by registry index */
typedef struct __attribute__((packed)) {
    UINT32 magic;
    UINT32 irq_level[PCI_PIRQ_N][16][SRC_WORDS];
} pci_irq_snap_v3_t;
#define PIRQ_V3_MAGIC 0x33524950u   /* 'PIR3' */

/* §pirq-line (A1) — v3 + the per-PIRQ wire sets.  Older payloads rebuild them as the union of the routed sets
 * (an assertion on an unrouted PIRQ was not recorded then). */
typedef struct __attribute__((packed)) {
    pci_irq_snap_v3_t v3;
    UINT32 pirq_src[PCI_PIRQ_N][SRC_WORDS];
} pci_irq_snap_v4_t;

static UINT32 pci_irq_snap_size_fn(void)
{
    return (UINT32)sizeof(pci_irq_snap_v4_t);
}

static void pci_irq_snap_save(void *buf)
{
    pthread_mutex_lock(&g_mtx);
    pci_irq_snap_v4_t *s4 = (pci_irq_snap_v4_t *)buf;
    pci_irq_snap_v3_t *s = &s4->v3;
    s->magic = PIRQ_V3_MAGIC;
    for (int p = 0; p < PCI_PIRQ_N; p++)
        for (int i = 0; i < 16; i++)
            for (int w = 0; w < SRC_WORDS; w++)
                s->irq_level[p][i][w] = irq_level[p][i].w[w];
    for (int p = 0; p < PCI_PIRQ_N; p++)
        for (int w = 0; w < SRC_WORDS; w++)
            s4->pirq_src[p][w] = pirq_src[p].w[w];
    pthread_mutex_unlock(&g_mtx);
}

static void rebuild_pirq_src(void)
{
    for (int p = 0; p < PCI_PIRQ_N; p++) {
        pirq_src[p] = (src_set_t){ { 0 } };
        for (int i = 0; i < 16; i++)
            for (int w = 0; w < SRC_WORDS; w++) pirq_src[p].w[w] |= irq_level[p][i].w[w];
    }
}

/* An older payload's (dev, func) source on bus 0 → this machine's registry index. */
static void add_old_src(src_set_t *dst, UINT32 old)
{
    pci_device_t *d = pci_find_device(0, (UINT8)(old & 31u), (UINT8)((old >> 5) & 7u));
    if (d) set_add(dst, (UINT32)pci_device_index(d));
}

static EFI_STATUS pci_irq_snap_load_old(const void *buf, UINT32 size);
static EFI_STATUS pci_irq_snap_load_locked(const void *buf, UINT32 size);
static EFI_STATUS pci_irq_snap_load(const void *buf, UINT32 size)
{
    pthread_mutex_lock(&g_mtx);
    EFI_STATUS st = pci_irq_snap_load_locked(buf, size);
    pthread_mutex_unlock(&g_mtx);
    return st;
}
static EFI_STATUS pci_irq_snap_load_locked(const void *buf, UINT32 size)
{
    if (size == sizeof(pci_irq_snap_v4_t)) {
        const pci_irq_snap_v4_t *s4 = (const pci_irq_snap_v4_t *)buf;
        EFI_STATUS st = pci_irq_snap_load_old(&s4->v3, sizeof(pci_irq_snap_v3_t));
        if (EFI_ERROR(st)) return st;
        for (int p = 0; p < PCI_PIRQ_N; p++)
            for (int w = 0; w < SRC_WORDS; w++) pirq_src[p].w[w] = s4->pirq_src[p][w];
        return EFI_SUCCESS;
    }
    EFI_STATUS st = pci_irq_snap_load_old(buf, size);
    if (!EFI_ERROR(st)) rebuild_pirq_src();
    return st;
}

static EFI_STATUS pci_irq_snap_load_old(const void *buf, UINT32 size)
{
    for (int p = 0; p < PCI_PIRQ_N; p++)
        for (int i = 0; i < 16; i++)
            irq_level[p][i] = (src_set_t){ { 0 } };
    if (size == sizeof(pci_irq_snap_v1_t)) {
        const pci_irq_snap_v1_t *s = (const pci_irq_snap_v1_t *)buf;
        for (int p = 0; p < 4; p++)
            for (int i = 0; i < 16; i++)
                for (UINT32 b = 0; b < 32; b++)
                    if (s->irq_level[p][i] & (1u << b)) add_old_src(&irq_level[p][i], SRC_OLD(b, 0));   /* func 0: bit = dev */
        return EFI_SUCCESS;
    }
    if (size == sizeof(pci_irq_snap_v2_t)) {
        const pci_irq_snap_v2_t *s = (const pci_irq_snap_v2_t *)buf;
        for (int p = 0; p < 4; p++)
            for (int i = 0; i < 16; i++)
                for (UINT32 b = 0; b < SRC_WORDS * 32u; b++)
                    if (s->irq_level[p][i][b >> 5] & (1u << (b & 31))) add_old_src(&irq_level[p][i], b);
        return EFI_SUCCESS;
    }
    if (size != sizeof(pci_irq_snap_v3_t)) return EFI_COMPROMISED_DATA;
    const pci_irq_snap_v3_t *s = (const pci_irq_snap_v3_t *)buf;
    if (s->magic != PIRQ_V3_MAGIC) return EFI_COMPROMISED_DATA;
    for (int p = 0; p < PCI_PIRQ_N; p++)
        for (int i = 0; i < 16; i++)
            for (int w = 0; w < SRC_WORDS; w++)
                irq_level[p][i].w[w] = s->irq_level[p][i][w];
    return EFI_SUCCESS;
}

static snapshot_device_ops_t pci_irq_snap_ops = {
    .name        = "pci_irq",
    .magic       = 0x51524950U,    /* 'PIRQ' */
    .version     = 1,   /* §irq-func: two payload sizes, one version — load tells them apart by size,
                         * so snapshots saved before the per-function sets still load */
    .size        = pci_irq_snap_size_fn,
    .fingerprint = NULL,
    .save        = pci_irq_snap_save,
    .load        = pci_irq_snap_load,
};

/* The bus-0 slot and pin a function's INTx arrives on (§pci-bridge swizzle through each bridge). */
static void root_slot_pin(const pci_device_t *d, UINT8 *slot, UINT8 *pin)
{
    UINT8 p = *pin;
    while (d->parent) {
        p = (UINT8)(((p - 1u + d->dev) & 3u) + 1u);
        d = d->parent;
    }
    *slot = d->dev; *pin = p;
}

/* P4 — the i845 board's wiring (board_i845.inc): by where the function sits, not by the 90s board's slots. */
#define OSA_I845_WIRE(w, dev, nr, a, b, c, d) { (w), (dev), { (a), (b), (c), (d) } },
static const struct { UINT8 where, dev; UINT8 pirq[4]; } i845_wire[] = {
#include "guest/pci/board_i845.inc"
};
#undef OSA_I845_WIRE
static BOOLEAN g_wire_i845;
void pci_irq_use_i845_wiring(void) { g_wire_i845 = TRUE; }

static UINT8 i845_pirq(const pci_device_t *d, UINT8 pin)
{
    /* Walk up to the function that sits directly on bus 0 or directly behind 00:01.0 / 00:1E.0 (deeper
     * bridges swizzle as the PCI bridge spec says). */
    while (d->parent && d->parent->parent) {
        pin = (UINT8)(((pin - 1u + d->dev) & 3u) + 1u);
        d = d->parent;
    }
    UINT8 where = !d->parent ? 0 : d->parent->dev == 0x01 ? 1 : 2;
    for (UINTN i = 0; i < sizeof(i845_wire) / sizeof(i845_wire[0]); i++)
        if (i845_wire[i].where == where && i845_wire[i].dev == d->dev)
            return i845_wire[i].pirq[(pin - 1) & 3];
    if (where == 2) return (UINT8)(4 + ((d->dev + pin - 1u) & 3u));   /* an undeclared hub-bus device: E-H rotation */
    return (UINT8)((d->dev + pin - 1u) & 3u);
}

static void set_level_pirq(UINT8 pirq, UINT32 src, BOOLEAN level)
{
    UINT8 irq;
    if (pirq >= PCI_PIRQ_N) return;
    {   /* §pirq-line — the PIRQ wire itself (the I/O APIC's pin) */
        BOOLEAN was = !set_empty(&pirq_src[pirq]);
        if (level) set_add(&pirq_src[pirq], src); else set_del(&pirq_src[pirq], src);
        BOOLEAN now = !set_empty(&pirq_src[pirq]);
        if (was != now) gsi_pirq_level(pirq, now);
    }
    irq = get_pirq_irq(pirq);
    if (irq >= 0x80 || irq > 15)
        return;  /* PIRQ disabled / invalid */
    if (level) {
        if (!irq_still_asserted(irq))           /* no function was asserting it: raise it on the PIC */
            pic_raise_irq(irq);
        set_add(&irq_level[pirq][irq], src);
    } else {
        set_del(&irq_level[pirq][irq], src);
        if (!irq_still_asserted(irq))           /* the last one let go: lower it */
            pic_lower_irq(irq);
    }
}

void pci_irq_set_level(struct pci_device *d, UINT8 pin, BOOLEAN level)
{
    if (!d || pin < 1 || pin > 4) return;
    UINT8 pirq;
    if (g_wire_i845) pirq = i845_pirq(d, pin);
    else {
        UINT8 slot, p = pin;
        root_slot_pin(d, &slot, &p);
        pirq = slot_pin_to_pirq(slot, p);
    }
    pthread_mutex_lock(&g_mtx);
    set_level_pirq(pirq, (UINT32)pci_device_index(d), level);
    pthread_mutex_unlock(&g_mtx);
}

/* A bus-0 function by its slot (the callers that predate §pci-bridge). */
void pci_irq_assert(UINT8 dev_slot, UINT8 func, UINT8 pin)
{
    pci_device_t *d = pci_find_device(0, dev_slot, func);
    if (d) pci_irq_set_level(d, pin, TRUE);
}

void pci_irq_deassert(UINT8 dev_slot, UINT8 func, UINT8 pin)
{
    pci_device_t *d = pci_find_device(0, dev_slot, func);
    if (d) pci_irq_set_level(d, pin, FALSE);
}

/* PIRQ p moved from old_irq to new_irq (≥ 16 = not routed).  The assertions carried = what sat on the old IRQ plus what a
 * raise after the register write already put on the new one, kept only where the function still asserts (pirq_src) —
 * with one thread that is exactly the old IRQ's set (the new one is empty and the old ⊆ pirq_src). */
static void move_locked(UINT8 p, UINT8 old_irq, UINT8 new_irq)
{
    src_set_t asserting = { { 0 } };
    if (old_irq < 16) asserting = irq_level[p][old_irq];
    if (new_irq < 16) for (int w = 0; w < SRC_WORDS; w++) asserting.w[w] |= irq_level[p][new_irq].w[w];
    if (set_empty(&asserting)) return;                  /* nothing was active on this PIRQ */
    for (int w = 0; w < SRC_WORDS; w++) asserting.w[w] &= pirq_src[p].w[w];
    if (old_irq < 16) {
        irq_level[p][old_irq] = (src_set_t){ { 0 } };
        if (!irq_still_asserted(old_irq)) pic_lower_irq(old_irq);
    }
    if (new_irq < 16) {
        BOOLEAN was_high = irq_still_asserted(new_irq);
        irq_level[p][new_irq] = asserting;
        BOOLEAN now_high = irq_still_asserted(new_irq);
        if (now_high && !was_high) pic_raise_irq(new_irq);
        else if (!now_high && was_high) pic_lower_irq(new_irq);
    }
    /* new_irq ≥ 0x80 — the PIRQ is now disabled: its assertions reach no 8259 line (pirq_src keeps them for the I/O APIC) */
}

void pci_irq_pirq_moved(UINT8 p, UINT8 old_irq, UINT8 new_irq)
{
    if (p >= PCI_PIRQ_N || old_irq == new_irq) return;
    pthread_mutex_lock(&g_mtx);
    move_locked(p, old_irq, new_irq);
    pthread_mutex_unlock(&g_mtx);
}

void pci_irq_routing_changed(const UINT8 old_pirq[4], const UINT8 new_pirq[4])
{
    /* A PIRQ routing register changed (e.g. PIRQA from IRQ 11 to IRQ 10): lower the old IRQ if nothing else holds it,
     * move the assertions, raise the new IRQ if it was low. */
    pthread_mutex_lock(&g_mtx);
    for (UINT8 p = 0; p < 4; p++)
        if (old_pirq[p] != new_pirq[p]) move_locked(p, old_pirq[p], new_pirq[p]);
    pthread_mutex_unlock(&g_mtx);
}
