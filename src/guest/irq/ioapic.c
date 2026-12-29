/*
 * I/O APIC — see ioapic.h.  DESIGN-P4-CLASS §6 A1.
 *
 * State: the 24 redirection entries (lo/hi), the input levels (`intin`), the requests waiting to be sent
 * (`irr`), ID / BOOT_CONFIG / the index register.  The entry's own bits carry Remote IRR (14) and Delivery
 * Status (12) — both read-only to software (82093AA; the ICH2 table calls RIRR «R/W» but defines it by the
 * hardware events only, and QEMU keeps it read-only too).
 *
 * Service (QEMU ioapic_service shape): a pin with its irr bit set and not masked is sent unless it is a
 * level pin whose Remote IRR is still set.  Sending a level interrupt sets Remote IRR (not for NMI / INIT,
 * §9.5.10) and leaves irr = the line; sending an edge clears irr.  Messages go out with the lock released
 * (apic_bus.h).  A message nobody accepts sets Delivery Status and stays pending (edge: irr kept; level: the
 * line is still in irr and Remote IRR is not set) — retried at the next service.
 */
#include <pthread.h>
#include "guest/irq/ioapic.h"
#include "guest/irq/apic_bus.h"
#include "guest/mmio.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/snapshot.h"

#define IOAPIC_BASE      0xFEC00000u
#define IOAPIC_WINDOW    0x1000u

#define RTE_VECTOR(lo)   ((UINT8)((lo) & 0xFF))
#define RTE_MODE(lo)     ((UINT8)(((lo) >> 8) & 7))
#define RTE_LOGICAL      (1u << 11)
#define RTE_DSTATUS      (1u << 12)
#define RTE_POLARITY     (1u << 13)
#define RTE_RIRR         (1u << 14)
#define RTE_LEVEL        (1u << 15)
#define RTE_MASKED       (1u << 16)
#define RTE_LO_RW        (0x000000FFu | (7u << 8) | RTE_LOGICAL | RTE_POLARITY | RTE_LEVEL | RTE_MASKED)

typedef struct {
    UINT32  lo[IOAPIC_PINS], hi[IOAPIC_PINS];
    UINT32  intin;          /* input levels */
    UINT32  irr;            /* requests waiting to be sent */
    UINT8   id;             /* ID bits 27:24 */
    UINT8   regsel;
    UINT8   boot_cfg;       /* BOOT_CONFIG bit 0 (DT) */
    UINT8   decode;         /* bit 0 APIC_EN · bit 1 XAPIC_EN */
} ioapic_state_t;

static ioapic_state_t   s;
static BOOLEAN          g_present;
static int              g_mmio = -1;
static UINT64           g_unaccepted;   /* messages no local APIC took (A1: all of them) */
static pthread_mutex_t  g_mtx = PTHREAD_MUTEX_INITIALIZER;

static snapshot_device_ops_t ioapic_snap_ops;

/* §split-irqchip (kvm.c) — the kernel's local APIC must know which vectors are level from this chip, to report their
 * EOI (KVM_EXIT_IOAPIC_EOI → ioapic_eoi).  The table is copied under the lock and sent outside it. */
extern void kvm_backend_ioapic_routes(const UINT32 *lo, const UINT32 *hi, UINT32 n);
static void routes_sync(void)
{
    UINT32 lo[IOAPIC_PINS], hi[IOAPIC_PINS];
    pthread_mutex_lock(&g_mtx);
    for (int i = 0; i < IOAPIC_PINS; i++) { lo[i] = s.lo[i]; hi[i] = s.hi[i]; }
    pthread_mutex_unlock(&g_mtx);
    kvm_backend_ioapic_routes(lo, hi, IOAPIC_PINS);
}

BOOLEAN ioapic_present(void) { return g_present; }

static void reset_state(void)
{
    for (int i = 0; i < IOAPIC_PINS; i++) { s.lo[i] = RTE_MASKED; s.hi[i] = 0; }   /* §9.5.10: mask = 1, 15:12 = 0 */
    s.intin = s.irr = 0;
    s.id = 0; s.regsel = 0; s.boot_cfg = 0;
}

/* ------------------------------------------------------------------ */
/* Service — pick the messages under the lock, send them outside it    */
/* ------------------------------------------------------------------ */

typedef struct { UINT8 pin, dest, mode, vector; BOOLEAN logical, level; } msg_t;

static int pick_locked(msg_t *out)
{
    int n = 0;
    for (UINT8 pin = 0; pin < IOAPIC_PINS; pin++) {
        UINT32 bit = 1u << pin, lo = s.lo[pin];
        if (!(s.irr & bit) || (lo & RTE_MASKED)) continue;
        UINT8 mode = RTE_MODE(lo);
        BOOLEAN level = (lo & RTE_LEVEL) && mode != APIC_DM_NMI && mode != APIC_DM_INIT;   /* NMI/INIT: edge always */
        if (level && (lo & RTE_RIRR)) continue;
        if (level) s.lo[pin] |= RTE_RIRR;
        else       s.irr &= ~bit;
        s.lo[pin] &= ~RTE_DSTATUS;
        out[n++] = (msg_t){ pin, (UINT8)(s.hi[pin] >> 24), mode, RTE_VECTOR(lo), (lo & RTE_LOGICAL) != 0, level };
    }
    return n;
}

static void send(const msg_t *m, int n)
{
    for (int i = 0; i < n; i++) {
        if (apic_bus_deliver(m[i].dest, m[i].logical, m[i].mode, m[i].vector, m[i].level, m[i].pin == IOAPIC_PIN_IRQ0)) continue;
        pthread_mutex_lock(&g_mtx);
        UINT32 bit = 1u << m[i].pin;
        s.lo[m[i].pin] |= RTE_DSTATUS;                       /* held pending */
        if (m[i].level) s.lo[m[i].pin] &= ~RTE_RIRR;          /* not accepted → nothing to EOI */
        else            s.irr |= bit;
        g_unaccepted++;
        pthread_mutex_unlock(&g_mtx);
    }
}

/* Called with the lock HELD; releases it. */
static void service_and_unlock(void)
{
    msg_t m[IOAPIC_PINS];
    int n = pick_locked(m);
    pthread_mutex_unlock(&g_mtx);
    if (n) send(m, n);
}

/* ------------------------------------------------------------------ */
/* Input pins · EOI                                                    */
/* ------------------------------------------------------------------ */

static void set_level_locked(UINT8 pin, BOOLEAN level)
{
    UINT32 bit = 1u << pin;
    if (!!(s.intin & bit) == !!level) return;
    if (level) {
        s.intin |= bit;
        if ((s.lo[pin] & RTE_LEVEL) || !(s.lo[pin] & RTE_MASKED))   /* an edge on a masked pin is dropped */
            s.irr |= bit;
    } else {
        s.intin &= ~bit;
        if (s.lo[pin] & RTE_LEVEL) s.irr &= ~bit;                    /* the level is withdrawn */
    }
}

void ioapic_set_level(UINT8 pin, BOOLEAN level)
{
    if (!g_present || pin >= IOAPIC_PINS) return;
    pthread_mutex_lock(&g_mtx);
    set_level_locked(pin, level);
    service_and_unlock();
}

void ioapic_edge(UINT8 pin)
{
    if (!g_present || pin >= IOAPIC_PINS) return;
    pthread_mutex_lock(&g_mtx);
    if (s.intin & (1u << pin)) { pthread_mutex_unlock(&g_mtx); return; }   /* held high: no edge */
    set_level_locked(pin, TRUE);
    msg_t m[IOAPIC_PINS];
    int n = pick_locked(m);
    set_level_locked(pin, FALSE);
    pthread_mutex_unlock(&g_mtx);
    if (n) send(m, n);
}

/* A4 — is an unmasked ExtINT entry wired (virtual wire through the I/O APIC — the 8259 then reaches the CPU)? */
BOOLEAN ioapic_extint_routed(void)
{
    if (!g_present) return FALSE;
    pthread_mutex_lock(&g_mtx);
    BOOLEAN r = FALSE;
    for (int pin = 0; pin < IOAPIC_PINS && !r; pin++)
        r = !(s.lo[pin] & RTE_MASKED) && RTE_MODE(s.lo[pin]) == APIC_DM_EXTINT;
    pthread_mutex_unlock(&g_mtx);
    return r;
}

void ioapic_eoi(UINT8 vector)
{
    if (!g_present) return;
    pthread_mutex_lock(&g_mtx);
    for (int pin = 0; pin < IOAPIC_PINS; pin++)
        if (RTE_VECTOR(s.lo[pin]) == vector && (s.lo[pin] & RTE_RIRR))
            s.lo[pin] &= ~RTE_RIRR;          /* a line still high is in irr and goes out again below */
    service_and_unlock();
}

/* ------------------------------------------------------------------ */
/* Registers                                                           */
/* ------------------------------------------------------------------ */

static UINT32 read_indirect(UINT8 r)
{
    switch (r) {
    case 0x00: return (UINT32)(s.id & 0x0F) << 24;
    case 0x01: return 0x00170002u | ((s.decode & 2) ? 0x8000u : 0);   /* 24 entries · version 02h · PRQ with XAPIC_EN */
    case 0x02: return (UINT32)(s.id & 0x0F) << 24;                    /* ARBID follows the ID load (§9.5.8) */
    case 0x03: return s.boot_cfg;
    }
    if (r >= 0x10 && r < 0x10 + 2 * IOAPIC_PINS) {
        int pin = (r - 0x10) >> 1;
        return (r & 1) ? s.hi[pin] : s.lo[pin];
    }
    return 0;
}

static void write_indirect(UINT8 r, UINT32 v)
{
    switch (r) {
    case 0x00: s.id = (UINT8)((v >> 24) & 0x0F); return;
    case 0x03: s.boot_cfg = (UINT8)(v & 1); return;
    }
    if (r >= 0x10 && r < 0x10 + 2 * IOAPIC_PINS) {
        int pin = (r - 0x10) >> 1;
        if (r & 1) { s.hi[pin] = v & 0xFF000000u; return; }
        UINT32 old = s.lo[pin];
        s.lo[pin] = (old & ~RTE_LO_RW) | (v & RTE_LO_RW);
        if (!(s.lo[pin] & RTE_LEVEL)) s.lo[pin] &= ~RTE_RIRR;          /* RIRR is undefined for edge */
        UINT32 bit = 1u << pin;
        /* Level pins: irr = the line, whatever the mask.  Edge pins: switching modes forgets a held level. */
        if (s.lo[pin] & RTE_LEVEL) { if (s.intin & bit) s.irr |= bit; else s.irr &= ~bit; }
        else if ((old & RTE_LEVEL) && !(s.lo[pin] & RTE_LEVEL)) s.irr &= ~bit;
    }
}

static UINT32 JIT_ABI ioapic_mmio_read(void *ctx, UINT32 addr, UINT32 size)
{
    (void)ctx;
    UINT32 off = addr & (IOAPIC_WINDOW - 1), v = 0;
    pthread_mutex_lock(&g_mtx);
    if ((off & ~3u) == 0x00)      v = s.regsel;
    else if ((off & ~3u) == 0x10) v = read_indirect(s.regsel);
    pthread_mutex_unlock(&g_mtx);
    v >>= (off & 3) * 8;
    return size >= 4 ? v : v & ((1u << (size * 8)) - 1u);
}

static void JIT_ABI ioapic_mmio_write(void *ctx, UINT32 addr, UINT32 value, UINT32 size)
{
    (void)ctx; (void)size;
    UINT32 off = addr & (IOAPIC_WINDOW - 1);
    pthread_mutex_lock(&g_mtx);
    switch (off) {
    case 0x00: s.regsel = (UINT8)value; pthread_mutex_unlock(&g_mtx); return;
    case 0x10:
        debug_printf(DBG_CLS_PIC, "[IOAPIC] reg %x <- %x\n", (UINT64)s.regsel, (UINT64)value);
        {   BOOLEAN rte = s.regsel >= 0x10 && s.regsel < 0x10 + 2 * IOAPIC_PINS;
            write_indirect(s.regsel, value);
            service_and_unlock();
            if (rte) routes_sync(); }
        return;
    case 0x20: {                                 /* IRQ pin assertion: a message for pin 4:0 (§9.5.4 · §5.8.4) */
        UINT8 pin = (UINT8)(value & 0x1F);
        if (pin < IOAPIC_PINS && pin != 0 && pin != 2 && pin != 8 && pin != 13 && !(s.lo[pin] & RTE_MASKED))
            s.irr |= 1u << pin;
        if (pin < IOAPIC_PINS && (s.lo[pin] & RTE_LEVEL) && !(s.intin & (1u << pin))) {
            /* a level message carries no held line: send it once, Remote IRR guards the EOI */
            msg_t m[IOAPIC_PINS];
            int n = pick_locked(m);
            s.irr &= ~(1u << pin);
            pthread_mutex_unlock(&g_mtx);
            if (n) send(m, n);
            return;
        }
        service_and_unlock();
        return;
    }
    case 0x40:                                   /* EOI register (§9.5.5) */
        pthread_mutex_unlock(&g_mtx);
        ioapic_eoi((UINT8)value);
        return;
    }
    pthread_mutex_unlock(&g_mtx);
}

void ioapic_set_decode(BOOLEAN apic_en, BOOLEAN xapic_en)
{
    if (!g_present) return;
    UINT8 d = (UINT8)((apic_en ? 1 : 0) | (xapic_en ? 2 : 0));
    pthread_mutex_lock(&g_mtx);
    UINT8 was = s.decode;
    s.decode = d;
    pthread_mutex_unlock(&g_mtx);
    if ((was ^ d) & 1) {
        if (g_mmio >= 0) { mmio_unregister(g_mmio); g_mmio = -1; }
        if (apic_en) g_mmio = mmio_register(IOAPIC_BASE, IOAPIC_WINDOW, 0, NULL, ioapic_mmio_read, ioapic_mmio_write);
        serial_printf("[IOAPIC] decode %a at FEC00000\n", apic_en ? "on" : "off");
    }
}

void ioapic_init(void)
{
    g_present = TRUE;
    reset_state();
    s.decode = 0;
    snapshot_register(&ioapic_snap_ops);
}

/* ------------------------------------------------------------------ */
/* Snapshot 'IOAP' v1                                                  */
/* ------------------------------------------------------------------ */
/* The whole state, decode included (the LPC's GEN_CNTL is restored by the PCI module, but nothing replays
 * its write callback — so the decode the region was registered with travels here). */

static UINT32 ioapic_snap_size(void) { return (UINT32)sizeof(ioapic_state_t); }

static void ioapic_snap_save(void *buf)
{
    pthread_mutex_lock(&g_mtx);
    *(ioapic_state_t *)buf = s;
    pthread_mutex_unlock(&g_mtx);
}

static EFI_STATUS ioapic_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(ioapic_state_t)) return EFI_COMPROMISED_DATA;
    const ioapic_state_t *in = (const ioapic_state_t *)buf;
    pthread_mutex_lock(&g_mtx);
    UINT8 dec = in->decode;
    s = *in;
    s.decode = 0;                                /* re-applied below, so the region matches the image */
    pthread_mutex_unlock(&g_mtx);
    if (g_mmio >= 0) { mmio_unregister(g_mmio); g_mmio = -1; }
    ioapic_set_decode((dec & 1) != 0, (dec & 2) != 0);
    routes_sync();
    debug_printf(DBG_CLS_PIC, "[IOAPIC] snap load: decode=%x intin=%x irr=%x\n",
                 (UINT64)dec, (UINT64)s.intin, (UINT64)s.irr);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t ioapic_snap_ops = {
    .name        = "ioapic",
    .magic       = 0x50414F49U,    /* 'IOAP' */
    .version     = 1,
    .size        = ioapic_snap_size,
    .fingerprint = NULL,
    .save        = ioapic_snap_save,
    .load        = ioapic_snap_load,
};
