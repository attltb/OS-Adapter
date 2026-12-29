/*
 * virtio_pci.c — virtio-pci transport, transitional (V0a legacy I/O BAR · V0b modern capabilities → BAR4 · INTx) + split virtqueues.
 * docs/device/DESIGN-PARAVIRT-DEVICES.md §4 · §5 V0.  Spec: OASIS «Virtual I/O Device (VIRTIO)» 1.x —
 * §2.7 split virtqueues · §4.1.4.8 legacy PCI layout · §2.7.2 legacy ring layout (the used ring 4 KB-aligned).
 *
 * Legacy register file (BAR0, I/O), offsets from the BAR base — without MSI-X the device config starts at 0x14:
 *   00 R  host features (32)      04 RW guest features (32)   08 RW queue PFN (32 · 4 KB pages · 0 = off)
 *   0C R  queue size (16)         0E RW queue select (16)     10 W  queue notify (16)
 *   12 RW device status (8)       13 R  ISR (8 · reading clears it and drops INTx)
 *
 * Modern (§4.1.4) — vendor capabilities (ID 09h) at config 40h… point into BAR4 (32-bit memory, 16 KB):
 *   0000 common cfg (§4.1.4.3 · 38h bytes)   1000 ISR (1 byte · read-to-clear)   2000 device cfg   3000 notify (× 4 per queue)
 * No VIRTIO_PCI_CAP_PCI_CFG: our PCI layer has no config-read hook to back its window (Linux · virtio-win do not use it).
 *
 * MSI-X (V0c · PCI 3.0 §6.8.2) — only where a local APIC exists (P4 Class): capability 11h after the vendor ones · table in
 * BAR1 (32-bit memory 4 KB · entries at 000h · PBA at 800h) · nq + 1 vectors.  A message goes onto the APIC bus as the I/O
 * APIC's do (apic_bus_deliver).  With MSI-X on, the legacy layout grows two vector registers and the device config moves to 18h.
 */
#include "guest/virtio/virtio.h"
#include "guest/cpuid/cpuid.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/pci_irq.h"
#include "guest/machine.h"
#include "guest/command.h"        /* mem_read* / mem_write* · gpa_in_ram */
#include "guest/mmio.h"
#include "guest/irq/apic_bus.h"
#include "guest/irq/lapic.h"
#include "guest/pci/msix.h"
#include "tools/serial.h"
#include "tools/timer.h"
#include "tools/snapshot.h"
#include "vm.h"                   /* §v3c vm_map_region_n · guest_himap_replace */
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#define LEG_HOST_FEATURES  0x00
#define LEG_GUEST_FEATURES 0x04
#define LEG_QUEUE_PFN      0x08
#define LEG_QUEUE_NUM      0x0C
#define LEG_QUEUE_SEL      0x0E
#define LEG_QUEUE_NOTIFY   0x10
#define LEG_STATUS         0x12
#define LEG_ISR            0x13
#define LEG_CONFIG         0x14
#define LEG_MSIX_CONFIG    0x14     /* with MSI-X enabled */
#define LEG_MSIX_QUEUE     0x16
#define LEG_CONFIG_MSIX    0x18

#define MOD_COMMON         0x0000
#define MOD_ISR            0x1000
#define MOD_DEVICE         0x2000
#define MOD_NOTIFY         0x3000
#define MOD_BAR_SIZE       0x4000
#define MOD_NOTIFY_MULT    4

#define CAP_COMMON         1
#define CAP_NOTIFY         2
#define CAP_ISR            3
#define CAP_DEVICE         4
#define CAP_SHM            8      /* VIRTIO_PCI_CAP_SHARED_MEMORY_CFG (struct virtio_pci_cap64 · 24 bytes) */

#define VIRTIO_MAX_DEVS    8
#define MSIX_MAX           (VIRTIO_MAX_QUEUES + 1)   /* vectors per device (config + one per queue) — the snapshot's table rows */

typedef struct {
    virtio_dev_t d;
    UINT32       io_size;     /* BAR0 bytes (power of 2) */
    int          mmio;        /* BAR4 window handle · −1 = off */
    UINT32       mmio_base;
    msix_t       mx;          /* MSI-X (guest/pci/msix.c) · mx.cap 0 = none (no local APIC) */
    /* §v2 layout (virtio_pci_attach) — the defaults are virtio_pci_add's */
    BOOLEAN      modern_only;
    UINT8        mod_bar, msix_bar;
    UINT32       off_common, off_isr;
    UINT32       lo_size;
    mmio_read_fn  lo_read;
    mmio_write_fn lo_write;
    void         *lo_ctx;
    void        (*prev_write_cb)(pci_device_t *d, UINT8 reg, UINT8 old_val, UINT8 new_val);
    void        (*prev_loaded)(pci_device_t *d);
    /* §v3c shared memory region (virtio_pci_layout_t) */
    UINT8        shm_bar, shm_id;
    UINT32       shm_region;
    UINT64       shm_size;
    BOOLEAN      shm_bar64;   /* §bar32: 64-bit only on a long-mode part */
    void        *shm_hva;
    BOOLEAN      shm_mapped;
    UINT64       shm_base;
    pthread_mutex_t lk;       /* §virtio-lock (virtio.h) */
} vdev_slot_t;

static vdev_slot_t g_dev[VIRTIO_MAX_DEVS];
static int         g_trace = -1;
static UINT64      g_st_notify, g_st_pop, g_st_empty, g_st_push, g_st_irq, g_st_noint, g_st_isr;   /* VIRTIO_TRACE summary */
static UINT32      g_ndev;
/* VIRTIO_TRACE 를 처음 볼 때 읽는다.  ★(12-07) 전엔 레지스터 추적 (trace) 안에서만 읽어, modern (MMIO) 만 쓰는 드라이버는
 * trace 를 안 거쳐 알림 카운터 줄이 끝내 안 나왔다 (Debian virtio-blk). */
static inline BOOLEAN trace_on(void)
{
    if (g_trace < 0) { const char *e = getenv("VIRTIO_TRACE"); g_trace = e && *e == '1'; }
    return g_trace > 0;
}

/* ------------------------------------------------------------------ */
/* guest memory                                                         */
/* ------------------------------------------------------------------ */
static BOOLEAN ram_ok(UINT64 gpa, UINT32 n)
{
    return n && gpa + n <= 0x100000000ull && gpa_in_ram((UINT32)gpa, n);
}
/* ★§vio-bulk (12-05) — 페이지 조각마다 memcpy 한 번 · 쓰기 알림 (vgatr · pwatch · dc_note_write) 도 조각마다 한 번.  예전엔 바이트마다
 *   mem_write8 이었다: JIT 이 한 번이라도 돈 뒤엔 (§smc-guard 장부 · §ptw 감시 비트가 선다) 바이트마다 비트 검사가 붙어 Debian
 *   virtio-blk 1 MB 읽기가 HV 에서 0.66 → 1.0 s (Hybrid 가 JIT 를 한 번 다녀오면 그 뒤 HV 내내).  ram_ok 가 범위 전체를 RAM 안으로 보장한다. */
BOOLEAN virtio_write_guest(UINT64 gpa, const void *src, UINT32 n)
{
    if (!ram_ok(gpa, n)) return FALSE;
    const UINT8 *s = (const UINT8 *)src;
    UINT32 a = (UINT32)gpa;
    while (n) {
        UINT32 k = 4096u - (a & 0xFFFu); if (k > n) k = n;
        vgatr_note_write(a, k);
        pwatch_note(a, k, s[0], "virtio");
        memcpy(guest_pages[a >> GUEST_PAGE_SHIFT] + (a & 0xFFFu), s, k);
        guest_note_write(a, k);                       /* §hostw — the vCPU: dc_note_write · another thread: marked for the vCPU */
        a += k; s += k; n -= k;
    }
    return TRUE;
}
BOOLEAN virtio_read_guest(UINT64 gpa, void *dst, UINT32 n)
{
    if (!ram_ok(gpa, n)) return FALSE;
    UINT8 *d = (UINT8 *)dst;
    UINT32 a = (UINT32)gpa;
    while (n) {
        UINT32 k = 4096u - (a & 0xFFFu); if (k > n) k = n;
        memcpy(d, guest_pages[a >> GUEST_PAGE_SHIFT] + (a & 0xFFFu), k);
        a += k; d += k; n -= k;
    }
    return TRUE;
}

static void mark_broken(virtio_dev_t *d, const char *why, UINT64 gpa)
{
    if (!d->broken)
        serial_printf("[virtio] %a: ★%a (gpa %lx) — NEEDS_RESET until the driver resets the device\n",
                      d->ops->name, why, gpa);
    d->broken = TRUE;
    d->status |= VIRTIO_S_NEEDS_RESET;
}

/* ------------------------------------------------------------------ */
/* interrupt                                                            */
/* ------------------------------------------------------------------ */
static vdev_slot_t *slot_of(virtio_dev_t *d) { return (vdev_slot_t *)d; }   /* d is the slot's first member */
static BOOLEAN msix_on(const vdev_slot_t *s) { return msix_enabled(&s->mx); }
/* INTx only while MSI-X is off (PCI 3.0 §6.8.2: an enabled MSI-X function must not assert INTx). */
static void irq_update(virtio_dev_t *d)
{
    pci_irq_set_level(d->pci, PCI_INTA, d->isr != 0 && !msix_on(slot_of(d)) && !(d->pci->config[0x05] & 0x04));
}

static void msix_fire(vdev_slot_t *s, UINT16 v) { msix_notify(&s->mx, v); }

void virtio_lock(virtio_dev_t *d)   { pthread_mutex_lock(&slot_of(d)->lk); }
void virtio_unlock(virtio_dev_t *d) { pthread_mutex_unlock(&slot_of(d)->lk); }

void virtio_config_changed(virtio_dev_t *d)
{
    d->cfg_gen++;
    vdev_slot_t *s = slot_of(d);
    if (msix_on(s)) { if (d->cfg_msix != VIRTIO_MSI_NO_VECTOR) msix_fire(s, d->cfg_msix); return; }
    d->isr |= 2;
    irq_update(d);
}

/* ------------------------------------------------------------------ */
/* split virtqueue (§2.7)                                               */
/* ------------------------------------------------------------------ */
static void queue_layout(virtq_t *q)
{
    UINT64 base = (UINT64)q->pfn << 12;
    q->desc  = base;
    q->avail = base + 16u * q->num;
    q->used  = (q->avail + 2u * (3u + q->num) + 4095u) & ~4095ull;    /* legacy vring_size: used ring on the next 4 KB */
}

BOOLEAN virtq_pop(virtio_dev_t *d, UINT16 qi, virtq_chain_t *c)
{
    if (qi >= d->ops->nq || d->broken) return FALSE;
    virtq_t *q = &d->q[qi];
    if (!q->enabled || !q->num) return FALSE;
    if (!ram_ok(q->avail, 4u + 2u * q->num)) { mark_broken(d, "avail ring outside RAM", q->avail); return FALSE; }
    UINT16 avail_idx = mem_read16((UINT32)q->avail + 2);
    if (avail_idx == q->last_avail) { g_st_empty++; return FALSE; }
    g_st_pop++;
    if ((UINT16)(avail_idx - q->last_avail) > q->num) { mark_broken(d, "avail idx ran ahead of the ring", q->avail); return FALSE; }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);                           /* the ring entry after the idx (§2.7.13.3) */
    UINT16 head = mem_read16((UINT32)q->avail + 4u + 2u * (q->last_avail % q->num));
    q->last_avail++;
    if (head >= q->num) { mark_broken(d, "head index out of range", head); return FALSE; }
    c->head = head; c->n = 0;
    UINT16 i = head;
    for (UINT32 hops = 0; ; hops++) {
        if (hops >= q->num || c->n >= VIRTQ_CHAIN_MAX) { mark_broken(d, "descriptor chain loops or is too long", i); return FALSE; }
        UINT64 da = q->desc + 16u * i;
        if (!ram_ok(da, 16)) { mark_broken(d, "descriptor table outside RAM", da); return FALSE; }
        UINT64 addr  = mem_read64((UINT32)da);
        UINT32 len   = mem_read32((UINT32)da + 8);
        UINT16 flags = mem_read16((UINT32)da + 12);
        UINT16 next  = mem_read16((UINT32)da + 14);
        if (flags & VIRTQ_DESC_F_INDIRECT) { mark_broken(d, "indirect descriptor (not offered)", da); return FALSE; }
        c->b[c->n].addr = addr; c->b[c->n].len = len; c->b[c->n].write = (flags & VIRTQ_DESC_F_WRITE) != 0;
        c->n++;
        if (!(flags & VIRTQ_DESC_F_NEXT)) break;
        if (next >= q->num) { mark_broken(d, "next index out of range", next); return FALSE; }
        i = next;
    }
    if (c->n > d->chain_longest) {                     /* §virtio-chain — the longest chain each device has seen (driver behaviour) */
        d->chain_longest = c->n;
        if (c->n >= 32) serial_printf("[virtio] %a: longest chain so far = %u descriptors (queue %u of %u)\n",
                                      d->ops->name, (UINT64)c->n, (UINT64)qi, (UINT64)q->num);
    }
    return TRUE;
}

void virtq_push(virtio_dev_t *d, UINT16 qi, UINT16 head, UINT32 len)
{
    if (qi >= d->ops->nq || d->broken) return;
    virtq_t *q = &d->q[qi];
    if (!q->enabled || !ram_ok(q->used, 4u + 8u * q->num)) { mark_broken(d, "used ring outside RAM", q->used); return; }
    UINT32 e = (UINT32)q->used + 4u + 8u * (q->used_idx % q->num);
    UINT32 el[2] = { head, len };
    (void)virtio_write_guest(e, el, 8);                                /* §hostw — the RAM write + the notice for this thread */
    __atomic_thread_fence(__ATOMIC_RELEASE);                           /* the element before the idx (§2.7.8) */
    q->used_idx++;
    (void)virtio_write_guest((UINT32)q->used + 2, &q->used_idx, 2);
    g_st_push++;
}

void virtq_notify_guest(virtio_dev_t *d, UINT16 qi)
{
    if (qi >= d->ops->nq || d->broken) return;
    virtq_t *q = &d->q[qi];
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (q->enabled && ram_ok(q->avail, 2) && (mem_read16((UINT32)q->avail) & VIRTQ_AVAIL_F_NO_INTERRUPT)) { g_st_noint++; return; }
    g_st_irq++;
    vdev_slot_t *s = slot_of(d);
    if (msix_on(s)) { if (q->msix != VIRTIO_MSI_NO_VECTOR) msix_fire(s, q->msix); return; }
    d->isr |= 1;
    irq_update(d);
}

/* ------------------------------------------------------------------ */
/* register file                                                        */
/* ------------------------------------------------------------------ */
static void dev_reset(virtio_dev_t *d)
{
    d->guest_features = 0; d->status = 0; d->isr = 0; d->qsel = 0; d->broken = FALSE;
    d->dfsel = d->gfsel = 0; d->modern = FALSE; d->cfg_gen = 0; d->cfg_msix = VIRTIO_MSI_NO_VECTOR;
    memset(d->q, 0, sizeof d->q);
    for (UINT16 i = 0; i < VIRTIO_MAX_QUEUES; i++) { d->q[i].num = d->ops->qmax; d->q[i].msix = VIRTIO_MSI_NO_VECTOR; }
    irq_update(d);
    if (d->ops->reset) d->ops->reset(d);
}

static vdev_slot_t *by_port(UINT16 port, UINT32 *off)
{
    for (UINT32 i = 0; i < g_ndev; i++) {
        vdev_slot_t *s = &g_dev[i];
        const UINT8 *c = s->d.pci->config;
        if (s->modern_only || !(c[PCI_COMMAND] & PCI_CMD_IO)) continue;
        UINT32 base = pci_cfg_read32(c, PCI_BAR0) & ~3u;
        if (base && port >= base && port < base + s->io_size) { *off = port - base; return s; }
    }
    return NULL;
}

static UINT32 reg_read(virtio_dev_t *d, UINT32 off, UINT32 size)
{
    UINT32 v = 0, cb = msix_on(slot_of(d)) ? LEG_CONFIG_MSIX : LEG_CONFIG;
    for (UINT32 k = 0; k < size; k++) {
        UINT32 o = off + k, b;
        if (o >= cb) {
            b = (o - cb < d->ops->cfg_size && d->ops->cfg_read) ? d->ops->cfg_read(d, o - cb) : 0xFF;
        } else if (o >= LEG_MSIX_CONFIG) {                               /* MSI-X on: config vector · queue vector */
            UINT16 r = o < LEG_MSIX_QUEUE ? d->cfg_msix : (d->qsel < d->ops->nq ? d->q[d->qsel].msix : VIRTIO_MSI_NO_VECTOR);
            b = (r >> (8 * (o & 1))) & 0xFF;
        } else {
            UINT32 r;
            switch (o & ~3u) {
            case LEG_HOST_FEATURES:  r = (UINT32)d->ops->features; break;
            case LEG_GUEST_FEATURES: r = (UINT32)d->guest_features; break;
            case LEG_QUEUE_PFN:      r = d->qsel < d->ops->nq ? d->q[d->qsel].pfn : 0; break;
            case LEG_QUEUE_NUM:      r = (d->qsel < d->ops->nq ? d->ops->qmax : 0) | ((UINT32)d->qsel << 16); break;
            default:                 /* 0x10: notify (reads 0) · status · ISR */
                if (o == LEG_STATUS) { b = d->status; goto have; }
                if (o == LEG_ISR)    { b = d->isr; d->isr = 0; irq_update(d); g_st_isr++; goto have; }   /* read-to-clear (§4.1.4.5) */
                r = 0; break;
            }
            b = (r >> (8 * (o & 3))) & 0xFF;
        }
    have:
        v |= (b & 0xFF) << (8 * k);
    }
    return v;
}

/* Device status — both interfaces.  Modern: FEATURES_OK sticks only for a subset of what we offer that includes VERSION_1
 * (§2.2.2 · §6.1); legacy drivers never set it. */
static void status_write(virtio_dev_t *d, UINT8 val, BOOLEAN modern)
{
    if (val == 0) { dev_reset(d); return; }
    if ((val & VIRTIO_S_FEATURES_OK) && !(d->status & VIRTIO_S_FEATURES_OK) && modern) {
        UINT64 offer = d->ops->features | (1ull << VIRTIO_F_VERSION_1);
        if ((d->guest_features & ~offer) || !(d->guest_features & (1ull << VIRTIO_F_VERSION_1))) {
            serial_printf("[virtio] %a: ★FEATURES_OK refused (driver %lx · offered %lx)\n", d->ops->name, d->guest_features, offer);
            val &= (UINT8)~VIRTIO_S_FEATURES_OK;
        } else d->modern = TRUE;
    }
    if ((val & VIRTIO_S_DRIVER_OK) && !(d->status & VIRTIO_S_DRIVER_OK))
        serial_printf("[virtio] %a: driver ready — %a interface (guest features %lx)\n", d->ops->name,
                      modern ? "modern" : "legacy", d->guest_features);
    UINT8 was = d->status;
    d->status = val | (d->status & VIRTIO_S_NEEDS_RESET);
    if (d->ops->status) d->ops->status(d, was);
}

static UINT16 vec_accept(virtio_dev_t *d, UINT32 v) { return v < slot_of(d)->mx.nvec ? (UINT16)v : VIRTIO_MSI_NO_VECTOR; }

static void reg_write(virtio_dev_t *d, UINT32 off, UINT32 size, UINT32 val)
{
    UINT32 cb = msix_on(slot_of(d)) ? LEG_CONFIG_MSIX : LEG_CONFIG;
    if (off >= cb) {
        for (UINT32 k = 0; k < size; k++)
            if (off + k - cb < d->ops->cfg_size && d->ops->cfg_write)
                d->ops->cfg_write(d, off + k - cb, (UINT8)(val >> (8 * k)));
        return;
    }
    if (off == LEG_MSIX_CONFIG && cb == LEG_CONFIG_MSIX) { d->cfg_msix = vec_accept(d, val & 0xFFFF); return; }
    if (off == LEG_MSIX_QUEUE  && cb == LEG_CONFIG_MSIX) {
        if (d->qsel < d->ops->nq) d->q[d->qsel].msix = vec_accept(d, val & 0xFFFF);
        return;
    }
    switch (off) {
    case LEG_GUEST_FEATURES:
        if (size == 4) d->guest_features = val & (UINT32)d->ops->features;
        break;
    case LEG_QUEUE_PFN:
        if (size == 4 && d->qsel < d->ops->nq) {
            virtq_t *q = &d->q[d->qsel];
            q->pfn = val; q->num = d->ops->qmax; q->last_avail = 0; q->used_idx = 0; q->enabled = val != 0;
            if (val) queue_layout(q); else q->desc = q->avail = q->used = 0;
        }
        break;
    case LEG_QUEUE_SEL:
        d->qsel = (UINT16)val;
        break;
    case LEG_QUEUE_NOTIFY:
        if (trace_on() && (++g_st_notify & 0xFFFF) == 0)
            serial_printf("[virtio-st] notify %lu · pop %lu · empty %lu · push %lu · irq %lu · no-int %lu · isr-read %lu\n",
                          g_st_notify, g_st_pop, g_st_empty, g_st_push, g_st_irq, g_st_noint, g_st_isr);
        if ((UINT16)val < d->ops->nq && d->ops->notify && !d->broken) d->ops->notify(d, (UINT16)val);
        break;
    case LEG_STATUS:
        status_write(d, (UINT8)val, FALSE);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* modern register file (BAR4)                                          */
/* ------------------------------------------------------------------ */
static UINT32 common_read(virtio_dev_t *d, UINT32 off, UINT32 size)
{
    const virtq_t *q = d->qsel < d->ops->nq ? &d->q[d->qsel] : NULL;
    UINT64 offer = d->ops->features | (1ull << VIRTIO_F_VERSION_1);
    UINT64 r;
    switch (off & ~3u) {                      /* the register containing `off` (fields are naturally aligned) */
    case 0x00: r = d->dfsel; break;
    case 0x04: r = d->dfsel == 0 ? (UINT32)offer : d->dfsel == 1 ? (UINT32)(offer >> 32) : 0; break;
    case 0x08: r = d->gfsel; break;
    case 0x0C: r = d->gfsel == 0 ? (UINT32)d->guest_features : d->gfsel == 1 ? (UINT32)(d->guest_features >> 32) : 0; break;
    case 0x10: r = d->cfg_msix | ((UINT32)d->ops->nq << 16); break;               /* config_msix_vector · num_queues */
    case 0x14: r = d->status | ((UINT32)d->cfg_gen << 8) | ((UINT32)d->qsel << 16); break;
    case 0x18: r = (q ? q->num : 0) | ((UINT32)(q ? q->msix : VIRTIO_MSI_NO_VECTOR) << 16); break;   /* queue_size · queue_msix_vector */
    case 0x1C: r = (q ? q->enabled : 0) | ((UINT32)(q ? d->qsel : 0) << 16); break; /* queue_enable · queue_notify_off = index */
    case 0x20: r = q ? (UINT32)q->desc  : 0; break;  case 0x24: r = q ? (UINT32)(q->desc  >> 32) : 0; break;
    case 0x28: r = q ? (UINT32)q->avail : 0; break;  case 0x2C: r = q ? (UINT32)(q->avail >> 32) : 0; break;
    case 0x30: r = q ? (UINT32)q->used  : 0; break;  case 0x34: r = q ? (UINT32)(q->used  >> 32) : 0; break;
    default:   r = 0; break;
    }
    r >>= 8 * (off & 3);
    return size == 4 ? (UINT32)r : (UINT32)(r & ((1u << (8 * size)) - 1));
}

static void set64(UINT64 *f, UINT32 off, UINT32 size, UINT32 val)
{
    UINT32 sh = 8 * (off & 7);
    UINT64 m = (size == 4 ? 0xFFFFFFFFull : (1ull << (8 * size)) - 1) << sh;
    *f = (*f & ~m) | (((UINT64)val << sh) & m);
}

static void common_write(virtio_dev_t *d, UINT32 off, UINT32 size, UINT32 val)
{
    virtq_t *q = d->qsel < d->ops->nq ? &d->q[d->qsel] : NULL;
    switch (off) {
    case 0x00: d->dfsel = val; break;
    case 0x08: d->gfsel = val; break;
    case 0x0C:
        if (d->status & VIRTIO_S_FEATURES_OK) break;              /* frozen after FEATURES_OK (§2.2.2) */
        if (d->gfsel == 0) d->guest_features = (d->guest_features & 0xFFFFFFFF00000000ull) | val;
        else if (d->gfsel == 1) d->guest_features = (d->guest_features & 0xFFFFFFFFull) | ((UINT64)val << 32);
        break;
    case 0x14: status_write(d, (UINT8)val, TRUE); break;
    case 0x16: d->qsel = (UINT16)val; break;
    case 0x18:                                                     /* queue_size — a power of 2 ≤ the max (§2.7) */
        if (q && !q->enabled && val && val <= d->ops->qmax && !(val & (val - 1))) q->num = (UINT16)val;
        break;
    case 0x1C:
        if (q && val == 1 && !q->enabled) { q->enabled = 1; q->last_avail = 0; q->used_idx = 0; }
        break;
    case 0x20: case 0x24: if (q && !q->enabled) set64(&q->desc,  off, size, val); break;
    case 0x28: case 0x2C: if (q && !q->enabled) set64(&q->avail, off, size, val); break;
    case 0x30: case 0x34: if (q && !q->enabled) set64(&q->used,  off, size, val); break;
    case 0x10: d->cfg_msix = vec_accept(d, val & 0xFFFF); break;
    case 0x1A: if (q) q->msix = vec_accept(d, val & 0xFFFF); break;
    default: break;
    }
}

static UINT32 JIT_ABI mod_read(void *ctx, UINT32 addr, UINT32 size)
{
    vdev_slot_t  *s = (vdev_slot_t *)ctx;
    virtio_dev_t *d = &s->d;
    if (addr < s->lo_size) return s->lo_read ? s->lo_read(s->lo_ctx, addr, size) : 0;   /* §v2 — the owner's window (its own locking) */
    UINT32 v = 0;
    virtio_lock(d);
    if (addr < s->off_isr) v = addr - s->off_common < 0x38 ? common_read(d, addr - s->off_common, size) : 0;
    else if (addr < MOD_DEVICE) {
        if (addr == s->off_isr) { v = d->isr; d->isr = 0; irq_update(d); g_st_isr++; }   /* read-to-clear (§4.1.4.5) */
    } else if (addr < MOD_NOTIFY) {
        UINT32 o = addr - MOD_DEVICE;
        for (UINT32 k = 0; k < size; k++)
            v |= (UINT32)((o + k < d->ops->cfg_size && d->ops->cfg_read) ? d->ops->cfg_read(d, o + k) : 0) << (8 * k);
    }                                                               /* notify reads 0 */
    virtio_unlock(d);
    return v;
}

static void JIT_ABI mod_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    vdev_slot_t  *s = (vdev_slot_t *)ctx;
    virtio_dev_t *d = &s->d;
    if (addr < s->lo_size) { if (s->lo_write) s->lo_write(s->lo_ctx, addr, val, size); return; }   /* §v2 (its own locking) */
    if (addr >= s->off_isr && addr < MOD_DEVICE) return;
    virtio_lock(d);
    if (addr < s->off_isr) { if (addr - s->off_common < 0x38) common_write(d, addr - s->off_common, size, val); }
    else if (addr < MOD_NOTIFY) {
        UINT32 o = addr - MOD_DEVICE;
        for (UINT32 k = 0; k < size; k++)
            if (o + k < d->ops->cfg_size && d->ops->cfg_write) d->ops->cfg_write(d, o + k, (UINT8)(val >> (8 * k)));
    } else {
        UINT32 qi = (addr - MOD_NOTIFY) / MOD_NOTIFY_MULT;           /* queue_notify_off = index · the value is the index too */
        if (trace_on() && (++g_st_notify & 0xFFFF) == 0)
            serial_printf("[virtio-st] notify %lu · pop %lu · empty %lu · push %lu · irq %lu · no-int %lu · isr-read %lu\n",
                          g_st_notify, g_st_pop, g_st_empty, g_st_push, g_st_irq, g_st_noint, g_st_isr);
        if (qi < d->ops->nq && d->ops->notify && !d->broken) d->ops->notify(d, (UINT16)qi);
    }
    virtio_unlock(d);
}

/* The modern window (BAR4 · §v2 any BAR) follows Command.Memory and the BAR (as ehci_bar_changed). */
static void bar4_changed(vdev_slot_t *s)
{
    const UINT8 *c = s->d.pci->config;
    UINT32 base = pci_cfg_read32(c, (UINT8)(PCI_BAR0 + 4 * s->mod_bar)) & ~0xFu;
    BOOLEAN on = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && base && s->d.pci->present;
    if (on && s->mmio >= 0 && base == s->mmio_base) return;
    if (s->mmio >= 0) { mmio_unregister(s->mmio); s->mmio = -1; }
    if (!on) return;
    s->mmio = mmio_register(base, MOD_BAR_SIZE, 0, s, mod_read, mod_write);
    s->mmio_base = base;
    serial_printf("[virtio] %a: modern registers @%x\n", s->d.ops->name, (UINT64)base);
}
/* §v3c — the shared memory BAR (64-bit) follows Command.Memory and the BAR, as ivshmem's BAR2. */
static void shm_changed(vdev_slot_t *s)
{
    if (!s->shm_size) return;
    const UINT8 *c = s->d.pci->config;
    UINT8 b = (UINT8)(PCI_BAR0 + 4 * s->shm_bar);
    UINT32 lo = pci_cfg_read32(c, b), hi = s->shm_bar64 ? pci_cfg_read32(c, (UINT8)(b + 4)) : 0;
    UINT64 base = ((UINT64)hi << 32) | (lo & ~0xFu);
    BOOLEAN probe = (lo & ~0xFu) == ((UINT32)~(s->shm_size - 1) & ~0xFu) || hi == 0xFFFFFFFFu;   /* the sizing probe */
    BOOLEAN on = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && base && !probe && s->d.pci->present;
    if (on && s->shm_mapped && base == s->shm_base) return;
    if (s->shm_mapped) {
        vm_map_region_n(vcpu, s->shm_region, s->shm_base, 0, 0, FALSE);
        guest_himap_replace(s->shm_base, s->shm_size, 0, 0);                  /* JIT: reads 0 · writes dropped */
        s->shm_mapped = FALSE;
    }
    if (!on) return;
    vm_map_region_n(vcpu, s->shm_region, base, (UINT64)(UINTN)s->shm_hva, s->shm_size, TRUE);
    guest_himap_replace(base, s->shm_size, (UINT64)(UINTN)s->shm_hva, GUEST_PERM_R | GUEST_PERM_W);
    s->shm_mapped = TRUE; s->shm_base = base;
    serial_printf("[virtio] %a: shared memory %u BAR%u @%lx (%lu MB)\n", s->d.ops->name, (UINT64)s->shm_id, (UINT64)s->shm_bar,
                  base, s->shm_size >> 20);
}
static vdev_slot_t *by_pci(pci_device_t *pci)
{
    for (UINT32 i = 0; i < g_ndev; i++) if (g_dev[i].d.pci == pci) return &g_dev[i];
    return NULL;
}
static void cfg_write_cb(pci_device_t *pci, UINT8 reg, UINT8 old_val, UINT8 new_val)
{
    (void)old_val; (void)new_val;
    vdev_slot_t *s = by_pci(pci);
    if (!s) return;
    if (s->prev_write_cb) s->prev_write_cb(pci, reg, old_val, new_val);   /* §v2 — the owner's first */
    UINT8 mb = (UINT8)(PCI_BAR0 + 4 * s->mod_bar);
    if (reg == PCI_COMMAND || (reg >= mb && reg < mb + 4)) bar4_changed(s);
    {   UINT8 sb = (UINT8)(PCI_BAR0 + 4 * s->shm_bar);
        if (s->shm_size && (reg == PCI_COMMAND || (reg >= sb && reg < sb + 8))) shm_changed(s); }
    virtio_lock(&s->d);                                                       /* MSI-X state · ISR → INTx */
    msix_cfg_write(&s->mx, reg);                                              /* table BAR · enable / function mask */
    if (reg == 0x05 || (s->mx.cap && reg == s->mx.cap + 3)) irq_update(&s->d);   /* INTx disable · MSI-X enable */
    virtio_unlock(&s->d);
}
static void cfg_loaded(pci_device_t *pci)
{
    vdev_slot_t *s = by_pci(pci);
    if (!s) return;
    if (s->prev_loaded) s->prev_loaded(pci);
    bar4_changed(s); shm_changed(s); msix_cfg_loaded(&s->mx);
}

/* VIRTIO_TRACE=1 — every register access of the first 400 (bring-up of a new driver) · then a counter line every 65 536 notifies */
static void trace(const virtio_dev_t *d, const char *rw, UINT32 off, UINT32 size, UINT32 v)
{
    static UINT32 n;
    if (!trace_on() || n >= 400) return;
    n++;
    serial_printf("[virtio-tr] %a %a off %x/%u = %x (status %x isr %x)\n", d->ops->name, rw, (UINT64)off, (UINT64)size, (UINT64)v,
                  (UINT64)d->status, (UINT64)d->isr);
}
static UINT32 reg_read_t(virtio_dev_t *d, UINT32 off, UINT32 size)
{
    virtio_lock(d); UINT32 v = reg_read(d, off, size); trace(d, "R", off, size, v); virtio_unlock(d);
    return v;
}
static void reg_write_t(virtio_dev_t *d, UINT32 off, UINT32 size, UINT32 v)
{
    virtio_lock(d); trace(d, "W", off, size, v); reg_write(d, off, size, v); virtio_unlock(d);
}

static UINT8  rd8 (UINT16 p)             { UINT32 o; vdev_slot_t *s = by_port(p, &o); return s ? (UINT8)reg_read_t(&s->d, o, 1) : 0xFF; }
static UINT16 rd16(UINT16 p)             { UINT32 o; vdev_slot_t *s = by_port(p, &o); return s ? (UINT16)reg_read_t(&s->d, o, 2) : 0xFFFF; }
static UINT32 rd32(UINT16 p)             { UINT32 o; vdev_slot_t *s = by_port(p, &o); return s ? reg_read_t(&s->d, o, 4) : 0xFFFFFFFFu; }
static void   wr8 (UINT16 p, UINT8 v)    { UINT32 o; vdev_slot_t *s = by_port(p, &o); if (s) reg_write_t(&s->d, o, 1, v); }
static void   wr16(UINT16 p, UINT16 v)   { UINT32 o; vdev_slot_t *s = by_port(p, &o); if (s) reg_write_t(&s->d, o, 2, v); }
static void   wr32(UINT16 p, UINT32 v)   { UINT32 o; vdev_slot_t *s = by_port(p, &o); if (s) reg_write_t(&s->d, o, 4, v); }

/* ------------------------------------------------------------------ */
/* snapshot — every virtio device's transport state, in registration order                                     */
/* ------------------------------------------------------------------ */
typedef struct {
    UINT64  guest_features;
    UINT32  dfsel, gfsel;
    UINT8   status, isr, broken, modern, cfg_gen, pad[3];
    UINT16  qsel, nq, cfg_msix, pad2;
    virtq_t q[VIRTIO_MAX_QUEUES];
    UINT32  msix_tab[MSIX_MAX][4];
    UINT64  msix_pba;
} vsnap_t;

static UINT32 snap_size(void) { return 4u + g_ndev * (UINT32)sizeof(vsnap_t); }
static void snap_save(void *buf)
{
    { extern void disk_io_drain(void); disk_io_drain(); }   /* §blk-wb — virtio-blk's writes behind are on the disk first */
    { extern void virtio_scsi_settle(void); virtio_scsi_settle(); }
    UINT8 *p = (UINT8 *)buf;
    memcpy(p, &g_ndev, 4); p += 4;
    for (UINT32 i = 0; i < g_ndev; i++) {
        virtio_dev_t *d = &g_dev[i].d;
        vsnap_t s; memset(&s, 0, sizeof s);
        virtio_lock(d);
        s.guest_features = d->guest_features; s.status = d->status; s.isr = d->isr; s.broken = d->broken;
        s.qsel = d->qsel; s.nq = d->ops->nq; memcpy(s.q, d->q, sizeof s.q);
        s.dfsel = d->dfsel; s.gfsel = d->gfsel; s.modern = d->modern; s.cfg_gen = d->cfg_gen;
        s.cfg_msix = d->cfg_msix; memcpy(s.msix_tab, g_dev[i].mx.tab, sizeof s.msix_tab); s.msix_pba = g_dev[i].mx.pba;
        virtio_unlock(d);
        memcpy(p, &s, sizeof s); p += sizeof s;
    }
}
/* What settle finished belongs to the saved machine, but its interrupt may not be in there: the interrupt controllers can be
 * saved before the devices.  So every queue in use is announced once after a load — a driver finds nothing new, or that. */
static int g_poke = -1;
static void poke_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    timer_unregister(g_poke); g_poke = -1;
    for (UINT32 i = 0; i < g_ndev; i++) {
        virtio_dev_t *d = &g_dev[i].d;
        virtio_lock(d);
        for (UINT16 q = 0; (d->status & 4 /* DRIVER_OK */) && q < d->ops->nq; q++)
            if (d->q[q].enabled && d->q[q].used_idx) virtq_notify_guest(d, q);
        virtio_unlock(d);
    }
}
static EFI_STATUS snap_load(const void *buf, UINT32 size)
{
    const UINT8 *p = (const UINT8 *)buf;
    UINT32 n;
    if (size < 4) return EFI_COMPROMISED_DATA;
    memcpy(&n, p, 4); p += 4;
    if (n != g_ndev || size != snap_size()) return EFI_COMPROMISED_DATA;
    { extern void virtio_scsi_drop(void); virtio_scsi_drop(); }
    for (UINT32 i = 0; i < n; i++) {
        virtio_dev_t *d = &g_dev[i].d;
        vsnap_t s; memcpy(&s, p, sizeof s); p += sizeof s;
        if (s.nq != d->ops->nq) return EFI_COMPROMISED_DATA;
        virtio_lock(d);
        d->guest_features = s.guest_features; d->status = s.status; d->isr = s.isr; d->broken = s.broken != 0;
        d->qsel = s.qsel; memcpy(d->q, s.q, sizeof d->q);
        d->dfsel = s.dfsel; d->gfsel = s.gfsel; d->modern = s.modern != 0; d->cfg_gen = s.cfg_gen;
        d->cfg_msix = s.cfg_msix; memcpy(g_dev[i].mx.tab, s.msix_tab, sizeof s.msix_tab); g_dev[i].mx.pba = s.msix_pba;
        virtio_unlock(d);
    }
    if (g_poke < 0) g_poke = timer_register_bsp(poke_fire, NULL, 200);
    return EFI_SUCCESS;                       /* the INTx level is pci_irq's own snapshot */
}
static snapshot_device_ops_t k_snap = {
    .name = "virtio", .magic = 0x4F495456U /* 'VTIO' */, .version = 3,
    .size = snap_size, .save = snap_save, .load = snap_load,
};

/* ------------------------------------------------------------------ */
/* device registration                                                  */
/* ------------------------------------------------------------------ */
static virtio_dev_t *setup_fn(pci_device_t *pci, const virtio_dev_ops_t *ops, void *priv, const virtio_pci_layout_t *lay);
static UINT16 transitional_pci_id(UINT16 type)
{
    switch (type) {                     /* §4.1.2.1 — transitional PCI Device IDs */
    case VIRTIO_ID_NET:     return 0x1000;
    case VIRTIO_ID_BLOCK:   return 0x1001;
    case VIRTIO_ID_CONSOLE: return 0x1003;
    case VIRTIO_ID_RNG:     return 0x1005;
    case VIRTIO_ID_SCSI:    return 0x1004;
    default:                return (UINT16)(0x1040 + type);   /* modern-only ID */
    }
}

virtio_dev_t *virtio_pci_add(const virtio_dev_ops_t *ops, void *priv)
{
    if (machine_get()->bus != MACHINE_BUS_PCI) return NULL;
    if (g_ndev >= VIRTIO_MAX_DEVS || ops->nq > VIRTIO_MAX_QUEUES || !ops->qmax || (ops->qmax & (ops->qmax - 1))) {
        serial_printf("[virtio] %a: ★bad device description or table full\n", ops->name);
        return NULL;
    }
    UINT8 slot = machine_pci_free_slot();
    if (slot == 0xFF) { serial_printf("[virtio] %a: no free PCI slot — not fitted\n", ops->name); return NULL; }
    pci_device_t *pci = pci_add_device_behind(machine_pci_slot_parent(), slot, 0);
    if (!pci) { serial_printf("[virtio] %a: PCI table full\n", ops->name); return NULL; }
    return setup_fn(pci, ops, priv, NULL);
}

virtio_dev_t *virtio_pci_attach(pci_device_t *pci, const virtio_dev_ops_t *ops, void *priv, const virtio_pci_layout_t *lay)
{
    if (!pci || !lay || g_ndev >= VIRTIO_MAX_DEVS || ops->nq > VIRTIO_MAX_QUEUES || !ops->qmax || (ops->qmax & (ops->qmax - 1))) {
        serial_printf("[virtio] %a: ★bad attach or table full\n", ops->name);
        return NULL;
    }
    return setup_fn(pci, ops, priv, lay);
}

static virtio_dev_t *setup_fn(pci_device_t *pci, const virtio_dev_ops_t *ops, void *priv, const virtio_pci_layout_t *lay)
{
    vdev_slot_t *s = &g_dev[g_ndev];
    memset(s, 0, sizeof *s);
    pthread_mutex_init(&s->lk, NULL);                          /* §virtio-lock — not recursive */
    s->d.ops = ops; s->d.pci = pci; s->d.priv = priv; s->mmio = -1; s->mx.mmio = -1;
    UINT32 need = LEG_CONFIG + ops->cfg_size, sz = 32;
    while (sz < need) sz <<= 1;
    s->io_size = sz;
    s->modern_only = lay != NULL;
    s->mod_bar  = lay ? lay->mod_bar  : 4;
    s->msix_bar = lay ? lay->msix_bar : 1;
    s->lo_size  = lay ? lay->lo_size  : 0;
    if (lay) { s->lo_read = lay->lo_read; s->lo_write = lay->lo_write; s->lo_ctx = lay->lo_ctx; }
    if (lay && lay->shm_size && lay->shm_hva && !(lay->shm_size & (lay->shm_size - 1)) && lay->shm_bar < 5) {
        s->shm_bar = lay->shm_bar; s->shm_id = lay->shm_id; s->shm_region = lay->shm_region;
        s->shm_size = lay->shm_size; s->shm_hva = lay->shm_hva;
    }
    s->off_common = s->lo_size ? 0x1000u : MOD_COMMON;       /* QEMU virtio-vga: common · ISR halved, moved past the VGA MMIO */
    s->off_isr    = s->lo_size ? 0x1800u : MOD_ISR;
    s->prev_write_cb = lay ? pci->write_cb : NULL;
    s->prev_loaded   = lay ? pci->on_config_loaded : NULL;

    UINT8 *c = pci->config;
    if (!s->modern_only) {
    pci_cfg_write16(c, PCI_VENDOR_ID, VIRTIO_PCI_VENDOR);
    pci_cfg_write16(c, PCI_DEVICE_ID, transitional_pci_id(ops->device_id));
    c[PCI_REVISION_ID] = 0x00;                                 /* transitional (§4.1.2.1 — revision 0) */
    } else {                                                   /* §v2 modern-only (§4.1.2.1: 1040h + type · revision ≥ 1) */
    pci_cfg_write16(c, PCI_VENDOR_ID, VIRTIO_PCI_VENDOR);
    pci_cfg_write16(c, PCI_DEVICE_ID, (UINT16)(0x1040 + ops->device_id));
    c[PCI_REVISION_ID] = 0x01;
    }
    c[PCI_CLASS_PROG]  = 0x00;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, ops->pci_class);
    pci_cfg_write16(c, PCI_SUBSYSTEM_VENDOR, VIRTIO_PCI_VENDOR);
    pci_cfg_write16(c, PCI_SUBSYSTEM_ID, ops->device_id);     /* legacy drivers match the type here */
    c[PCI_INTERRUPT_PIN] = PCI_PIN_INTA;
    pci_set_writable(pci, PCI_COMMAND, PCI_CMD_IO | PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);
    pci_set_writable(pci, 0x05, 0x04);                         /* INTx disable */
    pci_set_writable(pci, PCI_INTERRUPT_LINE, 0xFF);

    if (!s->modern_only) {
    c[PCI_BAR0] = 0x01;                                        /* I/O */
    pci_set_writable(pci, PCI_BAR0, (UINT8)(~(sz - 1) & 0xFC));
    pci_set_writable(pci, PCI_BAR0 + 1, (UINT8)(sz > 256 ? ~((sz - 1) >> 8) : 0xFF));
    {   UINT8 hi = machine_get()->ide_bmiba_decodes_16bit ? 0x00 : 0xFF;   /* the same rule as the other I/O BARs */
        pci_set_writable(pci, PCI_BAR0 + 2, hi);
        pci_set_writable(pci, PCI_BAR0 + 3, hi); }
    pci_register_io_bar(pci, 0, (UINT16)sz);
    pci_bar_set_read8(pci, 0, rd8);    pci_bar_set_write8(pci, 0, wr8);
    pci_bar_set_read16(pci, 0, rd16);  pci_bar_set_write16(pci, 0, wr16);
    pci_bar_set_read32(pci, 0, rd32);  pci_bar_set_write32(pci, 0, wr32);
    }

    /* BAR4 (§v2: mod_bar) — modern registers: 32-bit memory, 16 KB */
    {   UINT8 mb = (UINT8)(PCI_BAR0 + 4 * s->mod_bar);
        c[mb] = 0x00;
        pci_set_writable(pci, mb,     0x00);
        pci_set_writable(pci, (UINT8)(mb + 1), 0xC0);
        pci_set_writable(pci, (UINT8)(mb + 2), 0xFF);
        pci_set_writable(pci, (UINT8)(mb + 3), 0xFF); }
    /* §v3c the shared memory BAR — prefetchable (as ivshmem's BAR2): 64-bit (QEMU's shape) on a long-mode part ·
     * §bar32 32-bit on today's 32-bit classes (DESIGN-PARAVIRT-DEVICES §8.7.3 의 3) — the next BAR then reads 0. */
    if (s->shm_size) {
        UINT8 b = (UINT8)(PCI_BAR0 + 4 * s->shm_bar);
        UINT64 m = ~(s->shm_size - 1);
        s->shm_bar64 = cpuid_long_mode();
        c[b] = s->shm_bar64 ? 0x0C : 0x08;
        pci_set_writable(pci, b, (UINT8)(m & 0xF0));
        for (UINT8 i = 1; i < (s->shm_bar64 ? 8 : 4); i++) pci_set_writable(pci, (UINT8)(b + i), (UINT8)(m >> (8 * i)));
    }
    /* vendor capabilities (§4.1.4) — struct virtio_pci_cap: vndr 09h · next · len · cfg_type · bar · id · pad · offset · length */
    {   static const struct { UINT8 type; UINT32 off, len; } caps[] = {
            { CAP_COMMON, MOD_COMMON, 0x38 }, { CAP_ISR, MOD_ISR, 1 }, { CAP_DEVICE, MOD_DEVICE, 0 }, { CAP_NOTIFY, MOD_NOTIFY, 0 } };
        UINT8 at = 0x40, prev = 0;
        /* §v2 — a function whose owner already lists capabilities: ours go after its chain */
        if (c[0x34] && s->modern_only) {
            UINT8 p = c[0x34], last = 0, top = 0x40;
            for (int k = 0; p && k < 16; k++) { last = p; if (p + 16u > top) top = (UINT8)((p + 16u + 3u) & ~3u); p = c[p + 1]; }
            prev = last; at = top;
        }
        for (unsigned i = 0; i < sizeof caps / sizeof caps[0]; i++) {
            UINT32 len = caps[i].len;
            UINT32 off = caps[i].type == CAP_COMMON ? s->off_common : caps[i].type == CAP_ISR ? s->off_isr : caps[i].off;
            if (caps[i].type == CAP_DEVICE) { if (!ops->cfg_size) continue; len = ops->cfg_size; }
            if (caps[i].type == CAP_NOTIFY) len = (UINT32)ops->nq * MOD_NOTIFY_MULT;
            UINT8 clen = caps[i].type == CAP_NOTIFY ? 20 : 16;
            if (prev) c[prev + 1] = at; else c[0x34] = at;
            c[at] = 0x09; c[at + 1] = 0; c[at + 2] = clen; c[at + 3] = caps[i].type; c[at + 4] = s->mod_bar; c[at + 5] = 0;
            pci_cfg_write32(c, (UINT8)(at + 8), off);
            pci_cfg_write32(c, (UINT8)(at + 12), len);
            if (caps[i].type == CAP_NOTIFY) pci_cfg_write32(c, (UINT8)(at + 16), MOD_NOTIFY_MULT);
            prev = at; at = (UINT8)(at + ((clen + 3) & ~3));
        }
        if (s->shm_size) {                                     /* §v3c struct virtio_pci_cap64: cap · offset_hi · length_hi */
            if (prev) c[prev + 1] = at; else c[0x34] = at;
            c[at] = 0x09; c[at + 1] = 0; c[at + 2] = 24; c[at + 3] = CAP_SHM; c[at + 4] = s->shm_bar; c[at + 5] = s->shm_id;
            pci_cfg_write32(c, (UINT8)(at + 8), 0);
            pci_cfg_write32(c, (UINT8)(at + 12), (UINT32)s->shm_size);
            pci_cfg_write32(c, (UINT8)(at + 16), 0);
            pci_cfg_write32(c, (UINT8)(at + 20), (UINT32)(s->shm_size >> 32));
            prev = at; at = (UINT8)(at + 24);
        }
        pci_cfg_write16(c, PCI_STATUS, (UINT16)(pci_cfg_read16(c, PCI_STATUS) | 0x0010));   /* capabilities list */
        /* MSI-X (V0c) — only with a local APIC to take the messages (guest/pci/msix.c) */
        msix_init(&s->mx, pci, ops->name, at, prev, s->msix_bar, (UINT16)(ops->nq + 1));
        s->mx.lk = &s->lk;                                     /* the table window takes the device's lock */
    }
    pci->write_cb = cfg_write_cb;
    pci->on_config_loaded = cfg_loaded;

    g_ndev++;
    dev_reset(&s->d);
    if (g_ndev == 1) snapshot_register(&k_snap);
    serial_printf("[virtio] %a: virtio-pci %a (%a%u B · modern BAR%u 16 KB · %a) 1af4:%x · %u queue(s) × %u\n",
                  ops->name, s->modern_only ? "modern-only" : "transitional", s->modern_only ? "no legacy BAR · VGA MMIO " : "legacy BAR0 I/O ",
                  (UINT64)(s->modern_only ? s->lo_size : sz), (UINT64)s->mod_bar, s->mx.cap ? "INTx + MSI-X" : "INTx",
                  (UINT64)pci_cfg_read16(c, PCI_DEVICE_ID), (UINT64)ops->nq, (UINT64)ops->qmax);
    return &s->d;
}
