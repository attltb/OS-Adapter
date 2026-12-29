/*
 * virtio_vhost.c — §v5 vhost-user devices (docs/device/DESIGN-PARAVIRT-DEVICES.md §5 V5 · §7 V5).
 *
 * The PCI function, registers, MSI-X / INTx and feature negotiation are the common transport's (virtio_pci.c); the
 * queues are an outside backend's (host/vhost_user.c).  What lives here:
 *   - the device's identity from the ini type (blk · fs · scsi · …) and its features / config from the backend;
 *   - DRIVER_OK → start the backend's rings · reset → stop them;
 *   - a kick → the queue's kick eventfd;
 *   - a call → (BSP timer) copy the backend's shadow used entries into the guest's used ring, telling the JIT about
 *     every device-writable buffer first (dc_note_write — the backend wrote guest RAM behind the JIT's back), then
 *     interrupt.  See host/vhost_user.h for why the used ring is a shadow.
 * Snapshots: refused while a vhost-user device is fitted (the backend holds the queue state).
 */
#include "guest/virtio/virtio.h"
#include "guest/command.h"           /* mem_read* · dc_note_write · gpa_in_ram */
#include "config/setup_cfg.h"
#include "tools/serial.h"
#include "tools/timer.h"
#include "tools/snapshot.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#ifndef _WIN32
#include "host/vhost_user.h"
#endif

#define VU_QMAX        256
#define VU_CFG_MAX     256

/* Feature bits the transport / we decide, never the backend's to offer the guest. */
#define F_NOTIFY_ON_EMPTY   24
#define F_ANY_LAYOUT        27
#define F_RING_INDIRECT     28
#define F_RING_EVENT_IDX    29      /* ✗ — the guest reads avail_event in ITS used ring; the backend writes the shadow's */
#define F_PROTOCOL          30      /* vhost-user's own bit */

typedef struct {
    const char *word;
    UINT16      id;
    UINT16      pci_class;
    UINT32      cfg_size;
} vu_type_t;

static const vu_type_t k_types[] = {
    { "blk",   VIRTIO_ID_BLOCK, 0x0100, 60 },     /* struct virtio_blk_config up to write_zeroes_may_unmap */
    { "scsi",  VIRTIO_ID_SCSI,  0x0100, 36 },
    { "fs",    VIRTIO_ID_FS,    0x0180, 40 },     /* tag[36] · num_request_queues */
    { "rng",   VIRTIO_ID_RNG,   0x00FF, 0 },
    { "vsock", 19,              0x0780, 8 },      /* guest_cid */
    { "input", 18,              0x0980, 136 },
    { "sound", 25,              0x0401, 16 },
    { "gpio",  41,              0x00FF, 8 },
    { "i2c",   34,              0x00FF, 0 },
};

typedef struct {
    virtio_dev_ops_t ops;
    virtio_dev_t    *d;
    char             name[16];
    int              idx;
    int              tick;
    UINT8            cfg[VU_CFG_MAX];
    BOOLEAN          cfg_backend;     /* config comes from the backend (GET_CONFIG) — else synthesized */
#ifndef _WIN32
    host_vu_t       *vu;
#endif
    UINT64           calls, entries;
} vu_dev_t;

static vu_dev_t g_vu[SETUP_VHOST_USER_N];
static int      g_nvu;

#ifndef _WIN32
/* ------------------------------------------------------------------ */
/* completions (BSP)                                                    */
/* ------------------------------------------------------------------ */
/* The descriptor chain at `head` — every device-writable buffer is news to the JIT (the backend wrote it). */
static void note_chain(virtio_dev_t *d, virtq_t *q, UINT16 head)
{
    UINT64 table = q->desc;
    UINT32 tsize = q->num, i = head;
    BOOLEAN indirect = FALSE;
    for (UINT32 hops = 0; hops < 2u * VIRTQ_CHAIN_MAX; hops++) {
        if (i >= tsize) return;
        UINT64 da = table + 16u * i;
        if (da + 16 > 0x100000000ull || !gpa_in_ram((UINT32)da, 16)) return;
        UINT64 addr  = mem_read64((UINT32)da);
        UINT32 len   = mem_read32((UINT32)da + 8);
        UINT16 flags = mem_read16((UINT32)da + 12);
        UINT16 next  = mem_read16((UINT32)da + 14);
        if ((flags & VIRTQ_DESC_F_INDIRECT) && !indirect) {           /* §2.7.5.3 — one level, the table replaces the chain */
            table = addr; tsize = len / 16u; i = 0; indirect = TRUE;
            continue;
        }
        if ((flags & VIRTQ_DESC_F_WRITE) && len && addr + len <= 0x100000000ull && gpa_in_ram((UINT32)addr, len))
            dc_note_write((UINT32)addr, len);
        if (!(flags & VIRTQ_DESC_F_NEXT)) return;
        i = next;
    }
    (void)d;
}

static void deliver(vu_dev_t *v)
{
    UINT32 calls = host_vu_take_calls(v->vu);
    if (!calls || !host_vu_started(v->vu)) return;
    virtio_dev_t *d = v->d;
    for (UINT16 qi = 0; qi < d->ops->nq; qi++) {
        if (!(calls & (1u << qi))) continue;
        virtq_t *q = &d->q[qi];
        if (!q->enabled || !q->num) continue;
        volatile UINT8 *su = host_vu_shadow_used(v->vu, qi);
        UINT16 idx = __atomic_load_n((volatile UINT16 *)(su + 2), __ATOMIC_ACQUIRE);
        BOOLEAN any = FALSE;
        for (UINT32 guard = 0; q->used_idx != idx && guard < q->num; guard++) {
            volatile UINT8 *e = su + 4u + 8u * (q->used_idx % q->num);
            UINT32 id  = *(volatile UINT32 *)e;
            UINT32 len = *(volatile UINT32 *)(e + 4);
            if (id < q->num) note_chain(d, q, (UINT16)id);
            virtq_push(d, qi, (UINT16)id, len);                        /* the guest's ring · used_idx++ */
            v->entries++;
            any = TRUE;
        }
        v->calls++;
        if (any) virtq_notify_guest(d, qi);
    }
}

static void tick(void *arg, UINT64 sched)                            /* BSP */
{
    (void)sched;
    vu_dev_t *v = (vu_dev_t *)arg;
    timer_set_lazy(v->tick, TRUE);                                    /* a call after the take re-arms it */
    virtio_lock(v->d);                                                /* §virtio-lock — the queues (stop() has it already) */
    deliver(v);
    virtio_unlock(v->d);
}
static void wake(void *arg)                                           /* vhost thread */
{
    vu_dev_t *v = (vu_dev_t *)arg;
    if (v->tick >= 0) timer_fire_now(v->tick);                        /* §fire-now — not the next 1 ms tick */
}

/* ------------------------------------------------------------------ */
/* transport callbacks                                                  */
/* ------------------------------------------------------------------ */
static vu_dev_t *of(virtio_dev_t *d) { return (vu_dev_t *)d->priv; }

static void stop(vu_dev_t *v)
{
    if (!v->vu || !host_vu_started(v->vu)) return;
    UINT16 la[HOST_VU_MAX_QUEUES] = { 0 };
    deliver(v);
    host_vu_stop(v->vu, la);
    for (UINT16 i = 0; i < v->d->ops->nq && i < HOST_VU_MAX_QUEUES; i++) v->d->q[i].last_avail = la[i];   /* reset zeroes them anyway */
    serial_printf("[vhost-user] %a: stopped (%lu calls · %lu used entries)\n", v->name, v->calls, v->entries);
}

static void vu_notify(virtio_dev_t *d, UINT16 qi);
static void vu_status(virtio_dev_t *d, UINT8 was)
{
    vu_dev_t *v = of(d);
    if (!(d->status & VIRTIO_S_DRIVER_OK) || (was & VIRTIO_S_DRIVER_OK) || !v->vu) return;
    host_vu_ring_t r[HOST_VU_MAX_QUEUES];
    memset(r, 0, sizeof r);
    for (UINT16 i = 0; i < d->ops->nq && i < HOST_VU_MAX_QUEUES; i++) {
        const virtq_t *q = &d->q[i];
        if (!q->enabled || !q->num) continue;
        r[i].num = q->num; r[i].desc = q->desc;
        r[i].last_avail = q->last_avail; r[i].used_idx = q->used_idx;
    }
    if (host_vu_start(v->vu, d->guest_features, d->ops->nq, r)) {
        serial_printf("[vhost-user] %a: started — features %lx\n", v->name, d->guest_features);
        for (UINT16 i = 0; i < d->ops->nq; i++) vu_notify(d, i);      /* buffers posted before DRIVER_OK */
    } else
        serial_printf("[vhost-user] %a: ★start failed\n", v->name);
}

static void vu_reset(virtio_dev_t *d)
{
    vu_dev_t *v = of(d);
    if (v) stop(v);
}

/* A kick: copy the guest's new avail entries into the shadow avail ring (q->last_avail = how far we copied), then kick
 * the backend.  Before DRIVER_OK the entries wait in the guest's ring (vu_status copies them). */
static void vu_notify(virtio_dev_t *d, UINT16 qi)
{
    vu_dev_t *v = of(d);
    if (!v->vu || !host_vu_started(v->vu) || qi >= d->ops->nq || d->broken) return;
    virtq_t *q = &d->q[qi];
    if (!q->enabled || !q->num) return;
    if (q->avail + 4u + 2u * q->num > 0x100000000ull || !gpa_in_ram((UINT32)q->avail, 4u + 2u * q->num)) return;
    UINT16 idx = mem_read16((UINT32)q->avail + 2);
    if ((UINT16)(idx - q->last_avail) > q->num) {
        serial_printf("[vhost-user] %a: ★queue %u avail idx ran ahead of the ring (%u → %u)\n", v->name, (UINT64)qi,
                      (UINT64)q->last_avail, (UINT64)idx);
        return;
    }
    if (idx == q->last_avail) return;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    volatile UINT8 *sa = host_vu_shadow_avail(v->vu, qi);
    for (; q->last_avail != idx; q->last_avail++) {
        UINT16 slot = (UINT16)(q->last_avail % q->num);
        *(volatile UINT16 *)(sa + 4u + 2u * slot) = mem_read16((UINT32)q->avail + 4u + 2u * slot);
    }
    __atomic_store_n((volatile UINT16 *)(sa + 2), idx, __ATOMIC_RELEASE);
    host_vu_kick(v->vu, qi);
}

static UINT8 vu_cfg_read(virtio_dev_t *d, UINT32 off)
{
    vu_dev_t *v = of(d);
    if (off == 0 && v->cfg_backend && v->vu && host_vu_alive(v->vu)) {   /* re-read at the first byte (capacity · status may move) */
        UINT8 b[VU_CFG_MAX];
        if (host_vu_get_config(v->vu, b, d->ops->cfg_size)) memcpy(v->cfg, b, d->ops->cfg_size);
    }
    return off < VU_CFG_MAX ? v->cfg[off] : 0xFF;
}

static void vu_cfg_write(virtio_dev_t *d, UINT32 off, UINT8 val)
{
    vu_dev_t *v = of(d);
    if (off >= VU_CFG_MAX) return;
    v->cfg[off] = val;
    if (v->cfg_backend && v->vu) host_vu_set_config(v->vu, off, &val, 1);
}

/* ------------------------------------------------------------------ */
/* snapshot — refused                                                   */
/* ------------------------------------------------------------------ */
static UINT32 snap_size(void) { return 4; }
static EFI_STATUS snap_save(struct meta_file *f)
{
    (void)f;
    serial_printf("[vhost-user] ★snapshot refused — a vhost-user backend holds the queue state\n");
    return EFI_UNSUPPORTED;
}
static EFI_STATUS snap_load(struct meta_file *f, UINT32 size) { (void)f; (void)size; return EFI_UNSUPPORTED; }
static snapshot_device_ops_t k_snap = {
    .name = "vhost-user", .magic = 0x55534856U /* 'VHSU' */, .version = 1,
    .size = snap_size, .save_stream = snap_save, .load_stream = snap_load,
};

/* ------------------------------------------------------------------ */
/* init                                                                 */
/* ------------------------------------------------------------------ */
static const vu_type_t *type_of(const char *w, vu_type_t *tmp)
{
    for (unsigned i = 0; i < sizeof k_types / sizeof k_types[0]; i++)
        if (!strcmp(w, k_types[i].word)) return &k_types[i];
    UINT32 id = 0; const char *p = w;
    while (*p >= '0' && *p <= '9' && id < 1000) id = id * 10 + (UINT32)(*p++ - '0');
    if (*p || !id || id > 0xBF) return NULL;
    tmp->word = w; tmp->id = (UINT16)id; tmp->pci_class = 0x00FF; tmp->cfg_size = 0;   /* config: what the backend gives */
    return tmp;
}

static void add_one(int i, const setup_cfg_t *sc)
{
    vu_type_t tmp;
    const vu_type_t *t = type_of(sc->vhost_user[i], &tmp);
    if (!t) { serial_printf("[vhost-user] ★vhost_user%u = '%a' — unknown type\n", (UINT64)(i + 1), sc->vhost_user[i]); return; }
    vu_dev_t *v = &g_vu[g_nvu];
    memset(v, 0, sizeof *v);
    v->idx = i; v->tick = -1;
    snprintf(v->name, sizeof v->name, "vhost-%s%d", t->word, i + 1);
    v->vu = host_vu_connect(sc->vhost_user_socket[i], wake, v);
    if (!v->vu) return;                                               /* no backend — no device (the guest sees nothing) */

    UINT64 f = host_vu_features(v->vu);
    f &= ~((1ull << F_RING_EVENT_IDX) | (1ull << F_PROTOCOL) | (1ull << VIRTIO_F_VERSION_1));
    f &= 0xFFFFFFFFull;                                               /* VERSION_1 is the transport's · 33+ (platform · packed · in-order …) not ours yet */
    UINT32 cs = t->cfg_size;
    if (cs && host_vu_get_config(v->vu, v->cfg, cs)) v->cfg_backend = TRUE;
    UINT16 nq = 1;
    switch (t->id) {
    case VIRTIO_ID_BLOCK: {
        UINT16 n = v->cfg_backend && (f & (1ull << 12)) ? (UINT16)(v->cfg[34] | v->cfg[35] << 8) : 1;   /* VIRTIO_BLK_F_MQ · num_queues */
        nq = n ? n : 1; break; }
    case VIRTIO_ID_SCSI: {
        UINT32 n = v->cfg_backend ? (UINT32)(v->cfg[0] | v->cfg[1] << 8 | v->cfg[2] << 16 | (UINT32)v->cfg[3] << 24) : 1;
        nq = (UINT16)(2 + (n ? n : 1)); break; }
    case VIRTIO_ID_FS:
        if (!v->cfg_backend) {                                        /* virtiofsd gives no config — QEMU's device makes it */
            const char *tag = sc->vhost_user_tag[i][0] ? sc->vhost_user_tag[i] : "osa";
            memset(v->cfg, 0, sizeof v->cfg);
            strncpy((char *)v->cfg, tag, 36);
            v->cfg[36] = 1;                                           /* num_request_queues */
        }
        nq = (UINT16)(1 + (v->cfg[36] | v->cfg[37] << 8));
        break;
    case 19: nq = 3; break;                                            /* vsock: rx · tx · event */
    case 18: nq = 2; break;                                            /* input: event · status */
    case 25: nq = 4; break;                                            /* sound: control · event · tx · rx */
    case 41: nq = 2; break;                                            /* gpio: request · event */
    default:
        if (host_vu_queue_num(v->vu)) nq = host_vu_queue_num(v->vu);
        break;
    }
    if (host_vu_queue_num(v->vu) && nq > host_vu_queue_num(v->vu)) nq = host_vu_queue_num(v->vu);
    if (nq > VIRTIO_MAX_QUEUES) nq = VIRTIO_MAX_QUEUES;

    v->ops = (virtio_dev_ops_t){
        .name = v->name, .device_id = t->id, .pci_class = t->pci_class, .features = f, .nq = nq, .qmax = VU_QMAX,
        .cfg_size = cs, .cfg_read = cs ? vu_cfg_read : NULL, .cfg_write = cs ? vu_cfg_write : NULL,
        .notify = vu_notify, .reset = vu_reset, .status = vu_status,
    };
    v->d = virtio_pci_add(&v->ops, v);
    if (!v->d) return;
    v->tick = timer_register_bsp(tick, v, 1000);
    if (v->tick >= 0) timer_set_lazy(v->tick, TRUE);
    if (g_nvu++ == 0) snapshot_register(&k_snap);
    serial_printf("[vhost-user] %a: device %u · %u queue(s) · features %lx · config %a (%u B)\n", v->name, (UINT64)t->id,
                  (UINT64)nq, f, v->cfg_backend ? "from the backend" : cs ? "ours" : "none", (UINT64)cs);
}
#endif

void virtio_vhost_init(void)
{
    const setup_cfg_t *sc = setup_cfg_get();
    if (!sc || !setup_virtio_on(sc)) return;
    for (int i = 0; i < SETUP_VHOST_USER_N; i++) {
        if (!sc->vhost_user[i][0]) continue;
#ifdef _WIN32
        serial_printf("[vhost-user] vhost_user%u: no Windows backend — not fitted\n", (UINT64)(i + 1));
#else
        add_one(i, sc);
#endif
    }
}
