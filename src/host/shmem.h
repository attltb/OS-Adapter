/*
 * shmem.h — host side of §v4 IVSHMEM (guest/ivshmem/ivshmem.c · DESIGN-PARAVIRT-DEVICES §1.4 · §7 V4).
 *
 * plain    — a named POSIX shared-memory object (/dev/shm/<name>), the same object QEMU's
 *            `memory-backend-file,share=on,mem-path=/dev/shm/<name>` or Looking Glass opens.
 * doorbell — a client of an ivshmem server (QEMU contrib/ivshmem-server protocol · docs/specs/ivshmem-spec.rst):
 *            the server hands out our peer ID, the shared memory and eventfds — one per vector for every peer
 *            (to ring them) and our own (to be rung).  A thread here waits on ours and on the server socket.
 *
 * Linux only.  The Windows build leaves this file out (tools/win-vmm-build.sh WIN_DROP): the stand-ins return
 * NULL/0, so the device is not fitted there (logged).
 */
#ifndef HOST_SHMEM_H
#define HOST_SHMEM_H

#include <efi.h>

/* plain: open (create if missing) /dev/shm/<name> at least `size` bytes, map it shared.  NULL on failure
 * (logged).  An existing larger object is used as is; a smaller one grows. */
void *host_shmem_open(const char *name, UINT64 size);

/* doorbell */
typedef struct host_ivsh host_ivsh_t;
/* Connect to the server at `sock`, wait for the setup (ID · shared memory), start the thread.  `nvec` = our
 * vector count (QEMU `vectors`); `wake` runs on the thread when one of ours is rung.  NULL on failure (logged). */
host_ivsh_t *host_ivsh_connect(const char *sock, UINT32 nvec, void (*wake)(void));
INT32   host_ivsh_id(const host_ivsh_t *h);
void   *host_ivsh_mem(const host_ivsh_t *h, UINT64 *size);
/* Ring peer `peer` on vector `vec` (the Doorbell register) — ignored if that peer / vector is not connected. */
void    host_ivsh_ring(host_ivsh_t *h, UINT32 peer, UINT32 vec);
/* Our vectors rung since the last call (bit n = vector n), cleared. */
UINT64  host_ivsh_take(host_ivsh_t *h);

#endif
