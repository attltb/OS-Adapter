/*
 * host/win/virgl_wgl.c — WGL contexts for virglrenderer on Windows (host/virgl.c · DESIGN-WINDOWS-PORT 할 일 14 ·
 * 사용자 결정 12-06: virgl 지원).
 *
 * virglrenderer without VIRGL_RENDERER_USE_EGL / _GLX asks its embedder for GL contexts (create_gl_context ·
 * destroy_gl_context · make_current).  Here: desktop GL through wglCreateContextAttribsARB on one hidden window of the
 * virgl thread (every context shares its pixel format), «shared» = shared with the context current now (QEMU sdl2-gl's
 * SDL_GL_SHARE_WITH_CURRENT_CONTEXT — virglrenderer creates a sub-context's context while its parent is current).
 * libepoxy resolves WGL entry points per context and must be told of a wglMakeCurrent it did not do
 * (epoxy_handle_external_wglMakeCurrent — looked up in the already loaded libepoxy-0.dll).
 * Measured 12-06 (Radeon Vega 8 · 21.30.14 · ~/opt/src/virgl/test/vwgl.c): init · capsets · resources · transfers ·
 * a CLEAR read back — with virglrenderer's two patches for strict drivers (tools/virgl-win/osa-00*.patch).
 */
#include <windows.h>
#include <stdio.h>
void serial_printf(const char *fmt, ...);   /* tools/serial.h — not included: efi.h types clash with <windows.h> */

#define WGL_CONTEXT_MAJOR_VERSION_ARB             0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB             0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB              0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB          0x1
#define WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB 0x2
typedef HGLRC (WINAPI *cca_t)(HDC, HGLRC, const int *);

static HDC   g_dc;
static cca_t g_cca;
static void (*g_epoxy_mc)(void);
/* opengl32.dll by hand: the exe does not load it unless a virgl device comes up */
static HGLRC (WINAPI *p_create)(HDC);
static BOOL  (WINAPI *p_current)(HDC, HGLRC);
static PROC  (WINAPI *p_gpa)(LPCSTR);
static BOOL  (WINAPI *p_delete)(HGLRC);
static HGLRC (WINAPI *p_getcur)(void);
#define wglCreateContext     p_create
#define wglMakeCurrent       p_current
#define wglGetProcAddress    p_gpa
#define wglDeleteContext     p_delete
#define wglGetCurrentContext p_getcur

/* on the virgl thread, before virgl_renderer_init: the window and the ARB entry point.  FALSE = no desktop GL here */
int virgl_wgl_up(void)
{
    if (g_dc) return 1;
    HMODULE gl = LoadLibraryA("opengl32.dll");
    if (!gl) { serial_printf("[virgl] ★WGL: no opengl32.dll\n"); return 0; }
    *(FARPROC *)&p_create  = GetProcAddress(gl, "wglCreateContext");
    *(FARPROC *)&p_current = GetProcAddress(gl, "wglMakeCurrent");
    *(FARPROC *)&p_gpa     = GetProcAddress(gl, "wglGetProcAddress");
    *(FARPROC *)&p_delete  = GetProcAddress(gl, "wglDeleteContext");
    *(FARPROC *)&p_getcur  = GetProcAddress(gl, "wglGetCurrentContext");
    if (!p_create || !p_current || !p_gpa || !p_delete || !p_getcur) { serial_printf("[virgl] ★WGL: opengl32.dll entry points missing\n"); return 0; }
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "osa-virgl";
    RegisterClassA(&wc);
    HWND w = CreateWindowA("osa-virgl", "osa-virgl", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, NULL, NULL, wc.hInstance, NULL);
    HDC dc = w ? GetDC(w) : NULL;
    if (!dc) { serial_printf("[virgl] ★WGL: no hidden window (%u)\n", (unsigned long long)GetLastError()); return 0; }
    PIXELFORMATDESCRIPTOR pfd = { sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
    pfd.cDepthBits = 24; pfd.cStencilBits = 8;
    int pf = ChoosePixelFormat(dc, &pfd);
    if (!pf || !SetPixelFormat(dc, pf, &pfd)) { serial_printf("[virgl] ★WGL: no pixel format\n"); return 0; }
    HGLRC tmp = wglCreateContext(dc);
    if (!tmp || !wglMakeCurrent(dc, tmp)) { serial_printf("[virgl] ★WGL: no context\n"); return 0; }
    g_cca = (cca_t)(void *)wglGetProcAddress("wglCreateContextAttribsARB");
    const char *(WINAPI *gs)(unsigned) = (const char *(WINAPI *)(unsigned))(void *)GetProcAddress(GetModuleHandleA("opengl32.dll"), "glGetString");
    if (gs) serial_printf("[virgl] WGL: %a · %a · %a\n", gs(0x1F00), gs(0x1F01), gs(0x1F02));
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(tmp);
    if (!g_cca) { serial_printf("[virgl] ★WGL: no wglCreateContextAttribsARB\n"); return 0; }
    HMODULE ep = GetModuleHandleA("libepoxy-0.dll");
    if (ep) g_epoxy_mc = (void (*)(void))(void *)GetProcAddress(ep, "epoxy_handle_external_wglMakeCurrent");
    g_dc = dc;
    return 1;
}

void *virgl_wgl_create(int major, int minor, int compat, int shared)
{
    const int a[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, major, WGL_CONTEXT_MINOR_VERSION_ARB, minor,
                      WGL_CONTEXT_PROFILE_MASK_ARB, compat ? WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB : WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0 };
    HGLRC c = g_dc && g_cca ? g_cca(g_dc, shared ? wglGetCurrentContext() : NULL, a) : NULL;
    if (!c) serial_printf("[virgl] ★WGL: context %d.%d %a%a failed (%u)\n", (long long)major, (long long)minor, compat ? "compat" : "core",
                          shared ? " shared" : "", (unsigned long long)GetLastError());
    return c;
}

void virgl_wgl_destroy(void *c) { if (c) wglDeleteContext((HGLRC)c); }

int virgl_wgl_make_current(void *c)
{
    BOOL ok = wglMakeCurrent(c ? g_dc : NULL, (HGLRC)c);
    if (g_epoxy_mc) g_epoxy_mc();
    return ok ? 0 : -1;
}
