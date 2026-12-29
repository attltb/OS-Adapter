/*
 * ddraw.c — §x1-dd: the DirectDraw HAL of bochsdsp.dll (the display DLL of the NT-family Bochs VBE driver · §X1).
 *
 * framebuf (ReactOS) reported no DirectDraw at all: every surface was the HEL's system memory, a primary with
 * DDSCAPS_VIDEOMEMORY or a flip chain failed («Primary 표면생성오류» · 18M · 12-15), and WaitForVerticalBlank did not wait
 * (BM98's song-select slide ran in a blink).  What the card gives a DirectDraw HAL:
 *   · the frame buffer (BAR0) — a linear heap after the visible screen · user-mode views through the miniport's
 *     IOCTL_VIDEO_SHARE_VIDEO_MEMORY (DdMapMemory) · surface offsets (fpVidMem) count from the frame buffer start;
 *   · flipping = DISPI X/Y_OFFSET (the scan-out start; virtual width = the screen's, so any offset on a pixel is reachable),
 *     written at the start of vertical blank unless DDFLIP_NOVSYNC (the card has no latched start address of its own);
 *   · vertical blank = VGA input status 1 (3DAh bit 3) through BAR2 (0x400 + 0x1A — no I/O ports behind the AGP bridge).
 * No blitter: blits stay the HEL's (it locks video memory through the same views).
 * ★No palette caps at 8 bpp: with DDSCAPS_PALETTE / DDPCAPS_PRIMARYSURFACE XP's ddraw dropped the whole HAL in that mode (12-15 —
 *   ddtest: video memory 0 after SetDisplayMode 8); without them a DirectDraw palette goes the GDI way (DrvSetPalette).
 *
 * Copyright (C) 2026 OS Adapter.  GPL-2.0-or-later (it links with framebuf).
 */
#include "framebuf.h"

/* GUID_NTCallbacks (ddrawint.h declares it extern) — defined here: win32k exports no GUID data */
static const GUID k_guid_nt_callbacks = { 0x6fe9ecde, 0xdf89, 0x11d1, { 0x9d, 0xb0, 0x00, 0x60, 0x08, 0x27, 0x71, 0xba } };
static BOOL guid_eq(const GUID *a, const GUID *b)
{
    const ULONG *x = (const ULONG *)a, *y = (const ULONG *)b;
    return x[0] == y[0] && x[1] == y[1] && x[2] == y[2] && x[3] == y[3];
}

#define MMIO_VGA      0x400
#define MMIO_DISPI    0x500
#define DI_X_OFF      0x08
#define DI_Y_OFF      0x09
#define VGA_ST1_VR    0x08            /* 3DAh: vertical retrace */

/* Trace to port 0x402 (debugcon — the VMM logs it), like the miniport's */
static void dbg_ch(char c) { __asm__ volatile("outb %0, %1" : : "a"(c), "Nd"((USHORT)0x402)); }
static void dbg_hex(const char *t, ULONG v)
{
    static const char h[] = "0123456789abcdef";
    int i;
    for (; *t; t++) dbg_ch(*t);
    for (i = 0; i < 8; i++) dbg_ch(h[(v >> (28 - 4 * i)) & 15]);
    dbg_ch('\n');
}

static BOOL st1_vr(PPDEV p)
{
    return (*(volatile UCHAR *)(p->Mmio + MMIO_VGA + 0x1A) & VGA_ST1_VR) != 0;
}

/* Bounded busy-waits — a card that never toggles retrace (or a stalled clock) must not hang the desktop.
 * 2^22 reads ≫ one 60 Hz frame on any host we run. */
static void wait_vr(PPDEV p, BOOL in)
{
    ULONG n = 1u << 22;
    while (st1_vr(p) != in && --n) ;
}
static void wait_vb_begin(PPDEV p)
{
    if (st1_vr(p)) wait_vr(p, FALSE);
    wait_vr(p, TRUE);
}

static void set_start(PPDEV p, FLATPTR off)
{
    ULONG bpp = p->BitsPerPixel / 8, y = (ULONG)off / p->ScreenDelta, x = ((ULONG)off % p->ScreenDelta) / (bpp ? bpp : 1);
    *(volatile USHORT *)(p->Mmio + MMIO_DISPI + DI_X_OFF * 2) = (USHORT)x;
    *(volatile USHORT *)(p->Mmio + MMIO_DISPI + DI_Y_OFF * 2) = (USHORT)y;
    p->FlipOffset = off;
}

static DWORD APIENTRY DdWaitForVerticalBlank(PDD_WAITFORVERTICALBLANKDATA d)
{
    PPDEV p = (PPDEV)d->lpDD->dhpdev;
    d->ddRVal = DD_OK;
    switch (d->dwFlags) {
    case DDWAITVB_I_TESTVB:     d->bIsInVB = st1_vr(p); break;
    case DDWAITVB_BLOCKBEGIN:   wait_vb_begin(p); break;
    case DDWAITVB_BLOCKEND:     if (!st1_vr(p)) wait_vr(p, TRUE); wait_vr(p, FALSE); break;
    default:                    d->ddRVal = DDERR_UNSUPPORTED; break;
    }
    return DDHAL_DRIVER_HANDLED;
}

static DWORD APIENTRY DdMapMemory(PDD_MAPMEMORYDATA d)
{
    PPDEV p = (PPDEV)d->lpDD->dhpdev;
    VIDEO_SHARE_MEMORY sm;
    VIDEO_SHARE_MEMORY_INFORMATION si;
    ULONG ret;
    sm.ProcessHandle = d->hProcess;
    if (d->bMap) {
        sm.RequestedVirtualAddress = 0;
        sm.ViewOffset = 0;
        sm.ViewSize = (p->VramSize + 0xFFFFu) & ~0xFFFFu;
        if (EngDeviceIoControl(p->hDriver, IOCTL_VIDEO_SHARE_VIDEO_MEMORY, &sm, sizeof sm, &si, sizeof si, &ret)) {
            d->ddRVal = DDERR_GENERIC;
            return DDHAL_DRIVER_HANDLED;
        }
        d->fpProcess = (FLATPTR)si.VirtualAddress;
    } else {
        sm.RequestedVirtualAddress = (PVOID)d->fpProcess;
        sm.ViewOffset = 0;
        sm.ViewSize = 0;
        EngDeviceIoControl(p->hDriver, IOCTL_VIDEO_UNSHARE_VIDEO_MEMORY, &sm, sizeof sm, NULL, 0, &ret);
    }
    d->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD APIENTRY DdFlip(PDD_FLIPDATA d)
{
    PPDEV p = (PPDEV)d->lpDD->dhpdev;
    if (!(d->dwFlags & DDFLIP_NOVSYNC)) wait_vb_begin(p);
    set_start(p, d->lpSurfTarg->lpGbl->fpVidMem);
    d->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

/* The start address is written at once (in the blank) — a flip is never pending. */
static DWORD APIENTRY DdGetFlipStatus(PDD_GETFLIPSTATUSDATA d)
{
    d->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

/* The primary goes away with its flip chain — show GDI's page again (a game left on a back buffer otherwise). */
static DWORD APIENTRY DdDestroySurface(PDD_DESTROYSURFACEDATA d)
{
    PPDEV p = (PPDEV)d->lpDD->dhpdev;
    if ((d->lpDDSurface->ddsCaps.dwCaps & DDSCAPS_PRIMARYSURFACE) && p->FlipOffset) set_start(p, 0);
    return DDHAL_DRIVER_NOTHANDLED;                              /* the runtime frees the heap block */
}

static DWORD APIENTRY DdFlipToGDISurface(PDD_FLIPTOGDISURFACEDATA d)
{
    PPDEV p = (PPDEV)d->lpDD->dhpdev;
    if (d->dwToGDI && p->FlipOffset) set_start(p, 0);
    d->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD APIENTRY DdGetDriverInfo(PDD_GETDRIVERINFODATA d)
{
    d->ddRVal = DDERR_CURRENTLYNOTAVAIL;
    if (guid_eq(&d->guidInfo, &k_guid_nt_callbacks)) {
        DD_NTCALLBACKS cb;
        RtlZeroMemory(&cb, sizeof cb);
        cb.dwSize = sizeof cb;
        cb.dwFlags = DDHAL_NTCB32_FLIPTOGDISURFACE;
        cb.FlipToGDISurface = DdFlipToGDISurface;
        d->dwActualSize = sizeof cb;
        memcpy(d->lpvData, &cb, min(sizeof cb, d->dwExpectedSize));
        d->ddRVal = DD_OK;
    }
    return DDHAL_DRIVER_HANDLED;
}

static BOOL dd_init(PPDEV p)
{
    VIDEO_PUBLIC_ACCESS_RANGES r;
    ULONG ret;
    if (p->Mmio) return TRUE;
    if (EngDeviceIoControl(p->hDriver, IOCTL_VIDEO_QUERY_PUBLIC_ACCESS_RANGES, NULL, 0, &r, sizeof r, &ret) || !r.VirtualAddress)
        return FALSE;
    p->Mmio = (PUCHAR)r.VirtualAddress;
    p->VramSize = p->MemHeight * p->ScreenDelta;                 /* the miniport: VideoMemoryBitmapHeight = VRAM / stride */
    return TRUE;
}

BOOL APIENTRY
DrvGetDirectDrawInfo(
    DHPDEV dhpdev,
    DD_HALINFO *pHalInfo,
    DWORD *pdwNumHeaps,
    VIDEOMEMORY *pvmList,
    DWORD *pdwNumFourCCCodes,
    DWORD *pdwFourCC)
{
    PPDEV p = (PPDEV)dhpdev;
    ULONG prim, heap0, heap1;
    (void)pdwFourCC;
    if (!dd_init(p)) { dbg_hex("[bochsdsp] GetDirectDrawInfo: no registers, bpp=", p->BitsPerPixel); return FALSE; }
    dbg_hex(pvmList ? "[bochsdsp] GetDirectDrawInfo (heaps) bpp=" : "[bochsdsp] GetDirectDrawInfo bpp=", p->BitsPerPixel);
    prim  = p->ScreenDelta * p->ScreenHeight;
    heap0 = (prim + 0xFFFu) & ~0xFFFu;
    heap1 = p->VramSize;

    RtlZeroMemory(pHalInfo, sizeof *pHalInfo);
    pHalInfo->dwSize = sizeof *pHalInfo;
    pHalInfo->vmiData.fpPrimary = 0;
    pHalInfo->vmiData.pvPrimary = p->ScreenPtr;
    pHalInfo->vmiData.dwDisplayWidth = p->ScreenWidth;
    pHalInfo->vmiData.dwDisplayHeight = p->ScreenHeight;
    pHalInfo->vmiData.lDisplayPitch = p->ScreenDelta;
    pHalInfo->vmiData.ddpfDisplay.dwSize = sizeof(DDPIXELFORMAT);
    pHalInfo->vmiData.ddpfDisplay.dwFlags = DDPF_RGB | (p->BitsPerPixel == 8 ? DDPF_PALETTEINDEXED8 : 0);
    pHalInfo->vmiData.ddpfDisplay.dwRGBBitCount = p->BitsPerPixel;
    if (p->BitsPerPixel > 8) {
        pHalInfo->vmiData.ddpfDisplay.dwRBitMask = p->RedMask;
        pHalInfo->vmiData.ddpfDisplay.dwGBitMask = p->GreenMask;
        pHalInfo->vmiData.ddpfDisplay.dwBBitMask = p->BlueMask;
    }
    pHalInfo->vmiData.dwOffscreenAlign = 8;
    pHalInfo->vmiData.dwOverlayAlign = 8;
    pHalInfo->vmiData.dwTextureAlign = 8;
    pHalInfo->vmiData.dwZBufferAlign = 8;
    pHalInfo->vmiData.dwAlphaAlign = 8;

    pHalInfo->ddCaps.dwSize = sizeof(DDNTCORECAPS);
    pHalInfo->ddCaps.dwVidMemTotal = heap1 > heap0 ? heap1 - heap0 : 0;
    pHalInfo->ddCaps.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_OFFSCREENPLAIN |
                                      DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
    pHalInfo->ddCaps.dwCaps2 = DDCAPS2_NOPAGELOCKREQUIRED | DDCAPS2_WIDESURFACES;
    pHalInfo->GetDriverInfo = DdGetDriverInfo;
    pHalInfo->dwFlags = DDHALINFO_GETDRIVERINFOSET;

    *pdwNumFourCCCodes = 0;
    *pdwNumHeaps = heap1 > heap0 ? 1 : 0;
    if (pvmList && *pdwNumHeaps) {
        RtlZeroMemory(pvmList, sizeof *pvmList);
        pvmList->dwFlags = VIDMEM_ISLINEAR;
        pvmList->fpStart = heap0;
        pvmList->fpEnd = heap1 - 1;                              /* inclusive */
    }
    return TRUE;
}

BOOL APIENTRY
DrvEnableDirectDraw(
    DHPDEV dhpdev,
    DD_CALLBACKS *pCallbacks,
    DD_SURFACECALLBACKS *pSurfaceCallbacks,
    DD_PALETTECALLBACKS *pPaletteCallbacks)
{
    PPDEV p = (PPDEV)dhpdev;
    if (!dd_init(p)) { dbg_hex("[bochsdsp] EnableDirectDraw: no registers, bpp=", p->BitsPerPixel); return FALSE; }
    dbg_hex("[bochsdsp] EnableDirectDraw bpp=", p->BitsPerPixel);
    RtlZeroMemory(pCallbacks, sizeof(*pCallbacks));
    RtlZeroMemory(pSurfaceCallbacks, sizeof(*pSurfaceCallbacks));
    RtlZeroMemory(pPaletteCallbacks, sizeof(*pPaletteCallbacks));
    pCallbacks->dwSize = sizeof(*pCallbacks);
    pCallbacks->dwFlags = DDHAL_CB32_WAITFORVERTICALBLANK | DDHAL_CB32_MAPMEMORY;
    pCallbacks->WaitForVerticalBlank = DdWaitForVerticalBlank;
    pCallbacks->MapMemory = DdMapMemory;
    pSurfaceCallbacks->dwSize = sizeof(*pSurfaceCallbacks);
    pSurfaceCallbacks->dwFlags = DDHAL_SURFCB32_FLIP | DDHAL_SURFCB32_GETFLIPSTATUS | DDHAL_SURFCB32_DESTROYSURFACE;
    pSurfaceCallbacks->Flip = DdFlip;
    pSurfaceCallbacks->GetFlipStatus = DdGetFlipStatus;
    pSurfaceCallbacks->DestroySurface = DdDestroySurface;
    pPaletteCallbacks->dwSize = sizeof(*pPaletteCallbacks);
    p->FlipOffset = 0;
    return TRUE;
}

VOID APIENTRY
DrvDisableDirectDraw(
    DHPDEV dhpdev)
{
    PPDEV p = (PPDEV)dhpdev;
    if (p->Mmio && p->FlipOffset) set_start(p, 0);
}
