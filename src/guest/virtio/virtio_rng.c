/*
 * virtio_rng.c — virtio entropy device (VIRTIO 1.x §5.4).  One queue (requestq): every device-writable buffer the
 * driver posts comes back filled with host randomness.  No feature bits · no device config.
 * The smallest virtio device — V0's check of the common skeleton (docs/device/DESIGN-PARAVIRT-DEVICES.md §5).
 */
#ifdef _WIN32
#define _CRT_RAND_S
#endif
#include "guest/virtio/virtio.h"
#include "config/setup_cfg.h"
#include "tools/serial.h"
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#define RNG_QMAX      64
#define RNG_CHUNK_MAX 4096u        /* bytes filled per buffer — a driver asks for 16–64 (Linux hw_random) */

static virtio_dev_t *g_rng;
static UINT64        g_bytes;

static void host_random(UINT8 *p, UINT32 n)
{
#ifdef _WIN32
    for (UINT32 i = 0; i < n; i += 4) {
        unsigned int r = 0;
        rand_s(&r);
        UINT32 k = n - i < 4 ? n - i : 4;
        memcpy(p + i, &r, k);
    }
#else
    static int fd = -2;
    if (fd == -2) fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    UINT32 got = 0;
    while (fd >= 0 && got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r <= 0) break;
        got += (UINT32)r;
    }
    if (got < n) serial_printf("[virtio] rng: ★/dev/urandom short read (%u of %u)\n", (UINT64)got, (UINT64)n);
#endif
}

static void rng_notify(virtio_dev_t *d, UINT16 q)
{
    virtq_chain_t c;
    BOOLEAN any = FALSE;
    static UINT8 buf[RNG_CHUNK_MAX];
    while (virtq_pop(d, q, &c)) {
        UINT32 wrote = 0;
        for (UINT16 i = 0; i < c.n; i++) {
            if (!c.b[i].write) continue;
            UINT32 n = c.b[i].len < RNG_CHUNK_MAX ? c.b[i].len : RNG_CHUNK_MAX;
            host_random(buf, n);
            if (!virtio_write_guest(c.b[i].addr, buf, n)) break;
            wrote += n;
            if (n < c.b[i].len) break;            /* a short fill ends the chain (§5.4.6: «may return fewer») */
        }
        virtq_push(d, q, c.head, wrote);
        g_bytes += wrote;
        any = TRUE;
    }
    if (any) virtq_notify_guest(d, q);
}

static const virtio_dev_ops_t k_rng = {
    .name = "rng", .device_id = VIRTIO_ID_RNG, .pci_class = 0x00FF,   /* «unclassified · other» (as QEMU) */
    .features = 0, .nq = 1, .qmax = RNG_QMAX, .cfg_size = 0,
    .notify = rng_notify,
};

void virtio_rng_init(void)
{
    const setup_cfg_t *sc = setup_cfg_get();
    if (!sc || !sc->virtio_rng || !setup_virtio_on(sc)) return;   /* §virtio-opt */
    g_rng = virtio_pci_add(&k_rng, NULL);
}
