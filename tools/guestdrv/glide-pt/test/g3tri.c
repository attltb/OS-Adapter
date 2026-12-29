/*
 * g3tri.c — G3TRI.EXE: a Glide 3 smoke test for the X2 pass-through (GLIDE3X.DLL · SPEC-GLIDE-PT).
 *
 * As a Glide 3 game does: its own window, grGlideInit · grGet · grSstSelect · grSstWinOpen (640×480) · grVertexLayout ·
 * then ~5 s of a turning Gouraud triangle (grBufferClear · grDrawTriangle · grBufferSwap(1)) · grSstWinClose ·
 * grGlideShutdown.  Everything it learns goes to G3TRI.LOG in the current folder (the screen shows the triangle).
 * The DLL is loaded by name (GLIDE3X.DLL — SYSTEM / system32 or the current folder), entry points by GetProcAddress:
 * no Glide SDK needed.  Usage: G3TRI [seconds]
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

typedef unsigned int FxU32; typedef int FxI32;
#define GR_NUM_BOARDS   0x0f
#define GR_MEMORY_FB    0x0c
#define GR_NUM_TMU      0x13
#define GR_HARDWARE     0xa1
#define GR_RENDERER     0xa2
#define GR_VENDOR       0xa3
#define GR_VERSION      0xa4
#define GR_PARAM_XY     0x01
#define GR_PARAM_RGB    0x20
#define GR_PARAM_ENABLE 0x01
#define GR_BUFFER_BACKBUFFER 1

static FILE *lg;
static void L(const char *f, ...) { va_list a; va_start(a, f); vfprintf(lg, f, a); va_end(a); fputc('\n', lg); fflush(lg); }

static HMODULE g3;
static void *fn(const char *n)
{
    void *p = GetProcAddress(g3, n);
    if (!p) { L("missing %s", n); }
    return p;
}
#define F(ret, name, args, at) typedef ret (__stdcall *name##_t) args; static name##_t name;
F(void, grGlideInit, (void), 0)
F(void, grGlideShutdown, (void), 0)
F(FxU32, grGet, (FxU32, FxU32, FxI32 *), 12)
F(const char *, grGetString, (FxU32), 4)
F(void, grSstSelect, (int), 4)
F(FxU32, grSstWinOpen, (FxU32, int, int, int, int, int, int), 28)
F(int, grSstWinClose, (FxU32), 4)
F(void, grVertexLayout, (FxU32, FxI32, FxU32), 12)
F(void, grCoordinateSpace, (int), 4)
F(void, grColorCombine, (int, int, int, int, int), 20)
F(void, grBufferClear, (FxU32, FxU32, FxU32), 12)
F(void, grDrawTriangle, (const void *, const void *, const void *), 12)
F(void, grBufferSwap, (FxU32), 4)
F(void, grRenderBuffer, (int), 4)

static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProc(h, m, w, l); }

typedef struct { float x, y, r, g, b; } V;

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cl, int show)
{
    int secs = (cl && *cl) ? atoi(cl) : 5;
    FxI32 v = 0;
    (void)hp; (void)show;
    lg = fopen("G3TRI.LOG", "w");
    if (!lg) return 9;
    if (!(g3 = LoadLibrary("glide3x.dll"))) { L("LoadLibrary glide3x.dll failed (%lu)", GetLastError()); return 1; }
    char path[MAX_PATH]; GetModuleFileName(g3, path, sizeof path); L("glide3x.dll = %s", path);
#define R(name, at) name = (name##_t)fn("_" #name "@" #at); if (!name) return 2;
    R(grGlideInit, 0) R(grGlideShutdown, 0) R(grGet, 12) R(grGetString, 4) R(grSstSelect, 4) R(grSstWinOpen, 28)
    R(grSstWinClose, 4) R(grVertexLayout, 12) R(grCoordinateSpace, 4) R(grColorCombine, 20) R(grBufferClear, 12)
    R(grDrawTriangle, 12) R(grBufferSwap, 4) R(grRenderBuffer, 4)

    WNDCLASS wc = { 0 };
    wc.lpfnWndProc = wp; wc.hInstance = hi; wc.lpszClassName = "G3TRI"; wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClass(&wc);
    HWND w = CreateWindow("G3TRI", "G3TRI", WS_POPUP | WS_VISIBLE, 0, 0, 640, 480, NULL, NULL, hi, NULL);

    grGlideInit();
    grGet(GR_NUM_BOARDS, 4, &v); L("GR_NUM_BOARDS %d", v);
    if (v < 1) { L("FAIL: no board"); return 3; }
    grSstSelect(0);
    FxU32 ctx = grSstWinOpen((FxU32)w, 7 /* 640x480 */, 0 /* 60 Hz */, 0 /* ARGB */, 0 /* upper left */, 2, 1);
    L("grSstWinOpen -> 0x%x", ctx);
    if (!ctx) { L("FAIL: grSstWinOpen"); grGlideShutdown(); return 4; }
    L("GR_HARDWARE %s | GR_VERSION %s | GR_RENDERER %s | GR_VENDOR %s", grGetString(GR_HARDWARE), grGetString(GR_VERSION),
      grGetString(GR_RENDERER), grGetString(GR_VENDOR));
    v = 0; grGet(GR_MEMORY_FB, 4, &v); L("GR_MEMORY_FB %d", v);
    v = 0; grGet(GR_NUM_TMU, 4, &v); L("GR_NUM_TMU %d", v);

    grVertexLayout(GR_PARAM_XY, 0, GR_PARAM_ENABLE);
    grVertexLayout(GR_PARAM_RGB, 8, GR_PARAM_ENABLE);
    grCoordinateSpace(0);                               /* window coordinates */
    grColorCombine(1 /* LOCAL */, 0 /* ZERO */, 0 /* ITERATED */, 2 /* CONSTANT */, 0);
    grRenderBuffer(GR_BUFFER_BACKBUFFER);

    DWORD t0 = GetTickCount(); int frames = 0;
    while (GetTickCount() - t0 < (DWORD)secs * 1000) {
        MSG m; while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&m);
        float a = (GetTickCount() - t0) * 0.002f, c = 320, d = 240, rr = 200;
        V p[3];
        for (int i = 0; i < 3; i++) {
            float t = a + i * 2.0943951f;
            p[i].x = c + rr * cosf(t); p[i].y = d + rr * sinf(t);
            p[i].r = i == 0 ? 255 : 0; p[i].g = i == 1 ? 255 : 0; p[i].b = i == 2 ? 255 : 0;
        }
        grBufferClear(0x00203060, 0, 0xFFFF);
        grDrawTriangle(&p[0], &p[1], &p[2]);
        grBufferSwap(1);
        frames++;
    }
    L("%d frames in %d s", frames, secs);
    L("grSstWinClose -> %d", grSstWinClose(ctx));
    grGlideShutdown();
    L("OK");
    DestroyWindow(w);
    return 0;
}
