/*
 * gl_dmabuf.c — the guest GPU's scanout dma-buf as a GL texture in the presenter's context (§v3d).
 *
 * EGL_EXT_image_dma_buf_import (+ _modifiers) → EGLImage → glEGLImageTargetTexture2DOES.  libEGL is reached through
 * dlopen: the SDL build does not link it, and a box without it simply keeps the read-back path.  The importer reads
 * the buffer the host GPU writes (virglrenderer's render node); ordering is the kernel's implicit sync on the shared
 * buffer — the producer flushes its GL work after each batch (host/virgl.c).
 */
#include "host/gl_dmabuf.h"
#include "tools/serial.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <unistd.h>
#include <string.h>

#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#endif

#define NIMP 4                                     /* a page flip cycles 2–3 buffers: each imported once */

static struct {
    int                                  tried, ok;
    EGLDisplay (*get_display)(void);
    EGLContext (*get_context)(void);
    EGLint     (*get_error)(void);
    PFNEGLCREATEIMAGEKHRPROC             create;
    PFNEGLDESTROYIMAGEKHRPROC            destroy;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC  target;
    EGLDisplay                           dpy;
    EGLContext                           ctx;           /* the context the textures belong to */
    struct imp { UINT32 id, w, h; EGLImageKHR img; GLuint tex; UINT64 used; } imp[NIMP];
    struct imp                          *cur;
    UINT64                               tick;
    UINT32                               fails;
} G;

static BOOLEAN load(void)
{
    if (G.tried) return G.ok;
    G.tried = 1;
    void *h = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { serial_printf("[dmabuf] no libEGL — read-back stays\n"); return FALSE; }
    __eglMustCastToProperFunctionPointerType (*gpa)(const char *) = (__eglMustCastToProperFunctionPointerType (*)(const char *))dlsym(h, "eglGetProcAddress");
    *(void **)&G.get_display = dlsym(h, "eglGetCurrentDisplay");
    *(void **)&G.get_error   = dlsym(h, "eglGetError");
    *(void **)&G.get_context = dlsym(h, "eglGetCurrentContext");
    if (!gpa || !G.get_display || !G.get_error || !G.get_context) { serial_printf("[dmabuf] libEGL without eglGetProcAddress — read-back stays\n"); return FALSE; }
    G.create  = (PFNEGLCREATEIMAGEKHRPROC)gpa("eglCreateImageKHR");
    G.destroy = (PFNEGLDESTROYIMAGEKHRPROC)gpa("eglDestroyImageKHR");
    G.target  = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)gpa("glEGLImageTargetTexture2DOES");
    G.ok = G.create && G.destroy && G.target;
    if (!G.ok) serial_printf("[dmabuf] EGL image entry points missing — read-back stays\n");
    return G.ok;
}

static void imp_drop(struct imp *m)
{
    if (m->img && G.destroy) G.destroy(G.dpy, m->img);
    if (m->tex) glDeleteTextures(1, &m->tex);
    if (G.cur == m) G.cur = NULL;
    memset(m, 0, sizeof *m);
}

void gl_dmabuf_drop(void)
{
    for (UINT32 i = 0; i < NIMP; i++) imp_drop(&G.imp[i]);
}

/* The display's context was made again (drm_gl teardown · SDL re-creation): its textures went with the old one —
 * forget them without touching GL; the images belong to the display and are destroyed. */
static void ctx_check(void)
{
    if (!G.ok) return;
    EGLDisplay d = G.get_display();
    EGLContext c = G.get_context();
    if (d == G.dpy && c == G.ctx) return;
    for (UINT32 i = 0; i < NIMP; i++) if (G.imp[i].img && G.dpy != EGL_NO_DISPLAY) G.destroy(G.dpy, G.imp[i].img);
    memset(G.imp, 0, sizeof G.imp);
    G.cur = NULL; G.dpy = d; G.ctx = c;
}

BOOLEAN gl_dmabuf_bind(const ext_scanout_t *s, unsigned *tex, UINT32 *tw, UINT32 *th)
{
    ctx_check();
    if (s->fd < 0) {
        if (!G.cur) return FALSE;
        *tex = G.cur->tex; *tw = G.cur->w; *th = G.cur->h;
        return TRUE;
    }
    struct imp *m = NULL, *lru = &G.imp[0];
    for (UINT32 i = 0; i < NIMP; i++) {
        if (G.imp[i].tex && G.imp[i].id == s->id) { m = &G.imp[i]; break; }
        if (G.imp[i].used < lru->used) lru = &G.imp[i];
    }
    if (m) {                                        /* imported before: the same buffer */
        close(s->fd);
        m->used = ++G.tick; G.cur = m;
        *tex = m->tex; *tw = m->w; *th = m->h;
        return TRUE;
    }
    G.cur = NULL;
    if (!load()) { close(s->fd); return FALSE; }
    ctx_check();
    if (G.dpy == EGL_NO_DISPLAY || G.ctx == EGL_NO_CONTEXT) {
        if (G.fails++ < 4) serial_printf("[dmabuf] the display context is not EGL — read-back stays\n");
        close(s->fd); return FALSE;
    }
    m = lru;
    imp_drop(m);
    EGLint a[32], n = 0;
    a[n++] = EGL_WIDTH;                     a[n++] = (EGLint)s->bw;
    a[n++] = EGL_HEIGHT;                    a[n++] = (EGLint)s->bh;
    a[n++] = EGL_LINUX_DRM_FOURCC_EXT;      a[n++] = (EGLint)s->fourcc;
    a[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;     a[n++] = s->fd;
    a[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; a[n++] = (EGLint)s->offset;
    a[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;  a[n++] = (EGLint)s->stride;
    if (s->modifier != DRM_FORMAT_MOD_INVALID) {
        a[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; a[n++] = (EGLint)(s->modifier & 0xFFFFFFFFu);
        a[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; a[n++] = (EGLint)(s->modifier >> 32);
    }
    a[n++] = EGL_NONE;
    m->img = G.create(G.dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, (EGLClientBuffer)NULL, a);
    close(s->fd);                                   /* the image holds its own reference */
    if (m->img == EGL_NO_IMAGE_KHR) {
        m->img = NULL;
        if (G.fails++ < 4)
            serial_printf("[dmabuf] ★import failed (egl 0x%x) %ux%u fourcc %x pitch %u mod %lx — read-back stays\n",
                          (UINT64)G.get_error(), (UINT64)s->bw, (UINT64)s->bh, (UINT64)s->fourcc, (UINT64)s->stride, s->modifier);
        return FALSE;
    }
    glGenTextures(1, &m->tex);
    glBindTexture(GL_TEXTURE_2D, m->tex);
    G.target(GL_TEXTURE_2D, (GLeglImageOES)m->img);
    GLenum e = glGetError();
    if (e != GL_NO_ERROR) {
        if (G.fails++ < 4) serial_printf("[dmabuf] ★EGLImage → texture failed (gl 0x%x) — read-back stays\n", (UINT64)e);
        imp_drop(m);
        return FALSE;
    }
    m->id = s->id; m->w = s->bw; m->h = s->bh; m->used = ++G.tick; G.cur = m;
    static UINT32 logged;
    if (logged++ < 6)
        serial_printf("[dmabuf] scanout imported: %ux%u fourcc %x pitch %u mod %lx%a\n", (UINT64)s->bw, (UINT64)s->bh,
                      (UINT64)s->fourcc, (UINT64)s->stride, s->modifier, (UINT64)(UINTN)(s->y_flip ? " · y-flip" : ""));
    *tex = m->tex; *tw = m->w; *th = m->h;
    return TRUE;
}
