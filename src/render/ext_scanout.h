#ifndef RENDER_EXT_SCANOUT_H
#define RENDER_EXT_SCANOUT_H
/*
 * ext_scanout.h — a guest picture that lives in host GPU memory (§v3d · docs/device/DESIGN-PARAVIRT-DEVICES.md V3d).
 *
 * virtio-gpu's 3D scanout is a texture virglrenderer rendered on the host GPU.  The CPU path reads it back every
 * flush (glReadPixels) into the guest surface; when the display is a GL one it can instead sample that texture
 * directly: the device exports it as a dma-buf and publishes it here, the presenter imports it (host/gl_dmabuf.c)
 * and draws it with the postfx shader.  The guest surface is still kept (read back at a low rate) for whoever reads
 * CPU pixels — screenshots, overlays, the snapshot thumbnail; a recording asks for every frame (ext_scanout_cpu_full).
 *
 * Producer (virgl thread) → ext_scanout_set / _cursor;  consumer (present worker) → ext_scanout_get / _shown.
 * Layer-neutral: no EGL here — only the description of the buffer.
 */
#include <efi.h>

typedef struct {
    int     fd;            /* dma-buf (owned by this module; get() hands out a dup) · -1 = none */
    UINT32  w, h;          /* the scanout rect's size (the guest frame) */
    UINT32  x, y;          /* its origin inside the buffer */
    UINT32  bw, bh;        /* the whole buffer's size */
    UINT32  fourcc;        /* DRM_FORMAT_* */
    UINT32  stride, offset;
    UINT64  modifier;      /* DRM_FORMAT_MOD_INVALID = implicit */
    BOOLEAN y_flip;        /* row 0 of the buffer is the picture's bottom */
    UINT32  id;            /* the buffer's identity (the same id = the same buffer: an import can be kept) */
    UINT32  gen;           /* changes whenever the description changes (a page flip · a new rect) */
} ext_scanout_t;

typedef struct ext_cursor_s {
    BOOLEAN on;
    INT32   x, y;          /* hot spot position, scanout coordinates */
    UINT32  hx, hy;
    UINT32  gen;           /* changes when the image changes */
    UINT32  argb[64 * 64];
} ext_cursor_t;

/* producer — fd is taken over (closed when replaced); fd < 0 = no external scanout */
void    ext_scanout_set(const ext_scanout_t *s);
void    ext_scanout_cursor(const UINT32 *argb64, UINT32 hx, UINT32 hy, INT32 x, INT32 y, BOOLEAN update, BOOLEAN on);
/* The presenter drew from the external buffer within the last ~100 ms (the producer may skip read-backs). */
BOOLEAN ext_scanout_shown(void);
/* Someone needs every frame on the CPU (a recording) — the producer reads back at full rate. */
BOOLEAN ext_scanout_cpu_full(void);

/* The guest frame now on screen came from this scanout (virtio-gpu's 3D render, every guest frame) — without it within
 * the last ~100 ms the picture is another device's (VGA text, a 2D scanout) and get() says no. */
void    ext_scanout_note_rendered(void);

/* consumer — TRUE with a description whose fd is a dup the caller closes (only when *gen differs from `have_gen`;
 * otherwise TRUE with s->fd = -1: same buffer as before).  FALSE = no external scanout, or not the frame on screen. */
BOOLEAN ext_scanout_get(UINT32 have_gen, ext_scanout_t *s);
/* cursor copy when its gen differs (FALSE = unchanged); position always updated */
BOOLEAN ext_scanout_get_cursor(UINT32 have_gen, ext_cursor_t *c);
void    ext_scanout_mark_shown(void);
/* The presenter drew the CPU surface although the buffer was there (an overlay): read back at full rate again. */
void    ext_scanout_mark_unshown(void);

#endif
