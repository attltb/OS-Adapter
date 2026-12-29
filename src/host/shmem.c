/*
 * shmem.c — host side of §v4 IVSHMEM (shmem.h): POSIX shared memory (plain) and an ivshmem-server client (doorbell).
 *
 * Server protocol (QEMU docs/specs/ivshmem-spec.rst · contrib/ivshmem-server): one-way, server → client; each message
 * is an 8-byte little-endian signed number, optionally carrying one fd (SCM_RIGHTS).  In order: version 0 · our ID ·
 * −1 + the shared-memory fd · for each other peer, its ID N times with the eventfds for its vectors 0..N−1 · our ID
 * N times with our own eventfds.  Afterwards: a peer ID with an fd = that peer connected (next vector) · without = it
 * left.  Like QEMU we wait synchronously until the shared memory came, and take the rest on the thread.
 */
#include "host/shmem.h"
#include "tools/serial.h"
#include <pthread.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#define IVSH_VEC_MAX   64u          /* our side's vectors (msix.h MSIX_VEC_MAX) */
#define IVSH_PEERS_MAX 65536u       /* the Doorbell register's 16-bit peer field */

/* ------------------------------------------------------------------ */
/* plain                                                                */
/* ------------------------------------------------------------------ */
void *host_shmem_open(const char *name, UINT64 size)
{
    char path[128];
    if (!name || !*name || strchr(name, '/') || strlen(name) > 100) {
        serial_printf("[ivshmem] ★bad shared-memory name '%a' (one word, no '/')\n", name ? name : "");
        return NULL;
    }
    path[0] = '/'; strcpy(path + 1, name);
    int fd = shm_open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) { serial_printf("[ivshmem] ★shm_open(%a): %a\n", path, strerror(errno)); return NULL; }
    struct stat st;
    if (fstat(fd, &st) == 0 && (UINT64)st.st_size < size && ftruncate(fd, (off_t)size) < 0) {
        serial_printf("[ivshmem] ★ftruncate(/dev/shm%a, %lu): %a\n", path, size, strerror(errno));
        close(fd); return NULL;
    }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { serial_printf("[ivshmem] ★mmap(/dev/shm%a): %a\n", path, strerror(errno)); return NULL; }
    return p;
}

/* ------------------------------------------------------------------ */
/* doorbell                                                             */
/* ------------------------------------------------------------------ */
typedef struct { UINT32 n; int fd[IVSH_VEC_MAX]; } peer_t;

struct host_ivsh {
    int              sock;
    INT32            id;
    UINT32           nvec;
    void            *mem;
    UINT64           size;
    peer_t          *peers;          /* npeers entries, grown to the highest ID seen (QEMU resize_peers) · n = 0: absent */
    UINT32           npeers;
    pthread_mutex_t  mtx;            /* peers[] — the thread adds/removes, the vCPU rings */
    UINT64           pending;        /* atomic: our vectors rung */
    void           (*wake)(void);
    pthread_t        thr;
};

/* One message: exactly 8 bytes, the fd (if any) rides on them. */
static int recv_msg(int sock, INT64 *msg, int *fd)
{
    UINT8 buf[8]; size_t got = 0;
    *fd = -1;
    while (got < 8) {
        struct iovec iov = { buf + got, 8 - got };
        union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u;
        struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
        ssize_t n = recvmsg(sock, &mh, MSG_CMSG_CLOEXEC);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)))
                memcpy(fd, CMSG_DATA(c), sizeof(int));
        got += (size_t)n;
    }
    INT64 v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | buf[i];      /* little-endian */
    *msg = v;
    return 0;
}

static void peer_drop(host_ivsh_t *h, UINT32 id)
{
    peer_t *p = &h->peers[id];
    for (UINT32 v = 0; v < p->n; v++) close(p->fd[v]);
    p->n = 0;
}

/* Returns 1 when the message was the shared memory. */
static int process(host_ivsh_t *h, INT64 msg, int fd)
{
    if (msg == -1) {
        if (fd < 0 || h->mem) { if (fd >= 0) close(fd); return 0; }
        struct stat st;
        if (fstat(fd, &st) < 0 || st.st_size <= 0) { close(fd); return 0; }
        void *p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) { serial_printf("[ivshmem] ★mmap(server memory): %a\n", strerror(errno)); return 0; }
        h->mem = p; h->size = (UINT64)st.st_size;
        return 1;
    }
    if (msg < 0 || msg >= (INT64)IVSH_PEERS_MAX) { if (fd >= 0) close(fd); return 0; }
    UINT32 id = (UINT32)msg;
    pthread_mutex_lock(&h->mtx);
    if (id >= h->npeers) {
        UINT32 nn = h->npeers ? h->npeers : 16;
        while (nn <= id) nn *= 2;
        peer_t *np = realloc(h->peers, (size_t)nn * sizeof *np);
        if (!np) { pthread_mutex_unlock(&h->mtx); if (fd >= 0) close(fd); return 0; }
        memset(np + h->npeers, 0, (size_t)(nn - h->npeers) * sizeof *np);
        h->peers = np; h->npeers = nn;
    }
    if (fd < 0) {                                          /* disconnect */
        if (h->peers[id].n) serial_printf("[ivshmem] peer %u left\n", (UINT64)id);
        peer_drop(h, id);
    } else {
        peer_t *p = &h->peers[id];
        if (p->n >= h->nvec) close(fd);                    /* more vectors than ours — QEMU closes the extra */
        else {
            fcntl(fd, F_SETFL, O_NONBLOCK);
            p->fd[p->n++] = fd;
            if ((INT32)id != h->id && p->n == 1) serial_printf("[ivshmem] peer %u connected\n", (UINT64)id);
        }
    }
    pthread_mutex_unlock(&h->mtx);
    return 0;
}

static void *thread_fn(void *arg)
{
    host_ivsh_t *h = (host_ivsh_t *)arg;
    struct pollfd pf[1 + IVSH_VEC_MAX];
    for (;;) {
        UINT32 n = 0, own = 0;
        pf[n].fd = h->sock; pf[n].events = POLLIN; n++;
        pthread_mutex_lock(&h->mtx);
        if (h->id >= 0 && (UINT32)h->id < h->npeers) { own = h->peers[h->id].n; for (UINT32 v = 0; v < own; v++) { pf[n].fd = h->peers[h->id].fd[v]; pf[n].events = POLLIN; n++; } }
        pthread_mutex_unlock(&h->mtx);
        /* a short timeout: our own eventfds arrive after the setup, while we sleep here */
        if (poll(pf, n, 200) < 0) { if (errno == EINTR) continue; break; }
        BOOLEAN rung = FALSE;
        for (UINT32 v = 0; v < own; v++) {
            if (!(pf[1 + v].revents & POLLIN)) continue;
            UINT64 cnt;
            if (read(pf[1 + v].fd, &cnt, sizeof cnt) == (ssize_t)sizeof cnt) {
                __atomic_or_fetch(&h->pending, 1ull << v, __ATOMIC_SEQ_CST);
                rung = TRUE;
            }
        }
        if (rung && h->wake) h->wake();
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            INT64 msg; int fd;
            if (recv_msg(h->sock, &msg, &fd) < 0) {
                serial_printf("[ivshmem] server closed the connection — peers stay as they are (spec: clients may continue)\n");
                close(h->sock); h->sock = -1;
                /* keep serving our own vectors without the socket */
                for (;;) {
                    UINT32 m = 0;
                    pthread_mutex_lock(&h->mtx);
                    own = (UINT32)h->id < h->npeers ? h->peers[h->id].n : 0;
                    for (UINT32 v = 0; v < own; v++) { pf[m].fd = h->peers[h->id].fd[v]; pf[m].events = POLLIN; m++; }
                    pthread_mutex_unlock(&h->mtx);
                    if (!m) return NULL;
                    if (poll(pf, m, -1) < 0) { if (errno == EINTR) continue; return NULL; }
                    BOOLEAN r2 = FALSE;
                    for (UINT32 v = 0; v < m; v++) {
                        UINT64 cnt;
                        if ((pf[v].revents & POLLIN) && read(pf[v].fd, &cnt, sizeof cnt) == (ssize_t)sizeof cnt) {
                            __atomic_or_fetch(&h->pending, 1ull << v, __ATOMIC_SEQ_CST); r2 = TRUE;
                        }
                    }
                    if (r2 && h->wake) h->wake();
                }
            }
            process(h, msg, fd);
        }
    }
    return NULL;
}

host_ivsh_t *host_ivsh_connect(const char *sock, UINT32 nvec, void (*wake)(void))
{
    if (!sock || !*sock || strlen(sock) >= sizeof(((struct sockaddr_un *)0)->sun_path) || !nvec || nvec > IVSH_VEC_MAX) {
        serial_printf("[ivshmem] ★bad server socket '%a' or vector count %u (1-%u)\n", sock ? sock : "", (UINT64)nvec, (UINT64)IVSH_VEC_MAX);
        return NULL;
    }
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX; strcpy(a.sun_path, sock);
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
        serial_printf("[ivshmem] ★cannot reach the ivshmem server at %a: %a\n", sock, strerror(errno));
        if (s >= 0) close(s);
        return NULL;
    }
    host_ivsh_t *h = calloc(1, sizeof *h);
    if (!h) { close(s); return NULL; }
    h->sock = s; h->id = -1; h->nvec = nvec; h->wake = wake;
    pthread_mutex_init(&h->mtx, NULL);
    INT64 msg; int fd;
    const char *why = NULL;
    if (recv_msg(s, &msg, &fd) < 0) why = "no version";
    else if (msg != 0 || fd >= 0) why = "unknown protocol version";
    else if (recv_msg(s, &msg, &fd) < 0) why = "no ID";
    else if (fd >= 0 || msg < 0 || msg >= (INT64)IVSH_PEERS_MAX) why = "bad ID";
    else {
        h->id = (INT32)msg;
        for (;;) {                                         /* until the shared memory (QEMU ivshmem_recv_setup) */
            if (recv_msg(s, &msg, &fd) < 0) { why = "closed before the shared memory"; break; }
            if (process(h, msg, fd)) break;
        }
    }
    if (why) {
        serial_printf("[ivshmem] ★ivshmem server %a: %a\n", sock, why);
        close(s); free(h->peers); free(h);
        return NULL;
    }
    if (pthread_create(&h->thr, NULL, thread_fn, h) != 0) {
        serial_printf("[ivshmem] ★no thread\n");
        munmap(h->mem, h->size); close(s); free(h->peers); free(h);
        return NULL;
    }
    pthread_detach(h->thr);
    return h;
}

INT32 host_ivsh_id(const host_ivsh_t *h) { return h ? h->id : -1; }
void *host_ivsh_mem(const host_ivsh_t *h, UINT64 *size) { if (size) *size = h ? h->size : 0; return h ? h->mem : NULL; }

void host_ivsh_ring(host_ivsh_t *h, UINT32 peer, UINT32 vec)
{
    if (!h) return;
    pthread_mutex_lock(&h->mtx);
    if (peer < h->npeers && vec < h->peers[peer].n) {
        UINT64 one = 1;
        if (write(h->peers[peer].fd[vec], &one, sizeof one) < 0) { /* full counter (EAGAIN): the peer has it pending already */ }
    }
    pthread_mutex_unlock(&h->mtx);
}

UINT64 host_ivsh_take(host_ivsh_t *h) { return h ? __atomic_exchange_n(&h->pending, 0, __ATOMIC_SEQ_CST) : 0; }
