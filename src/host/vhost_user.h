#ifndef HOST_VHOST_USER_H
#define HOST_VHOST_USER_H
/*
 * host/vhost_user.h — §v5 the vhost-user FRONTEND (docs/device/DESIGN-PARAVIRT-DEVICES.md §5 V5 · §7 V5).
 *
 * A virtio device whose queues an outside process serves (the «backend»: qemu-storage-daemon's vhost-user-blk export ·
 * virtiofsd · rust-vmm vhost-device-* …).  We speak the vhost-user protocol (QEMU docs/interop/vhost-user.rst) over a
 * unix socket: hand the backend the guest RAM (a memfd — vmm_main.c) and each ring's addresses, then kick it through an
 * eventfd per queue and take its «call» eventfds back.  The PCI function, the registers and the interrupts stay ours
 * (guest/virtio/virtio_vhost.c).
 *
 * ★The backend sees neither of the guest's rings — only its descriptors and buffers.  Each queue's avail and used rings
 * are SHADOWS in a second shared region (a memfd only we and the backend see, at a guest-physical address no guest can
 * reach).  On a kick the vCPU copies the new avail entries in; on a call it copies the new used entries out — after
 * telling the JIT which buffers the backend wrote (dc_note_write · the §smc-guard ledger), which it could not see
 * happen.  So:
 *   - the JIT never runs stale code out of a buffer a disk read refilled, on any engine, with no backend cooperation;
 *   - the guest's interrupt suppression (avail NO_INTERRUPT — SeaBIOS polls · Linux NAPI) never reaches the backend:
 *     it always calls, and we decide whether the guest gets an interrupt.  A backend that read the guest's flag would
 *     skip the call while the guest polls a used ring only we fill (12-03 first run: SeaBIOS «1 call · 0 entries»).
 */
#include <efi.h>

#define HOST_VU_MAX_QUEUES  8

typedef struct host_vu host_vu_t;

/* The guest RAM's memfd (vmm_main.c · −1 = plain anonymous memory, no vhost-user). */
extern int g_guest_ram_fd;

/* Connect and run the feature handshake.  `wake` runs on the vhost thread when a call eventfd fired (the device's BSP
 * timer kick).  NULL = no backend (logged). */
host_vu_t *host_vu_connect(const char *path, void (*wake)(void *), void *arg);
UINT64  host_vu_features(const host_vu_t *v);                 /* the backend's virtio features (VHOST_USER_F_PROTOCOL_FEATURES masked) */
UINT16  host_vu_queue_num(const host_vu_t *v);                /* GET_QUEUE_NUM (protocol MQ) · 0 = unknown */
BOOLEAN host_vu_get_config(host_vu_t *v, void *buf, UINT32 n);   /* GET_CONFIG (protocol CONFIG) — offset 0, n bytes */
BOOLEAN host_vu_set_config(host_vu_t *v, UINT32 off, const void *buf, UINT32 n);
BOOLEAN host_vu_alive(const host_vu_t *v);

typedef struct {
    UINT16 num;
    UINT64 desc;                  /* guest-physical (the avail · used rings are shadows) */
    UINT16 last_avail;            /* next avail slot the backend takes (SET_VRING_BASE) = the shadow avail idx to start from */
    UINT16 used_idx;              /* the guest's used.idx now — the shadow starts there */
} host_vu_ring_t;

/* Start queues 0..nq-1 (rings[i].num == 0 = leave that queue off).  `features` = what the driver accepted. */
BOOLEAN host_vu_start(host_vu_t *v, UINT64 features, UINT16 nq, const host_vu_ring_t *rings);
/* Stop every started queue (GET_VRING_BASE) — last_avail[i] = where the backend stopped. */
void    host_vu_stop(host_vu_t *v, UINT16 *last_avail);
BOOLEAN host_vu_started(const host_vu_t *v);
void    host_vu_kick(host_vu_t *v, UINT16 q);
/* Queues whose call fired since the last take (bit i = queue i). */
UINT32  host_vu_take_calls(host_vu_t *v);
/* Queue q's shadow rings (avail: flags · idx · ring[num] · used: flags · idx · ring[num]) — valid while started. */
volatile UINT8 *host_vu_shadow_avail(host_vu_t *v, UINT16 q);
volatile UINT8 *host_vu_shadow_used(host_vu_t *v, UINT16 q);

#endif
