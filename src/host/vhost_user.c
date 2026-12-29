/*
 * vhost_user.c — §v5 the vhost-user frontend (host/vhost_user.h).
 *
 * Protocol = QEMU docs/interop/vhost-user.rst: every message is a 12-byte header (request · flags · payload size) and a
 * payload; file descriptors ride along as SCM_RIGHTS.  Replies set flag bit 2.  We are the only one who talks first —
 * we take no backend-initiated channel (no BACKEND_REQ) — so every reply is read right after its request, on the
 * calling (vCPU / init) thread.  The thread here only waits on the call eventfds and the socket hang-up.
 */
#define _GNU_SOURCE                     /* memfd_create · pthread_setname_np */
#include "host/vhost_user.h"
#include "vm.h"                          /* guest_mem_base · g_guest_ram_size */
#include "tools/serial.h"
#include <pthread.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>

int g_guest_ram_fd = -1;

/* requests (front-end → back-end) */
enum {
    VU_GET_FEATURES = 1, VU_SET_FEATURES = 2, VU_SET_OWNER = 3, VU_RESET_OWNER = 4, VU_SET_MEM_TABLE = 5,
    VU_SET_VRING_NUM = 8, VU_SET_VRING_ADDR = 9, VU_SET_VRING_BASE = 10, VU_GET_VRING_BASE = 11,
    VU_SET_VRING_KICK = 12, VU_SET_VRING_CALL = 13, VU_SET_VRING_ERR = 14,
    VU_GET_PROTOCOL_FEATURES = 15, VU_SET_PROTOCOL_FEATURES = 16, VU_GET_QUEUE_NUM = 17, VU_SET_VRING_ENABLE = 18,
    VU_GET_CONFIG = 24, VU_SET_CONFIG = 25, VU_RESET_DEVICE = 34,
};
#define VU_FLAG_VERSION    0x1u
#define VU_FLAG_REPLY      0x4u
#define VU_FLAG_NEED_REPLY 0x8u
#define VU_F_PROTOCOL_FEATURES 30          /* the virtio feature bit that says «protocol features exist» */
/* protocol features we take */
#define VUP_MQ           0
#define VUP_REPLY_ACK    3
#define VUP_CONFIG       9
#define VUP_RESET_DEVICE 13
#define VU_WANT_PROTO ((1ull << VUP_MQ) | (1ull << VUP_REPLY_ACK) | (1ull << VUP_CONFIG) | (1ull << VUP_RESET_DEVICE))

#define VU_CFG_MAX       256u
#define SHADOW_PER_Q     0x4000u           /* avail ring at 0 (≤ 6 + 2 × 1024 B) · used ring at 0x1000 (≤ 6 + 8 × 1024 B) */
#define SHADOW_USED      0x1000u
#define SHADOW_SIZE      (SHADOW_PER_Q * HOST_VU_MAX_QUEUES)
#define SHADOW_GPA       0x10000000000ull  /* 1 TB — no guest-physical address of ours gets near it */

typedef struct __attribute__((packed)) {
    UINT32 req, flags, size;
    union {
        UINT64 u64;
        struct { UINT32 index, num; } state;
        struct { UINT32 index, flags; UINT64 desc, used, avail, log; } addr;
        struct { UINT32 nregions, pad; struct { UINT64 gpa, size, uaddr, off; } r[8]; } mem;
        struct { UINT32 offset, size, flags; UINT8 data[VU_CFG_MAX]; } cfg;
    } p;
} vu_msg_t;
#define VU_HDR 12u

struct host_vu {
    int      sock;
    char     path[108];
    BOOLEAN  dead;
    UINT64   features;            /* the backend's (all bits) */
    UINT64   proto;               /* negotiated protocol features */
    UINT16   queue_num;
    int      kick[HOST_VU_MAX_QUEUES], call[HOST_VU_MAX_QUEUES];
    int      ctl;                 /* wakes the thread (quit) */
    UINT8   *shadow;              /* SHADOW_SIZE · MAP_SHARED of shadow_fd */
    int      shadow_fd;
    BOOLEAN  started;
    UINT16   nq;
    BOOLEAN  qon[HOST_VU_MAX_QUEUES];
    UINT32   pending;             /* calls not yet taken (atomic) */
    void   (*wake)(void *);
    void    *wake_arg;
    pthread_t thr;
};

/* ------------------------------------------------------------------ */
/* messages                                                             */
/* ------------------------------------------------------------------ */
static void vu_dead(host_vu_t *v, const char *why)
{
    if (!v->dead) serial_printf("[vhost-user] %a: ★backend gone (%a) — the device stops answering\n", v->path, why);
    v->dead = TRUE;
}

static BOOLEAN vu_send(host_vu_t *v, vu_msg_t *m, const int *fds, int nfd)
{
    if (v->dead) return FALSE;
    m->flags |= VU_FLAG_VERSION;
    struct iovec io = { m, VU_HDR + m->size };
    union { char buf[CMSG_SPACE(sizeof(int) * 8)]; struct cmsghdr align; } u;
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1 };
    if (nfd > 0) {
        memset(&u, 0, sizeof u);
        mh.msg_control = u.buf; mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfd);
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfd);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)nfd);
    }
    ssize_t r;
    do r = sendmsg(v->sock, &mh, MSG_NOSIGNAL); while (r < 0 && errno == EINTR);
    if (r != (ssize_t)(VU_HDR + m->size)) { vu_dead(v, r < 0 ? strerror(errno) : "short send"); return FALSE; }
    return TRUE;
}

static BOOLEAN read_full(int fd, void *p, size_t n)
{
    UINT8 *b = (UINT8 *)p;
    while (n) {
        ssize_t r = read(fd, b, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return FALSE;
        b += r; n -= (size_t)r;
    }
    return TRUE;
}

static BOOLEAN vu_recv(host_vu_t *v, UINT32 req, vu_msg_t *m)
{
    if (v->dead) return FALSE;
    if (!read_full(v->sock, m, VU_HDR)) { vu_dead(v, "socket closed"); return FALSE; }
    if (m->size > sizeof m->p || !(m->flags & VU_FLAG_REPLY) || m->req != req) {
        serial_printf("[vhost-user] %a: ★bad reply (req %u flags %x size %u — expected reply to %u)\n",
                      v->path, (UINT64)m->req, (UINT64)m->flags, (UINT64)m->size, (UINT64)req);
        vu_dead(v, "protocol");
        return FALSE;
    }
    if (m->size && !read_full(v->sock, &m->p, m->size)) { vu_dead(v, "socket closed"); return FALSE; }
    return TRUE;
}

/* A request with no reply of its own — with REPLY_ACK we ask for the ack (the backend applied it). */
static BOOLEAN vu_call(host_vu_t *v, vu_msg_t *m, const int *fds, int nfd)
{
    UINT32 req = m->req;
    BOOLEAN ack = (v->proto & (1ull << VUP_REPLY_ACK)) != 0;
    if (ack) m->flags |= VU_FLAG_NEED_REPLY;
    if (!vu_send(v, m, fds, nfd)) return FALSE;
    if (!ack) return TRUE;
    vu_msg_t r;
    if (!vu_recv(v, req, &r) || r.size != 8) return FALSE;
    if (r.p.u64) serial_printf("[vhost-user] %a: ★request %u refused (%lx)\n", v->path, (UINT64)req, r.p.u64);
    return r.p.u64 == 0;
}

static BOOLEAN vu_get_u64(host_vu_t *v, UINT32 req, UINT64 *out)
{
    vu_msg_t m = { .req = req };
    if (!vu_send(v, &m, NULL, 0)) return FALSE;
    vu_msg_t r;
    if (!vu_recv(v, req, &r) || r.size != 8) return FALSE;
    *out = r.p.u64;
    return TRUE;
}
static BOOLEAN vu_set_u64(host_vu_t *v, UINT32 req, UINT64 val)
{
    vu_msg_t m = { .req = req, .size = 8 };
    m.p.u64 = val;
    return vu_call(v, &m, NULL, 0);
}
static BOOLEAN vu_state(host_vu_t *v, UINT32 req, UINT32 index, UINT32 num)
{
    vu_msg_t m = { .req = req, .size = 8 };
    m.p.state.index = index; m.p.state.num = num;
    return vu_call(v, &m, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* the call thread                                                      */
/* ------------------------------------------------------------------ */
static void *thread_main(void *arg)
{
    host_vu_t *v = (host_vu_t *)arg;
    pthread_setname_np(pthread_self(), "osa-vhost");
    struct pollfd p[HOST_VU_MAX_QUEUES + 2];
    for (;;) {
        int n = 0;
        p[n].fd = v->ctl; p[n].events = POLLIN; n++;
        p[n].fd = v->sock; p[n].events = 0; n++;                        /* hang-up only — replies are the caller's */
        for (int q = 0; q < HOST_VU_MAX_QUEUES; q++) { p[n].fd = v->call[q]; p[n].events = POLLIN; n++; }
        if (poll(p, (nfds_t)n, -1) < 0) { if (errno == EINTR) continue; break; }
        if (p[0].revents) break;
        if (p[1].revents & (POLLHUP | POLLERR)) { vu_dead(v, "hang-up"); p[1].fd = -1; }
        UINT32 got = 0;
        for (int q = 0; q < HOST_VU_MAX_QUEUES; q++) {
            if (!(p[2 + q].revents & POLLIN)) continue;
            UINT64 c;
            if (read(v->call[q], &c, 8) == 8) got |= 1u << q;
        }
        if (got) {
            __atomic_fetch_or(&v->pending, got, __ATOMIC_SEQ_CST);
            if (v->wake) v->wake(v->wake_arg);
        }
        if (v->dead) {                                                  /* keep serving the call fds, stop watching the socket */
            struct pollfd w[HOST_VU_MAX_QUEUES + 1]; int k = 0;
            w[k].fd = v->ctl; w[k].events = POLLIN; k++;
            for (int q = 0; q < HOST_VU_MAX_QUEUES; q++) { w[k].fd = v->call[q]; w[k].events = POLLIN; k++; }
            if (poll(w, (nfds_t)k, 1000) > 0 && w[0].revents) break;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* API                                                                  */
/* ------------------------------------------------------------------ */
host_vu_t *host_vu_connect(const char *path, void (*wake)(void *), void *arg)
{
    if (g_guest_ram_fd < 0) {
        serial_printf("[vhost-user] ★guest RAM is not a memfd — no vhost-user device\n");
        return NULL;
    }
    if (!path || !*path || strlen(path) >= sizeof ((struct sockaddr_un *)0)->sun_path) {
        serial_printf("[vhost-user] ★bad socket path '%a'\n", path ? path : "");
        return NULL;
    }
    host_vu_t *v = (host_vu_t *)calloc(1, sizeof *v);
    if (!v) return NULL;
    strncpy(v->path, path, sizeof v->path - 1);
    v->wake = wake; v->wake_arg = arg; v->shadow_fd = -1; v->ctl = -1;
    for (int q = 0; q < HOST_VU_MAX_QUEUES; q++) v->kick[q] = v->call[q] = -1;

    v->sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    strcpy(sa.sun_path, path);
    if (v->sock < 0 || connect(v->sock, (struct sockaddr *)&sa, sizeof sa) < 0) {
        serial_printf("[vhost-user] %a: ★connect: %a — is the backend running?\n", path, strerror(errno));
        goto fail;
    }
    if (!vu_get_u64(v, VU_GET_FEATURES, &v->features)) goto fail;
    if (v->features & (1ull << VU_F_PROTOCOL_FEATURES)) {
        UINT64 pf;
        if (!vu_get_u64(v, VU_GET_PROTOCOL_FEATURES, &pf)) goto fail;
        UINT64 want = pf & VU_WANT_PROTO;
        { vu_msg_t m = { .req = VU_SET_PROTOCOL_FEATURES, .size = 8 }; m.p.u64 = want;   /* no ack yet: proto still 0 */
          if (!vu_send(v, &m, NULL, 0)) goto fail; }
        v->proto = want;
        if (want & (1ull << VUP_MQ)) {
            UINT64 qn;
            if (!vu_get_u64(v, VU_GET_QUEUE_NUM, &qn)) goto fail;
            v->queue_num = (UINT16)(qn > 0xFFFF ? 0xFFFF : qn);
        }
        serial_printf("[vhost-user] %a: protocol features %lx (backend %lx)\n", path, want, pf);
    }
    {   vu_msg_t m = { .req = VU_SET_OWNER };
        if (!vu_call(v, &m, NULL, 0)) goto fail; }

    v->shadow_fd = memfd_create("osa-vhost-shadow", MFD_CLOEXEC);
    if (v->shadow_fd < 0 || ftruncate(v->shadow_fd, SHADOW_SIZE) < 0) goto fail;
    v->shadow = (UINT8 *)mmap(NULL, SHADOW_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, v->shadow_fd, 0);
    if (v->shadow == MAP_FAILED) { v->shadow = NULL; goto fail; }
    for (int q = 0; q < HOST_VU_MAX_QUEUES; q++) {
        v->kick[q] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        v->call[q] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (v->kick[q] < 0 || v->call[q] < 0) goto fail;
    }
    v->ctl = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (v->ctl < 0 || pthread_create(&v->thr, NULL, thread_main, v)) goto fail;
    serial_printf("[vhost-user] %a: connected · features %lx · queues %u\n", path, v->features, (UINT64)v->queue_num);
    return v;
fail:
    if (v->sock >= 0) close(v->sock);
    for (int q = 0; q < HOST_VU_MAX_QUEUES; q++) { if (v->kick[q] >= 0) close(v->kick[q]); if (v->call[q] >= 0) close(v->call[q]); }
    if (v->ctl >= 0) close(v->ctl);
    if (v->shadow) munmap(v->shadow, SHADOW_SIZE);
    if (v->shadow_fd >= 0) close(v->shadow_fd);
    if (!v->dead) serial_printf("[vhost-user] %a: ★handshake failed\n", path);
    free(v);
    return NULL;
}

UINT64  host_vu_features(const host_vu_t *v) { return v->features & ~(1ull << VU_F_PROTOCOL_FEATURES); }
UINT16  host_vu_queue_num(const host_vu_t *v) { return v->queue_num; }
BOOLEAN host_vu_alive(const host_vu_t *v)     { return !v->dead; }
BOOLEAN host_vu_started(const host_vu_t *v)   { return v->started; }

BOOLEAN host_vu_get_config(host_vu_t *v, void *buf, UINT32 n)
{
    if (!(v->proto & (1ull << VUP_CONFIG)) || n > VU_CFG_MAX) return FALSE;
    vu_msg_t m = { .req = VU_GET_CONFIG, .size = 12 + n };
    m.p.cfg.offset = 0; m.p.cfg.size = n; m.p.cfg.flags = 0;
    if (!vu_send(v, &m, NULL, 0)) return FALSE;
    vu_msg_t r;
    if (!vu_recv(v, VU_GET_CONFIG, &r) || r.size != 12 + n || r.p.cfg.size != n) return FALSE;
    memcpy(buf, r.p.cfg.data, n);
    return TRUE;
}

BOOLEAN host_vu_set_config(host_vu_t *v, UINT32 off, const void *buf, UINT32 n)
{
    if (!(v->proto & (1ull << VUP_CONFIG)) || n > VU_CFG_MAX) return FALSE;
    vu_msg_t m = { .req = VU_SET_CONFIG, .size = 12 + n };
    m.p.cfg.offset = off; m.p.cfg.size = n; m.p.cfg.flags = 0;   /* flags 0 = a write that takes effect now (not migration) */
    memcpy(m.p.cfg.data, buf, n);
    return vu_call(v, &m, NULL, 0);
}

static UINT64 ram_uaddr(UINT64 gpa) { return (UINT64)(UINTN)guest_mem_base + gpa; }

BOOLEAN host_vu_start(host_vu_t *v, UINT64 features, UINT16 nq, const host_vu_ring_t *rings)
{
    if (v->dead || v->started || nq > HOST_VU_MAX_QUEUES) return FALSE;
    UINT64 f = features;
    if (v->features & (1ull << VU_F_PROTOCOL_FEATURES)) f |= 1ull << VU_F_PROTOCOL_FEATURES;
    if (!vu_set_u64(v, VU_SET_FEATURES, f)) return FALSE;
    {   vu_msg_t m = { .req = VU_SET_MEM_TABLE, .size = 8 + 2 * 32 };
        m.p.mem.nregions = 2;
        m.p.mem.r[0].gpa = 0;          m.p.mem.r[0].size = g_guest_ram_size; m.p.mem.r[0].uaddr = ram_uaddr(0);              m.p.mem.r[0].off = 0;
        m.p.mem.r[1].gpa = SHADOW_GPA; m.p.mem.r[1].size = SHADOW_SIZE;      m.p.mem.r[1].uaddr = (UINT64)(UINTN)v->shadow; m.p.mem.r[1].off = 0;
        int fds[2] = { g_guest_ram_fd, v->shadow_fd };
        if (!vu_call(v, &m, fds, 2)) return FALSE;
    }
    BOOLEAN pf = (v->features & (1ull << VU_F_PROTOCOL_FEATURES)) != 0;
    for (UINT16 q = 0; q < nq; q++) {
        const host_vu_ring_t *r = &rings[q];
        v->qon[q] = FALSE;
        if (!r->num) continue;
        if (r->num > 1024 || r->desc + 16ull * r->num > g_guest_ram_size) {
            serial_printf("[vhost-user] %a: ★queue %u outside RAM — not started\n", v->path, (UINT64)q);
            continue;
        }
        volatile UINT8 *sa = v->shadow + (UINTN)q * SHADOW_PER_Q, *su = sa + SHADOW_USED;
        memset((void *)sa, 0, SHADOW_PER_Q);
        *(volatile UINT16 *)(sa + 2) = r->last_avail;                  /* nothing copied yet — host_vu_kick's caller fills */
        *(volatile UINT16 *)(su + 2) = r->used_idx;                    /* the backend resumes used.idx from here */
        { UINT64 drain; if (read(v->call[q], &drain, 8) < 0) { /* nothing pending */ } }
        if (!vu_state(v, VU_SET_VRING_NUM, q, r->num) || !vu_state(v, VU_SET_VRING_BASE, q, r->last_avail)) return FALSE;
        {   vu_msg_t m = { .req = VU_SET_VRING_ADDR, .size = 40 };
            m.p.addr.index = q; m.p.addr.flags = 0;
            m.p.addr.desc = ram_uaddr(r->desc); m.p.addr.avail = (UINT64)(UINTN)sa;
            m.p.addr.used = (UINT64)(UINTN)su; m.p.addr.log = 0;
            if (!vu_call(v, &m, NULL, 0)) return FALSE; }
        {   vu_msg_t m = { .req = VU_SET_VRING_KICK, .size = 8 }; m.p.u64 = q;
            if (!vu_call(v, &m, &v->kick[q], 1)) return FALSE; }
        {   vu_msg_t m = { .req = VU_SET_VRING_CALL, .size = 8 }; m.p.u64 = q;
            if (!vu_call(v, &m, &v->call[q], 1)) return FALSE; }
        v->qon[q] = TRUE;
    }
    if (pf)
        for (UINT16 q = 0; q < nq; q++)
            if (v->qon[q] && !vu_state(v, VU_SET_VRING_ENABLE, q, 1)) return FALSE;
    v->nq = nq; v->started = TRUE;
    return TRUE;
}

void host_vu_stop(host_vu_t *v, UINT16 *last_avail)
{
    if (!v->started) return;
    BOOLEAN pf = (v->features & (1ull << VU_F_PROTOCOL_FEATURES)) != 0;
    for (UINT16 q = 0; q < v->nq; q++) {
        if (!v->qon[q]) continue;
        if (pf) vu_state(v, VU_SET_VRING_ENABLE, q, 0);
        vu_msg_t m = { .req = VU_GET_VRING_BASE, .size = 8 };
        m.p.state.index = q; m.p.state.num = 0;
        vu_msg_t r;
        if (vu_send(v, &m, NULL, 0) && vu_recv(v, VU_GET_VRING_BASE, &r) && r.size == 8 && last_avail)
            last_avail[q] = (UINT16)r.p.state.num;
        v->qon[q] = FALSE;
    }
    v->started = FALSE;
}

void host_vu_kick(host_vu_t *v, UINT16 q)
{
    if (q >= HOST_VU_MAX_QUEUES) return;
    UINT64 one = 1;
    if (write(v->kick[q], &one, 8) < 0) { /* counter saturated — the backend is behind anyway */ }
}

UINT32 host_vu_take_calls(host_vu_t *v) { return __atomic_exchange_n(&v->pending, 0u, __ATOMIC_SEQ_CST); }

volatile UINT8 *host_vu_shadow_avail(host_vu_t *v, UINT16 q)
{
    return q < HOST_VU_MAX_QUEUES ? v->shadow + (UINTN)q * SHADOW_PER_Q : NULL;
}
volatile UINT8 *host_vu_shadow_used(host_vu_t *v, UINT16 q)
{
    return q < HOST_VU_MAX_QUEUES ? v->shadow + (UINTN)q * SHADOW_PER_Q + SHADOW_USED : NULL;
}
