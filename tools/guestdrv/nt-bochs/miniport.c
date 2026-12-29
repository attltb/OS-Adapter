/*
 * miniport.c — bochsvid.sys: NT video miniport for the Bochs / QEMU «std» VGA (PCI 1234:1111 · BAR0 = linear frame buffer ·
 * BAR2 = 4 KB of registers: VGA ports 3C0h+ at 0x400 · DISPI at 0x500, as QEMU's vga.mmio).
 * ★No I/O ports: behind a PCI-PCI (AGP) bridge port 1CEh is outside the bridge's I/O window — XP code 12 (12-03).  NT 4 / 2000 / XP / 2003 (XDDM).  §X1 (docs/device/DESIGN-PARAVIRT-DEVICES.md §1.7 · §7 X1).
 *
 * The display DLL is ReactOS's generic frame-buffer driver (framebuf · GPL · Filip Navara) built here as bochsdsp.dll;
 * this miniport is ours.  It answers the IOCTLs framebuf sends: mode list · set mode · map / unmap the frame buffer · share it with a process (DirectDraw · §x1-dd) ·
 * palette · reset.  Modes: 640×480 … 2560×1600 at 8 · 16 · 32 bpp (up to the card's DISPI GETCAPS maximum) (+ the monitor's preferred size from its EDID), as many
 * as the card's DISPI VIDEO_MEMORY_64K holds.
 *
 * Copyright (C) 2026 OS Adapter.  GPL-2.0-or-later (it ships next to framebuf).
 */
#include <ntdef.h>
#include <ddk/miniport.h>
#include <ddk/video.h>
#include <devioctl.h>
#include <ntddvdeo.h>
#include <ddk/dderror.h>

#define MMIO_VGA      0x400           /* + (port − 3C0h) */
#define MMIO_DISPI    0x500           /* + index × 2 */
#define DI_ID         0x00
#define DI_XRES       0x01
#define DI_YRES       0x02
#define DI_BPP        0x03
#define DI_ENABLE     0x04
#define DI_BANK       0x05
#define DI_VIRT_W     0x06
#define DI_VIRT_H     0x07
#define DI_X_OFF      0x08
#define DI_Y_OFF      0x09
#define DI_VMEM_64K   0x0A
#define DISPI_ENABLED 0x01
#define DISPI_GETCAPS 0x02            /* with ENABLE: XRES / YRES / BPP read the card's maximum */
#define DISPI_LFB     0x40
#define DISPI_8BITDAC 0x20

typedef struct { USHORT w, h, bpp; } MODE_DEF;
/* §x1-lowres — the low-resolution modes old DirectDraw games set (EFZ «320*240の解像度の設定に失敗» · 12-15); XP keeps
 * modes under 640×480 out of Display Properties, a full-screen program still gets them.
 * The last three = the monitor's preferred size (EDID) at 8 · 16 · 32 bpp when the list lacks it (1680×1050) · 0 = unused */
static MODE_DEF k_modes[] = {
    { 320, 200, 8 }, { 320, 240, 8 }, { 400, 300, 8 }, { 512, 384, 8 }, { 640, 400, 8 },
    { 640, 480, 8 },  { 800, 600, 8 },  { 1024, 768, 8 },  { 1152, 864, 8 },  { 1280, 1024, 8 },  { 1600, 1200, 8 }, { 1920, 1200, 8 }, { 2560, 1600, 8 },
    { 320, 200, 16 }, { 320, 240, 16 }, { 400, 300, 16 }, { 512, 384, 16 }, { 640, 400, 16 },
    { 640, 480, 16 }, { 800, 600, 16 }, { 1024, 768, 16 }, { 1152, 864, 16 }, { 1280, 1024, 16 }, { 1600, 1200, 16 }, { 1920, 1200, 16 }, { 2560, 1600, 16 },
    { 320, 200, 32 }, { 320, 240, 32 }, { 400, 300, 32 }, { 512, 384, 32 }, { 640, 400, 32 },
    { 640, 480, 32 }, { 800, 600, 32 }, { 1024, 768, 32 }, { 1152, 864, 32 }, { 1280, 1024, 32 }, { 1600, 1200, 32 }, { 1920, 1200, 32 }, { 2560, 1600, 32 },
    { 0, 0, 8 }, { 0, 0, 16 }, { 0, 0, 32 },
};
#define NFIXED (NMODES - 3)
#define NMODES (sizeof k_modes / sizeof k_modes[0])

typedef struct {
    PHYSICAL_ADDRESS fb_phys;
    ULONG            fb_len;          /* BAR length */
    ULONG            vram;            /* DISPI video memory */
    ULONG            max_w, max_h;    /* DISPI's largest mode (GETCAPS) — our std card 2560 × 1600 (§std-16m) */
    PUCHAR           mmio;            /* mapped BAR2 */
    ULONG            nmodes;
    UCHAR            mode_of[NMODES]; /* our index → k_modes index */
    ULONG            cur;             /* current mode (ours) · ~0 = none */
} DEVEXT, *PDEVEXT;

/* Debug trace to port 0x402 (QEMU debugcon — our VMM logs it like SeaBIOS's) */
static void dbg(const char *s)
{
    for (; *s; s++) __asm__ volatile("outb %0, %1" : : "a"(*s), "Nd"((USHORT)0x402));
}
static void dbg_hex(const char *s, ULONG v)
{
    static const char h[] = "0123456789abcdef";
    char b[12]; int i;
    dbg(s);
    for (i = 0; i < 8; i++) b[i] = h[(v >> (28 - 4 * i)) & 15];
    b[8] = '\n'; b[9] = 0;
    dbg(b);
}

static void dispi_w(PDEVEXT x, USHORT idx, USHORT v)
{
    VideoPortWriteRegisterUshort((PUSHORT)(x->mmio + MMIO_DISPI + idx * 2u), v);
}
static USHORT dispi_r(PDEVEXT x, USHORT idx)
{
    return VideoPortReadRegisterUshort((PUSHORT)(x->mmio + MMIO_DISPI + idx * 2u));
}

static ULONG mode_bytes(const MODE_DEF *m) { return (ULONG)m->w * m->h * (m->bpp / 8); }

/* §mon-model — the monitor's preferred size: the EDID's first detailed timing (BAR2 + 0, as QEMU's std VGA).
 * Recorded as OSA.EdidXResolution / YResolution under the device key (Control\Video\{guid}\0000) — bochsreg
 * sets it as the first mode in place of the INF's 1024×768.  0 × 0 = no EDID (no DDC monitor, or an older VMM). */
static void edid_preferred(PDEVEXT x)
{
    UCHAR e[128], sum = 0;
    ULONG i, w = 0, h = 0;
    for (i = 0; i < 128; i++) { e[i] = VideoPortReadRegisterUchar(x->mmio + i); sum = (UCHAR)(sum + e[i]); }
    if (!sum && e[0] == 0 && e[1] == 0xFF && e[7] == 0 && (e[54] | e[55])) {
        w = e[56] | (ULONG)(e[58] >> 4) << 8;
        h = e[59] | (ULONG)(e[61] >> 4) << 8;
    }
    dbg_hex("[bochsvid] EDID preferred w=", w); dbg_hex("[bochsvid] EDID preferred h=", h);
    if (w > x->max_w || h > x->max_h) { dbg("[bochsvid] EDID size is past the card's - not offered\n"); w = h = 0; }
    if (w && h) {
        for (i = 0; i < NFIXED; i++)
            if (k_modes[i].w == w && k_modes[i].h == h) break;
        if (i == NFIXED)
            for (i = NFIXED; i < NMODES; i++) { k_modes[i].w = (USHORT)w; k_modes[i].h = (USHORT)h; }
    }
    VideoPortSetRegistryParameters(x, L"OSA.EdidXResolution", &w, sizeof w);
    VideoPortSetRegistryParameters(x, L"OSA.EdidYResolution", &h, sizeof h);
}

static VP_STATUS NTAPI find_adapter(PVOID ext, PVOID ctx, PWSTR args, PVIDEO_PORT_CONFIG_INFO ci, PUCHAR again)
{
    PDEVEXT x = (PDEVEXT)ext;
    VIDEO_ACCESS_RANGE r[3];
    (void)ctx; (void)args;
    *again = FALSE;
    dbg_hex("[bochsvid] find_adapter ci->Length=", ci->Length);
    if (ci->Length < sizeof(VIDEO_PORT_CONFIG_INFO)) { dbg_hex("[bochsvid] ci too small, ours=", sizeof(VIDEO_PORT_CONFIG_INFO)); return ERROR_INVALID_PARAMETER; }
    VideoPortZeroMemory(r, sizeof r);
    {   USHORT vid = 0x1234, did = 0x1111;
        ULONG slot = 0;
        VP_STATUS st = VideoPortGetAccessRanges(x, 0, NULL, 2, r, &vid, &did, &slot);   /* BAR0 · BAR2 */
        if (st != NO_ERROR) { dbg_hex("[bochsvid] GetAccessRanges=", st); return st; } }
    dbg_hex("[bochsvid] BAR0=", r[0].RangeStart.LowPart); dbg_hex("[bochsvid] BAR2=", r[1].RangeStart.LowPart);
    if (r[1].RangeLength < 0x1000) { dbg_hex("[bochsvid] no register BAR2, len=", r[1].RangeLength); return ERROR_DEV_NOT_EXIST; }
    x->fb_phys = r[0].RangeStart;
    x->fb_len  = r[0].RangeLength;
    x->mmio = (PUCHAR)VideoPortGetDeviceBase(x, r[1].RangeStart, 0x1000, FALSE);
    if (!x->mmio) { dbg("[bochsvid] GetDeviceBase failed\n"); return ERROR_INVALID_PARAMETER; }
    {   USHORT id = dispi_r(x, DI_ID);
        dbg_hex("[bochsvid] DISPI id=", id);
        if (id < 0xB0C0 || id > 0xB0CF) return ERROR_DEV_NOT_EXIST;
        x->vram = id >= 0xB0C2 ? (ULONG)dispi_r(x, DI_VMEM_64K) << 16 : 0; }
    if (!x->vram || x->vram > x->fb_len) x->vram = x->fb_len;
    if (dispi_r(x, DI_ID) >= 0xB0C1) {                          /* GETCAPS: the card's largest mode */
        dispi_w(x, DI_ENABLE, DISPI_GETCAPS);
        x->max_w = dispi_r(x, DI_XRES); x->max_h = dispi_r(x, DI_YRES);
        dispi_w(x, DI_ENABLE, 0);
    }
    if (!x->max_w || !x->max_h) { x->max_w = 1600; x->max_h = 1200; }
    dbg_hex("[bochsvid] max w=", x->max_w); dbg_hex("[bochsvid] max h=", x->max_h);
    edid_preferred(x);
    x->nmodes = 0;
    for (ULONG i = 0; i < NMODES; i++)
        if (k_modes[i].w && k_modes[i].w <= x->max_w && k_modes[i].h <= x->max_h && mode_bytes(&k_modes[i]) <= x->vram)
            x->mode_of[x->nmodes++] = (UCHAR)i;
    x->cur = ~0u;
    ci->NumEmulatorAccessEntries = 0;
    ci->EmulatorAccessEntries = NULL;
    ci->EmulatorAccessEntriesContext = 0;
    ci->VdmPhysicalVideoMemoryAddress.QuadPart = 0xA0000;
    ci->VdmPhysicalVideoMemoryLength = 0x20000;
    ci->HardwareStateSize = 0;
    dbg_hex("[bochsvid] find_adapter ok, modes=", x->nmodes);
    return NO_ERROR;
}

static BOOLEAN NTAPI hw_init(PVOID ext) { (void)ext; return TRUE; }

static void fill_mode(PDEVEXT x, ULONG i, PVIDEO_MODE_INFORMATION mi)
{
    const MODE_DEF *m = &k_modes[x->mode_of[i]];
    VideoPortZeroMemory(mi, sizeof *mi);
    mi->Length = sizeof *mi;
    mi->ModeIndex = i;
    mi->VisScreenWidth = m->w;
    mi->VisScreenHeight = m->h;
    mi->ScreenStride = (ULONG)m->w * (m->bpp / 8);
    mi->NumberOfPlanes = 1;
    mi->BitsPerPlane = m->bpp;
    mi->Frequency = 60;
    mi->XMillimeter = 320;
    mi->YMillimeter = 240;
    mi->VideoMemoryBitmapWidth = m->w;
    mi->VideoMemoryBitmapHeight = (USHORT)(x->vram / mi->ScreenStride);
    mi->AttributeFlags = VIDEO_MODE_GRAPHICS | VIDEO_MODE_COLOR | VIDEO_MODE_NO_OFF_SCREEN;
    switch (m->bpp) {
    case 8:
        mi->NumberRedBits = mi->NumberGreenBits = mi->NumberBlueBits = 6;
        mi->AttributeFlags |= VIDEO_MODE_PALETTE_DRIVEN | VIDEO_MODE_MANAGED_PALETTE;
        break;
    case 16:                                                     /* 5:6:5 */
        mi->NumberRedBits = 5; mi->NumberGreenBits = 6; mi->NumberBlueBits = 5;
        mi->RedMask = 0xF800; mi->GreenMask = 0x07E0; mi->BlueMask = 0x001F;
        break;
    default:                                                     /* x8r8g8b8 */
        mi->NumberRedBits = mi->NumberGreenBits = mi->NumberBlueBits = 8;
        mi->RedMask = 0xFF0000; mi->GreenMask = 0x00FF00; mi->BlueMask = 0x0000FF;
        break;
    }
}

static BOOLEAN set_mode(PDEVEXT x, ULONG i)
{
    if (i >= x->nmodes) return FALSE;
    const MODE_DEF *m = &k_modes[x->mode_of[i]];
    dispi_w(x, DI_ENABLE, 0);
    dispi_w(x, DI_XRES, m->w);
    dispi_w(x, DI_YRES, m->h);
    dispi_w(x, DI_BPP, m->bpp);
    dispi_w(x, DI_BANK, 0);
    dispi_w(x, DI_VIRT_W, m->w);
    dispi_w(x, DI_VIRT_H, m->h);
    dispi_w(x, DI_X_OFF, 0);
    dispi_w(x, DI_Y_OFF, 0);
    dispi_w(x, DI_ENABLE, DISPI_ENABLED | DISPI_LFB);
    x->cur = i;
    return TRUE;
}

static void reset_vga(PDEVEXT x)
{
    dispi_w(x, DI_ENABLE, 0);                                    /* back to the VGA state underneath (the BIOS's text mode) */
    x->cur = ~0u;
}

static BOOLEAN NTAPI start_io(PVOID ext, PVIDEO_REQUEST_PACKET rp)
{
    PDEVEXT x = (PDEVEXT)ext;
    PSTATUS_BLOCK sb = rp->StatusBlock;
    sb->Information = 0;
    sb->Status = NO_ERROR;
    switch (rp->IoControlCode) {
    case IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES: {
        PVIDEO_NUM_MODES n = (PVIDEO_NUM_MODES)rp->OutputBuffer;
        if (rp->OutputBufferLength < sizeof *n) { sb->Status = ERROR_INSUFFICIENT_BUFFER; break; }
        n->NumModes = x->nmodes;
        n->ModeInformationLength = sizeof(VIDEO_MODE_INFORMATION);
        sb->Information = sizeof *n;
        break; }
    case IOCTL_VIDEO_QUERY_AVAIL_MODES: {
        ULONG need = x->nmodes * sizeof(VIDEO_MODE_INFORMATION);
        if (rp->OutputBufferLength < need) { sb->Status = ERROR_INSUFFICIENT_BUFFER; break; }
        for (ULONG i = 0; i < x->nmodes; i++) fill_mode(x, i, (PVIDEO_MODE_INFORMATION)rp->OutputBuffer + i);
        sb->Information = need;
        break; }
    case IOCTL_VIDEO_QUERY_CURRENT_MODE:
        if (rp->OutputBufferLength < sizeof(VIDEO_MODE_INFORMATION)) { sb->Status = ERROR_INSUFFICIENT_BUFFER; break; }
        if (x->cur == ~0u) { sb->Status = ERROR_INVALID_PARAMETER; break; }
        fill_mode(x, x->cur, (PVIDEO_MODE_INFORMATION)rp->OutputBuffer);
        sb->Information = sizeof(VIDEO_MODE_INFORMATION);
        break;
    case IOCTL_VIDEO_SET_CURRENT_MODE:
        if (rp->InputBufferLength < sizeof(VIDEO_MODE) ||
            !set_mode(x, ((PVIDEO_MODE)rp->InputBuffer)->RequestedMode & ~VIDEO_MODE_NO_ZERO_MEMORY))
            sb->Status = ERROR_INVALID_PARAMETER;
        break;
    case IOCTL_VIDEO_RESET_DEVICE:
        reset_vga(x);
        break;
    case IOCTL_VIDEO_MAP_VIDEO_MEMORY: {
        PVIDEO_MEMORY in = (PVIDEO_MEMORY)rp->InputBuffer;
        PVIDEO_MEMORY_INFORMATION out = (PVIDEO_MEMORY_INFORMATION)rp->OutputBuffer;
        if (rp->InputBufferLength < sizeof *in || rp->OutputBufferLength < sizeof *out) { sb->Status = ERROR_INSUFFICIENT_BUFFER; break; }
        PVOID va = in->RequestedVirtualAddress;
        /* P6CACHE = 프레임버퍼를 WC 로 (실기 드라이버와 같음) — 없으면 XP 가 UC 로 매핑해 HV (AMD NPT 는 게스트 메모리 종류를 따른다)
         * 에서 프레임버퍼 쓰기가 캐시 없이 간다 (XP Quake 2 HV 32 fps · 12-13) */
        ULONG len = x->vram, inio = VIDEO_MEMORY_SPACE_MEMORY | VIDEO_MEMORY_SPACE_P6CACHE;
        sb->Status = VideoPortMapMemory(x, x->fb_phys, &len, &inio, &va);
        if (sb->Status != NO_ERROR) break;
        out->VideoRamBase = va;
        out->VideoRamLength = len;
        out->FrameBufferBase = va;
        out->FrameBufferLength = len;
        sb->Information = sizeof *out;
        break; }
    case IOCTL_VIDEO_UNMAP_VIDEO_MEMORY:
        if (rp->InputBufferLength < sizeof(VIDEO_MEMORY)) { sb->Status = ERROR_INSUFFICIENT_BUFFER; break; }
        sb->Status = VideoPortUnmapMemory(x, ((PVIDEO_MEMORY)rp->InputBuffer)->RequestedVirtualAddress, NULL);
        break;
    /* §x1-dd — DirectDraw's user-mode view of the frame buffer (the display DLL's DdMapMemory).  videoprt takes the
     * target process in the VirtualAddress argument when VIDEO_MEMORY_SPACE_USER_MODE is set (the DDK samples' idiom). */
    case IOCTL_VIDEO_SHARE_VIDEO_MEMORY: {
        PVIDEO_SHARE_MEMORY in = (PVIDEO_SHARE_MEMORY)rp->InputBuffer;
        PVIDEO_SHARE_MEMORY_INFORMATION out = (PVIDEO_SHARE_MEMORY_INFORMATION)rp->OutputBuffer;
        if (rp->InputBufferLength < sizeof *in || rp->OutputBufferLength < sizeof *out) { sb->Status = ERROR_INSUFFICIENT_BUFFER; break; }
        if (in->ViewOffset > x->fb_len || in->ViewSize > x->fb_len - in->ViewOffset) { sb->Status = ERROR_INVALID_PARAMETER; break; }
        PHYSICAL_ADDRESS pa = x->fb_phys;
        pa.QuadPart += in->ViewOffset;
        PVOID va = in->ProcessHandle;
        ULONG len = in->ViewSize, inio = VIDEO_MEMORY_SPACE_MEMORY | VIDEO_MEMORY_SPACE_USER_MODE | VIDEO_MEMORY_SPACE_P6CACHE;
        sb->Status = VideoPortMapMemory(x, pa, &len, &inio, &va);
        if (sb->Status != NO_ERROR) { dbg_hex("[bochsvid] SHARE_VIDEO_MEMORY failed=", sb->Status); break; }
        out->SharedViewOffset = in->ViewOffset;
        out->VirtualAddress = va;
        out->SharedViewSize = len;
        sb->Information = sizeof *out;
        break; }
    case IOCTL_VIDEO_UNSHARE_VIDEO_MEMORY: {
        PVIDEO_SHARE_MEMORY in = (PVIDEO_SHARE_MEMORY)rp->InputBuffer;
        if (rp->InputBufferLength < sizeof *in) { sb->Status = ERROR_INSUFFICIENT_BUFFER; break; }
        sb->Status = VideoPortUnmapMemory(x, in->RequestedVirtualAddress, in->ProcessHandle);
        break; }
    case IOCTL_VIDEO_SET_COLOR_REGISTERS: {
        PVIDEO_CLUT c = (PVIDEO_CLUT)rp->InputBuffer;
        if (rp->InputBufferLength < sizeof(VIDEO_CLUT) - sizeof(ULONG) ||
            rp->InputBufferLength < sizeof(VIDEO_CLUT) - sizeof(ULONG) + c->NumEntries * sizeof(ULONG) ||
            (ULONG)c->FirstEntry + c->NumEntries > 256) { sb->Status = ERROR_INVALID_PARAMETER; break; }
        /* 6-bit DAC (DISPI_8BITDAC off).  The entries come ALREADY at the DAC's width: the mode reports
         * NumberRedBits = 6, and the display driver shifts by 8 - ulDACRed before the IOCTL (ReactOS framebuf
         * palette.c `PaletteShift` · the DDK framebuf likewise).  Shifting here again left every 256-colour
         * screen at a quarter of its brightness (12-15 — XP 256-colour compatibility mode, ours and QEMU std). */
        for (ULONG i = 0; i < c->NumEntries; i++) {
            VideoPortWriteRegisterUchar(x->mmio + MMIO_VGA + 0x08, (UCHAR)(c->FirstEntry + i));
            VideoPortWriteRegisterUchar(x->mmio + MMIO_VGA + 0x09, (UCHAR)(c->LookupTable[i].RgbArray.Red   & 0x3F));
            VideoPortWriteRegisterUchar(x->mmio + MMIO_VGA + 0x09, (UCHAR)(c->LookupTable[i].RgbArray.Green & 0x3F));
            VideoPortWriteRegisterUchar(x->mmio + MMIO_VGA + 0x09, (UCHAR)(c->LookupTable[i].RgbArray.Blue  & 0x3F));
        }
        break; }
    case IOCTL_VIDEO_QUERY_PUBLIC_ACCESS_RANGES: {
        PVIDEO_PUBLIC_ACCESS_RANGES p = (PVIDEO_PUBLIC_ACCESS_RANGES)rp->OutputBuffer;
        if (rp->OutputBufferLength < sizeof *p) { sb->Status = ERROR_INSUFFICIENT_BUFFER; break; }
        p->InIoSpace = 0; p->MappedInIoSpace = 0; p->VirtualAddress = x->mmio;
        sb->Information = sizeof *p;
        break; }
    case IOCTL_VIDEO_FREE_PUBLIC_ACCESS_RANGES:
        break;
    default:
        sb->Status = ERROR_INVALID_FUNCTION;
        break;
    }
    return TRUE;
}

static BOOLEAN NTAPI reset_hw(PVOID ext, ULONG cols, ULONG rows)
{
    (void)cols; (void)rows;
    reset_vga((PDEVEXT)ext);
    return FALSE;                                                /* «do an INT 10h mode 3 too» */
}

static VP_STATUS NTAPI get_power(PVOID ext, ULONG id, PVIDEO_POWER_MANAGEMENT p)
{
    (void)ext; (void)id; (void)p;
    return NO_ERROR;
}
static VP_STATUS NTAPI set_power(PVOID ext, ULONG id, PVIDEO_POWER_MANAGEMENT p)
{
    (void)ext; (void)id; (void)p;
    return NO_ERROR;
}
/* ★videoprt calls a miniport PnP only when it has all three of get/set power and this — without it the driver is
 *   «legacy» and DriverEntry fails on a PnP-started device (code 37 · 12-03).  No children (no DDC monitor). */
static VP_STATUS NTAPI get_child(PVOID ext, PVIDEO_CHILD_ENUM_INFO ci, PVIDEO_CHILD_TYPE type, PUCHAR desc, PULONG uid, PULONG unused)
{
    (void)ext; (void)ci; (void)type; (void)desc; (void)uid; (void)unused;
    return ERROR_NO_MORE_DEVICES;
}

ULONG NTAPI DriverEntry(PVOID ctx1, PVOID ctx2)
{
    ULONG rc;
    VIDEO_HW_INITIALIZATION_DATA d;
    VideoPortZeroMemory(&d, sizeof d);
    d.HwInitDataSize = SIZE_OF_WXP_VIDEO_HW_INITIALIZATION_DATA;   /* ★XP videoprt rejects a struct larger than it knows (mingw carries the post-XP Reserved field) — code 37 (12-03) */
    d.AdapterInterfaceType = PCIBus;
    d.HwFindAdapter = find_adapter;
    d.HwInitialize = hw_init;
    d.HwStartIO = start_io;
    d.HwResetHw = reset_hw;
    d.HwGetPowerState = get_power;
    d.HwSetPowerState = set_power;
    d.HwGetVideoChildDescriptor = get_child;
    d.HwDeviceExtensionSize = sizeof(DEVEXT);
    dbg("[bochsvid] DriverEntry\n");
    rc = VideoPortInitialize(ctx1, ctx2, &d, NULL);
    dbg_hex("[bochsvid] VideoPortInitialize=", rc);
    return rc;
}
