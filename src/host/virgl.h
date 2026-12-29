#ifndef HOST_VIRGL_H
#define HOST_VIRGL_H
/*
 * virgl.h — the 3D half of virtio-gpu (§v3 · docs/device/DESIGN-PARAVIRT-DEVICES.md V3): virglrenderer on a host thread.
 *
 * virglrenderer (MIT · the library QEMU's virtio-gpu-gl uses) turns the guest Mesa driver's command streams into host
 * OpenGL.  It is loaded at run time (dlopen libvirglrenderer.so.1) — a box without it simply gets the 2D device.  It
 * owns an EGL context on a render node (VIRGL_RENDERER_USE_EGL — no window), so it runs on ONE thread of its own: every
 * virgl call happens there.  The vCPU never waits for it:
 *
 *   vCPU (notify)      pops a chain, gathers the request, notes the device-writable buffers → host_virgl_submit
 *   virgl thread       runs the command; unfenced → done list at once · fenced → held until virgl signals the fence
 *   BSP timer (wake)   host_virgl_take → writes the answer into the guest's buffers, pushes the used ring, interrupts
 *
 * so the guest RAM writes that the JIT watches (mem_write → SMC / page-table hooks) stay on the vCPU.  What virgl itself
 * writes into the guest's backing pages (TRANSFER_FROM_HOST_3D) goes straight to the memory, as on QEMU — those pages
 * are buffers, not code.
 *
 * Venus (§v3c · Vulkan): virglrenderer's render server (`virgl_render_server`) runs the Vulkan contexts.  It needs blob
 * resources and a host-visible shared memory region: host_virgl_hostmem() reserves that region's host address range,
 * the device maps it into the guest once (a BAR), and RESOURCE_MAP_BLOB places a blob's memory (its exported fd)
 * at the guest's offset with mmap(MAP_FIXED) — KVM and the JIT's ring-0 mirror follow host mapping changes on their own.
 *
 * The screen: SET_SCANOUT / RESOURCE_FLUSH read the scanout resource back (glReadPixels inside virgl) and hand the
 * pixels to virtio_gpu.c (virtio_gpu_3d_*), which draws them like a 2D resource.  Linux-only (Windows: not built —
 * the stand-ins return FALSE / NULL and the device stays 2D).
 */
#include <efi.h>

typedef struct { UINT64 addr; UINT32 len; } vgl_wbuf_t;

typedef struct vgl_job {
    struct vgl_job *next;
    UINT32      gen;          /* host_virgl_reset generation it was submitted in (older ones are dropped) */
    UINT16      q, head;      /* queue · chain head */
    UINT8      *req;          /* the device-readable bytes (owned) */
    UINT32      reqlen;
    UINT8      *resp;         /* the answer (owned · NULL for the cursor queue) */
    UINT32      resplen;
    UINT64      fence;        /* fenced: the answer waits for this virgl fence */
    UINT32      fctx;         /* §v3c per-context fence (FLAG_INFO_RING_IDX): its context · ring */
    UINT8       fring;
    BOOLEAN     fenced, fper_ctx;
    UINT32      nw;
    vgl_wbuf_t  w[];          /* the device-writable buffers */
} vgl_job_t;

/* Load virglrenderer, start the thread, initialise it there (EGL on a render node).  Blocks until that is done.
 * FALSE = no 3D (logged: library missing · no render node · init failed) — the device offers 2D only.
 * `wake` runs on the virgl thread whenever a job completed. */
BOOLEAN    host_virgl_start(void (*wake)(void));
UINT32     host_virgl_num_capsets(void);
/* §v3c — Venus is up (capset 4): the device offers RESOURCE_BLOB · CONTEXT_INIT and the host-visible region. */
BOOLEAN    host_virgl_venus(void);
/* The host-visible region's host range (reserved at start · NULL when Venus is off). */
void      *host_virgl_hostmem(UINT64 *size);
void       host_virgl_submit(vgl_job_t *j);           /* vCPU · takes ownership */
vgl_job_t *host_virgl_take(void);                     /* vCPU · the next completed job of this generation (NULL = none) */
void       host_virgl_free(vgl_job_t *j);
/* Device reset: drop everything in flight, reset virglrenderer (all contexts · resources).  Synchronous. */
void       host_virgl_reset(void);
/* Counters for the log. */
void       host_virgl_stats(UINT64 *jobs, UINT64 *submits, UINT64 *frames);

/* Into the device (virtio_gpu.c) — called on the virgl thread. */
void virtio_gpu_3d_scanout(UINT32 res, UINT32 w, UINT32 h);                          /* res 0 = scanout off */
void virtio_gpu_3d_frame(const UINT8 *px, UINT32 w, UINT32 h, UINT32 fmt);           /* the scanout rect, rows top → bottom */
void virtio_gpu_3d_cursor(const UINT32 *argb64, UINT32 hx, UINT32 hy, INT32 x, INT32 y, BOOLEAN update);

#endif
