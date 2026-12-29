/*
 * host/win/egl_wgl.c — the EGL subset of our GL pass-through, on WGL (egl_wgl.h · DESIGN-WINDOWS-PORT 할 일 12).
 * Built into the VMM (Mesa GL PT · guest/glidept/mesapt_cntx.c) and into the Glide DLL (tools/glide-host/build-win.sh,
 * -DOSA_EGL_WGL_STDERR: no serial log there).
 */
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "egl_wgl.h"

#ifdef OSA_EGL_WGL_STDERR
#define LOG(...) fprintf(stderr, __VA_ARGS__)
#else
void serial_printf(const char *fmt, ...);   /* tools/serial.h — not included: efi.h types clash with <windows.h> */
static void LOG(const char *fmt, ...)
{
    char b[512];
    va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    serial_printf("%a", b);
}
#endif

#define WGL_DRAW_TO_WINDOW_ARB            0x2001
#define WGL_ACCELERATION_ARB              0x2003
#define WGL_SUPPORT_OPENGL_ARB            0x2010
#define WGL_DOUBLE_BUFFER_ARB             0x2011
#define WGL_PIXEL_TYPE_ARB                0x2013
#define WGL_RED_BITS_ARB                  0x2015
#define WGL_GREEN_BITS_ARB                0x2017
#define WGL_BLUE_BITS_ARB                 0x2019
#define WGL_ALPHA_BITS_ARB                0x201B
#define WGL_DEPTH_BITS_ARB                0x2022
#define WGL_STENCIL_BITS_ARB              0x2023
#define WGL_FULL_ACCELERATION_ARB         0x2027
#define WGL_TYPE_RGBA_ARB                 0x202B
#define WGL_DRAW_TO_PBUFFER_ARB           0x202D
#define WGL_SAMPLE_BUFFERS_ARB            0x2041
#define WGL_SAMPLES_ARB                   0x2042
#define WGL_CONTEXT_MAJOR_VERSION_ARB     0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB     0x2092
#define WGL_CONTEXT_FLAGS_ARB             0x2094
#define WGL_CONTEXT_PROFILE_MASK_ARB      0x9126

typedef void *HPBUF;
static HGLRC (WINAPI *p_create)(HDC);
static BOOL  (WINAPI *p_current)(HDC, HGLRC);
static PROC  (WINAPI *p_gpa)(LPCSTR);
static BOOL  (WINAPI *p_delete)(HGLRC);
static HGLRC (WINAPI *p_cca)(HDC, HGLRC, const int *);
static BOOL  (WINAPI *p_cpf)(HDC, const int *, const FLOAT *, UINT, int *, UINT *);
static BOOL  (WINAPI *p_gpfa)(HDC, int, int, UINT, const int *, int *);
static HPBUF (WINAPI *p_pb_create)(HDC, int, int, int, const int *);
static HDC   (WINAPI *p_pb_dc)(HPBUF);
static int   (WINAPI *p_pb_rdc)(HPBUF, HDC);
static BOOL  (WINAPI *p_pb_destroy)(HPBUF);
static BOOL  (WINAPI *p_mcc)(HDC, HDC, HGLRC);           /* WGL_ARB_make_current_read — draw ≠ read */

static HMODULE gl;
static HDC     wdc;                 /* the hidden window's DC: EGL_NO_SURFACE · the DC contexts are made on */
static HGLRC   own;                 /* the display's own context — a GetProcAddress with none current */
static int     pf;                  /* the pixel format — window + pbuffer */
static int     pf_double;           /* its pbuffers are double-buffered (GL_BACK exists) */
static int     init;
static EGLint  err = EGL_SUCCESS;
static int     attr[8];             /* the pixel format's R G B A D S · sample buffers · samples */

typedef struct { HPBUF pb; HDC dc; int w, h; } surf_t;
static __thread HGLRC   cur_ctx;
static __thread surf_t *cur_draw, *cur_read;

#define DPY ((EGLDisplay)(uintptr_t)1)
#define CFG ((EGLConfig)(uintptr_t)1)

EGLDisplay osa_eglGetDisplay(EGLNativeDisplayType d) { (void)d; return DPY; }
EGLDisplay osa_eglGetPlatformDisplayEXT(EGLenum platform, void *native, const EGLint *a) { (void)platform; (void)native; (void)a; return DPY; }
EGLBoolean osa_eglTerminate(EGLDisplay d) { (void)d; return EGL_TRUE; }   /* the window stays: as EGL's default display */
EGLBoolean osa_eglBindAPI(EGLenum api) { return api == EGL_OPENGL_API; }
EGLint osa_eglGetError(void) { EGLint e = err; err = EGL_SUCCESS; return e; }

static int fail(EGLint e) { err = e; return 0; }

static FARPROC gl_sym(const char *n) { return GetProcAddress(gl, n); }

EGLBoolean osa_eglInitialize(EGLDisplay d, EGLint *major, EGLint *minor)
{
    (void)d;
    if (major) *major = 1;
    if (minor) *minor = 5;
    if (init) return init > 0;
    init = -1;
    if (!(gl = LoadLibraryA("opengl32.dll"))) { LOG("[egl-wgl] ★no opengl32.dll\n"); return fail(EGL_NOT_INITIALIZED); }
    *(FARPROC *)&p_create  = gl_sym("wglCreateContext");
    *(FARPROC *)&p_current = gl_sym("wglMakeCurrent");
    *(FARPROC *)&p_gpa     = gl_sym("wglGetProcAddress");
    *(FARPROC *)&p_delete  = gl_sym("wglDeleteContext");
    if (!p_create || !p_current || !p_gpa || !p_delete) { LOG("[egl-wgl] ★opengl32.dll entry points missing\n"); return fail(EGL_NOT_INITIALIZED); }

    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "osa-egl-wgl";
    RegisterClassA(&wc);
    /* two windows: SetPixelFormat is once per window — the first takes a plain format to get WGL's ARB entry points
     * (a context must be current), the second the ARB-chosen one, kept */
    HWND w0 = CreateWindowA("osa-egl-wgl", "osa-egl-wgl", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, NULL, NULL, wc.hInstance, NULL);
    HDC dc0 = w0 ? GetDC(w0) : NULL;
    if (!dc0) { LOG("[egl-wgl] ★no hidden window (%lu)\n", GetLastError()); return fail(EGL_NOT_INITIALIZED); }
    PIXELFORMATDESCRIPTOR pfd = { sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
    pfd.cAlphaBits = 8; pfd.cDepthBits = 24; pfd.cStencilBits = 8;
    int f0 = ChoosePixelFormat(dc0, &pfd);
    HGLRC tmp = NULL;
    if (!f0 || !SetPixelFormat(dc0, f0, &pfd) || !(tmp = p_create(dc0)) || !p_current(dc0, tmp)) {
        LOG("[egl-wgl] ★no first context (%lu)\n", GetLastError()); return fail(EGL_NOT_INITIALIZED);
    }
    *(PROC *)&p_cca        = p_gpa("wglCreateContextAttribsARB");
    *(PROC *)&p_cpf        = p_gpa("wglChoosePixelFormatARB");
    *(PROC *)&p_gpfa       = p_gpa("wglGetPixelFormatAttribivARB");
    *(PROC *)&p_pb_create  = p_gpa("wglCreatePbufferARB");
    *(PROC *)&p_pb_dc      = p_gpa("wglGetPbufferDCARB");
    *(PROC *)&p_pb_rdc     = p_gpa("wglReleasePbufferDCARB");
    *(PROC *)&p_pb_destroy = p_gpa("wglDestroyPbufferARB");
    *(PROC *)&p_mcc        = p_gpa("wglMakeContextCurrentARB");
    const char *(WINAPI *gs)(unsigned) = (const char *(WINAPI *)(unsigned))(void *)gl_sym("glGetString");
    if (gs) LOG("[egl-wgl] %s · %s · %s\n", gs(0x1F00), gs(0x1F01), gs(0x1F02));
    p_current(NULL, NULL);
    p_delete(tmp);
    if (!p_cca || !p_cpf || !p_gpfa) { LOG("[egl-wgl] ★no WGL_ARB_create_context · pixel_format\n"); return fail(EGL_NOT_INITIALIZED); }

    HWND w = CreateWindowA("osa-egl-wgl", "osa-egl-wgl", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, NULL, NULL, wc.hInstance, NULL);
    HDC dc = w ? GetDC(w) : NULL;
    if (!dc) { LOG("[egl-wgl] ★no hidden window (%lu)\n", GetLastError()); return fail(EGL_NOT_INITIALIZED); }
    /* RGBA8 · D24S8 · drawn to the window and to pbuffers · double-buffered (else single — reported) */
    int fmts[1]; UINT n = 0;
    for (int dbl = 1; dbl >= 0 && !n; dbl--) {
        const int want[] = { WGL_DRAW_TO_WINDOW_ARB, 1, WGL_DRAW_TO_PBUFFER_ARB, p_pb_create ? 1 : 0, WGL_SUPPORT_OPENGL_ARB, 1,
                             WGL_ACCELERATION_ARB, WGL_FULL_ACCELERATION_ARB, WGL_PIXEL_TYPE_ARB, WGL_TYPE_RGBA_ARB,
                             WGL_DOUBLE_BUFFER_ARB, dbl, WGL_RED_BITS_ARB, 8, WGL_GREEN_BITS_ARB, 8, WGL_BLUE_BITS_ARB, 8,
                             WGL_ALPHA_BITS_ARB, 8, WGL_DEPTH_BITS_ARB, 24, WGL_STENCIL_BITS_ARB, 8, WGL_SAMPLE_BUFFERS_ARB, 0, 0 };
        if (!p_cpf(dc, want, NULL, 1, fmts, &n)) n = 0;
        pf_double = dbl;
    }
    if (!n) { LOG("[egl-wgl] ★no RGBA8 · D24S8 pixel format\n"); return fail(EGL_NOT_INITIALIZED); }
    pf = fmts[0];
    PIXELFORMATDESCRIPTOR got;
    DescribePixelFormat(dc, pf, sizeof got, &got);
    if (!SetPixelFormat(dc, pf, &got)) { LOG("[egl-wgl] ★SetPixelFormat %d (%lu)\n", pf, GetLastError()); return fail(EGL_NOT_INITIALIZED); }
    const int q[] = { WGL_RED_BITS_ARB, WGL_GREEN_BITS_ARB, WGL_BLUE_BITS_ARB, WGL_ALPHA_BITS_ARB, WGL_DEPTH_BITS_ARB,
                      WGL_STENCIL_BITS_ARB, WGL_SAMPLE_BUFFERS_ARB, WGL_SAMPLES_ARB };
    if (!p_gpfa(dc, pf, 0, 8, q, attr)) { attr[0] = attr[1] = attr[2] = attr[3] = 8; attr[4] = 24; attr[5] = 8; attr[6] = attr[7] = 0; }
    static const int none[] = { 0 };
    own = p_cca(dc, NULL, none);
    wdc = dc;
    init = 1;
    LOG("[egl-wgl] pixel format %d · %s-buffered · pbuffers %s\n", pf, pf_double ? "double" : "★single", p_pb_create ? "yes" : "★no");
    return EGL_TRUE;
}

const char *osa_eglQueryString(EGLDisplay d, EGLint name)
{
    (void)d;
    switch (name) {
    case EGL_VENDOR:      return "OS Adapter (WGL)";
    case EGL_VERSION:     return "1.5 WGL";
    case EGL_CLIENT_APIS: return "OpenGL";
    case EGL_EXTENSIONS:  return "EGL_KHR_create_context EGL_KHR_no_config_context EGL_KHR_surfaceless_context";
    default:              return NULL;
    }
}

EGLBoolean osa_eglChooseConfig(EGLDisplay d, const EGLint *a, EGLConfig *cfg, EGLint n, EGLint *num)
{
    (void)d; (void)a;
    if (init <= 0) { if (num) *num = 0; return fail(EGL_NOT_INITIALIZED); }
    if (cfg && n > 0) cfg[0] = CFG;
    if (num) *num = 1;
    return EGL_TRUE;
}

EGLBoolean osa_eglGetConfigAttrib(EGLDisplay d, EGLConfig cfg, EGLint a, EGLint *v)
{
    (void)d; (void)cfg;
    switch (a) {
    case EGL_RED_SIZE:       *v = attr[0]; break;
    case EGL_GREEN_SIZE:     *v = attr[1]; break;
    case EGL_BLUE_SIZE:      *v = attr[2]; break;
    case EGL_ALPHA_SIZE:     *v = attr[3]; break;
    case EGL_DEPTH_SIZE:     *v = attr[4]; break;
    case EGL_STENCIL_SIZE:   *v = attr[5]; break;
    case EGL_SAMPLE_BUFFERS: *v = attr[6]; break;
    case EGL_SAMPLES:        *v = attr[7]; break;
    default:                 return fail(EGL_BAD_ATTRIBUTE);
    }
    return EGL_TRUE;
}

EGLSurface osa_eglCreatePbufferSurface(EGLDisplay d, EGLConfig cfg, const EGLint *a)
{
    (void)d; (void)cfg;
    if (init <= 0 || !p_pb_create || !p_pb_dc) { fail(EGL_BAD_MATCH); return EGL_NO_SURFACE; }
    int w = 0, h = 0;
    for (int i = 0; a && a[i] != EGL_NONE; i += 2) {
        if (a[i] == EGL_WIDTH) w = a[i + 1];
        if (a[i] == EGL_HEIGHT) h = a[i + 1];
    }
    static const int none[] = { 0 };
    HPBUF pb = p_pb_create(wdc, pf, w, h, none);
    HDC dc = pb ? p_pb_dc(pb) : NULL;
    if (!dc) {
        LOG("[egl-wgl] ★pbuffer %dx%d (%lu)\n", w, h, GetLastError());
        if (pb) p_pb_destroy(pb);
        fail(EGL_BAD_ALLOC); return EGL_NO_SURFACE;
    }
    surf_t *s = calloc(1, sizeof *s);
    s->pb = pb; s->dc = dc; s->w = w; s->h = h;
    return (EGLSurface)s;
}

EGLBoolean osa_eglDestroySurface(EGLDisplay d, EGLSurface sf)
{
    (void)d;
    surf_t *s = (surf_t *)sf;
    if (!s) return fail(EGL_BAD_SURFACE);
    if (cur_draw == s || cur_read == s) { p_current(NULL, NULL); cur_ctx = NULL; cur_draw = cur_read = NULL; }
    p_pb_rdc(s->pb, s->dc);
    p_pb_destroy(s->pb);
    free(s);
    return EGL_TRUE;
}

EGLContext osa_eglCreateContext(EGLDisplay d, EGLConfig cfg, EGLContext share, const EGLint *a)
{
    (void)d; (void)cfg;
    if (init <= 0) { fail(EGL_NOT_INITIALIZED); return EGL_NO_CONTEXT; }
    int wa[16], k = 0, flags = 0;
    for (int i = 0; a && a[i] != EGL_NONE && k < 10; i += 2) {
        switch (a[i]) {
        case EGL_CONTEXT_MAJOR_VERSION:       wa[k++] = WGL_CONTEXT_MAJOR_VERSION_ARB; wa[k++] = a[i + 1]; break;
        case EGL_CONTEXT_MINOR_VERSION:       wa[k++] = WGL_CONTEXT_MINOR_VERSION_ARB; wa[k++] = a[i + 1]; break;
        case EGL_CONTEXT_OPENGL_PROFILE_MASK: wa[k++] = WGL_CONTEXT_PROFILE_MASK_ARB;  wa[k++] = a[i + 1]; break;   /* same bits */
        case EGL_CONTEXT_OPENGL_DEBUG:              if (a[i + 1]) flags |= 1; break;
        case EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE: if (a[i + 1]) flags |= 2; break;
        default: break;
        }
    }
    if (flags) { wa[k++] = WGL_CONTEXT_FLAGS_ARB; wa[k++] = flags; }
    wa[k] = 0;
    HGLRC c = p_cca(wdc, (HGLRC)share, wa);
    if (!c) {
        LOG("[egl-wgl] ★wglCreateContextAttribsARB (%lu)\n", GetLastError());
        fail(EGL_BAD_MATCH); return EGL_NO_CONTEXT;
    }
    return (EGLContext)c;
}

EGLBoolean osa_eglDestroyContext(EGLDisplay d, EGLContext c)
{
    (void)d;
    if (!c) return fail(EGL_BAD_CONTEXT);
    if (cur_ctx == (HGLRC)c) { p_current(NULL, NULL); cur_ctx = NULL; cur_draw = cur_read = NULL; }
    p_delete((HGLRC)c);
    return EGL_TRUE;
}

EGLBoolean osa_eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext c)
{
    (void)d;
    if (init <= 0) return fail(EGL_NOT_INITIALIZED);
    if (c == EGL_NO_CONTEXT) {
        p_current(NULL, NULL);
        cur_ctx = NULL; cur_draw = cur_read = NULL;
        return EGL_TRUE;
    }
    surf_t *sd = (surf_t *)draw, *sr = (surf_t *)read;
    HDC dd = sd ? sd->dc : wdc, rd = sr ? sr->dc : wdc;
    BOOL ok = (dd != rd && p_mcc) ? p_mcc(dd, rd, (HGLRC)c) : p_current(dd, (HGLRC)c);
    if (!ok) { LOG("[egl-wgl] ★wglMakeCurrent (%lu)\n", GetLastError()); return fail(EGL_BAD_MATCH); }
    cur_ctx = (HGLRC)c; cur_draw = sd; cur_read = sr;
    return EGL_TRUE;
}

EGLContext osa_eglGetCurrentContext(void) { return (EGLContext)cur_ctx; }
EGLSurface osa_eglGetCurrentSurface(EGLint which) { return (EGLSurface)(which == EGL_READ ? cur_read : cur_draw); }

void (*osa_eglGetProcAddress(const char *name))(void)
{
    if (!name) return NULL;
    if (!strcmp(name, "eglGetPlatformDisplayEXT")) return (void (*)(void))osa_eglGetPlatformDisplayEXT;
    if (!strncmp(name, "egl", 3)) return NULL;
    if (init <= 0 && !osa_eglInitialize(DPY, NULL, NULL)) return NULL;
    /* WGL gives out only with a context current: borrow the display's own when the thread has none */
    int borrowed = 0;
    if (!cur_ctx && own) borrowed = p_current(wdc, own);
    PROC p = p_gpa(name);
    if (borrowed) p_current(NULL, NULL);
    uintptr_t v = (uintptr_t)p;
    if (v <= 3 || v == (uintptr_t)-1) p = NULL;            /* some drivers answer 1 · 2 · 3 · -1 for «no» */
    if (!p) p = (PROC)gl_sym(name);                         /* GL 1.1: opengl32.dll's own export */
    return (void (*)(void))p;
}
