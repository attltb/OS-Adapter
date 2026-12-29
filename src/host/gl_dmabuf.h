#ifndef HOST_GL_DMABUF_H
#define HOST_GL_DMABUF_H
/*
 * gl_dmabuf.h — import the guest GPU's scanout dma-buf into the presenter's GL context (§v3d · render/ext_scanout.h).
 * Present worker only, with the display's GL context current (EGL: SDL's GLES context or drm_gl's).  Linux; the
 * Windows build has the stand-in (always FALSE).
 */
#include <efi.h>
#include "render/ext_scanout.h"

/* s->fd >= 0: (re)import that buffer (the fd is consumed);  s->fd < 0: keep the current one.
 * TRUE = *tex is a GL texture of the buffer (*tw x *th).  FALSE = no import (the caller draws the CPU surface). */
BOOLEAN gl_dmabuf_bind(const ext_scanout_t *s, unsigned *tex, UINT32 *tw, UINT32 *th);
/* Drop the imported texture (the context is going away, or the scanout went off). */
void    gl_dmabuf_drop(void);

#endif
