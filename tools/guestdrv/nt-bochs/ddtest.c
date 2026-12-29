/* ddtest.exe — §x1-dd probe: DirectDraw on the guest's display driver (HAL caps · fullscreen flip chain · vblank · offscreen
 * surfaces · GetDC · Lock).  Writes C:\ddtest.txt.  Build: i686-w64-mingw32-gcc -O2 -mwindows -static-libgcc -o ddtest.exe ddtest.c -lddraw -lgdi32
 * usage: ddtest [bpp [w h]]  (default 8 640 480) */
#include <windows.h>
#include <ddraw.h>
#include <stdio.h>

static FILE *lf;
#define L(...) do { fprintf(lf, __VA_ARGS__); fflush(lf); } while (0)

static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }

static void try_surf(LPDIRECTDRAW dd, const char *name, DWORD caps, int w, int h)
{
    DDSURFACEDESC sd; LPDIRECTDRAWSURFACE s = NULL; HRESULT hr; HDC dc;
    ZeroMemory(&sd, sizeof sd); sd.dwSize = sizeof sd;
    sd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT; sd.ddsCaps.dwCaps = caps; sd.dwWidth = w; sd.dwHeight = h;
    hr = IDirectDraw_CreateSurface(dd, &sd, &s, NULL);
    L("%s %dx%d caps=%08lx: Create=%08lx", name, w, h, caps, hr);
    if (hr) { L("\n"); return; }
    ZeroMemory(&sd, sizeof sd); sd.dwSize = sizeof sd;
    IDirectDrawSurface_GetSurfaceDesc(s, &sd);
    L(" got caps=%08lx pitch=%ld", sd.ddsCaps.dwCaps, sd.lPitch);
    hr = IDirectDrawSurface_GetDC(s, &dc);
    L(" GetDC=%08lx", hr);
    if (!hr) { PatBlt(dc, 0, 0, w, h, WHITENESS); IDirectDrawSurface_ReleaseDC(s, dc); }
    ZeroMemory(&sd, sizeof sd); sd.dwSize = sizeof sd;
    hr = IDirectDrawSurface_Lock(s, NULL, &sd, DDLOCK_WAIT, NULL);
    L(" Lock=%08lx ptr=%p", hr, sd.lpSurface);
    if (!hr) { L(" px0=%02x", *(BYTE *)sd.lpSurface); IDirectDrawSurface_Unlock(s, NULL); }
    L("\n");
    IDirectDrawSurface_Release(s);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cl, int sh)
{
    LPDIRECTDRAW dd; HRESULT hr; DDCAPS hc, he; HWND wnd; WNDCLASSA wc = { 0 };
    DDSURFACEDESC sd; LPDIRECTDRAWSURFACE prim = NULL, back = NULL; DDSCAPS bc;
    int bpp = 8, mw = 640, mh = 480;
    sscanf(cl, "%d %d %d", &bpp, &mw, &mh);
    (void)hp; (void)sh;
    lf = fopen("C:\\ddtest.txt", "w");
    wc.lpfnWndProc = wp; wc.hInstance = hi; wc.lpszClassName = "ddt";
    RegisterClassA(&wc);
    wnd = CreateWindowExA(WS_EX_TOPMOST, "ddt", "ddt", WS_POPUP | WS_VISIBLE, 0, 0, 640, 480, 0, 0, hi, 0);
    hr = DirectDrawCreate(NULL, &dd, NULL); L("DirectDrawCreate=%08lx\n", hr); if (hr) return 1;
    ZeroMemory(&hc, sizeof hc); hc.dwSize = sizeof hc; ZeroMemory(&he, sizeof he); he.dwSize = sizeof he;
    hr = IDirectDraw_GetCaps(dd, &hc, &he);
    L("GetCaps=%08lx hal caps=%08lx caps2=%08lx ddscaps=%08lx vidmem=%lu free=%lu palcaps=%08lx\n", hr, hc.dwCaps, hc.dwCaps2,
      hc.ddsCaps.dwCaps, hc.dwVidMemTotal, hc.dwVidMemFree, hc.dwPalCaps);
    hr = IDirectDraw_SetCooperativeLevel(dd, wnd, DDSCL_EXCLUSIVE | DDSCL_FULLSCREEN); L("SetCoop=%08lx\n", hr);
    hr = IDirectDraw_SetDisplayMode(dd, mw, mh, bpp); L("SetDisplayMode %dx%dx%d=%08lx\n", mw, mh, bpp, hr);
    ZeroMemory(&hc, sizeof hc); hc.dwSize = sizeof hc;
    IDirectDraw_GetCaps(dd, &hc, NULL);
    L("after mode: vidmem=%lu free=%lu ddscaps=%08lx\n", hc.dwVidMemTotal, hc.dwVidMemFree, hc.ddsCaps.dwCaps);
    ZeroMemory(&sd, sizeof sd); sd.dwSize = sizeof sd; sd.dwFlags = DDSD_CAPS | DDSD_BACKBUFFERCOUNT;
    sd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VIDEOMEMORY; sd.dwBackBufferCount = 1;
    hr = IDirectDraw_CreateSurface(dd, &sd, &prim, NULL); L("primary flip chain=%08lx\n", hr);
    if (!hr) {
        bc.dwCaps = DDSCAPS_BACKBUFFER;
        hr = IDirectDrawSurface_GetAttachedSurface(prim, &bc, &back); L("GetAttached=%08lx\n", hr);
        if (bpp == 8) {
            PALETTEENTRY pe[256]; LPDIRECTDRAWPALETTE pal; int i;
            for (i = 0; i < 256; i++) { pe[i].peRed = i; pe[i].peGreen = 255 - i; pe[i].peBlue = i / 2; pe[i].peFlags = 0; }
            hr = IDirectDraw_CreatePalette(dd, DDPCAPS_8BIT | DDPCAPS_ALLOW256, pe, &pal, NULL); L("CreatePalette=%08lx", hr);
            if (!hr) { hr = IDirectDrawSurface_SetPalette(prim, pal); L(" SetPalette=%08lx", hr); }
            L("\n");
        }
        {   DWORD t0 = GetTickCount(); int i;
            for (i = 0; i < 60; i++) { hr = IDirectDrawSurface_Flip(prim, NULL, DDFLIP_WAIT); if (hr) break; }
            L("60 flips=%08lx in %lu ms\n", hr, GetTickCount() - t0); }
        {   DWORD t0 = GetTickCount(); int i;
            for (i = 0; i < 60; i++) { hr = IDirectDraw_WaitForVerticalBlank(dd, DDWAITVB_BLOCKBEGIN, NULL); if (hr) break; }
            L("60 WaitVB=%08lx in %lu ms\n", hr, GetTickCount() - t0); }
        {   HDC dc; hr = IDirectDrawSurface_GetDC(back, &dc); L("back GetDC=%08lx\n", hr); if (!hr) IDirectDrawSurface_ReleaseDC(back, dc); }
    }
    try_surf(dd, "plain default", DDSCAPS_OFFSCREENPLAIN, 640, 480);
    try_surf(dd, "plain vid", DDSCAPS_OFFSCREENPLAIN | DDSCAPS_VIDEOMEMORY, 640, 480);
    try_surf(dd, "plain sys", DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY, 640, 480);
    try_surf(dd, "wide default", DDSCAPS_OFFSCREENPLAIN, 1024, 512);
    try_surf(dd, "wide vid", DDSCAPS_OFFSCREENPLAIN | DDSCAPS_VIDEOMEMORY, 2048, 256);
    try_surf(dd, "odd vid", DDSCAPS_OFFSCREENPLAIN | DDSCAPS_VIDEOMEMORY, 333, 77);
    if (prim) IDirectDrawSurface_Release(prim);
    IDirectDraw_RestoreDisplayMode(dd);
    IDirectDraw_Release(dd);
    L("done\n");
    fclose(lf);
    return 0;
}
