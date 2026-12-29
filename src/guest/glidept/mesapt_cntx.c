/*
 * QEMU MESA GL Pass-Through
 *
 *  Copyright (c) 2020
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public
 * License along with this library;
 * if not, see <http://www.gnu.org/licenses/>.
 */

/*
 * mesapt_cntx.c — X2 Mesa GL PT: the context backend on EGL (docs/device/SPEC-GLIDE-PT.md §8).
 *
 * Takes the place of qemu-3dfx's mglcntx_linux.c (GLX on QEMU's SDL window) — written after it and mglcntx_sdlgl.c,
 * whose wgl* emulation (MGLFuncHandler) it keeps.  The differences:
 *   · no window: the guest's default framebuffer is an EGL pbuffer the size of the guest's screen (surfaceless
 *     platform — the same display openglide uses), so `glBindFramebuffer(0)` in the guest is that surface;
 *   · wglSwapBuffers reads the surface out into one of two frames (only when the display has taken the last one —
 *     a pbuffer has one buffer, so the read happens at the swap, before the next frame draws into it); glidept.c
 *     shows the newest in place of the VGA picture while a context is drawing (as the Glide pass-through does);
 *   · no render scaler: the surface is the guest's screen size, so nothing is scaled (mesa_gui_fullscreen = 0);
 *   · the gamma ramp (WGL_3DFX_gamma_control) is applied on read-out;
 *   · §win — a program in the desktop's mode (a window, not full screen) does not replace the VGA: at each swap (and a
 *     front-buffer flush) its client area is read into shared memory and the guest draws it into the window with GDI
 *     (SetDIBitsToDevice) — the guest's own drawing, so overlapping windows · colour depth · capture are the guest's;
 *   · cursor sprite · mouse warp: not drawn (QEMU drew the guest cursor over its window — the VGA picture we
 *     replace has no cursor of its own either; a game draws its own).
 * MGLUpdateGuestBufo = 0: buffer objects are One-copy (SPEC §5).
 * Windows: this same file — its EGL calls go to WGL (host/win/egl_wgl.c: pbuffers · wglCreateContextAttribsARB).
 */
#define _GNU_SOURCE
#include "qmesa/qmesa_osdep.h"
#include "qmesa/mesagl_impl.h"
#include "mesapt_exec.h"
#include "tools/serial.h"
#ifdef _WIN32
#define EGL_NO_PLATFORM_SPECIFIC_TYPES   /* no <windows.h>: its PIXELFORMATDESCRIPTOR is the guest's below */
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#ifdef _WIN32
#include "host/win/egl_wgl.h"     /* the same EGL calls on WGL (DESIGN-WINDOWS-PORT 할 일 12) */
#else
#include "host/egl_card.h"
#endif
#include <math.h>
#include <time.h>

#define DPRINTF(fmt, ...) \
    do { serial_printf("[mesapt] " fmt "\n", ## __VA_ARGS__); } while(0)
#define DPRINTF_COND(cond,fmt, ...) \
    if (cond) { serial_printf("[mesapt] " fmt "\n", ## __VA_ARGS__); }

typedef uint16_t WORD;
typedef uint32_t DWORD;
typedef uint8_t BYTE;
typedef struct tagPIXELFORMATDESCRIPTOR {
  WORD  nSize;
  WORD  nVersion;
  DWORD dwFlags;
  BYTE  iPixelType;
  BYTE  cColorBits;
  BYTE  cRedBits;
  BYTE  cRedShift;
  BYTE  cGreenBits;
  BYTE  cGreenShift;
  BYTE  cBlueBits;
  BYTE  cBlueShift;
  BYTE  cAlphaBits;
  BYTE  cAlphaShift;
  BYTE  cAccumBits;
  BYTE  cAccumRedBits;
  BYTE  cAccumGreenBits;
  BYTE  cAccumBlueBits;
  BYTE  cAccumAlphaBits;
  BYTE  cDepthBits;
  BYTE  cStencilBits;
  BYTE  cAuxBuffers;
  BYTE  iLayerType;
  BYTE  bReserved;
  DWORD dwLayerMask;
  DWORD dwVisibleMask;
  DWORD dwDamageMask;
} PIXELFORMATDESCRIPTOR;

#define WGL_NUMBER_PIXEL_FORMATS_ARB            0x2000
#define WGL_DRAW_TO_WINDOW_ARB                  0x2001
#define WGL_ACCELERATION_ARB                    0x2003
#define WGL_SWAP_METHOD_ARB                     0x2007
#define WGL_SUPPORT_OPENGL_ARB                  0x2010
#define WGL_DOUBLE_BUFFER_ARB                   0x2011
#define WGL_PIXEL_TYPE_ARB                      0x2013
#define WGL_COLOR_BITS_ARB                      0x2014
#define WGL_RED_BITS_ARB                        0x2015
#define WGL_RED_SHIFT_ARB                       0x2016
#define WGL_GREEN_BITS_ARB                      0x2017
#define WGL_GREEN_SHIFT_ARB                     0x2018
#define WGL_BLUE_BITS_ARB                       0x2019
#define WGL_BLUE_SHIFT_ARB                      0x201A
#define WGL_ALPHA_BITS_ARB                      0x201B
#define WGL_ALPHA_SHIFT_ARB                     0x201C
#define WGL_DEPTH_BITS_ARB                      0x2022
#define WGL_STENCIL_BITS_ARB                    0x2023
#define WGL_AUX_BUFFERS_ARB                     0x2024
#define WGL_FULL_ACCELERATION_ARB               0x2027
#define WGL_SWAP_EXCHANGE_ARB                   0x2028
#define WGL_TYPE_RGBA_ARB                       0x202B
#define WGL_SAMPLE_BUFFERS_ARB                  0x2041
#define WGL_SAMPLES_ARB                         0x2042
#define WGL_CONTEXT_MAJOR_VERSION_ARB           0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB           0x2092
#define WGL_CONTEXT_FLAGS_ARB                   0x2094
#define WGL_CONTEXT_PROFILE_MASK_ARB            0x9126
#define WGL_TEXTURE_FORMAT_ARB                  0x2072
#define WGL_TEXTURE_TARGET_ARB                  0x2073
#define WGL_TEXTURE_RGB_ARB                     0x2075
#define WGL_TEXTURE_RGBA_ARB                    0x2076
#define WGL_TEXTURE_2D_ARB                      0x207A
#define WGL_MIPMAP_LEVEL_ARB                    0x207B
#define WGL_TEXTURE_RECTANGLE_NV                0x20A2
#define WGL_DRAW_TO_PBUFFER_ARB                 0x202D
#define WGL_PBUFFER_WIDTH_ARB                   0x2034
#define WGL_PBUFFER_HEIGHT_ARB                  0x2035

typedef struct { int width, height, target, format, level; } HPBUFFERARB;

static const PIXELFORMATDESCRIPTOR pfd = {
    .nSize = sizeof(PIXELFORMATDESCRIPTOR),
    .nVersion = 1,
    .dwFlags = 0x225,
    .cColorBits = 32,
    .cRedBits = 8, .cGreenBits = 8, .cBlueBits = 8, .cAlphaBits = 8,
    .cRedShift = 16, .cGreenShift = 8, .cBlueShift = 0, .cAlphaShift = 24,
    .cDepthBits = 24,
    .cStencilBits = 8,
    .cAuxBuffers = 0,
};
static const int iAttribs[] = {
    WGL_NUMBER_PIXEL_FORMATS_ARB, 1,
    WGL_DRAW_TO_WINDOW_ARB, 1,
    WGL_ACCELERATION_ARB, WGL_FULL_ACCELERATION_ARB,
    WGL_SWAP_METHOD_ARB, WGL_SWAP_EXCHANGE_ARB,
    WGL_SUPPORT_OPENGL_ARB, 1,
    WGL_DOUBLE_BUFFER_ARB, 1,
    WGL_PIXEL_TYPE_ARB, WGL_TYPE_RGBA_ARB,
    WGL_COLOR_BITS_ARB, 32,
    WGL_RED_BITS_ARB, 8,
    WGL_RED_SHIFT_ARB, 16,
    WGL_GREEN_BITS_ARB, 8,
    WGL_GREEN_SHIFT_ARB, 8,
    WGL_BLUE_BITS_ARB, 8,
    WGL_BLUE_SHIFT_ARB, 0,
    WGL_ALPHA_BITS_ARB, 8,
    WGL_ALPHA_SHIFT_ARB, 24,
    WGL_DEPTH_BITS_ARB, 24,
    WGL_STENCIL_BITS_ARB, 8,
    WGL_AUX_BUFFERS_ARB, 0,
    WGL_SAMPLE_BUFFERS_ARB, 0,
    WGL_SAMPLES_ARB, 0,
    0,0
};

static const mesapt_cntx_ops_t *ops;
void mesapt_cntx_set_ops(const mesapt_cntx_ops_t *o) { ops = o; }

static EGLDisplay dpy = EGL_NO_DISPLAY;
static EGLConfig  cfg;
static EGLSurface surf = EGL_NO_SURFACE;       /* the guest's default framebuffer */
static int        surf_w, surf_h;
static EGLContext ctx[MAX_LVLCNTX];
static EGLint     cattr[16] = { EGL_NONE };    /* wglCreateContextAttribsARB → the next contexts */
static HPBUFFERARB hPbuffer[MAX_PBUFFER];
static EGLSurface PBDC[MAX_PBUFFER];
static EGLContext PBRC[MAX_PBUFFER];
static int cAlphaBits = 8, cDepthBits = 24, cStencilBits = 8, cAuxBuffers, cSampleBuf[2];
static int swapped_ever;                       /* OSA: the level-0 context has swapped (MGLFlushFront) */
static int cur_level = -1;                     /* ctx[cur_level] is current on surf · -1 none / a pbuffer */
static unsigned short gamma_lut[3][256];
static int gamma_on;

int glwnd_ready(void) { return 1; }            /* no window to wait for */
int MGLExtIsAvail(const char *xstr, const char *str) { return find_xstr(xstr, str); }
int MGLUpdateGuestBufo(mapbufo_t *bufo, const int add) { (void)bufo; (void)add; return 0; }
/* mesagl_blit.c: v = { guest w, guest h, window w, window h } — ours are the same, so nothing scales */
int mesa_gui_fullscreen(int *v)
{
    if (v) { v[0] = surf_w; v[1] = surf_h; v[2] = surf_w; v[3] = surf_h; }
    return 0;
}

void SetMesaFuncPtr(void *p) { (void)p; }
void *MesaGLGetProc(const char *proc) { return (void *)eglGetProcAddress(proc); }

static EGLDisplay open_display(void)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay d = EGL_NO_DISPLAY;
#ifndef _WIN32
    char node[64];
    if ((d = egl_card_display(node, sizeof node)) != EGL_NO_DISPLAY) {       /* §pt-gpu */
        DPRINTF("§pt-gpu: drawing on %s", node);
        return d;
    }
#endif
    if (gpd)
        d = gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (d == EGL_NO_DISPLAY)
        d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    return d;
}

static int egl_up(void)
{
    if (dpy != EGL_NO_DISPLAY) return 1;
    EGLint major, minor, n = 0;
    EGLDisplay d = open_display();
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, &major, &minor) || !eglBindAPI(EGL_OPENGL_API)) {
        DPRINTF("*!ERR* no EGL display with desktop OpenGL (0x%x)", eglGetError());
        return 0;
    }
    const EGLint want[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE };
    if (!eglChooseConfig(d, want, &cfg, 1, &n) || n < 1) {
        DPRINTF("*!ERR* no RGBA8 · D24S8 pbuffer config (0x%x)", eglGetError());
        return 0;
    }
    eglGetConfigAttrib(d, cfg, EGL_ALPHA_SIZE, &cAlphaBits);
    eglGetConfigAttrib(d, cfg, EGL_DEPTH_SIZE, &cDepthBits);
    eglGetConfigAttrib(d, cfg, EGL_STENCIL_SIZE, &cStencilBits);
    eglGetConfigAttrib(d, cfg, EGL_SAMPLE_BUFFERS, &cSampleBuf[0]);
    eglGetConfigAttrib(d, cfg, EGL_SAMPLES, &cSampleBuf[1]);
    dpy = d;
    DPRINTF("EGL %d.%d · %s", major, minor, eglQueryString(d, EGL_VENDOR));
    return 1;
}

/* the guest's screen, from glidept.c — clamped to what a frame holds */
static void screen_size(int *w, int *h)
{
    *w = 640; *h = 480;
    if (ops && ops->screen) ops->screen(w, h);
    if (*w < 64 || *h < 64) { *w = 640; *h = 480; }
}

static void make_current_level(int n)
{
    eglMakeCurrent(dpy, surf, surf, ctx[n]);
    cur_level = n;
}

/* the default framebuffer follows the guest's screen: a mode change between frames gives a new surface */
static void surface_fit(void)
{
    int w, h;
    screen_size(&w, &h);
    if (surf != EGL_NO_SURFACE && w == surf_w && h == surf_h) return;
    EGLContext cur = eglGetCurrentContext();
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
    const EGLint pa[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE };
    surf = eglCreatePbufferSurface(dpy, cfg, pa);
    if (surf == EGL_NO_SURFACE) {
        DPRINTF("*!ERR* pbuffer %dx%d (0x%x)", w, h, eglGetError());
        surf_w = surf_h = 0;
        return;
    }
    surf_w = w; surf_h = h;
    DPRINTF("default framebuffer %dx%d", w, h);
    if (cur != EGL_NO_CONTEXT && cur_level >= 0) make_current_level(cur_level);
}

static EGLContext create_context(EGLContext share)
{
    EGLint a[20], k = 0;
    int has_profile = 0;
    for (int i = 0; cattr[i] != EGL_NONE && k < 16; i += 2) {
        a[k++] = cattr[i]; a[k++] = cattr[i + 1];
        if (cattr[i] == EGL_CONTEXT_OPENGL_PROFILE_MASK) has_profile = 1;
    }
    if (!has_profile) { a[k++] = EGL_CONTEXT_OPENGL_PROFILE_MASK; a[k++] = EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT; }
    a[k] = EGL_NONE;
    EGLContext c = eglCreateContext(dpy, cfg, share, a);
    if (c == EGL_NO_CONTEXT)
        DPRINTF("*!ERR* eglCreateContext (0x%x)", eglGetError());
    return c;
}

static void destroy_context(int n)
{
    if (ctx[n] == EGL_NO_CONTEXT) return;
    if (eglGetCurrentContext() == ctx[n]) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        cur_level = -1;
    }
    eglDestroyContext(dpy, ctx[n]);
    ctx[n] = EGL_NO_CONTEXT;
}

static void TmpContextPurge(void)
{
    int n;
    for (n = MAX_LVLCNTX; ((n > 1) && !ctx[--n]););
    if ((n == 1) && ctx[--n]) {
        destroy_context(n);
        DPRINTF("MESAGL curr %d purge %d", n, 1);
    }
}


void MGLDeleteContext(int level)
{
    int n = (level)? ((level % MAX_LVLCNTX)? (level % MAX_LVLCNTX):1):level;
    if (n)
        destroy_context(n);
    else {
        for (int i = MAX_LVLCNTX; i > 1;)
            destroy_context(--i);
        MesaBlitFree();
        /* §pt-hold — not «the VGA now» (qemu-3dfx: MGLActivateHandler(0, 0)).  An application that drops its context
         * and makes the next one (3DMark2000 between D3D devices) is still on screen; on the real thing the screen
         * keeps the last picture it drew (the primary surface is VRAM).  Ours keeps the last frame instead of the VGA,
         * whose memory the guest never drew (every picture went to GL) — that showed as ~1.5 s of garbage
         * (SPEC-GLIDE-PT §8).  Held only for a program that switched the display mode (§pt-hold below). */
        MGLActivateHandler(0, 2);
    }
}

static int base_known;                          /* §pt-hold — a DLL is loaded and base_mode is its desktop mode */
void MGLWndRelease(void)
{
    if (dpy == EGL_NO_DISPLAY) return;
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    cur_level = -1;
    for (int i = 0; i < MAX_LVLCNTX; i++) destroy_context(i);
    if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
    surf = EGL_NO_SURFACE; surf_w = surf_h = 0;
    CompareAttribArray(NULL);
    cattr[0] = EGL_NONE;
    gamma_on = 0;
    deactivateCancel(); base_known = 0;
    if (ops && ops->shown) ops->shown(0);
    /* the display stays initialised: eglTerminate would pull it from under openglide (the same default display) */
}

int MGLCreateContext(uint32_t gDC)
{
    int i, ret;
    i = gDC & (MAX_PBUFFER - 1);
    if (gDC == ((MESAGL_HPBDC & 0xFFFFFFF0U) | i)) {
        ret = 0;
    }
    else {
        for (i = MAX_LVLCNTX; i > 1;)
            destroy_context(--i);
        swapped_ever = 0;                       /* OSA: front-buffer presentation until the first swap */
        if (!ctx[0] && egl_up())
            ctx[0] = create_context(EGL_NO_CONTEXT);
        ret = (ctx[0])? 0:1;
    }
    return ret;
}

int MGLMakeCurrent(uint32_t cntxRC, int level)
{
    int n = (level)? ((level % MAX_LVLCNTX)? (level % MAX_LVLCNTX):1):level;
    uint32_t i = cntxRC & (MAX_PBUFFER - 1);
    if (cntxRC == (MESAGL_MAGIC - n)) {
        surface_fit();
        make_current_level(n);
        InitMesaGLExt();
        wrContextSRGB(ContextUseSRGB());
        if (!n)
            MGLActivateHandler(1, 0);
    }
    if (cntxRC == (((MESAGL_MAGIC & 0xFFFFFFFU) << 4) | i)) {
        eglMakeCurrent(dpy, PBDC[i], PBDC[i], PBRC[i]);
        cur_level = -1;
    }
    return 0;
}

/* ---- the picture ---------------------------------------------------------------------------------------------- */
#define FR_W 1600
#define FR_H 1200
static uint32_t *frame[2];
static int fw[2], fh[2];
static volatile int newest = -1;
static volatile int want = 1;                  /* the display took the newest — read at the next swap */

static void read_out_buf(GLenum buf);
uint64_t mesapt_read_ns, mesapt_out_ns;       /* MESAPT_TRACE (glidept.c): glReadPixels · the whole read-out since the last swap */
static uint64_t tr_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void read_out(void) { read_out_buf(GL_BACK); }

/* §win — the window's client area (the bottom-left w × h of the surface: the program's viewport) into the guest's
 * frame, as a bottom-up DIB.  0 = nothing read (no client size · no room). */
static int read_window(GLenum buf)
{
    int cw = 0, ch = 0;
    size_t cap = 0;
    uint8_t *dst = (ops && ops->wframe) ? ops->wframe(&cap) : NULL;
    if (ops && ops->client) ops->client(&cw, &ch);
    if (!dst || cw <= 0 || ch <= 0) return 0;
    if (cw > surf_w) cw = surf_w;
    if (ch > surf_h) ch = surf_h;
    if ((size_t)cw * ch * 4 > cap) return 0;
    MESA_PFN(PFNGLGETINTEGERVPROC, glGetIntegerv);
    MESA_PFN(PFNGLPIXELSTOREIPROC, glPixelStorei);
    PFNGLBINDFRAMEBUFFERPROC p_glBindFramebuffer = (PFNGLBINDFRAMEBUFFERPROC)GLFEnumFuncPtr(FEnum_glBindFramebuffer);
    PFNGLBINDBUFFERPROC p_glBindBuffer = (PFNGLBINDBUFFERPROC)GLFEnumFuncPtr(FEnum_glBindBuffer);
    PFNGLREADBUFFERPROC p_glReadBuffer = (PFNGLREADBUFFERPROC)GLFEnumFuncPtr(FEnum_glReadBuffer);
    PFNGLREADPIXELSPROC p_glReadPixels = (PFNGLREADPIXELSPROC)GLFEnumFuncPtr(FEnum_glReadPixels);
    if (!p_glReadPixels || !p_glBindFramebuffer || !p_glReadBuffer) return 0;
    static const GLenum pk[] = { GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_PIXELS, GL_PACK_SKIP_ROWS,
                                 GL_PACK_SWAP_BYTES, GL_PACK_LSB_FIRST, GL_PACK_IMAGE_HEIGHT, GL_PACK_SKIP_IMAGES };
    GLint save_pk[8], rfb = 0, pbo = 0, rbuf = GL_BACK;
    for (int i = 0; i < 8; i++) PFN_CALL(glGetIntegerv(pk[i], &save_pk[i]));
    PFN_CALL(glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb));
    PFN_CALL(glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pbo));
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    PFN_CALL(glGetIntegerv(GL_READ_BUFFER, &rbuf));
    p_glReadBuffer(buf);
    if (pbo && p_glBindBuffer) p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (int i = 0; i < 8; i++) PFN_CALL(glPixelStorei(pk[i], i == 0 ? 4 : 0));
    const uint64_t r0 = tr_ns();
    p_glReadPixels(0, 0, cw, ch, GL_BGRA, GL_UNSIGNED_BYTE, dst);    /* bottom row first — the DIB's order */
    mesapt_read_ns += tr_ns() - r0;
    for (int i = 0; i < 8; i++) PFN_CALL(glPixelStorei(pk[i], save_pk[i]));
    if (pbo && p_glBindBuffer) p_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    p_glReadBuffer(rbuf);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    if (gamma_on) {
        uint32_t *f = (uint32_t *)dst;
        for (size_t i = 0; i < (size_t)cw * ch; i++) {
            uint32_t p = f[i];
            f[i] = ((uint32_t)(gamma_lut[0][(p >> 16) & 0xFF] >> 8) << 16) |
                   ((uint32_t)(gamma_lut[1][(p >> 8) & 0xFF] >> 8) << 8) | (gamma_lut[2][p & 0xFF] >> 8);
        }
    }
    if (ops->wframe_ready) ops->wframe_ready(cw, ch);
    return 1;
}
static void read_out_buf(GLenum buf)
{
    MESA_PFN(PFNGLGETINTEGERVPROC, glGetIntegerv);
    MESA_PFN(PFNGLPIXELSTOREIPROC, glPixelStorei);
    PFNGLBINDFRAMEBUFFERPROC p_glBindFramebuffer = (PFNGLBINDFRAMEBUFFERPROC)GLFEnumFuncPtr(FEnum_glBindFramebuffer);
    PFNGLBINDBUFFERPROC p_glBindBuffer = (PFNGLBINDBUFFERPROC)GLFEnumFuncPtr(FEnum_glBindBuffer);
    PFNGLREADBUFFERPROC p_glReadBuffer = (PFNGLREADBUFFERPROC)GLFEnumFuncPtr(FEnum_glReadBuffer);
    PFNGLREADPIXELSPROC p_glReadPixels = (PFNGLREADPIXELSPROC)GLFEnumFuncPtr(FEnum_glReadPixels);
    if (!frame[0] || !surf_w || !p_glReadPixels || !p_glBindFramebuffer || !p_glReadBuffer) return;
    int w = surf_w > FR_W ? FR_W : surf_w, h = surf_h > FR_H ? FR_H : surf_h;
    int k = newest == 0 ? 1 : 0;
    /* the guest's state the read touches: read framebuffer · its read buffer · pack buffer · pack parameters */
    static const GLenum pk[] = { GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_PIXELS, GL_PACK_SKIP_ROWS,
                                 GL_PACK_SWAP_BYTES, GL_PACK_LSB_FIRST, GL_PACK_IMAGE_HEIGHT, GL_PACK_SKIP_IMAGES };
    GLint save_pk[8], rfb = 0, pbo = 0, rbuf = GL_BACK;
    for (int i = 0; i < 8; i++) PFN_CALL(glGetIntegerv(pk[i], &save_pk[i]));
    PFN_CALL(glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb));
    PFN_CALL(glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pbo));
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    PFN_CALL(glGetIntegerv(GL_READ_BUFFER, &rbuf));
    p_glReadBuffer(buf);
    if (pbo && p_glBindBuffer) p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (int i = 0; i < 8; i++) PFN_CALL(glPixelStorei(pk[i], i == 0 ? 4 : 0));
    PFN_CALL(glPixelStorei(GL_PACK_ROW_LENGTH, FR_W));
    const uint64_t r0 = tr_ns();
    p_glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, frame[k]);
    mesapt_read_ns += tr_ns() - r0;
    for (int i = 0; i < 8; i++) PFN_CALL(glPixelStorei(pk[i], save_pk[i]));
    if (pbo && p_glBindBuffer) p_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    p_glReadBuffer(rbuf);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    /* bottom row first → top first · the gamma ramp */
    uint32_t *f = frame[k];
    for (int y = 0; y < h / 2; y++) {
        uint32_t *a = f + (size_t)y * FR_W, *b = f + (size_t)(h - 1 - y) * FR_W;
        for (int x = 0; x < w; x++) { uint32_t t = a[x]; a[x] = b[x]; b[x] = t; }
    }
    if (gamma_on)
        for (int y = 0; y < h; y++) {
            uint32_t *r = f + (size_t)y * FR_W;
            for (int x = 0; x < w; x++) {
                uint32_t p = r[x];
                r[x] = ((uint32_t)(gamma_lut[0][(p >> 16) & 0xFF] >> 8) << 16) |
                       ((uint32_t)(gamma_lut[1][(p >> 8) & 0xFF] >> 8) << 8) | (gamma_lut[2][p & 0xFF] >> 8);
            }
        }
    fw[k] = w; fh[k] = h;
    mesapt_out_ns += tr_ns() - r0;
    __atomic_store_n(&newest, k, __ATOMIC_RELEASE);
}

int mesapt_cntx_read_front(uint32_t *dst, int pitch_px, int maxw, int maxh, int *w, int *h)
{
    int k = __atomic_load_n(&newest, __ATOMIC_ACQUIRE);
    if (k < 0) return 0;
    int cw = fw[k] < maxw ? fw[k] : maxw, ch = fh[k] < maxh ? fh[k] : maxh;
    for (int y = 0; y < ch; y++) {
        const uint32_t *s = frame[k] + (size_t)y * FR_W;
        uint32_t *d = dst + (size_t)y * pitch_px;
        for (int x = 0; x < cw; x++) d[x] = s[x] | 0xFF000000u;
    }
    *w = cw; *h = ch;
    __atomic_store_n(&want, 1, __ATOMIC_RELEASE);
    return 1;
}

static int windowed(void);
static void under_copy(GLenum buf);
/* §win-min — the guest says the program's window is minimized (a width with no height · osa_mesa.h M_CLIENT_MIN).  A
 * program that keeps swapping then (Quake 2) has nothing on the real thing's screen; ours put its picture over the desktop. */
static int minimized(void)
{
    int w = 0, h = 0;
    if (ops && ops->client) ops->client(&w, &h);
    return w > 0 && h == 0;
}
static void swap_unseen(void)
{
    if (ops->shown) ops->shown(0);
    __atomic_store_n(&want, 1, __ATOMIC_RELEASE);       /* restored: the first swap is read, not the frame from before */
    if (ops->swapped) ops->swapped();
    surface_fit();
}
int MGLSwapBuffers(void)
{
    swapped_ever = 1;
    MGLActivateHandler(1, 0);
    MesaBlitScale();
    if (minimized()) { swap_unseen(); return 1; }
    if (cur_level == 0 && windowed()) {         /* §win — into the window, by the guest */
        if (ops && ops->shown) ops->shown(0);
        read_window(GL_BACK);
        if (ops && ops->swapped) ops->swapped();
        surface_fit();
        return 1;
    }
    if (ops && ops->shown) ops->shown(1);       /* §win — full screen (again): over the VGA */
    if (cur_level == 0) under_copy(GL_BACK);
    if (!frame[0]) {
        frame[0] = malloc((size_t)FR_W * FR_H * 4);
        frame[1] = malloc((size_t)FR_W * FR_H * 4);
        if (!frame[0] || !frame[1]) { free(frame[0]); free(frame[1]); frame[0] = frame[1] = NULL; }
    }
    if (cur_level == 0 && (__atomic_load_n(&newest, __ATOMIC_ACQUIRE) < 0 || __atomic_exchange_n(&want, 0, __ATOMIC_ACQ_REL)))
        read_out();
    if (ops && ops->swapped) ops->swapped();
    surface_fit();                              /* a mode change shows from the next frame on */
    return 1;
}

/* OSA — a program that draws to the FRONT buffer and never swaps (wined3d's DirectDraw primary · old GL demos):
 * on the real thing (and on qemu-3dfx's GLX window) the front buffer is on screen.  Ours is a pbuffer read on swap, so
 * glFlush · glFinish on the default framebuffer present instead — until the context's first swap (double-buffered
 * programs flush mid-frame).  Same pacing as a swap: read only when the display took the previous frame. */
int MGLFlushFront(void)
{
    if (swapped_ever || cur_level != 0) return 0;
    MESA_PFN(PFNGLGETINTEGERVPROC, glGetIntegerv);
    GLint dfb = 0, db = GL_BACK;
    PFN_CALL(glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dfb));
    if (dfb) return 0;
    PFN_CALL(glGetIntegerv(GL_DRAW_BUFFER, &db));
    MGLActivateHandler(1, 0);
    if (minimized()) { swap_unseen(); return 1; }
    if (windowed()) {                           /* §win */
        if (ops && ops->shown) ops->shown(0);
        read_window((GLenum)db);
        if (ops && ops->swapped) ops->swapped();
        surface_fit();
        return 1;
    }
    if (ops && ops->shown) ops->shown(1);
    under_copy((GLenum)db);
    if (!frame[0]) {
        frame[0] = malloc((size_t)FR_W * FR_H * 4);
        frame[1] = malloc((size_t)FR_W * FR_H * 4);
        if (!frame[0] || !frame[1]) { free(frame[0]); free(frame[1]); frame[0] = frame[1] = NULL; }
    }
    if (__atomic_load_n(&newest, __ATOMIC_ACQUIRE) < 0 || __atomic_exchange_n(&want, 0, __ATOMIC_ACQ_REL))
        read_out_buf((GLenum)db);
    if (ops && ops->swapped) ops->swapped();
    surface_fit();
    return 1;
}

static int MGLPresetPixelFormat(void)
{
    ImplMesaGLReset();
    if (!egl_up()) return 0;
    DPRINTF("pixel format ABGR%d888 D%dS%d nSamples %d %d", cAlphaBits, cDepthBits, cStencilBits, cSampleBuf[0], cSampleBuf[1]);
    return 1;
}

int MGLChoosePixelFormat(void)
{
    DPRINTF("ChoosePixelFormat()");
    if (dpy == EGL_NO_DISPLAY)
        return MGLPresetPixelFormat();
    return 1;
}

int MGLSetPixelFormat(int fmt, const void *p)
{
    (void)fmt; (void)p;
    int ret = (dpy == EGL_NO_DISPLAY)? MGLPresetPixelFormat():1;
    if (ret) surface_fit();
    TmpContextPurge();
    DPRINTF("SetPixelFormat() ret %d", ret);
    return ret;
}

int MGLDescribePixelFormat(int fmt, unsigned int sz, void *p)
{
    (void)fmt; (void)sz;
    if (dpy == EGL_NO_DISPLAY)
        MGLPresetPixelFormat();
    memcpy(p, &pfd, sizeof(PIXELFORMATDESCRIPTOR));
    ((PIXELFORMATDESCRIPTOR *)p)->cDepthBits = cDepthBits;
    ((PIXELFORMATDESCRIPTOR *)p)->cStencilBits = cStencilBits;
    ((PIXELFORMATDESCRIPTOR *)p)->cAuxBuffers = cAuxBuffers;
    return 1;
}

int NumPbuffer(void)
{
    int i, c;
    for (i = 0, c = 0; i < MAX_PBUFFER;)
        if (hPbuffer[i++].width) c++;
    return c;
}

int DrawableContext(void) { return ctx[0] && ctx[0] == eglGetCurrentContext(); }

static int PbufferGLBinding(const int target)
{
    switch (target) {
        case WGL_TEXTURE_2D_ARB:        return GL_TEXTURE_BINDING_2D;
        case WGL_TEXTURE_RECTANGLE_NV:  return GL_TEXTURE_BINDING_RECTANGLE;
        default:                        return 0;
    }
}
static int PbufferGLAttrib(const int attr)
{
    switch (attr) {
        case WGL_TEXTURE_2D_ARB:        return GL_TEXTURE_2D;
        case WGL_TEXTURE_RECTANGLE_NV:  return GL_TEXTURE_RECTANGLE;
        case WGL_TEXTURE_RGB_ARB:       return GL_RGB;
        case WGL_TEXTURE_RGBA_ARB:      return GL_RGBA;
        default:                        return 0;
    }
}
static int LookupAttribArray(const int *attrib, const int attr)
{
    int ret = 0;
    for (int i = 0; attrib[i]; i+=2) {
        if (attrib[i] == attr) {
            switch (attr) {
                case WGL_DEPTH_BITS_ARB:     ret = cDepthBits; break;
                case WGL_STENCIL_BITS_ARB:   ret = cStencilBits; break;
                case WGL_AUX_BUFFERS_ARB:    ret = cAuxBuffers; break;
                case WGL_SAMPLE_BUFFERS_ARB: ret = cSampleBuf[0]; break;
                case WGL_SAMPLES_ARB:        ret = cSampleBuf[1]; break;
                default:                     ret = attrib[i+1]; break;
            }
            break;
        }
    }
    return ret;
}

/* WGL_ARB_create_context attributes → EGL's (the profile bits are the same) */
static void context_attribs(const int *wa)
{
    int k = 0, major = LookupAttribArray(wa, WGL_CONTEXT_MAJOR_VERSION_ARB),
        minor = LookupAttribArray(wa, WGL_CONTEXT_MINOR_VERSION_ARB),
        pfmsk = LookupAttribArray(wa, WGL_CONTEXT_PROFILE_MASK_ARB),
        flags = LookupAttribArray(wa, WGL_CONTEXT_FLAGS_ARB);
    if (major) {
        cattr[k++] = EGL_CONTEXT_MAJOR_VERSION; cattr[k++] = major;
        cattr[k++] = EGL_CONTEXT_MINOR_VERSION; cattr[k++] = minor;
    }
    if (pfmsk) { cattr[k++] = EGL_CONTEXT_OPENGL_PROFILE_MASK; cattr[k++] = pfmsk; }
    if (flags & 1) { cattr[k++] = EGL_CONTEXT_OPENGL_DEBUG; cattr[k++] = EGL_TRUE; }
    if (flags & 2) { cattr[k++] = EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE; cattr[k++] = EGL_TRUE; }
    cattr[k] = EGL_NONE;
}

void MGLFuncHandler(const char *name)
{
    char fname[64];
    uint32_t *argsp = (uint32_t *)(name + ALIGNED((strnlen(name, sizeof(fname))+1)));
    strncpy(fname, name, sizeof(fname)-1);
    fname[sizeof(fname)-1] = 0;

#define FUNCP_HANDLER(a) \
    if (!memcmp(fname, a, sizeof(a)))

    FUNCP_HANDLER("wglShareLists") {
        uint32_t i, ret = 0;
        i = argsp[1] & (MAX_PBUFFER - 1);
        if ((argsp[0] == MESAGL_MAGIC) && (argsp[1] == ((MESAGL_MAGIC & 0xFFFFFFFU) << 4 | i)))
            ret = 1;
        else {
            DPRINTF("  *WARN* ShareLists called with unknown contexts, %x %x", argsp[0], argsp[1]);
        }
        argsp[0] = ret;
        return;
    }
    FUNCP_HANDLER("wglUseFontBitmapsA") {
        fgFontGenList(argsp[1], argsp[2], argsp[3]);
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglSwapIntervalEXT") {          /* a pbuffer has no swap to pace: the guest paces itself */
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglGetSwapIntervalEXT") {
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglGetExtensionsStringARB") {
        const char wglext[] = "WGL_3DFX_gamma_control "
            "WGL_ARB_create_context "
            "WGL_ARB_create_context_profile "
            "WGL_ARB_extensions_string "
            "WGL_ARB_multisample "
            "WGL_ARB_pixel_format "
            "WGL_ARB_pbuffer WGL_ARB_render_texture WGL_NV_render_texture_rectangle "
            "WGL_EXT_extensions_string "
            "WGL_EXT_swap_control "
            ;
        memcpy((char *)name, wglext, sizeof(wglext));
        *((char *)name + sizeof(wglext) - 2) = '\0';
        return;
    }
    FUNCP_HANDLER("wglCreateContextAttribsARB") {
        uint32_t i, ret;
        if (!egl_up()) { argsp[0] = 0; return; }
        for (i = 0; ((i < MAX_LVLCNTX) && ctx[i]); i++);
        argsp[1] = (argsp[0])? i:0;
        if (argsp[1] == 0) {
            if (CompareAttribArray((const int *)&argsp[2])) {
                for (i = MAX_LVLCNTX; i > 0;)
                    destroy_context(--i);
                MGLActivateHandler(0, 0);
                context_attribs((const int *)&argsp[2]);
                ctx[0] = create_context(EGL_NO_CONTEXT);
            }
            ret = (ctx[0])? 1:0;
        }
        else {
            if (i == MAX_LVLCNTX) {
                destroy_context(1);
                for (i = 1; i < (MAX_LVLCNTX - 1); i++)
                    ctx[i] = ctx[i + 1];
                ctx[i] = EGL_NO_CONTEXT;
                argsp[1] = i;
            }
            context_attribs((const int *)&argsp[2]);
            ctx[i] = create_context(ctx[i-1]);
            ret = (ctx[i])? 1:0;
        }
        argsp[0] = ret;
        return;
    }
    FUNCP_HANDLER("wglGetPixelFormatAttribfvARB") {
        const int *ia = (const int *)&argsp[4], n = argsp[2];
        float pf[64];
        for (int i = 0; i < n && i < 64; i++)
            pf[i] = (float)LookupAttribArray(iAttribs, ia[i]);
        memcpy(&argsp[2], pf, (n < 64 ? n : 64)*sizeof(float));
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglGetPixelFormatAttribivARB") {
        const int *ia = (const int *)&argsp[4], n = argsp[2];
        int pi[64];
        for (int i = 0; i < n && i < 64; i++)
            pi[i] = LookupAttribArray(iAttribs, ia[i]);
        memcpy(&argsp[2], pi, (n < 64 ? n : 64)*sizeof(int));
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglChoosePixelFormatARB") {
        const int *ia = (const int *)argsp;
        if (LookupAttribArray(ia, WGL_DRAW_TO_PBUFFER_ARB)) {
            argsp[1] = 0x02;
        }
        else {
            DPRINTF("%-32s", "wglChoosePixelFormatARB()");
            argsp[1] = MGLChoosePixelFormat();
        }
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglBindTexImageARB") {
        uint32_t x = argsp[0] & (MAX_PBUFFER - 1);
        MESA_PFN(PFNGLGETINTEGERVPROC, glGetIntegerv);
        MESA_PFN(PFNGLBINDTEXTUREPROC, glBindTexture);
        MESA_PFN(PFNGLCOPYTEXIMAGE2DPROC, glCopyTexImage2D);
        if (PBRC[x] && PbufferGLBinding(hPbuffer[x].target) && PbufferGLAttrib(hPbuffer[x].format)) {
            GLint bound = 0;
            EGLContext pc = eglGetCurrentContext();
            EGLSurface pd = eglGetCurrentSurface(EGL_DRAW), pr = eglGetCurrentSurface(EGL_READ);
            PFN_CALL(glGetIntegerv(PbufferGLBinding(hPbuffer[x].target), &bound));
            eglMakeCurrent(dpy, PBDC[x], PBDC[x], PBRC[x]);
            PFN_CALL(glBindTexture(PbufferGLAttrib(hPbuffer[x].target), bound));
            PFN_CALL(glCopyTexImage2D(PbufferGLAttrib(hPbuffer[x].target), hPbuffer[x].level,
                PbufferGLAttrib(hPbuffer[x].format), 0, 0, hPbuffer[x].width, hPbuffer[x].height, 0));
            eglMakeCurrent(dpy, pd, pr, pc);
        }
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglReleaseTexImageARB") {
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglCreatePbufferARB") {
        uint32_t i;
        for (i = 0; ((i < MAX_PBUFFER) && hPbuffer[i].width); i++);
        if (MAX_PBUFFER == i || !egl_up()) {
            DPRINTF("MAX_PBUFFER reached %-24u", i);
            argsp[0] = 0;
            return;
        }
        hPbuffer[i].width = argsp[1];
        hPbuffer[i].height = argsp[2];
        const int *pattr = (const int *)&argsp[4];
        hPbuffer[i].target = LookupAttribArray(pattr, WGL_TEXTURE_TARGET_ARB);
        hPbuffer[i].format = LookupAttribArray(pattr, WGL_TEXTURE_FORMAT_ARB);
        hPbuffer[i].level = LookupAttribArray(pattr, WGL_MIPMAP_LEVEL_ARB);
        const EGLint pa[] = { EGL_WIDTH, hPbuffer[i].width, EGL_HEIGHT, hPbuffer[i].height, EGL_NONE };
        PBDC[i] = eglCreatePbufferSurface(dpy, cfg, pa);
        PBRC[i] = (PBDC[i] != EGL_NO_SURFACE)? create_context(ctx[0]):EGL_NO_CONTEXT;
        argsp[0] = (PBDC[i] != EGL_NO_SURFACE && PBRC[i] != EGL_NO_CONTEXT)? 1:0;
        argsp[1] = i;
        return;
    }
    FUNCP_HANDLER("wglDestroyPbufferARB") {
        uint32_t i = argsp[0] & (MAX_PBUFFER - 1);
        if (PBRC[i]) {
            if (eglGetCurrentContext() == PBRC[i]) eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(dpy, PBRC[i]);
        }
        if (PBDC[i]) eglDestroySurface(dpy, PBDC[i]);
        PBRC[i] = EGL_NO_CONTEXT; PBDC[i] = EGL_NO_SURFACE;
        memset(&hPbuffer[i], 0, sizeof(HPBUFFERARB));
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglQueryPbufferARB") {
        uint32_t i = argsp[0] & (MAX_PBUFFER - 1);
        switch(argsp[1]) {
            case WGL_PBUFFER_WIDTH_ARB:  argsp[2] = hPbuffer[i].width; break;
            case WGL_PBUFFER_HEIGHT_ARB: argsp[2] = hPbuffer[i].height; break;
            case WGL_TEXTURE_TARGET_ARB: argsp[2] = hPbuffer[i].target; break;
            case WGL_TEXTURE_FORMAT_ARB: argsp[2] = hPbuffer[i].format; break;
            case WGL_MIPMAP_LEVEL_ARB:   argsp[2] = hPbuffer[i].level; break;
            default:
                argsp[0] = 0;
                return;
        }
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglGetDeviceGammaRamp3DFX") {
        if (ContextUseSRGB()) { argsp[0] = 0; return; }
        if (!gamma_on)
            for (int i = 0; i < 256; i++)
                gamma_lut[0][i] = gamma_lut[1][i] = gamma_lut[2][i] = (unsigned short)(i * 257);
        memcpy(&argsp[2], gamma_lut, sizeof gamma_lut);
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglSetDeviceGammaRamp3DFX") {
        if (ContextUseSRGB()) { argsp[0] = 0; return; }
        /* OSA — a flat channel (every entry the same — e.g. all zero) is no ramp: refused, the picture keeps its
         * ramp (Windows GDI refuses ramps that far off too).  wine9x's GetGammaRamp hands back zeros (wined3d
         * swapchain.c memsets the ramp) and its swapchain restores that «original» ramp on release — through our
         * SetDeviceGammaRamp hook every 3DMark03 frame read out black. */
        {
            const unsigned short (*r)[256] = (const unsigned short (*)[256])&argsp[0];
            for (int c = 0; c < 3; c++) {
                unsigned short lo = r[c][0], hi = r[c][0];
                for (int i = 1; i < 256; i++) { if (r[c][i] < lo) lo = r[c][i]; if (r[c][i] > hi) hi = r[c][i]; }
                if (lo == hi) { argsp[0] = 0; return; }
            }
        }
        memcpy(gamma_lut, &argsp[0], sizeof gamma_lut);
        gamma_on = 0;
        for (int i = 0; i < 256 && !gamma_on; i++)
            for (int c = 0; c < 3; c++)
                if ((gamma_lut[c][i] >> 8) != i) { gamma_on = 1; break; }
        argsp[0] = 1;
        return;
    }
    FUNCP_HANDLER("wglSetDeviceCursor3DFX") {
        return;
    }

    DPRINTF("  *WARN* Unhandled GLFunc %s", name);
    argsp[0] = 0;
}

/* ---- mglcntx_mingw.c's shared tail (CompareAttribArray · activation · find_xstr · stats), QEMU timers taken out --- */
int CompareAttribArray(const int *attrib)
{
    static struct { int *array; int len; } s;
    int i;
    if (!attrib) {
        s.len = 0;
        return 0;
    }
    for (i = 0; attrib[i]; i+=2);
    if (i && (s.len == (i * (int)sizeof(int))) && !memcmp(s.array, attrib, s.len))
        return 0;
    s.len = i * sizeof(int);
    s.array = realloc(s.array, s.len ? s.len : sizeof(int));
    memcpy(s.array, attrib, s.len);
    return 1;
}

/* §pt-hold — the deferred «the VGA comes back».  qemu-3dfx: the VGA at once when the context goes (MGLDeleteContext)
 * and DispTimerMS after GL went quiet (the display timer of mesapt_exec.c).  For a program that switched the display
 * mode (full screen — the VGA's mode is not the one it was when the DLL loaded) ours keeps the last 3D frame until the
 * guest sets another mode instead (user 12-06): on the real thing the screen keeps what was last drawn, and our VGA
 * memory under it was never drawn (every picture went to GL) — 3DMark2000 loading a scene for longer than the timer
 * showed ~1.5 s of that garbage (SPEC-GLIDE-PT §8).  A new context drawing (MGLActivateHandler(1)) and the DLL
 * unloading (MGLWndRelease) end it too.  A program in the desktop's mode (a window — 3DMark2000's launcher probes a
 * context at start and drops it) keeps qemu-3dfx's rules: held forever, its last frame would cover the desktop. */
static int64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }
static int64_t deact_at;                        /* qemu-3dfx's one-shot timer */
static int deact_pending;                       /* §pt-hold — until the mode changes */
static uint64_t held_mode;                      /* the VGA's mode when the hold began */
static uint64_t base_mode;                      /* the VGA's mode when the DLL loaded (MGLTmpContext) */

static uint64_t vga_mode_now(void) { return (ops && ops->vga_mode) ? ops->vga_mode() : 0; }
void deactivateCancel(void) { deact_at = 0; deact_pending = 0; }
static void deactivateOnce(void)
{
    if (!GetContextZERO())
        CompareAttribArray(NULL);
    if (ops && ops->shown) ops->shown(0);
}
/* deferred: 0 = now · 1 = GL went quiet (the display timer) · 2 = the context was deleted */
void deactivateSched(const int deferred)
{
    deactivateCancel();
    if (deferred && base_known && vga_mode_now() != base_mode) {
        deact_pending = 1;
        held_mode = vga_mode_now();
    }
    else if (deferred == 1 && GetDispTimerMS())
        deact_at = now_ms() + GetDispTimerMS();
    else
        deactivateOnce();
}
void deactivateGuiRefSched(void) { deactivateCancel(); }
/* mesapt_exec_tick's half here: the deferred deactivation */
void mesapt_cntx_tick(void)
{
    if ((deact_pending && vga_mode_now() != held_mode) || (deact_at && now_ms() >= deact_at)) {
        deactivateCancel(); deactivateOnce();
    }
}

void MGLTmpContext(void) { base_mode = vga_mode_now(); base_known = 1; }   /* DLL loaded — §pt-hold's «desktop mode» */
/* §win — the program draws in a window: the display is in the mode it had when the DLL loaded (the desktop's).  By the
 * mode alone — the window is not known before the first swap, and a context made current then must not cover the desktop
 * (seen: Q2 loading its level over the whole screen).  A program full screen at the desktop's own mode is drawn this way
 * too
 * while another window is in front of it; in front and covering the screen it is shown as full screen (§win-full). */
static int at_base(void) { return base_known && vga_mode_now() == base_mode && ops && ops->client && ops->wframe; }
static int windowed(void) { return at_base() && !(ops->client_full && ops->client_full()); }
/* §win-full — the guest's own copy under our picture, once a second: what its screen shows when ours goes (another
 * window in front · the display timer during a long load) is the program's picture, not an unpainted window. */
static void under_copy(GLenum buf)
{
    static int64_t last;
    int64_t t = now_ms();
    if (!at_base() || t - last < 1000) return;
    last = t;
    read_window(buf);
}

void MGLActivateHandler(const int i, const int d)
{
    static int last;
    if (i != last) {
        last = i;
        DPRINTF_COND(GLFuncTrace(), "wm_activate %s%-32d", (d)? "dfr ":"imm ", i);
        if (i) {
            deactivateGuiRefSched();
            if (ops && ops->shown && !at_base() && !minimized()) ops->shown(1);   /* §win — in the desktop's mode only a swap says which */
        }
        else
            deactivateSched(d);
    }
}

void MGLCursorDefine(int hot_x, int hot_y, int width, int height, const void *data)
{ (void)hot_x; (void)hot_y; (void)width; (void)height; (void)data; }
void MGLMouseWarp(const uint32_t ci) { (void)ci; }

int find_xstr(const char *xstr, const char *str)
{
#define MAX_XSTR 128
    int nbuf, ret = 0;
    char *xbuf, *stok, *save = NULL;
    if (xstr) {
        size_t slen = strnlen(str, MAX_XSTR);
        nbuf = strnlen(xstr, 3*PAGE_SIZE);
        xbuf = malloc(nbuf + 1);
        if (!xbuf) return 0;
        memcpy(xbuf, xstr, nbuf); xbuf[nbuf] = 0;
        stok = strtok_r(xbuf, " ", &save);
        while (stok) {
            size_t xlen = strnlen(stok, MAX_XSTR);
            if ((slen == xlen) && !strncmp(stok, str, xlen)) {
                ret = 1;
                break;
            }
            stok = strtok_r(NULL, " ", &save);
        }
        free(xbuf);
    }
    return ret;
}

static void stat_swap(void) { }
static void stat_last(void) { }
void mesastat(PPERFSTAT s) { s->stat = stat_swap; s->last = stat_last; }
