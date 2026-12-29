// Video Bios Extensions handlers
//
// Copyright (C) 2012  Kevin O'Connor <kevin@koconnor.net>
// Copyright (C) 2011  Julian Pidancet <julian.pidancet@citrix.com>
// Copyright (C) 2001-2008 the LGPL VGABios developers Team
//
// This file may be distributed under the terms of the GNU LGPLv3 license.

#include "biosvar.h" // GET_GLOBAL
#include "bregs.h" // struct bregs
#include "config.h" // CONFIG_*
#include "output.h" // dprintf
#include "std/vbe.h" // struct vbe_info
#include "string.h" // memset_far
#include "vgabios.h" // get_current_mode
#include "vgahw.h" // vgahw_set_mode
#include "vgautil.h" // handle_104f
#include "x86.h" // inb
#include "stdvga.h" // stdvga_sequ_read

#define VBE_OEM_STRING "SeaBIOS VBE(C) 2011"
#define VBE_VENDOR_STRING "SeaBIOS Developers"
#define VBE_PRODUCT_STRING "SeaBIOS VBE Adapter"
#define VBE_REVISION_STRING "Rev. 1"

u32 VBE_total_memory VAR16 = 256 * 1024;
u32 VBE_capabilities VAR16;
u32 VBE_framebuffer VAR16;
u16 VBE_win_granularity VAR16;
u8 VBE_edid[256] VAR16;

/* The Voodoo3 ROM's identity (vbeinfo-voodoo3-real · docs/ref/vbios/voodoo3-2k11sd-vbeinfo.log):
 * OemSoftwareRev 0201 and three strings.  With «VBE2» the ROM writes them into
 * the caller's OemData — OEM string at +100h, the mode list right after it, then
 * vendor · product · revision — and points there; without it, at itself. */
#define BNS_OEM_STRING "3dfx Interactive, Inc."
#define BNS_PRODUCT_STRING "Voodoo3 2000 "
#define BNS_REVISION_STRING "210-0364-00X"

static u16
vbe_put_string(u16 seg, u16 off, const char *s)
{
    for (;; off++, s++) {
        char c = GET_GLOBAL(*(char*)s);
        SET_FARVAR(seg, *(char*)(u32)off, c);
        if (!c)
            return off + 1;
    }
}

static void
vbe_banshee_strings(u16 seg, struct vbe_info *info, int vbe2)
{
    SET_FARVAR(seg, info->oem_revision, 0x0201);
    if (!vbe2) {
        SET_FARVAR(seg, info->oem_string, SEGOFF(get_global_seg(), (u32)BNS_OEM_STRING));
        SET_FARVAR(seg, info->oem_vendor_string, SEGOFF(get_global_seg(), (u32)BNS_OEM_STRING));
        SET_FARVAR(seg, info->oem_product_string, SEGOFF(get_global_seg(), (u32)BNS_PRODUCT_STRING));
        SET_FARVAR(seg, info->oem_revision_string, SEGOFF(get_global_seg(), (u32)BNS_REVISION_STRING));
        return;
    }
    u16 off = (u16)(u32)info->oem_data;
    SET_FARVAR(seg, info->oem_string, SEGOFF(seg, off));
    off = vbe_put_string(seg, off, BNS_OEM_STRING);
    /* move the list the generic code built in reserved[] after it */
    u16 *src = (void*)info->reserved, *dst = (void*)(u32)off;
    SET_FARVAR(seg, info->video_mode, SEGOFF(seg, off));
    for (;;) {
        u16 m = GET_FARVAR(seg, *src);
        SET_FARVAR(seg, *dst, m);
        SET_FARVAR(seg, *src, 0);
        src++; dst++;
        if (m == 0xffff)
            break;
    }
    off = (u16)(u32)dst;
    SET_FARVAR(seg, info->oem_vendor_string, SEGOFF(seg, off));
    off = vbe_put_string(seg, off, BNS_OEM_STRING);
    SET_FARVAR(seg, info->oem_product_string, SEGOFF(seg, off));
    off = vbe_put_string(seg, off, BNS_PRODUCT_STRING);
    SET_FARVAR(seg, info->oem_revision_string, SEGOFF(seg, off));
    vbe_put_string(seg, off, BNS_REVISION_STRING);
}

static void
vbe_104f00(struct bregs *regs)
{
    u16 seg = regs->es;
    struct vbe_info *info = (void*)(regs->di+0);
    size_t info_size = offsetof(struct vbe_info, oem_data);

    if (GET_FARVAR(seg, info->signature) == VBE2_SIGNATURE) {
        dprintf(4, "Get VBE Controller: VBE2 Signature found\n");
        info_size = sizeof(*info);
    } else if (GET_FARVAR(seg, info->signature) == VESA_SIGNATURE) {
        dprintf(4, "Get VBE Controller: VESA Signature found\n");
    } else {
        dprintf(4, "Get VBE Controller: Invalid Signature\n");
    }

    memset_far(seg, info, 0, info_size);

    SET_FARVAR(seg, info->signature, VESA_SIGNATURE);

    /* The period cards report what their real ROMs report — VBE 1.2, banked
     * only (GD5446 · 86c764x1 · 86c375_1, measured by tools/vbeinfo-diff.py).
     * VBE 3.0 + LFB is the basic card's promise alone (CONFIG_VGA_BOCHS,
     * .config-vga-bochs) — docs/device/VBE-ROM-DIFF.md. */
    /* The Voodoo3 ROM (2k11sd) is VBE 3.0 with an LFB — DESIGN-P4-CLASS V8.1. */
    SET_FARVAR(seg, info->version, (CONFIG_VGA_BOCHS || CONFIG_VGA_BANSHEE) ? 0x0300 : 0x0102);

    SET_FARVAR(seg, info->oem_string,
            SEGOFF(get_global_seg(), (u32)VBE_OEM_STRING));
    SET_FARVAR(seg, info->capabilities, GET_GLOBAL(VBE_capabilities));

    /* We generate our mode list in the reserved field of the info block */
    u16 *destmode = (void*)info->reserved;
    SET_FARVAR(seg, info->video_mode, SEGOFF(seg, (u32)destmode));

    /* Total memory (in 64k blocks) */
    SET_FARVAR(seg, info->total_memory
               , GET_GLOBAL(VBE_total_memory) / (64*1024));

    SET_FARVAR(seg, info->oem_vendor_string,
            SEGOFF(get_global_seg(), (u32)VBE_VENDOR_STRING));
    SET_FARVAR(seg, info->oem_product_string,
            SEGOFF(get_global_seg(), (u32)VBE_PRODUCT_STRING));
    SET_FARVAR(seg, info->oem_revision_string,
            SEGOFF(get_global_seg(), (u32)VBE_REVISION_STRING));

    /* Fill list of modes */
    u16 *last = (void*)&info->reserved[sizeof(info->reserved)];
    vgahw_list_modes(seg, destmode, last - 1);

    if (CONFIG_VGA_BANSHEE)
        vbe_banshee_strings(seg, info, info_size == sizeof(*info));

    regs->ax = 0x004f;
}

static void
vbe_104f01(struct bregs *regs)
{
    u16 seg = regs->es;
    struct vbe_mode_info *info = (void*)(regs->di+0);
    u16 mode = regs->cx;

    dprintf(1, "VBE mode info request: %x\n", mode);

    /* No VBE mode info exists for the standard VGA mode numbers (0x00-0x13).
     * vgahw_find_mode() falls back to the stdvga table for them, and the
     * block we would then build describes mode 0x13 as a 320x200x8 packed
     * mode with a linear framebuffer at the PCI BAR -- which it is not.
     * The real Cirrus GD5446 VBIOS (86Box oracle, 5446bv.vbi) answers 0x4F01
     * on 0x13 with AX=0x014F; it accepts 0x6A, a VESA-defined mode number,
     * so the cut is at the standard-VGA range rather than at 0x100.
     * Mode SETTING (0x4F02) is unaffected -- a legacy mode number there is
     * legal and still resolves through the same fallback. */
    if ((mode & ~MF_VBEFLAGS) < 0x14) {
        dprintf(1, "VBE mode %x is a standard VGA mode - no VBE info\n", mode);
        regs->ax = 0x014f;
        return;
    }

    struct vgamode_s *vmode_g = vgahw_find_mode(mode & ~MF_VBEFLAGS);
    if (! vmode_g) {
        dprintf(1, "VBE mode %x not found\n", mode);
        regs->ax = 0x014f;
        return;
    }

    memset_far(seg, info, 0, sizeof(*info));

    // Basic information about video controller.
    u32 win_granularity = vgahw_win_granularity(vmode_g);
    SET_FARVAR(seg, info->winA_attributes,
               (win_granularity ? VBE_WINDOW_ATTRIBUTE_RELOCATABLE : 0) |
               VBE_WINDOW_ATTRIBUTE_READABLE |
               VBE_WINDOW_ATTRIBUTE_WRITEABLE);
    SET_FARVAR(seg, info->winB_attributes, 0);
    u8 memmodel = GET_GLOBAL(vmode_g->memmodel);
    u16 win_size = 64; /* Bank size 64K */
    /* Text modes: the window is the 32KB B800 one (the S3 ROMs, 86c764x1 /
     * 86c375_1, report granularity = size = 32 there). */
    if (memmodel == MM_TEXT && GET_GLOBAL(vmode_g->sstart) == SEG_CTEXT)
        win_granularity = win_size = 32;
    SET_FARVAR(seg, info->win_granularity, win_granularity);
    SET_FARVAR(seg, info->win_size, win_size);
    SET_FARVAR(seg, info->winA_seg, GET_GLOBAL(vmode_g->sstart));
    /* The S3 ROMs report window B at the same segment as A (attributes 0 —
     * not readable or writeable); the Cirrus ROM reports 0. */
    SET_FARVAR(seg, info->winB_seg, (CONFIG_VGA_S3TRIO64 || CONFIG_VGA_S3VIRGE)
                                    ? GET_GLOBAL(vmode_g->sstart) : 0x0);
    extern void entry_104f05(void);
    SET_FARVAR(seg, info->win_func_ptr
               , SEGOFF(get_global_seg(), (u32)entry_104f05));
    /* The GD5428 ROM gives its text modes no window function (0:0). */
    if (CONFIG_VGA_CIRRUS && memmodel == MM_TEXT)
        SET_FARVAR(seg, info->win_func_ptr, SEGOFF(0, 0));
    // Basic information about mode.
    int width = GET_GLOBAL(vmode_g->width);
    int height = GET_GLOBAL(vmode_g->height);
    int linesize = vgahw_minimum_linelength(vmode_g);
    SET_FARVAR(seg, info->bytes_per_scanline, linesize);
    SET_FARVAR(seg, info->xres, width);
    SET_FARVAR(seg, info->yres, height);
    SET_FARVAR(seg, info->xcharsize, GET_GLOBAL(vmode_g->cwidth));
    SET_FARVAR(seg, info->ycharsize, GET_GLOBAL(vmode_g->cheight));
    int depth = GET_GLOBAL(vmode_g->depth);
    SET_FARVAR(seg, info->bits_per_pixel, depth);
    SET_FARVAR(seg, info->mem_model, memmodel);
    SET_FARVAR(seg, info->reserved0, 1);

    // Mode specific info.  The card ROMs (Cirrus GD5446, S3 86c764x1 / 86c375_1,
    // all VBE 1.2) are the reference — docs/device/VBE-ROM-DIFF.md.
    // ★NOT_VGA_COMPATIBLE is never set by them: these modes keep the VGA register
    //   file and the banked A000 window.
    u16 mode_attr = VBE_MODE_ATTRIBUTE_SUPPORTED |
                    VBE_MODE_ATTRIBUTE_EXTENDED_INFORMATION_AVAILABLE |
                    VBE_MODE_ATTRIBUTE_COLOR_MODE |
                    VBE_MODE_ATTRIBUTE_GRAPHICS_MODE;
    // The basic card's DISPI modes really are not VGA-register modes (upstream).
    if (CONFIG_VGA_BOCHS)
        mode_attr |= VBE_MODE_ATTRIBUTE_NOT_VGA_COMPATIBLE;
    u32 framebuffer = 0;
    int planes = 1, banks = 1;
    // Image pages = whole frames that fit, minus the visible one — no 64KB
    // rounding of a frame (the ROMs count 640x480x8 in 4MB as 12, not 11).
    u32 pagemem = GET_GLOBAL(VBE_total_memory);
    u32 pages = 1;
    switch (memmodel) {
    case MM_TEXT:
        mode_attr &= ~VBE_MODE_ATTRIBUTE_GRAPHICS_MODE;
        mode_attr |= VBE_MODE_ATTRIBUTE_TTY_BIOS_SUPPORT;
        if (GET_GLOBAL(vmode_g->sstart) == SEG_MTEXT)
            mode_attr &= ~VBE_MODE_ATTRIBUTE_COLOR_MODE;
        if (GET_GLOBAL(vmode_g->sstart) == SEG_CTEXT && !CONFIG_VGA_CIRRUS)
            planes = 4;                 /* the S3 ROMs: text is the 4-plane VGA layout */
        pages = 2;                      /* unchanged — the S3 ROMs' text count is not derived */
        /* The GD5428 ROM (CL-GD542X 1.41, the only Cirrus table with text modes):
         * 1 plane, and the pages of its 32 KB B800 buffer — 132x25 → 4 (field 3),
         * 132x43 → 2 (field 1).  vbeinfo-cl5428-real, 2026-11-20. */
        if (CONFIG_VGA_CIRRUS)
            pages = (32*1024) / (width * height * 2);
        /* The Voodoo3 ROM: one plane, the pages of a 64 KB B800-based buffer
         * (80x60 → 6 · 132x25 → 9 · 132x43 → 5 · 132x50/60 → 4). */
        if (CONFIG_VGA_BANSHEE) {
            planes = 1;
            pages = (64*1024) / (width * height * 2);
        }
        break;
    case MM_CGA:
        pages = 2;
        banks = 2;
        SET_FARVAR(seg, info->bank_size, 8);
        break;
    case MM_PLANAR:
        planes = 4;
        pagemem /= 4;
        /* The Trio64 ROM counts a plane as 256KB (the VGA-compatible planar
         * reach); the Cirrus and ViRGE ROMs count the full quarter. */
        if (CONFIG_VGA_S3TRIO64 && pagemem > 256*1024)
            pagemem = 256*1024;
        pages = pagemem / (height * linesize);
        if (CONFIG_VGA_BANSHEE)
            pages = 1;      /* the Voodoo3 ROM: 800x600x4 → 0 image pages */
        break;
    default:
        /* LFB is advertised by the basic card only (VBE 2.0+ field; see 4F00).
         * VBE_framebuffer itself stays set — vgafb.c draws through it. */
        framebuffer = (CONFIG_VGA_BOCHS || CONFIG_VGA_BANSHEE) ? GET_GLOBAL(VBE_framebuffer) : 0;
        if (framebuffer)
            mode_attr |= VBE_MODE_ATTRIBUTE_LINEAR_FRAME_BUFFER_MODE;
        pages = pagemem / (height * linesize);
        break;
    }
    /* TTY output through the BIOS — the Cirrus ROM claims it on its 4/8bpp
     * modes up to 1152 wide, the S3 ROMs only on planar 800x600. */
    /* the Voodoo3 ROM claims it on every graphics mode (attributes 9F / 1F) */
    if (CONFIG_VGA_BANSHEE && memmodel != MM_TEXT)
        mode_attr |= VBE_MODE_ATTRIBUTE_TTY_BIOS_SUPPORT;
    if (memmodel == MM_PACKED || memmodel == MM_PLANAR) {
        /* the GD5428 ROM claims it on all of them, 1280 included */
        if (CONFIG_VGA_CIRRUS ? (CONFIG_VGA_CIRRUS_5428 || width <= 1152)
            : ((CONFIG_VGA_S3TRIO64 || CONFIG_VGA_S3VIRGE)
               && memmodel == MM_PLANAR && width <= 800))
            mode_attr |= VBE_MODE_ATTRIBUTE_TTY_BIOS_SUPPORT;
    }
    /* The Voodoo3 ROM does not cap the count: it keeps its low byte (320x240x8 in
     * 16 MB → D9h · 320x200x8 → 261 → 05h). */
    if (pages > 128 && !CONFIG_VGA_BANSHEE)
        pages = 128;
    SET_FARVAR(seg, info->mode_attributes, mode_attr);
    SET_FARVAR(seg, info->planes, planes);
    SET_FARVAR(seg, info->pages, pages ? pages - 1 : 0);
    SET_FARVAR(seg, info->banks, banks);

    // Pixel color breakdown
    u8 r_size, r_pos, g_size, g_pos, b_size, b_pos, a_size, a_pos;
    switch (depth) {
    case 15: r_size = 5; r_pos = 10; g_size = 5; g_pos = 5;
             b_size = 5; b_pos = 0;
             /* the Cirrus ROM leaves bit 15 undescribed (0/0); the S3 ROMs give 1/15 */
             a_size = CONFIG_VGA_CIRRUS ? 0 : 1; a_pos = CONFIG_VGA_CIRRUS ? 0 : 15; break;
    case 16: r_size = 5; r_pos = 11; g_size = 6; g_pos = 5;
             b_size = 5; b_pos = 0; a_size = 0; a_pos = 0; break;
    case 24: r_size = 8; r_pos = 16; g_size = 8; g_pos = 8;
             b_size = 8; b_pos = 0; a_size = 0; a_pos = 0; break;
    case 32: r_size = 8; r_pos = 16; g_size = 8; g_pos = 8;
             b_size = 8; b_pos = 0; a_size = 8; a_pos = 24;
             /* DirectColorModeInfo stays 0 — the S3 ROMs do not claim the
              * reserved byte usable */
             break;
    default: r_size = 0; r_pos = 0; g_size = 0; g_pos = 0;
             b_size = 0; b_pos = 0; a_size = 0; a_pos = 0; break;
    }
    SET_FARVAR(seg, info->red_size, r_size);
    SET_FARVAR(seg, info->red_pos, r_pos);
    SET_FARVAR(seg, info->green_size, g_size);
    SET_FARVAR(seg, info->green_pos, g_pos);
    SET_FARVAR(seg, info->blue_size, b_size);
    SET_FARVAR(seg, info->blue_pos, b_pos);
    SET_FARVAR(seg, info->alpha_size, a_size);
    SET_FARVAR(seg, info->alpha_pos, a_pos);

    /* The Voodoo3 ROM (VBE 3.0) fills the 3.0 fields on every mode, LFB or not:
     * LinBytesPerScanLine · Bnk/LinNumberOfImagePages = NumberOfImagePages ·
     * MaxPixelClock 160 MHz (graphics) / 40 MHz (text). */
    if (CONFIG_VGA_BANSHEE) {
        SET_FARVAR(seg, info->linear_bytes_per_scanline, linesize);
        SET_FARVAR(seg, info->bank_pages, pages ? pages - 1 : 0);
        SET_FARVAR(seg, info->linear_pages, pages ? pages - 1 : 0);
        SET_FARVAR(seg, info->pixclock_max, memmodel == MM_TEXT ? 40000000 : 160000000);
    }

    // Linear framebuffer info.
    if (framebuffer) {
        SET_FARVAR(seg, info->phys_base, framebuffer);

        SET_FARVAR(seg, info->reserved1, 0);
        SET_FARVAR(seg, info->reserved2, 0);
        SET_FARVAR(seg, info->linear_bytes_per_scanline, linesize);
        if (!CONFIG_VGA_BANSHEE)
            SET_FARVAR(seg, info->linear_pages, 0);
        SET_FARVAR(seg, info->linear_red_size, r_size);
        SET_FARVAR(seg, info->linear_red_pos, r_pos);
        SET_FARVAR(seg, info->linear_green_size, g_size);
        SET_FARVAR(seg, info->linear_green_pos, g_pos);
        SET_FARVAR(seg, info->linear_blue_size, b_size);
        SET_FARVAR(seg, info->linear_blue_pos, b_pos);
        SET_FARVAR(seg, info->linear_alpha_size, a_size);
        SET_FARVAR(seg, info->linear_alpha_pos, a_pos);
    }

    regs->ax = 0x004f;
}

static void
vbe_104f02(struct bregs *regs)
{
    dprintf(1, "VBE mode set: %x\n", regs->bx);

    int mode = regs->bx & ~MF_VBEFLAGS;
    int flags = regs->bx & MF_VBEFLAGS;
    /* The period card ROMs (GD5446 · 86c764x1 · 86c375_1 — VBE 1.2, banked
     * only) refuse a set with D14 (linear framebuffer) with AX=014F and leave
     * the current mode untouched — every mode number, VESA and card-own alike
     * (tools/tests/device/vbeinfo.c, the LF lines; 2026-10-21).  Accepting it
     * handed the caller a "linear" mode whose PhysBasePtr is 0. */
    if ((CONFIG_VGA_CIRRUS || CONFIG_VGA_S3TRIO64 || CONFIG_VGA_S3VIRGE)
        && (flags & MF_LINEARFB)) {
        regs->ax = 0x014f;
        return;
    }
    /* The Voodoo3 ROM keeps the VESA number of a mode set by its native one (4F03). */
    if (CONFIG_VGA_BANSHEE)
        mode = banshee_vesa_number(mode);
    int ret = vga_set_mode(mode, flags);
    /* D11: the VBE 3.0 CRTCInfoBlock at ES:DI (refresh-rate control) — the Voodoo3 ROM
     * lays it over the mode it just set (C000:2DC8). */
    if (CONFIG_VGA_BANSHEE && !ret && (flags & MF_CUSTOMCRTC))
        banshee_set_crtcinfo(regs->es, (void*)(regs->di + 0));

    regs->ah = ret;
    regs->al = 0x4f;
}

static void
vbe_104f03(struct bregs *regs)
{
    regs->bx = GET_BDA_EXT(vbe_mode);
    dprintf(1, "VBE current mode=%x\n", regs->bx);
    regs->ax = 0x004f;
}

static void
vbe_104f04(struct bregs *regs)
{
    u16 seg = regs->es;
    void *data = (void*)(regs->bx+0);
    u16 states = regs->cx;
    u8 cmd = regs->dl;
    if (states & ~0x0f || cmd > 2)
        goto fail;
    int ret = vgahw_save_restore(states | (cmd<<8), seg, data);
    if (ret < 0)
        goto fail;
    if (cmd == 0)
        regs->bx = DIV_ROUND_UP(ret, 64);
    regs->ax = 0x004f;
    return;
fail:
    regs->ax = 0x014f;
}

void VISIBLE16
vbe_104f05(struct bregs *regs)
{
    if (regs->bh > 1 || regs->bl > 1)
        goto fail;
    if ((GET_BDA_EXT(vbe_mode) & MF_LINEARFB) && !CONFIG_VGA_BANSHEE) {
        regs->ah = VBE_RETURN_STATUS_INVALID;
        return;
    }
    struct vgamode_s *curmode_g = get_current_mode();
    if (! curmode_g)
        goto fail;
    if (regs->bh) {
        int ret = vgahw_get_window(curmode_g, regs->bl);
        if (ret < 0)
            goto fail;
        regs->dx = ret;
        regs->ax = 0x004f;
        return;
    }
    int ret = vgahw_set_window(curmode_g, regs->bl, regs->dx);
    if (ret)
        goto fail;
    regs->ax = 0x004f;
    return;
fail:
    regs->ax = 0x014f;
}

static void
vbe_104f06(struct bregs *regs)
{
    if (regs->bl > 0x02)
        goto fail;
    struct vgamode_s *curmode_g = get_current_mode();
    if (! curmode_g)
        goto fail;
    int bpp = vga_bpp(curmode_g);

    if (regs->bl == 0x00) {
        int ret = vgahw_set_linelength(curmode_g
                                       , DIV_ROUND_UP(regs->cx * bpp, 8));
        if (ret)
            goto fail;
    } else if (regs->bl == 0x02) {
        int ret = vgahw_set_linelength(curmode_g, regs->cx);
        if (ret)
            goto fail;
    }
    int linelength = vgahw_get_linelength(curmode_g);
    if (linelength < 0)
        goto fail;

    regs->bx = linelength;
    regs->cx = (linelength * 8) / bpp;
    /* The Voodoo3 ROM: a text line is 8 pixels a cell (CX = BX * 4) and the lines are
     * those of the 32 KB B800 buffer; an 800x600x4 line those of the 64 KB window. */
    if (CONFIG_VGA_BANSHEE && GET_GLOBAL(curmode_g->memmodel) == MM_TEXT) {
        regs->cx = linelength * 4;
        regs->dx = (32*1024) / linelength;
        regs->ax = 0x004f;
        return;
    }
    if (CONFIG_VGA_BANSHEE && GET_GLOBAL(curmode_g->memmodel) == MM_PLANAR) {
        regs->dx = (64*1024) / linelength;
        regs->ax = 0x004f;
        return;
    }
    /* A planar mode's line length is per plane: lines = one plane's share of
     * memory / pitch (the card ROMs answer 800x600x4 in 4MB with 28F5h). */
    u32 linemem = GET_GLOBAL(VBE_total_memory);
    if (GET_GLOBAL(curmode_g->memmodel) == MM_PLANAR)
        linemem /= 4;
    regs->dx = linemem / linelength;
    regs->ax = 0x004f;
    return;
fail:
    regs->ax = 0x014f;
}

static void
vbe_104f07(struct bregs *regs)
{
    struct vgamode_s *curmode_g = get_current_mode();
    if (! curmode_g)
        goto fail;
    int bpp = vga_bpp(curmode_g);
    int linelength = vgahw_get_linelength(curmode_g);
    if (linelength < 0)
        goto fail;

    int ret;
    switch (regs->bl) {
    case 0x80:
    case 0x00:
        ret = vgahw_set_displaystart(
            curmode_g, DIV_ROUND_UP(regs->cx * bpp, 8) + linelength * regs->dx);
        if (ret)
            goto fail;
        break;
    case 0x01:
        ret = vgahw_get_displaystart(curmode_g);
        if (ret < 0)
            goto fail;
        regs->dx = ret / linelength;
        regs->cx = (ret % linelength) * 8 / bpp;
        break;
    default:
        goto fail;
    }
    regs->ax = 0x004f;
    return;
fail:
    regs->ax = 0x014f;
}

static void
vbe_104f08(struct bregs *regs)
{
    struct vgamode_s *curmode_g = get_current_mode();
    if (! curmode_g)
        goto fail;
    u8 memmodel = GET_GLOBAL(curmode_g->memmodel);
    if (memmodel == MM_DIRECT || memmodel == MM_YUV) {
        regs->ax = 0x034f;
        return;
    }
    if (regs->bl > 1)
        goto fail;
    if (regs->bl == 0) {
        int ret = vgahw_set_dacformat(curmode_g, regs->bh);
        if (ret < 0)
            goto fail;
    }
    int ret = vgahw_get_dacformat(curmode_g);
    if (ret < 0)
        goto fail;
    regs->bh = ret;
    regs->ax = 0x004f;
    return;
fail:
    regs->ax = 0x014f;
}

/* «Function not supported» the way each card ROM says it (s3vdump/clvdump
 * «probe 4F20», 2026-10-29): the GD5446 ROM returns with AX untouched, both S3
 * ROMs return AX=4F00.  Neither is the 0100 the generic code used. */
static void
vbe_104fXX(struct bregs *regs)
{
    debug_stub(regs);
    if (CONFIG_VGA_CIRRUS)
        return;
    /* Voodoo3 (2k11sd C000:343A): AL < 16h through its table — the empty slots
     * (0C-0F · 11-14) return with AX untouched; past the table AX=0100. */
    if (CONFIG_VGA_BANSHEE) {
        if (regs->al >= 0x16)
            regs->ax = 0x0100;
        return;
    }
    if (CONFIG_VGA_S3TRIO64 || CONFIG_VGA_S3VIRGE) {
        regs->ax = 0x4f00;
        return;
    }
    regs->ax = 0x0100;
}

static void
vbe_104f09(struct bregs *regs)
{
    if (!CONFIG_VGA_STDVGA_PORTS) {
        // DAC palette support only available on devices with stdvga ports
        regs->ax = 0x0100;
        return;
    }

    struct vgamode_s *curmode_g = get_current_mode();
    if (! curmode_g)
        goto fail;
    u8 memmodel = GET_GLOBAL(curmode_g->memmodel);
    u8 depth = GET_GLOBAL(curmode_g->depth);
    if (memmodel == MM_DIRECT || memmodel == MM_YUV || depth > 8) {
        regs->ax = 0x034f;
        return;
    }
    if (regs->dh)
        goto fail;
    u8 start = regs->dl;
    int count = regs->cx;
    int max_colors = 1 << depth;
    if (start + count > max_colors)
        goto fail;
    u16 seg = regs->es;
    struct vbe_palette_entry *data_far = (void*)(regs->di+0);
    int i;
    switch (regs->bl) {
    case 0x80:
    case 0x00:
#if MODESEGMENT == 1
        /* ★OSA §dac-outs (12-19 · stdvga.c's peer) — the index once, then 32 colours at a time reordered to R G B on the stack
         *   (96 bytes) and sent with one `rep outsb`: the DAC's write index advances after every third data byte.  The 4 OUTs a
         *   colour were 1024 exits a palette on a hypervisor without coalesced ports — DOS Quake (VGA 13h · VBE 4F09) spent
         *   half its timedemo here on WHPX (Trio64 HV 520 fps <-> Linux 1006 with 3C8-3C9 coalesced).
         * Not in virtual-8086 mode (§dac-v86 · stdvga.c). */
        if (!(cr0_vm86_read() & CR0_PE)) {
            if (count <= 0)
                break;
            outb(start, VGAREG_DAC_WRITE_ADDRESS);
            for (i = 0; i < count; ) {
                u8 buf[32 * 3];
                int n = count - i < 32 ? count - i : 32, j;
                for (j = 0; j < n; j++) {
                    struct vbe_palette_entry rgb = GET_FARVAR(seg, data_far[i + j]);
                    buf[j * 3] = rgb.red; buf[j * 3 + 1] = rgb.green; buf[j * 3 + 2] = rgb.blue;
                }
                SET_SEG(ES, GET_SEG(SS));
                outsb(VGAREG_DAC_DATA, buf, (u32)n * 3);
                i += n;
            }
            break;
        }
#endif
        for (i = 0; i < count; i++) {
            struct vbe_palette_entry rgb = GET_FARVAR(seg, data_far[i]);
            stdvga_dac_write(start + i, rgb);
        }
        break;
    case 0x01:
        for (i = 0; i < count; i++) {
            struct vbe_palette_entry rgb = stdvga_dac_read(start + i);
            SET_FARVAR(seg, data_far[i], rgb);
        }
        break;
    default:
        goto fail;
    }
    regs->ax = 0x004f;
    return;
fail:
    regs->ax = 0x014f;
}

static void
vbe_104f0a(struct bregs *regs)
{
    /* The Voodoo3 ROM (C000:31DE) hands out its protected-mode table for any BL. */
    if (CONFIG_VGA_BANSHEE) {
        extern u8 bns_pm_table[], bns_pm_table_end[];
        regs->es = get_global_seg();
        regs->di = (u32)bns_pm_table;
        regs->cx = bns_pm_table_end - bns_pm_table;
        regs->ax = 0x004f;
        return;
    }
    vbe_104fXX(regs);   /* no PM interface — answered like any unknown function */
}

/* 4F0Bh BL=00 «get nearest pixel clock» — the Voodoo3 ROM (C000:31EA) answers it
 * for BL=00 alone (else 014F), ignoring the mode in DX. */
static void
vbe_104f0b(struct bregs *regs)
{
    if (regs->bl) {
        regs->ax = 0x014f;
        return;
    }
    regs->ecx = banshee_vbe_pixclock(regs->ecx);
    regs->ax = 0x004f;
}

/* §s3-dpms — VBE/PM on the S3 card ROMs (Trio64 86c764x1 · ViRGE 86c375), as
 * s3vdump pm_pass measured them (2026-11-12, mode 03h and 101h, both ROMs):
 *   BL=00  BX=0710 (standby · suspend · off; VBE/PM 1.0)
 *   BL=01  BH=01/02/04 → SR01 b5 (screen off) · SR0D[7:4] = 1/4/5 (sync off:
 *          HSYNC · VSYNC · both) · SR18 b5; BH=00 clears all three, SR0D[3:0]
 *          kept (ViRGE leaves 02 there)
 *   BL=02  BH = the state back
 * Not reproduced: the Trio64 ROM answers BH=00 with AX=014F (registers still
 * restored) while a VBE mode is set; mode 03h answers 004F — one mode
 * measured, condition not pinned down.  The ROM's handling of other BH values
 * and of the SR08 lock was not measured: here other BH are refused and SR08 is
 * put back as found. */
static void
vbe_104f10_s3(struct bregs *regs)
{
    u8 bh = regs->bh, sr08, d;
    switch (regs->bl) {
    case 0x00:
        regs->bx = 0x0710;
        break;
    case 0x01:
        if (bh != 0 && bh != 1 && bh != 2 && bh != 4) { regs->ax = 0x014f; return; }
        d = bh == 1 ? 0x10 : bh == 2 ? 0x40 : bh == 4 ? 0x50 : 0x00;
        sr08 = stdvga_sequ_read(0x08);
        stdvga_sequ_write(0x08, 0x06);
        stdvga_sequ_write(0x01, (stdvga_sequ_read(0x01) & ~0x20) | (bh ? 0x20 : 0));
        stdvga_sequ_write(0x0d, (stdvga_sequ_read(0x0d) & 0x0f) | d);
        stdvga_sequ_write(0x18, (stdvga_sequ_read(0x18) & ~0x20) | (bh ? 0x20 : 0));
        stdvga_sequ_write(0x08, sr08);
        break;
    case 0x02:
        sr08 = stdvga_sequ_read(0x08);
        stdvga_sequ_write(0x08, 0x06);
        d = stdvga_sequ_read(0x0d) & 0xf0;
        stdvga_sequ_write(0x08, sr08);
        regs->bh = d == 0x10 ? 1 : d == 0x40 ? 2 : d == 0x50 ? 4 : 0;
        break;
    default:
        regs->ax = 0x014f;
        return;
    }
    regs->ax = 0x004f;
}

static void
vbe_104f10(struct bregs *regs)
{
    if (CONFIG_VGA_CIRRUS) {        /* the card ROM's own VBE/PM (clext.c) */
        clext_vbe_pm(regs);
        return;
    }
    if (CONFIG_VGA_S3TRIO64 || CONFIG_VGA_S3VIRGE) {
        vbe_104f10_s3(regs);
        return;
    }
    if (CONFIG_VGA_BANSHEE) {
        banshee_vbe_pm(regs);
        return;
    }
    switch (regs->bl) {
    case 0x00:
        regs->bx = 0x0f30;
        break;
    case 0x01:
        MASK_BDA_EXT(flags, BF_PM_MASK, regs->bh & BF_PM_MASK);
        break;
    case 0x02:
        regs->bh = GET_BDA_EXT(flags) & BF_PM_MASK;
        break;
    default:
        regs->ax = 0x014f;
        return;
    }
    regs->ax = 0x004f;
}

/* DDC2B master on the card's pins — SR8 (GD5446) · serial port E8h (ViRGE). */
static void
ddc_set(int scl, int sda)
{
    u8 v = (sda ? 2 : 0) | (scl ? 1 : 0);
    if (CONFIG_VGA_CIRRUS)
        stdvga_sequ_write(0x08, 0x40 | v);
    else
        outb(0x10 | v, 0xE8);
}

static int
ddc_sda(void)
{
    if (CONFIG_VGA_CIRRUS)
        return (stdvga_sequ_read(0x08) & 0x80) != 0;
    return (inb(0xE8) & 0x08) != 0;
}

static u8
ddc_open(u8 *sr6)
{
    if (!CONFIG_VGA_CIRRUS)
        return inb(0xE8) & 0x13;
    *sr6 = stdvga_sequ_read(0x06);
    stdvga_sequ_write(0x06, 0x12);
    return stdvga_sequ_read(0x08);
}

static void
ddc_close(u8 keep, u8 sr6)
{
    if (!CONFIG_VGA_CIRRUS) {
        outb(keep, 0xE8);
        return;
    }
    stdvga_sequ_write(0x08, keep);
    stdvga_sequ_write(0x06, sr6 == 0x12 ? 0x12 : 0x00);
}

static void
ddc_start(void)
{
    ddc_set(1, 1); ddc_set(1, 0); ddc_set(0, 0);
}

static void
ddc_stop(void)
{
    ddc_set(0, 0); ddc_set(1, 0); ddc_set(1, 1);
}

static int
ddc_put(u8 b)
{
    int i, ack;
    for (i = 7; i >= 0; i--) {
        int bit = (b >> i) & 1;
        ddc_set(0, bit); ddc_set(1, bit); ddc_set(0, bit);
    }
    ddc_set(0, 1); ddc_set(1, 1);
    ack = !ddc_sda();
    ddc_set(0, 1);
    return ack;
}

static u8
ddc_get(int ack)
{
    int i;
    u8 b = 0;
    for (i = 0; i < 8; i++) {
        ddc_set(0, 1); ddc_set(1, 1);
        b = (b << 1) | ddc_sda();
        ddc_set(0, 1);
    }
    ddc_set(0, ack ? 0 : 1); ddc_set(1, ack ? 0 : 1); ddc_set(0, 1);
    return b;
}

static int
ddc_probe(void)
{
    ddc_start();
    int ack = ddc_put(0xA0);
    ddc_stop();
    return ack;
}

static int
ddc_read_edid(u16 seg, u16 di)
{
    int i;
    ddc_start();
    if (!ddc_put(0xA0) || !ddc_put(0)) {
        ddc_stop();
        return 0;
    }
    ddc_start();
    if (!ddc_put(0xA1)) {
        ddc_stop();
        return 0;
    }
    for (i = 0; i < 128; i++)
        SET_FARVAR(seg, *(u8*)(u32)(u16)(di + i), ddc_get(i != 127));
    ddc_stop();
    return 1;
}

static void
vbe_104f15(struct bregs *regs)
{
    /* VBE/DDC as each card ROM answers it (86Box with the card's real ROM, ddctest).
     *   Trio64: 00 → 004F BX=0000 (no DDC level) · anything else → 014F
     *   GD5446: reads the monitor through SR8.  00 → 004F BX=0002 (DDC2)
     *   ViRGE:  reads it through the serial port.  00 → 004F BX=0102 · 01 ignores DX
     * The ROMs read the pins, so with no monitor they fail — GD5446: 01 → 014F
     * BX=0000 · 00 → not a function it knows (AX untouched); ViRGE: 014F for
     * both (s3vdump, measured on a machine with nothing on the pins).  Ours always
     * has a monitor, but the code path is the same one. */
    if (CONFIG_VGA_BANSHEE) {
        banshee_vbe_ddc(regs);
        return;
    }
    if (CONFIG_VGA_S3TRIO64) {
        if (regs->bl == 0x00) {
            regs->bx = 0x0000;
            regs->ax = 0x004f;
        } else {
            regs->ax = 0x014f;
        }
        return;
    }
    if (CONFIG_VGA_S3VIRGE || CONFIG_VGA_CIRRUS) {
        if (CONFIG_VGA_CIRRUS && regs->bl == 0x01 && regs->dx != 0) {
            vbe_104fXX(regs);       /* the GD5446 ROM knows block 0 only: AX untouched, no bytes */
            return;
        }
        u8 sr6 = 0, keep = ddc_open(&sr6);
        int ok = (regs->bl == 0x00) ? ddc_probe()
               : (regs->bl == 0x01) ? ddc_read_edid(regs->es, regs->di) : 0;
        ddc_close(keep, sr6);
        if (ok) {
            if (regs->bl == 0x00)
                regs->bx = CONFIG_VGA_CIRRUS ? 0x0002 : 0x0102;
            regs->ax = 0x004f;
        } else if (CONFIG_VGA_S3VIRGE) {
            regs->ax = 0x014f;
        } else if (regs->bl == 0x01) {
            regs->bx = 0x0000;      /* the ROM clears BX on the way out */
            regs->ax = 0x014f;
        } else
            vbe_104fXX(regs);
        return;
    }

    int offset;

    switch (regs->bl) {
    case 0x00:
        if (GET_GLOBAL(VBE_edid[0]) != 0x00 ||
            GET_GLOBAL(VBE_edid[1]) != 0xff)
            goto err;
        regs->bx = 0x0103;
        break;
    case 0x01:
        offset = regs->dx * 128;
        if (offset >= sizeof(VBE_edid))
            goto err;
        memcpy_far(regs->es, (void*)(regs->di+0),
                   get_global_seg(), VBE_edid + offset,
                   128);
        break;
    err:
    default:
        regs->ax = 0x014f;
        return;
    }
    regs->ax = 0x004f;
}


void noinline
handle_104f(struct bregs *regs)
{
    if (!CONFIG_VGA_VBE) {
        vbe_104fXX(regs);
        return;
    }

    switch (regs->al) {
    case 0x00: vbe_104f00(regs); break;
    case 0x01: vbe_104f01(regs); break;
    case 0x02: vbe_104f02(regs); break;
    case 0x03: vbe_104f03(regs); break;
    case 0x04: vbe_104f04(regs); break;
    case 0x05: vbe_104f05(regs); break;
    case 0x06: vbe_104f06(regs); break;
    case 0x07: vbe_104f07(regs); break;
    case 0x08: vbe_104f08(regs); break;
    case 0x09:
        /* None of the three card ROMs (Trio64 86c764x1 · ViRGE 86c375 · GD5446,
         * all VBE 1.2) answers 4F09 — s3vdump/clvdump «probe 4F09/01» (2026-10-29).  The VBIOS
         * follows the card ROM, and every byte here is upper memory the guest
         * loses (§rom-size). */
        if (CONFIG_VGA_S3TRIO64 || CONFIG_VGA_S3VIRGE || CONFIG_VGA_CIRRUS)
            vbe_104fXX(regs);
        else
            vbe_104f09(regs);
        break;
    case 0x0a: vbe_104f0a(regs); break;
    case 0x0b:
        if (CONFIG_VGA_BANSHEE)
            vbe_104f0b(regs);
        else
            vbe_104fXX(regs);
        break;
    case 0x10: vbe_104f10(regs); break;
    case 0x15: vbe_104f15(regs); break;
    default:   vbe_104fXX(regs); break;
    }
}
