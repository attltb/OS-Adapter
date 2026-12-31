/*
 * vid_voodoo_banshee_core.c — the 86Box side of the Voodoo3 / Banshee (DESIGN-P4-CLASS §4 V3).
 *
 * The card's display side (VGA core, desktop scan-out, PCI, the init / video register file)
 * is ours — src/guest/vga/banshee.c.  What is here is what talks to the 86Box engine
 * (voodoo_t): the register space's 2D / 3D / texture / 3D-LFB arms and the CMDFIFO and AGP
 * registers (banshee_reg_readl/writew/writel · banshee_cmd_read/write), the engine status,
 * the CMDFIFO watch on linear-window stores, and the swap at vertical retrace.  The bodies
 * are 86Box vid_voodoo_banshee.c's, copied whole; the changes are marked «osa:».
 *   osa: the I/O-remap arm calls back into banshee.c (bcore_host_ext_inl/outl) for the
 *        init / video registers; status bit 6 asks banshee.c for the retrace
 *        (bcore_host_vretrace); the overlay address is kept here for the display side.
 * The 2D engine itself is vid_voodoo_banshee_blitter.c (86Box, unchanged).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include <wchar.h>
#include <math.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/machine.h>
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/timer.h>
#include <86box/plat.h>
#include <86box/thread.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_voodoo_common.h>
#include <86box/vid_voodoo_banshee.h>
#include <86box/vid_voodoo_banshee_blitter.h>
#include <86box/vid_voodoo_display.h>
#include <86box/vid_voodoo_fb.h>
#include <86box/vid_voodoo_fifo.h>
#include <86box/vid_voodoo_regs.h>
#include <86box/vid_voodoo_render.h>
#include <86box/vid_voodoo_texture.h>

#define banshee_log(...) do { } while (0)
#define MIN(a, b) ((a) < (b) ? (a) : (b))

/* osa: banshee_t cut down to what these functions touch. */
typedef struct banshee_t {
    voodoo_t *voodoo;
    uint32_t  intrCtrl;
    uint32_t  agpReqSize, agpHostAddressHigh, agpHostAddressLow;
    uint32_t  agpGraphicsAddress, agpGraphicsStride, agpMoveCMD;
    uint32_t  overlay_addr;           /* osa: svga.overlay.addr */
} banshee_t;
static banshee_t g_core;
static void osa_rf_reset(int n);   /* §whpx-ramfifo (end of file) */
static void osa_rf_depth_note(int n, uint32_t val);
static void osa_rf_cmdw_note(uint32_t addr, uint32_t val);
static int g_rf_dbg;   /* (defined with the §whpx-ramfifo block) */
void serial_printf(const char *fmt, ...);

/* osa: banshee.c */
extern uint32_t bcore_host_ext_inl(uint32_t off);
extern void     bcore_host_ext_outl(uint32_t off, uint32_t val);
extern int      bcore_host_vretrace(void);

enum {
    cmdBaseAddr0  = 0x20, cmdBaseSize0 = 0x24, cmdBump0 = 0x28, cmdRdPtrL0 = 0x2c, cmdRdPtrH0 = 0x30,
    cmdAMin0      = 0x34, cmdAMax0 = 0x3c, cmdStatus0 = 0x40, cmdFifoDepth0 = 0x44, cmdHoleCnt0 = 0x48,
    cmdBaseAddr1  = 0x50, cmdBaseSize1 = 0x50 + 0x4, cmdBump1 = 0x50 + 0x8, cmdRdPtrL1 = 0x50 + 0xc,
    cmdRdPtrH1    = 0x50 + 0x10, cmdAMin1 = 0x50 + 0x14, cmdAMax1 = 0x50 + 0x1c, cmdStatus1 = 0x50 + 0x20,
    cmdFifoDepth1 = 0x50 + 0x24, cmdHoleCnt1 = 0x50 + 0x28,
    Agp_agpReqSize = 0x00, Agp_agpHostAddressLow = 0x04, Agp_agpHostAddressHigh = 0x08,
    Agp_agpGraphicsAddress = 0x0C, Agp_agpGraphicsStride = 0x10, Agp_agpMoveCMD = 0x14,
};

static uint32_t banshee_status(banshee_t *banshee);
static uint32_t banshee_cmd_read(banshee_t *banshee, uint32_t addr);

static uint32_t
banshee_status(banshee_t *banshee)
{
    voodoo_t     *voodoo       = banshee->voodoo;
    int           fifo_entries = FIFO_ENTRIES;
    int           swap_count   = voodoo->swap_count;
    int           written      = voodoo->cmd_written + voodoo->cmd_written_fifo;
    int           busy         = (written - voodoo->cmd_read) || (voodoo->cmdfifo_depth_rd != voodoo->cmdfifo_depth_wr) || (voodoo->cmdfifo_depth_rd_2 != voodoo->cmdfifo_depth_wr_2) || RENDER_VOODOO_BUSY(voodoo, 0) || RENDER_VOODOO_BUSY(voodoo, 1) || RENDER_VOODOO_BUSY(voodoo, 2) || RENDER_VOODOO_BUSY(voodoo, 3) || voodoo->voodoo_busy;
    uint32_t      ret          = 0;

    if (fifo_entries < 0x20)
        ret |= 0x1f - fifo_entries;
    else
        ret |= 0x1f;
    if (fifo_entries)
        ret |= 0x20;
    if (swap_count < 7)
        ret |= (swap_count << 28);
    else
        ret |= (7 << 28);
    if (!bcore_host_vretrace())
        ret |= 0x40;

    if (busy)
        ret |= 0x780; /*Busy*/

    if (voodoo->cmdfifo_depth_rd != voodoo->cmdfifo_depth_wr)
        ret |= (1 << 11);

    if (voodoo->cmdfifo_depth_rd_2 != voodoo->cmdfifo_depth_wr_2)
        ret |= (1 << 12);

    /* §fifo-wake-now — a status read while work is waiting means the guest is polling for it: wake the FIFO thread NOW.
     * 86Box defers the wake by WAKE_DELAY (100 µs) to batch writes — there that is EMULATED time, so the CPU keeps
     * running meanwhile.  Here it is host time, rounded up to the timer thread's ~200 µs turn: every 2D command the guest
     * waited on cost ~250-300 µs of a busy-poll (12-15 · XP + Voodoo3: ~2 000 waits = ~0.5 s of the black screen with
     * only the cursor between the 1024x768 mode set and the desktop · BNS_POLL_STATS). */
    if (!voodoo->voodoo_busy) {
        if (busy)
            voodoo_wake_fifo_thread_now(voodoo);
        else
            voodoo_wake_fifo_thread(voodoo);
    }

#if 0
    banshee_log("banshee_status: busy %i  %i (%i %i)  %i   %i %i  %04x(%08x):%08x %08x\n", busy, written, voodoo->cmd_written, voodoo->cmd_written_fifo, voodoo->cmd_read, voodoo->cmdfifo_depth_rd, voodoo->cmdfifo_depth_wr, CS,cs,cpu_state.pc, ret);
#endif

    return ret;
}

static uint32_t
banshee_cmd_read(banshee_t *banshee, uint32_t addr)
{
    const voodoo_t *voodoo = banshee->voodoo;
    uint32_t        ret    = 0xffffffff;

    switch (addr & 0x1fc) {
        case Agp_agpHostAddressLow:
            ret = banshee->agpHostAddressLow;
            break;

        case Agp_agpHostAddressHigh:
            ret = banshee->agpHostAddressHigh;
            break;

        case Agp_agpGraphicsAddress:
            ret = banshee->agpGraphicsAddress;
            break;

        case Agp_agpGraphicsStride:
            ret = banshee->agpGraphicsStride;
            break;

        case Agp_agpReqSize:
            ret = banshee->agpReqSize;
            break;

        case Agp_agpMoveCMD:
            ret = banshee->agpMoveCMD;
            break;

        case cmdBaseAddr0:
            ret = voodoo->cmdfifo_base >> 12;
#if 0
            banshee_log("Read cmdfifo_base %08x\n", ret);
#endif
            break;

        case cmdRdPtrL0:
            ret = voodoo->cmdfifo_rp;
#if 0
            banshee_log("Read cmdfifo_rp %08x\n", ret);
#endif
            break;

        case cmdFifoDepth0:
            ret = voodoo->cmdfifo_depth_wr - voodoo->cmdfifo_depth_rd;
#if 0
            banshee_log("Read cmdfifo_depth %08x\n", ret);
#endif
            break;

        case cmdStatus0:
            ret = voodoo->cmd_status;
            break;

        case cmdBaseSize0:
            ret = voodoo->cmdfifo_size;
            if (voodoo->cmdfifo_enabled)
                ret |= 0x100;
            if (voodoo->cmdfifo_in_agp)
                ret |= 0x200;
            break;

        case cmdBaseAddr1:
            ret = voodoo->cmdfifo_base_2 >> 12;
#if 0
            banshee_log("Read cmdfifo_base %08x\n", ret);
#endif
            break;

        case cmdRdPtrL1:
            ret = voodoo->cmdfifo_rp_2;
#if 0
            banshee_log("Read cmdfifo_rp %08x\n", ret);
#endif
            break;

        case cmdFifoDepth1:
            ret = voodoo->cmdfifo_depth_wr_2 - voodoo->cmdfifo_depth_rd_2;
#if 0
            banshee_log("Read cmdfifo_depth %08x\n", ret);
#endif
            break;

        case cmdStatus1:
            ret = voodoo->cmd_status_2;
            break;

        case cmdBaseSize1:
            ret = voodoo->cmdfifo_size_2;
            if (voodoo->cmdfifo_enabled_2)
                ret |= 0x100;
            if (voodoo->cmdfifo_in_agp_2)
                ret |= 0x200;
            break;

        case 0x108:
            break;

        default:
            fatal("Unknown banshee_cmd_read 0x%08x (reg 0x%03x)\n", addr, addr & 0x1fc);
    }

    return ret;
}

static uint32_t
banshee_reg_readl(uint32_t addr, void *priv)
{
    banshee_t *banshee = (banshee_t *) priv;
    voodoo_t  *voodoo  = banshee->voodoo;
    uint32_t   ret     = 0xffffffff;

    cycles -= voodoo->read_time;

    switch (addr & 0x1f00000) {
        case 0x0000000: /*IO remap*/
            if (!(addr & 0x80000))
                ret = bcore_host_ext_inl(addr & 0xff);
            else
                ret = banshee_cmd_read(banshee, addr);
            break;

        case 0x0100000: /*2D registers*/
            voodoo_flush(voodoo);
            switch (addr & 0x1fc) {
                case SST_status:
                    ret = banshee_status(banshee);
                    break;

                case SST_intrCtrl:
                    ret = banshee->intrCtrl & 0x0030003f;
                    break;

                case 0x08:
                    ret = voodoo->banshee_blt.clip0Min;
                    break;
                case 0x0c:
                    ret = voodoo->banshee_blt.clip0Max;
                    break;
                case 0x10:
                    ret = voodoo->banshee_blt.dstBaseAddr;
                    break;
                case 0x14:
                    ret = voodoo->banshee_blt.dstFormat;
                    break;
                case 0x34:
                    ret = voodoo->banshee_blt.srcBaseAddr;
                    break;
                case 0x38:
                    ret = voodoo->banshee_blt.commandExtra;
                    break;
                case 0x5c:
                    ret = voodoo->banshee_blt.srcXY;
                    break;
                case 0x60:
                    ret = voodoo->banshee_blt.colorBack;
                    break;
                case 0x64:
                    ret = voodoo->banshee_blt.colorFore;
                    break;
                case 0x68:
                    ret = voodoo->banshee_blt.dstSize;
                    break;
                case 0x6c:
                    ret = voodoo->banshee_blt.dstXY;
                    break;
                case 0x70:
                    ret = voodoo->banshee_blt.command;
                    break;
                default:
                    banshee_log("banshee_reg_readl: addr=%08x\n", addr);
            }
            break;

        case 0x0200000:
        case 0x0300000:
        case 0x0400000:
        case 0x0500000: /*3D registers*/
            switch (addr & 0x3fc) {
                case SST_status:
                    ret = banshee_status(banshee);
                    break;

                case SST_intrCtrl:
                    ret = banshee->intrCtrl & 0x0030003f;
                    break;

                case SST_fbzColorPath:
                    voodoo_flush(voodoo);
                    ret = voodoo->params.fbzColorPath;
                    break;
                case SST_fogMode:
                    voodoo_flush(voodoo);
                    ret = voodoo->params.fogMode;
                    break;
                case SST_alphaMode:
                    voodoo_flush(voodoo);
                    ret = voodoo->params.alphaMode;
                    break;
                case SST_fbzMode:
                    voodoo_flush(voodoo);
                    ret = voodoo->params.fbzMode;
                    break;
                case SST_lfbMode:
                    voodoo_flush(voodoo);
                    ret = voodoo->lfbMode;
                    break;
                case SST_clipLeftRight:
                    ret = voodoo->params.clipRight | (voodoo->params.clipLeft << 16);
                    break;
                case SST_clipLowYHighY:
                    ret = voodoo->params.clipHighY | (voodoo->params.clipLowY << 16);
                    break;

                case SST_clipLeftRight1:
                    ret = voodoo->params.clipRight1 | (voodoo->params.clipLeft1 << 16);
                    break;
                case SST_clipTopBottom1:
                    ret = voodoo->params.clipHighY1 | (voodoo->params.clipLowY1 << 16);
                    break;

                case SST_stipple:
                    voodoo_flush(voodoo);
                    ret = voodoo->params.stipple;
                    break;
                case SST_color0:
                    voodoo_flush(voodoo);
                    ret = voodoo->params.color0;
                    break;
                case SST_color1:
                    voodoo_flush(voodoo);
                    ret = voodoo->params.color1;
                    break;

                case SST_fbiPixelsIn:
                    ret = voodoo->fbiPixelsIn & 0xffffff;
                    break;
                case SST_fbiChromaFail:
                    ret = voodoo->fbiChromaFail & 0xffffff;
                    break;
                case SST_fbiZFuncFail:
                    ret = voodoo->fbiZFuncFail & 0xffffff;
                    break;
                case SST_fbiAFuncFail:
                    ret = voodoo->fbiAFuncFail & 0xffffff;
                    break;
                case SST_fbiPixelsOut:
                    ret = voodoo->fbiPixelsOut & 0xffffff;
                    break;

                default:
                    banshee_log("banshee_reg_readl: 3D addr=%08x\n", addr);
                    break;
            }
            break;

        default:
            break;
    }

#if 0
    if (addr != 0xe0000000)
        banshee_log("banshee_reg_readl: addr=%08x ret=%08x %04x(%08x):%08x\n", addr, ret, CS,cs,cpu_state.pc);
#endif

    return ret;
}

static void
banshee_reg_writew(uint32_t addr, uint16_t val, void *priv)
{
    banshee_t *banshee = (banshee_t *) priv;
    voodoo_t  *voodoo  = banshee->voodoo;

    cycles -= voodoo->write_time;

#if 0
    banshee_log("banshee_reg_writew: addr=%08x val=%04x\n", addr, val);
#endif
    switch (addr & 0x1f00000) {
        case 0x1000000:
        case 0x1100000:
        case 0x1200000:
        case 0x1300000: /*3D LFB*/
        case 0x1400000:
        case 0x1500000:
        case 0x1600000:
        case 0x1700000:
        case 0x1800000:
        case 0x1900000:
        case 0x1a00000:
        case 0x1b00000:
        case 0x1c00000:
        case 0x1d00000:
        case 0x1e00000:
        case 0x1f00000:
            voodoo_queue_command(voodoo, (addr & 0xffffff) | FIFO_WRITEW_FB, val);
            break;

        default:
            break;
    }
}

void voodoo_host_agp_bump_seen(void);   /* voodoo_host.c — V7 first-use marker */
void
banshee_cmd_write(void *priv, uint32_t addr, uint32_t val)
{
    osa_rf_cmdw_note(addr, val);   /* §whpx-ramfifo RAMFIFO_DEBUG */
    banshee_t *banshee = (banshee_t *) priv;
    voodoo_t *voodoo   = banshee->voodoo;
#if 0
    banshee_log("banshee_cmd_write: addr=%03x val=%08x\n", addr & 0x1fc, val);
#endif
    switch (addr & 0x1fc) {
        case Agp_agpHostAddressLow:
            banshee->agpHostAddressLow = val;
            break;

        case Agp_agpHostAddressHigh:
            banshee->agpHostAddressHigh = val;
            break;

        case Agp_agpGraphicsAddress:
            banshee->agpGraphicsAddress = val;
            break;

        case Agp_agpGraphicsStride:
            banshee->agpGraphicsStride = val;
            break;

        case Agp_agpReqSize:
            banshee->agpReqSize = val;
            break;

        case Agp_agpMoveCMD: {
            uint32_t src_addr = banshee->agpHostAddressLow;
            uint32_t src_width = banshee->agpHostAddressHigh & 0x3fff;
            uint32_t src_stride = (banshee->agpHostAddressHigh >> 14) & 0x3fff;
            uint32_t src_end = src_addr + (banshee->agpReqSize & 0xfffff); /* don't know whether or not stride is accounted for! */
            uint32_t dest_addr = banshee->agpGraphicsAddress & 0x3ffffff;
            uint32_t dest_stride = banshee->agpGraphicsStride & 0x7fff;
#if 0
            banshee_log("AGP: %d bytes W%d from %08x S%d to %d:%08x S%d\n", src_end - src_addr, src_width, src_addr, src_stride, (val >> 3) & 3, dest_addr, dest_stride);
#endif
            banshee->agpMoveCMD = val;
            switch ((val >> 3) & 3) {
                case 0: /*Linear framebuffer (Banshee)*/
                case 1: /*Planar YUV*/
                    if (voodoo->texture_present[0][(dest_addr & voodoo->texture_mask) >> TEX_DIRTY_SHIFT]) {
#if 0
                        banshee_log("texture_present at %08x %i\n", dest_addr, (dest_addr & voodoo->texture_mask) >> TEX_DIRTY_SHIFT);
#endif
                        flush_texture_cache(voodoo, dest_addr & voodoo->texture_mask, 0);
                    }
                    if (voodoo->texture_present[1][(dest_addr & voodoo->texture_mask) >> TEX_DIRTY_SHIFT]) {
#if 0
                        banshee_log("texture_present at %08x %i\n", dest_addr, (dest_addr & voodoo->texture_mask) >> TEX_DIRTY_SHIFT);
#endif
                        flush_texture_cache(voodoo, dest_addr & voodoo->texture_mask, 1);
                    }
                    while ((src_addr < src_end) && (dest_addr <= voodoo->fb_mask)) {
                        dma_bm_read(src_addr, &voodoo->fb_mem[dest_addr], MIN(src_width, voodoo->fb_mask - dest_addr), 4);
                        src_addr += src_stride;
                        dest_addr += dest_stride;
                    }
                    break;
                case 2: /*Framebuffer*/
                    src_width &= ~3;
                    while (src_addr < src_end) {
                        for (uint32_t i = 0; i < src_width; i += 4)
                            voodoo_fb_writel(dest_addr + i, mem_readl_phys(src_addr + i), voodoo);
                        src_addr += src_stride;
                        dest_addr += dest_stride;
                    }
                    break;
                case 3: /*Texture*/
                    src_width &= ~3;
                    while (src_addr < src_end) {
                        for (uint32_t i = 0; i < src_width; i += 4)
                            voodoo_tex_writel(dest_addr + i, mem_readl_phys(src_addr + i), voodoo);
                        src_addr += src_stride;
                        dest_addr += dest_stride;
                    }
                    break;

                default:
                    break;
            }
            break;
        }

        case cmdBaseAddr0:
            voodoo->cmdfifo_base = (val & 0xfff) << 12;
            voodoo->cmdfifo_end  = voodoo->cmdfifo_base + (((voodoo->cmdfifo_size & 0xff) + 1) << 12);
#if 0
            banshee_log("cmdfifo_base=%08x  cmdfifo_end=%08x %08x\n", voodoo->cmdfifo_base, voodoo->cmdfifo_end, val);
#endif
            osa_rf_reset(0);                                  /* §whpx-ramfifo */
            break;

        case cmdBaseSize0:
            voodoo->cmdfifo_size    = val;
            voodoo->cmdfifo_end     = voodoo->cmdfifo_base + (((voodoo->cmdfifo_size & 0xff) + 1) << 12);
            voodoo->cmdfifo_enabled = val & 0x100;
            if (!voodoo->cmdfifo_enabled)
                voodoo->cmdfifo_in_sub = 0; /*Not sure exactly when this should be reset*/
            voodoo->cmdfifo_in_agp = val & 0x200;
#if 0
            banshee_log("cmdfifo_base=%08x  cmdfifo_end=%08x\n", voodoo->cmdfifo_base, voodoo->cmdfifo_end);
#endif
            osa_rf_reset(0);                                  /* §whpx-ramfifo */
            break;

#if 0
            voodoo->cmdfifo_end = ((val >> 16) & 0x3ff) << 12;
            banshee_log("CMDFIFO base=%08x end=%08x\n", voodoo->cmdfifo_base, voodoo->cmdfifo_end);
            break;
#endif

        case cmdBump0:
            /* V7 — spec «software list management» (Voodoo3 PG §11.3.3/§11.3.9): with the CMDFIFO in AGP memory
             * the card cannot see the writes, so the driver adds the words it made valid to cmdFifoDepth.
             * 86Box has no case for it. */
            voodoo->cmdfifo_depth_wr += val & 0xffff;
            voodoo_host_agp_bump_seen();
            voodoo_wake_fifo_thread(voodoo);
            break;
        case cmdRdPtrL0:
            voodoo->cmdfifo_rp = val;
            break;
        case cmdAMin0:
            voodoo->cmdfifo_amin = val;
            break;
        case cmdAMax0:
            voodoo->cmdfifo_amax = val;
            break;
        case cmdFifoDepth0:
            voodoo->cmdfifo_depth_rd = 0;
            voodoo->cmdfifo_depth_wr = val & 0xffff;
            osa_rf_depth_note(0, val);                        /* §whpx-ramfifo */
            break;

        case cmdBaseAddr1:
            voodoo->cmdfifo_base_2 = (val & 0xfff) << 12;
            voodoo->cmdfifo_end_2  = voodoo->cmdfifo_base_2 + (((voodoo->cmdfifo_size_2 & 0xff) + 1) << 12);
#if 0
            banshee_log("cmdfifo_base=%08x  cmdfifo_end=%08x %08x\n", voodoo->cmdfifo_base, voodoo->cmdfifo_end, val);
#endif
            osa_rf_reset(1);                                  /* §whpx-ramfifo */
            break;

        case cmdBaseSize1:
            voodoo->cmdfifo_size_2    = val;
            voodoo->cmdfifo_end_2     = voodoo->cmdfifo_base_2 + (((voodoo->cmdfifo_size_2 & 0xff) + 1) << 12);
            voodoo->cmdfifo_enabled_2 = val & 0x100;
            if (!voodoo->cmdfifo_enabled_2)
                voodoo->cmdfifo_in_sub_2 = 0; /*Not sure exactly when this should be reset*/
            voodoo->cmdfifo_in_agp_2 = val & 0x200;
#if 0
            banshee_log("cmdfifo_base=%08x  cmdfifo_end=%08x\n", voodoo->cmdfifo_base, voodoo->cmdfifo_end);
#endif
            osa_rf_reset(1);                                  /* §whpx-ramfifo */
            break;

#if 0
            voodoo->cmdfifo_end = ((val >> 16) & 0x3ff) << 12;
            banshee_log("CMDFIFO base=%08x end=%08x\n", voodoo->cmdfifo_base, voodoo->cmdfifo_end);
            break;
#endif

        case cmdBump1:                                          /* V7 — as cmdBump0 */
            voodoo->cmdfifo_depth_wr_2 += val & 0xffff;
            voodoo_host_agp_bump_seen();
            voodoo_wake_fifo_thread(voodoo);
            break;
        case cmdRdPtrL1:
            voodoo->cmdfifo_rp_2 = val;
            break;
        case cmdAMin1:
            voodoo->cmdfifo_amin_2 = val;
            break;
        case cmdAMax1:
            voodoo->cmdfifo_amax_2 = val;
            break;
        case cmdFifoDepth1:
            voodoo->cmdfifo_depth_rd_2 = 0;
            voodoo->cmdfifo_depth_wr_2 = val & 0xffff;
            osa_rf_depth_note(1, val);                        /* §whpx-ramfifo */
            break;

        default:
            banshee_log("Unknown banshee_cmd_write: addr=%08x val=%08x reg=0x%03x\n", addr, val, addr & 0x1fc);
            break;
    }

#if 0
    cmdBaseSize0  = 0x24,
    cmdBump0      = 0x28,
    cmdRdPtrL0    = 0x2c,
    cmdRdPtrH0    = 0x30,
    cmdAMin0      = 0x34,
    cmdAMax0      = 0x3c,
    cmdFifoDepth0 = 0x44,
    cmdHoleCnt0   = 0x48
    }
#endif
}

static void
banshee_reg_writel(uint32_t addr, uint32_t val, void *priv)
{
    banshee_t *banshee = (banshee_t *) priv;
    voodoo_t  *voodoo  = banshee->voodoo;

    if (addr == voodoo->last_write_addr + 4)
        cycles -= voodoo->burst_time;
    else
        cycles -= voodoo->write_time;
    voodoo->last_write_addr = addr;

#if 0
    banshee_log("banshee_reg_writel: addr=%08x val=%08x\n", addr, val);
#endif

    switch (addr & 0x1f00000) {
        case 0x0000000: /*IO remap*/
            if (!(addr & 0x80000))
                bcore_host_ext_outl(addr & 0xff, val);
            else
                banshee_cmd_write(banshee, addr, val);
#if 0
            banshee_log("CMD!!! write %08x %08x\n", addr, val);
#endif
            break;

        case 0x0100000: /*2D registers*/
            if ((addr & 0x3fc) == SST_intrCtrl) {
                banshee->intrCtrl = val & 0x0030003f;
            } else {
                voodoo_queue_command(voodoo, (addr & 0x1fc) | FIFO_WRITEL_2DREG, val);
            }
            break;

        case 0x0200000:
        case 0x0300000:
        case 0x0400000:
        case 0x0500000: /*3D registers*/
            switch (addr & 0x3fc) {
                case SST_intrCtrl:
                    banshee->intrCtrl = val & 0x0030003f;
#if 0
                    banshee_log("intrCtrl=%08x\n", val);
#endif
                    break;

                case SST_userIntrCMD:
                    fatal("userIntrCMD write %08x\n", val);
                    break;

                case SST_swapbufferCMD:
                    voodoo->cmd_written++;
                    voodoo_queue_command(voodoo, (addr & 0x3fc) | FIFO_WRITEL_REG, val);
                    if (!voodoo->voodoo_busy)
                        voodoo_wake_fifo_threads(voodoo->set, voodoo);
#if 0
                    banshee_log("SST_swapbufferCMD write: %i %i\n", voodoo->cmd_written, voodoo->cmd_written_fifo);
#endif
                    break;
                case SST_triangleCMD:
                    voodoo->cmd_written++;
                    voodoo_queue_command(voodoo, (addr & 0x3fc) | FIFO_WRITEL_REG, val);
                    if (!voodoo->voodoo_busy)
                        voodoo_wake_fifo_threads(voodoo->set, voodoo);
                    break;
                case SST_ftriangleCMD:
                    voodoo->cmd_written++;
                    voodoo_queue_command(voodoo, (addr & 0x3fc) | FIFO_WRITEL_REG, val);
                    if (!voodoo->voodoo_busy)
                        voodoo_wake_fifo_threads(voodoo->set, voodoo);
                    break;
                case SST_fastfillCMD:
                    voodoo->cmd_written++;
                    voodoo_queue_command(voodoo, (addr & 0x3fc) | FIFO_WRITEL_REG, val);
                    if (!voodoo->voodoo_busy)
                        voodoo_wake_fifo_threads(voodoo->set, voodoo);
                    break;
                case SST_nopCMD:
                    voodoo->cmd_written++;
                    voodoo_queue_command(voodoo, (addr & 0x3fc) | FIFO_WRITEL_REG, val);
                    if (!voodoo->voodoo_busy)
                        voodoo_wake_fifo_threads(voodoo->set, voodoo);
                    break;

                case SST_swapPending:
                    thread_wait_mutex(voodoo->swap_mutex);
                    voodoo->swap_count++;
                    thread_release_mutex(voodoo->swap_mutex);
#if 0
                    voodoo->cmd_written++;
#endif
                    break;

                default:
                    voodoo_queue_command(voodoo, (addr & 0x3ffffc) | FIFO_WRITEL_REG, val);
                    break;
            }
            break;

        case 0x0600000:
        case 0x0700000: /*TMU0 Texture download*/
            voodoo->tex_count++;
            voodoo_queue_command(voodoo, (addr & 0x1ffffc) | FIFO_WRITEL_TEX, val);
            break;

        case 0x1000000:
        case 0x1100000:
        case 0x1200000:
        case 0x1300000: /*3D LFB*/
        case 0x1400000:
        case 0x1500000:
        case 0x1600000:
        case 0x1700000:
        case 0x1800000:
        case 0x1900000:
        case 0x1a00000:
        case 0x1b00000:
        case 0x1c00000:
        case 0x1d00000:
        case 0x1e00000:
        case 0x1f00000:
            voodoo_queue_command(voodoo, (addr & 0xfffffc) | FIFO_WRITEL_FB, val);
            break;

        default:
            break;
    }
}

/* The CMDFIFO half of 86Box banshee_write_linear_l: a dword the guest stored into VRAM
 * (through the linear window — already stored by the caller) at VRAM address `addr`. */
void
bcore_lfb_written(uint32_t addr)
{
    banshee_t *banshee = &g_core;
    voodoo_t  *voodoo  = banshee->voodoo;

    if (voodoo->cmdfifo_enabled && addr >= voodoo->cmdfifo_base && addr < voodoo->cmdfifo_end) {
        {   /* RAMFIFO_DEBUG with OSA_RAMFIFO=0: the guest's stores in program order — the ones that are not «amax + 4» */
            static int k;
            if (g_rf_dbg && addr != voodoo->cmdfifo_amax + 4 && k++ < 3000)
                serial_printf("[rfseq] store %x = %x · amax %x amin %x hole %d · unc %d\n", (uint64_t) addr,
                              (uint64_t) *(uint32_t *) &voodoo->fb_mem[addr & voodoo->fb_mask], (uint64_t) voodoo->cmdfifo_amax,
                              (uint64_t) voodoo->cmdfifo_amin, (int64_t) voodoo->cmdfifo_holecount,
                              (int64_t) (voodoo->cmdfifo_depth_wr - voodoo->cmdfifo_depth_rd));
        }
#if 0
        banshee_log("CMDFIFO write %08x %08x  old amin=%08x amax=%08x hlcnt=%i depth_wr=%i rp=%08x\n", addr, val, voodoo->cmdfifo_amin, voodoo->cmdfifo_amax, voodoo->cmdfifo_holecount, voodoo->cmdfifo_depth_wr, voodoo->cmdfifo_rp);
#endif
        if (addr == voodoo->cmdfifo_base && !voodoo->cmdfifo_holecount) {
#if 0
            if (voodoo->cmdfifo_holecount)
                fatal("CMDFIFO reset pointers while outstanding holes\n");
#endif
            /*Reset pointers*/
            voodoo->cmdfifo_amin = voodoo->cmdfifo_base;
            voodoo->cmdfifo_amax = voodoo->cmdfifo_base;
            voodoo->cmdfifo_depth_wr++;
            voodoo_wake_fifo_thread(voodoo);
        } else if (voodoo->cmdfifo_holecount) {
#if 0
            if ((addr <= voodoo->cmdfifo_amin && voodoo->cmdfifo_amin != -4) || addr >= voodoo->cmdfifo_amax)
                fatal("CMDFIFO holecount write outside of amin/amax - amin=%08x amax=%08x holecount=%i\n", voodoo->cmdfifo_amin, voodoo->cmdfifo_amax, voodoo->cmdfifo_holecount);
            banshee_log("holecount %i\n", voodoo->cmdfifo_holecount);
#endif
            voodoo->cmdfifo_holecount--;
            if (!voodoo->cmdfifo_holecount) {
                /*Filled in holes, resume normal operation*/
                voodoo->cmdfifo_depth_wr += ((voodoo->cmdfifo_amax - voodoo->cmdfifo_amin) >> 2);
                voodoo->cmdfifo_amin = voodoo->cmdfifo_amax;
                voodoo_wake_fifo_thread(voodoo);
#if 0
                banshee_log("hole filled! amin=%08x amax=%08x added %i words\n", voodoo->cmdfifo_amin, voodoo->cmdfifo_amax, words_to_add);
#endif
            }
        } else if (addr == voodoo->cmdfifo_amax + 4) {
            /*In-order write*/
            voodoo->cmdfifo_amin = addr;
            voodoo->cmdfifo_amax = addr;
            voodoo->cmdfifo_depth_wr++;
            voodoo_wake_fifo_thread(voodoo);
        } else {
            /*Out-of-order write*/
            if (addr < voodoo->cmdfifo_amin) {
                /*Reset back to start. Note that write is still out of order!*/
                voodoo->cmdfifo_amin = voodoo->cmdfifo_base - 4;
            }
#if 0
            else if (addr < voodoo->cmdfifo_amax)
                fatal("Out-of-order write really out of order\n");
#endif
            voodoo->cmdfifo_amax      = addr;
            voodoo->cmdfifo_holecount = ((voodoo->cmdfifo_amax - voodoo->cmdfifo_amin) >> 2) - 1;
#if 0
            banshee_log("CMDFIFO out of order: amin=%08x amax=%08x holecount=%i\n", voodoo->cmdfifo_amin, voodoo->cmdfifo_amax, voodoo->cmdfifo_holecount);
#endif
        }
    }

    if (voodoo->cmdfifo_enabled_2 && addr >= voodoo->cmdfifo_base_2 && addr < voodoo->cmdfifo_end_2) {
#if 0
        banshee_log("CMDFIFO write %08x %08x  old amin=%08x amax=%08x hlcnt=%i depth_wr=%i rp=%08x\n", addr, val, voodoo->cmdfifo_amin, voodoo->cmdfifo_amax, voodoo->cmdfifo_holecount, voodoo->cmdfifo_depth_wr, voodoo->cmdfifo_rp);
#endif
        if (addr == voodoo->cmdfifo_base_2 && !voodoo->cmdfifo_holecount_2) {
#if 0
            if (voodoo->cmdfifo_holecount)
                fatal("CMDFIFO reset pointers while outstanding holes\n");
#endif
            /*Reset pointers*/
            voodoo->cmdfifo_amin_2 = voodoo->cmdfifo_base_2;
            voodoo->cmdfifo_amax_2 = voodoo->cmdfifo_base_2;
            voodoo->cmdfifo_depth_wr_2++;
            voodoo_wake_fifo_thread(voodoo);
        } else if (voodoo->cmdfifo_holecount_2) {
#if 0
            if ((addr <= voodoo->cmdfifo_amin && voodoo->cmdfifo_amin != -4) || addr >= voodoo->cmdfifo_amax)
                fatal("CMDFIFO holecount write outside of amin/amax - amin=%08x amax=%08x holecount=%i\n", voodoo->cmdfifo_amin, voodoo->cmdfifo_amax, voodoo->cmdfifo_holecount);
            banshee_log("holecount %i\n", voodoo->cmdfifo_holecount);
#endif
            voodoo->cmdfifo_holecount_2--;
            if (!voodoo->cmdfifo_holecount_2) {
                /*Filled in holes, resume normal operation*/
                voodoo->cmdfifo_depth_wr_2 += ((voodoo->cmdfifo_amax_2 - voodoo->cmdfifo_amin_2) >> 2);
                voodoo->cmdfifo_amin_2 = voodoo->cmdfifo_amax_2;
                voodoo_wake_fifo_thread(voodoo);
#if 0
                banshee_log("hole filled! amin=%08x amax=%08x added %i words\n", voodoo->cmdfifo_amin, voodoo->cmdfifo_amax, words_to_add);
#endif
            }
        } else if (addr == voodoo->cmdfifo_amax_2 + 4) {
            /*In-order write*/
            voodoo->cmdfifo_amin_2 = addr;
            voodoo->cmdfifo_amax_2 = addr;
            voodoo->cmdfifo_depth_wr_2++;
            voodoo_wake_fifo_thread(voodoo);
        } else {
            /*Out-of-order write*/
            if (addr < voodoo->cmdfifo_amin_2) {
                /*Reset back to start. Note that write is still out of order!*/
                voodoo->cmdfifo_amin_2 = voodoo->cmdfifo_base_2 - 4;
            }
#if 0
            else if (addr < voodoo->cmdfifo_amax)
                fatal("Out-of-order write really out of order\n");
#endif
            voodoo->cmdfifo_amax_2      = addr;
            voodoo->cmdfifo_holecount_2 = ((voodoo->cmdfifo_amax_2 - voodoo->cmdfifo_amin_2) >> 2) - 1;
#if 0
            banshee_log("CMDFIFO out of order: amin=%08x amax=%08x holecount=%i\n", voodoo->cmdfifo_amin, voodoo->cmdfifo_amax, voodoo->cmdfifo_holecount);
#endif
        }
    }
}

void
banshee_set_overlay_addr(void *priv, UNUSED(uint32_t addr))
{
    banshee_t *banshee = (banshee_t *) priv;
    voodoo_t  *voodoo  = banshee->voodoo;

    banshee->overlay_addr = banshee->voodoo->leftOverlayBuf & 0xfffffff;
    memset(voodoo->dirty_line, 1, sizeof(voodoo->dirty_line));
}

void
bcore_vsync(void)
{
    banshee_t *banshee = &g_core;
    voodoo_t  *voodoo  = banshee->voodoo;

    voodoo->retrace_count++;
    thread_wait_mutex(voodoo->swap_mutex);
    if (voodoo->swap_pending && (voodoo->retrace_count > voodoo->swap_interval)) {
        if (voodoo->swap_count > 0)
            voodoo->swap_count--;
        voodoo->swap_pending = 0;
        thread_release_mutex(voodoo->swap_mutex);

        memset(voodoo->dirty_line, 1, sizeof(voodoo->dirty_line));
        voodoo->retrace_count = 0;
        banshee_set_overlay_addr(banshee, voodoo->swap_offset);
        thread_set_event(voodoo->wake_fifo_thread);
        voodoo->frame_count++;
    } else
        thread_release_mutex(voodoo->swap_mutex);

    voodoo->overlay.src_y = 0;
}

/* ================================================================== */
/* osa: the entry points banshee.c calls                              */
/* ================================================================== */
/* The engine over the card's VRAM (86Box banshee_init_common, the voodoo half). */
int
bcore_init(uint8_t *vram, uint32_t vram_bytes, uint8_t *changedvram)
{
    voodoo_t *voodoo = voodoo_2d3d_card_init(VOODOO_3);
    if (!voodoo)
        return -1;
    g_core.voodoo         = voodoo;
    voodoo->priv          = &g_core;
    voodoo->vram          = vram;
    voodoo->vram_max      = vram_bytes;
    voodoo->changedvram   = changedvram;
    voodoo->fb_mem        = vram;
    voodoo->fb_mask       = vram_bytes - 1;
    voodoo->tex_mem[0]    = vram;
    voodoo->tex_mem_w[0]  = (uint16_t *) vram;
    voodoo->tex_mem[1]    = vram;
    voodoo->tex_mem_w[1]  = (uint16_t *) vram;
    voodoo->texture_mask  = vram_bytes - 1;
    voodoo->cmd_status    = (1 << 28);
    voodoo->cmd_status_2  = (1 << 28);
    voodoo_generate_filter_v1(voodoo);
    return 0;
}

uint32_t bcore_status(void)                         { return banshee_status(&g_core); }
uint32_t bcore_reg_readl(uint32_t addr)             { return banshee_reg_readl(addr, &g_core); }
void     bcore_reg_writew(uint32_t addr, uint16_t v) { banshee_reg_writew(addr, v, &g_core); }
void     bcore_reg_writel(uint32_t addr, uint32_t v) { banshee_reg_writel(addr, v, &g_core); }
uint32_t bcore_overlay_addr(void)                   { return g_core.overlay_addr; }

/* ---- snapshot (DESIGN-P4-CLASS V6) — the engine image (voodoo_host.c), then this file's banshee_t.  The
 * engine goes first because bringing it to rest may still move overlay_addr (a swap the flush lets through). ---- */
extern unsigned long long voodoo_host_card_snap_size(void);
extern int voodoo_host_card_save(voodoo_t *v, int (*put)(void *, const void *, uint32_t), void *ctx);
extern int voodoo_host_card_load(voodoo_t *v, int (*get)(void *, void *, uint32_t), void *ctx);
extern void voodoo_host_card_vram(voodoo_t *v, int before);
extern void voodoo_host_card_load_fence(voodoo_t *v, int end);
extern const char *voodoo_host_snap_why;
uint32_t
bcore_snap_size(void)
{
    return g_core.voodoo ? (uint32_t)(voodoo_host_card_snap_size() + sizeof(banshee_t)) : 0;
}
int
bcore_snap_save(int (*put)(void *, const void *, uint32_t), void *ctx)
{
    if (!g_core.voodoo || voodoo_host_card_save(g_core.voodoo, put, ctx))
        return -1;
    banshee_t b = g_core;
    b.voodoo    = NULL;
    return put(ctx, &b, sizeof b);
}
int
bcore_snap_load(int (*get)(void *, void *, uint32_t), void *ctx)
{
    banshee_t b;
    if (!g_core.voodoo || voodoo_host_card_load(g_core.voodoo, get, ctx))
        return -1;
    if (get(ctx, &b, sizeof b)) { voodoo_host_snap_why = "short banshee_t"; return -1; }
    b.voodoo = g_core.voodoo;
    g_core   = b;
    return 0;
}
const char *bcore_snap_why(void) { return voodoo_host_snap_why; }
/* vga_device.c, around the VRAM write: the engine at rest first, so the VRAM saved is what its image says */
/* vga_device.c, around its whole load (the VRAM comes before this card's block) */
void
bcore_snap_load_fence(int end)
{
    if (g_core.voodoo)
        voodoo_host_card_load_fence(g_core.voodoo, end);
}
void
bcore_snap_vram(int before)
{
    if (g_core.voodoo)
        voodoo_host_card_vram(g_core.voodoo, before);
}

/* lfbMemoryConfig (86Box banshee_ext_outl) — the engine's copy of the tile geometry. */
void
bcore_lfb_memory_config(uint32_t val)
{
    voodoo_t *voodoo = g_core.voodoo;
    if (!voodoo)
        return;
    voodoo->tile_base         = (val & 0x1fff) << 12;
    voodoo->tile_stride       = 1024 << ((val >> 13) & 7);
    voodoo->tile_stride_shift = 10 + ((val >> 13) & 7);
    voodoo->tile_x            = ((val >> 16) & 0x7f) * 128;
    voodoo->tile_x_real       = ((val >> 16) & 0x7f) * 128 * 32;
}
/* miscInit0 Y origin swap · vidScreenSize (86Box banshee_ext_outl) */
void bcore_misc_init0(uint32_t val) { if (g_core.voodoo) g_core.voodoo->y_origin_swap = (val >> 18) & 0xfff; }
void
bcore_screen_size(uint32_t val)
{
    if (!g_core.voodoo)
        return;
    g_core.voodoo->h_disp = (val & 0xfff) + 1;
    g_core.voodoo->v_disp = (val >> 12) & 0xfff;
}
/* The CMDFIFO windows inside VRAM, for the linear window's trap (0 = off). */
int
bcore_cmdfifo_range(int n, uint32_t *base, uint32_t *end)
{
    voodoo_t *v = g_core.voodoo;
    if (!v)
        return 0;
    if (n == 0) { *base = v->cmdfifo_base;   *end = v->cmdfifo_end;   return v->cmdfifo_enabled && !v->cmdfifo_in_agp; }
    *base = v->cmdfifo_base_2; *end = v->cmdfifo_end_2; return v->cmdfifo_enabled_2 && !v->cmdfifo_in_agp_2;
}

/* ══ §whpx-ramfifo — the CMDFIFO as plain RAM (DESIGN-WINDOWS-PORT §whpx-ramfifo · WHPX · KVM since 12-08) ═════════
 * WHPX has no coalesced MMIO, so a CMDFIFO carved out of the linear window costs an exit per dword (~10 µs · ~65 % of
 * an XP desktop's HV time); KVM's coalesced ring still traps into the kernel on every store (XP xpwork HV 11.0 → 7.4 s).  In this mode the ring stays RAM and its writes are found again at the points where the
 * guest can look at the engine (register accesses · a lazy 1 ms BSP tick · a snapshot): every word the engine consumed
 * is overwritten with RF_POISON, so whatever the guest stores into a free slot differs from it, and the new words go
 * into hole counting in address order — the in-order branch of bcore_lfb_written, with one FIFO-thread wake per sync.
 * The scan never looks at words not yet consumed (it stops after the free slots: ring − (depth_wr − depth_rd)).
 * Off (osa_rf_on 0 · OSA_RAMFIFO=0) = the carve, as before. */
#define RF_POISON 0x9E3779B7u
void serial_printf(const char *fmt, ...);
volatile int osa_rf_on;                                   /* the FIFO thread reads it (vid_voodoo_fifo.c) */
static int g_rf_dbg, g_rf_dbg_n;                           /* RAMFIFO_DEBUG=1 (also: the counts, every 2 M syncs) */
static struct { uint32_t from, last, fed, amax0, cons, erp; int unc, wrapped; } g_rf_hist[64];   /* the last syncs that fed */
static unsigned g_rf_hist_n;
typedef struct { uint32_t start, n, cap; uint32_t *val; } rf_undo_t;
static rf_undo_t g_rf_undo[2];                            /* the packet being parsed: its words before poisoning */
static uint32_t  g_rf_cons[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };   /* the ring address after the engine's last consumed word · ~0 = none */
static uint64_t  g_rf_syncs, g_rf_words, g_rf_pdata, g_rf_wraps, g_rf_holes, g_rf_lastsay;
static struct { uint32_t addr; unsigned long long since; int on; } g_rf_hole[2];   /* the hole the scan stopped at */
unsigned long long voodoo_host_now_us(void);   /* guest time (voodoo.c) */
#define RF_HOLE_DATA_US 50000ull                /* a hole this old with words beyond it = the guest wrote RF_POISON */

typedef struct {
    uint32_t base, end;
    volatile int *enabled, *depth_wr, *depth_rd;
    uint32_t *amin, *amax;
    int *holecount, *in_agp;
} rf_fifo_t;
static int rf_fifo(voodoo_t *v, int n, rf_fifo_t *f)
{
    if (n == 0) *f = (rf_fifo_t){ v->cmdfifo_base, v->cmdfifo_end, &v->cmdfifo_enabled, &v->cmdfifo_depth_wr, &v->cmdfifo_depth_rd,
                                  &v->cmdfifo_amin, &v->cmdfifo_amax, &v->cmdfifo_holecount, &v->cmdfifo_in_agp };
    else        *f = (rf_fifo_t){ v->cmdfifo_base_2, v->cmdfifo_end_2, &v->cmdfifo_enabled_2, &v->cmdfifo_depth_wr_2, &v->cmdfifo_depth_rd_2,
                                  &v->cmdfifo_amin_2, &v->cmdfifo_amax_2, &v->cmdfifo_holecount_2, &v->cmdfifo_in_agp_2 };
    return *f->enabled && !*f->in_agp && f->end > f->base && f->end - 1 <= v->fb_mask;
}
static inline uint32_t *rf_word(voodoo_t *v, uint32_t a) { return (uint32_t *) &v->fb_mem[a & v->fb_mask]; }

/* banshee.c, once the backend is known (kvm_backend_ram_cmdfifo) */
void
bcore_ramfifo_mode(int on)
{
    osa_rf_on = on;
    const char *e = getenv("RAMFIFO_DEBUG");
    g_rf_dbg = e && e[0] == '1';
}

/* poison `words` slots from `a` on (wrapping at end → base) */
static void rf_poison(voodoo_t *v, const rf_fifo_t *f, uint32_t a, uint32_t words)
{
    for (uint32_t i = 0; i < words; i++, a += 4) {
        if (a >= f->end || a < f->base) a = f->base;
        __atomic_store_n(rf_word(v, a), RF_POISON, __ATOMIC_RELAXED);
    }
}

/* cmdBaseAddr / cmdBaseSize written (0 or 1): a ring just enabled or moved — all of it free */
static void
osa_rf_reset(int n)
{
    voodoo_t *v = g_core.voodoo;
    rf_fifo_t f;
    if (!osa_rf_on || !v || !rf_fifo(v, n, &f))
        return;
    uint32_t words = (f.end - f.base) >> 2;
    rf_poison(v, &f, f.base, words);
    rf_undo_t *u = &g_rf_undo[n];
    if (u->cap < words) {
        uint32_t *nv = realloc(u->val, (size_t) words * 4u);
        if (nv) { u->val = nv; u->cap = words; }
    }
    u->n = 0;
    g_rf_cons[n] = 0xFFFFFFFFu;
    serial_printf("[banshee] §ramfifo CMDFIFO %d = RAM %x-%x (%u words poisoned)\n", (uint64_t) n, (uint64_t) f.base, (uint64_t) f.end, (uint64_t) words);
}

/* the FIFO thread: a ring word was read (not in a JSR subroutine · not AGP) — keep it for the snapshot, poison it */
void
osa_rf_consumed(voodoo_t *v, int n, uint32_t rp)
{
    rf_fifo_t f;
    if (v != g_core.voodoo || !rf_fifo(v, n, &f))
        return;
    uint32_t a = rp & v->fb_mask;
    if (a < f.base || a >= f.end)
        return;
    uint32_t *p = rf_word(v, a);
    if (g_rf_dbg && *p == RF_POISON) {
        static int dumped;
        if (!dumped++) {
            for (unsigned i = g_rf_hist_n > 64 ? g_rf_hist_n - 64 : 0; i < g_rf_hist_n; i++) {
                unsigned h = i & 63;
                serial_printf("[rfhist] %u: fed %x..%x (%u) · amax was %x · cons %x erp %x unc %d wrapped %d\n", (uint64_t) i,
                              (uint64_t) g_rf_hist[h].from, (uint64_t) g_rf_hist[h].last, (uint64_t) g_rf_hist[h].fed, (uint64_t) g_rf_hist[h].amax0,
                              (uint64_t) g_rf_hist[h].cons, (uint64_t) g_rf_hist[h].erp, (int64_t) g_rf_hist[h].unc, (int64_t) g_rf_hist[h].wrapped);
            }
        }
    }
    if (g_rf_dbg && *p == RF_POISON && g_rf_dbg_n++ < 400)
        serial_printf("[rfdbg] ★engine read POISON fifo %d at %x · dwr %d drd %d · amax %x · cons %x\n", (uint64_t) n, (uint64_t) a,
                      (int64_t) (n ? v->cmdfifo_depth_wr_2 : v->cmdfifo_depth_wr), (int64_t) (n ? v->cmdfifo_depth_rd_2 : v->cmdfifo_depth_rd),
                      (uint64_t) (n ? v->cmdfifo_amax_2 : v->cmdfifo_amax), (uint64_t) g_rf_cons[n]);
    rf_undo_t *u = &g_rf_undo[n];
    if (u->n && a != u->start + 4u * u->n) u->n = 0;              /* a jump inside the packet: keep the tail only */
    if (!u->n) u->start = a;
    if (u->n < u->cap) u->val[u->n++] = *p;
    __atomic_store_n(p, RF_POISON, __ATOMIC_RELAXED);
    __atomic_store_n(&g_rf_cons[n], a + 4u, __ATOMIC_RELEASE);     /* the poison before the position · both before depth_rd++ */
    __atomic_thread_fence(__ATOMIC_RELEASE);
}
/* The engine's own VRAM writes into a ring (§whpx-ramfifo · §s3-carry 12-08).  On the card a 2D destination that lands
 * in the CMDFIFO's memory is only memory — the FIFO's pointers move on host writes alone (86Box's carve sees host writes
 * only).  Here every non-poison word in a free slot reads as a guest store: XP's 3dfx driver, woken, fills its desktop
 * at D00000 (stride 1000h) one row past 16 MB — the row wraps to VRAM 0, the ring — and the zeros went in as 10 000
 * commands; the engine ran to the ring's end without a JMP and the driver waited on cmdRdPtr forever (STOP 0xEA).
 * The FIFO thread marks the range before it writes (sync stops there), and once the write is done puts poison back in
 * the free slots it touched (words the engine has read · or the guest has not written yet — not the waiting ones). */
static struct { uint32_t lo, hi; volatile int on; uint32_t prev; uint32_t cap; uint32_t *val; uint8_t *mark; } g_rf_eng[2];
static uint64_t g_rf_eng_n;
/* the word the engine last wrote: done now (the next destination is being computed) — keep what it left */
static void rf_eng_record(voodoo_t *v, int n)
{
    const uint32_t p = g_rf_eng[n].prev;
    if (p == 0xFFFFFFFFu) return;
    const uint32_t i = p >> 2;
    if (i < g_rf_eng[n].cap) { g_rf_eng[n].val[i] = __atomic_load_n(rf_word(v, p), __ATOMIC_RELAXED); g_rf_eng[n].mark[i] = 1; }
    g_rf_eng[n].prev = 0xFFFFFFFFu;
}
void
osa_rf_engine_dst(voodoo_t *v, uint32_t a)
{
    if (!osa_rf_on || v != g_core.voodoo)
        return;
    for (int n = 0; n < 2; n++) {
        rf_fifo_t f;
        if (!rf_fifo(v, n, &f) || a < f.base || a >= f.end)
            continue;
        if (g_rf_eng[n].cap < (f.end >> 2)) {   /* indexed by VRAM word (rings sit low: base + size ≤ end) */
            uint32_t *nv = realloc(g_rf_eng[n].val, (size_t) (f.end >> 2) * 4u);
            uint8_t  *nm = realloc(g_rf_eng[n].mark, (size_t) (f.end >> 2));
            if (!nv || !nm) { free(nv); free(nm); g_rf_eng[n].val = NULL; g_rf_eng[n].mark = NULL; g_rf_eng[n].cap = 0; continue; }
            g_rf_eng[n].val = nv; g_rf_eng[n].mark = nm; g_rf_eng[n].cap = f.end >> 2;
            memset(nm, 0, (size_t) (f.end >> 2));
        }
        a &= ~3u;
        if (!g_rf_eng[n].on) {
            g_rf_eng[n].prev = 0xFFFFFFFFu;
            g_rf_eng[n].lo = g_rf_eng[n].hi = a;
            __atomic_store_n(&g_rf_eng[n].on, 1, __ATOMIC_SEQ_CST);
        } else {
            if (a < g_rf_eng[n].lo) __atomic_store_n(&g_rf_eng[n].lo, a, __ATOMIC_RELEASE);
            if (a > g_rf_eng[n].hi) __atomic_store_n(&g_rf_eng[n].hi, a, __ATOMIC_RELEASE);
        }
        if (g_rf_eng[n].prev != a) rf_eng_record(v, n);
        g_rf_eng[n].prev = a;
    }
}
void
osa_rf_engine_settle(voodoo_t *v)
{
    if (v != g_core.voodoo)
        return;
    for (int n = 0; n < 2; n++) {
        if (!g_rf_eng[n].on)
            continue;
        rf_eng_record(v, n);
        rf_fifo_t f;
        if (rf_fifo(v, n, &f) && g_rf_eng[n].mark) {
            /* waiting = from where the engine reads next up to the last word put in (ring order) — the engine's write
             * over those stays (on the card it destroys them too: they read back as what it wrote) */
            const int unc = __atomic_load_n(f.depth_wr, __ATOMIC_ACQUIRE) - __atomic_load_n(f.depth_rd, __ATOMIC_ACQUIRE);
            const uint32_t rp = (uint32_t) (n ? v->cmdfifo_rp_2 : v->cmdfifo_rp) & v->fb_mask;
            const uint32_t am = *f.amax;
            uint32_t k = 0, kept = 0;
            for (uint32_t a = g_rf_eng[n].lo; a <= g_rf_eng[n].hi && a < f.end; a += 4) {
                const uint32_t i = a >> 2;
                if (i >= g_rf_eng[n].cap || !g_rf_eng[n].mark[i]) continue;
                g_rf_eng[n].mark[i] = 0;
                int waiting = 0;
                if (unc > 0)
                    waiting = rp <= am ? (a >= rp && a <= am) : (a >= rp || a <= am);
                if (waiting) continue;
                /* a different value now = the guest stored a command there after the engine passed: it goes in */
                if (__atomic_load_n(rf_word(v, a), __ATOMIC_RELAXED) != g_rf_eng[n].val[i]) { kept++; continue; }
                __atomic_store_n(rf_word(v, a), RF_POISON, __ATOMIC_RELAXED);
                k++;
            }
            if (g_rf_eng_n++ < 4)
                serial_printf("[banshee] §ramfifo CMDFIFO %d: the engine wrote %x-%x inside the ring — %u free slots poisoned again · %u stored over by the guest since\n",
                              (uint64_t) n, (uint64_t) g_rf_eng[n].lo, (uint64_t) g_rf_eng[n].hi + 3u, (uint64_t) k, (uint64_t) kept);
        }
        __atomic_store_n(&g_rf_eng[n].on, 0, __ATOMIC_SEQ_CST);
    }
}
void
osa_rf_pkt_start(voodoo_t *v, int n)
{
    if (v != g_core.voodoo) return;
    g_rf_undo[n].n = 0;
    osa_rf_engine_settle(v);   /* the command before this packet is done */
}

/* vCPU thread, the guest stopped: put the words stored into free slots since the last sync into hole counting */
void
bcore_ramfifo_sync(void)
{
    voodoo_t *v = g_core.voodoo;
    if (!osa_rf_on || !v)
        return;
    int woke = 0;
    for (int n = 0; n < 2; n++) {
        rf_fifo_t f;
        if (!rf_fifo(v, n, &f))
            continue;
        if (*f.holecount)                                          /* not ours (a carve-era state): leave it */
            continue;
        const uint32_t words = (f.end - f.base) >> 2;
        int unc = __atomic_load_n(f.depth_wr, __ATOMIC_ACQUIRE) - __atomic_load_n(f.depth_rd, __ATOMIC_ACQUIRE);
        if (unc < 0) unc = 0;
        if ((uint32_t) unc >= words) continue;
        const uint32_t erp = (uint32_t) __atomic_load_n(n ? &v->cmdfifo_rp_2 : &v->cmdfifo_rp, __ATOMIC_ACQUIRE) & v->fb_mask;
        const int in_sub = n ? v->cmdfifo_in_sub_2 : v->cmdfifo_in_sub;
        /* Where the new words begin.  Caught up (nothing waiting): where the engine reads next — after the driver's JMP
         * that is its target (base), and the driver went on writing there (it writes the ring strictly in order: the
         * JMP, then base — RAMFIFO_DEBUG [rfseq] with the carve).  Words waiting: right after the last one put in. */
        uint32_t a, free;
        if (unc == 0 && !in_sub && erp >= f.base && erp < f.end) {
            a = erp; free = words;
        } else {
            a = *f.amax + 4u;
            if (a >= f.end || a < f.base) continue;                /* the last word put in was the ring's last: only a JMP goes on */
            free = (uint32_t) ((f.end - a) >> 2);                  /* no further than the end — the engine never wraps by itself */
            uint32_t c = __atomic_load_n(&g_rf_cons[n], __ATOMIC_ACQUIRE);   /* nor into what the engine has not read */
            if (c != 0xFFFFFFFFu && c > a && c < f.end && ((c - a) >> 2) < free) free = (c - a) >> 2;
        }
        uint32_t seen = 0, fed = 0, last = 0;
        const uint32_t from = a;
        while (seen < free && a < f.end) {
            if (__atomic_load_n(&g_rf_eng[n].on, __ATOMIC_SEQ_CST) && a >= __atomic_load_n(&g_rf_eng[n].lo, __ATOMIC_ACQUIRE) &&
                a <= __atomic_load_n(&g_rf_eng[n].hi, __ATOMIC_ACQUIRE))
                break;                                              /* the engine is writing here (osa_rf_engine_dst) */
            uint32_t w = __atomic_load_n(rf_word(v, a), __ATOMIC_ACQUIRE);
            if (w == RF_POISON) {
                /* a hole (body stored, header not yet — hole counting) or the end of what is new.  Either way stop here,
                 * unless the same hole has had words beyond it for RF_HOLE_DATA_US: then it is the guest's own data. */
                uint32_t k = 1, b = a;
                int beyond = 0;
                for (; k <= 16 && seen + k < free; k++) {
                    b += 4; if (b >= f.end) break;
                    if (__atomic_load_n(rf_word(v, b), __ATOMIC_ACQUIRE) != RF_POISON) { beyond = 1; break; }
                }
                if (!beyond)
                    break;
                unsigned long long now = voodoo_host_now_us();
                if (!g_rf_hole[n].on || g_rf_hole[n].addr != a) {
                    g_rf_hole[n].on = 1; g_rf_hole[n].addr = a; g_rf_hole[n].since = now; g_rf_holes++;
                    break;
                }
                if (now - g_rf_hole[n].since < RF_HOLE_DATA_US)
                    break;
                if (g_rf_pdata++ < 8)
                    serial_printf("[banshee] §ramfifo ★CMDFIFO %d word %x = RF_POISON held %lu us with data beyond — taken as data\n",
                                  (uint64_t) n, (uint64_t) a, (uint64_t) (now - g_rf_hole[n].since));
                g_rf_hole[n].on = 0;
            }
            if (g_rf_hole[n].on && g_rf_hole[n].addr == a) g_rf_hole[n].on = 0;
            last = a; fed++; seen++; a += 4;
        }
        if (fed && g_rf_dbg) {
            unsigned h = g_rf_hist_n++ & 63;
            g_rf_hist[h].from = from; g_rf_hist[h].last = last; g_rf_hist[h].fed = fed; g_rf_hist[h].amax0 = *f.amax;
            g_rf_hist[h].cons = g_rf_cons[n]; g_rf_hist[h].unc = unc; g_rf_hist[h].wrapped = from != *f.amax + 4u;
            g_rf_hist[h].erp = erp;
        }
        if (fed) {
            if (from != *f.amax + 4u) g_rf_wraps++;                 /* began at the engine's JMP target */
            *f.amin = *f.amax = last;                                /* bcore_lfb_written's in-order (and base-reset) branch */
            __atomic_add_fetch(f.depth_wr, (int) fed, __ATOMIC_RELEASE);
            g_rf_words += fed;
            woke = 1;
        }
    }
    g_rf_syncs++;
    if (woke)
        voodoo_wake_fifo_thread(v);
    if (g_rf_dbg && g_rf_syncs - g_rf_lastsay >= 2000000u) {   /* debug only: a guest that polls the card gets here all the time */
        g_rf_lastsay = g_rf_syncs;
        serial_printf("[banshee] §ramfifo %lu syncs · %lu words · %lu holes · %lu poison-valued data · %lu JMP restarts\n", g_rf_syncs, g_rf_words, g_rf_holes, g_rf_pdata, g_rf_wraps);
    }
}

/* snapshot (voodoo_host.c): put_back = 1 before VRAM is saved (a half-parsed packet is parsed again after a load, from
 * its start — its consumed words must be there), 0 after (poison again) */
void
osa_rf_snap_undo(voodoo_t *v, int put_back)
{
    if (!osa_rf_on || v != g_core.voodoo)
        return;
    for (int n = 0; n < 2; n++) {
        rf_undo_t *u = &g_rf_undo[n];
        if (!u->n || !(n ? v->osa_pkt2_active : v->osa_pkt_active))
            continue;
        for (uint32_t i = 0; i < u->n; i++)
            *rf_word(v, u->start + 4u * i) = put_back ? u->val[i] : RF_POISON;
    }
}
/* after a load: the free slots poisoned (a snapshot from a KVM host has none) */
void
osa_rf_after_load(voodoo_t *v)
{
    if (!osa_rf_on || v != g_core.voodoo)
        return;
    for (int n = 0; n < 2; n++) {
        rf_fifo_t f;
        /* the world before the load: an engine write into the ring the FIFO thread was inside (osa_rf_engine_dst) —
         * a mark left on stops every sync there · a hole it was timing is not one of this world's */
        __atomic_store_n(&g_rf_eng[n].on, 0, __ATOMIC_SEQ_CST);
        g_rf_eng[n].prev = 0xFFFFFFFFu;
        if (g_rf_eng[n].mark) memset(g_rf_eng[n].mark, 0, g_rf_eng[n].cap);
        g_rf_hole[n].on = 0;
        g_rf_undo[n].n = 0;
        g_rf_cons[n] = 0xFFFFFFFFu;
        if (!rf_fifo(v, n, &f) || *f.holecount)
            continue;
        {   uint32_t rp = (uint32_t) (n ? v->cmdfifo_rp_2 : v->cmdfifo_rp) & v->fb_mask;   /* where the engine reads next */
            if (rp >= f.base && rp < f.end) g_rf_cons[n] = rp; }
        const uint32_t words = (f.end - f.base) >> 2;
        int unc = f.depth_wr[0] - f.depth_rd[0];
        if (unc < 0) unc = 0;
        const uint32_t erp = (uint32_t) (n ? v->cmdfifo_rp_2 : v->cmdfifo_rp) & v->fb_mask;
        if (unc == 0) {
            rf_poison(v, &f, f.base, words);                         /* nothing waits: all of it is free */
        } else {
            /* free = after the last word put in up to where the engine reads (wrapping) */
            uint32_t a = *f.amax + 4u;
            if (a >= f.end || a < f.base) a = f.base;
            if (erp >= f.base && erp < f.end) {
                uint32_t d = erp >= a ? (erp - a) >> 2 : (f.end - a + erp - f.base) >> 2;
                rf_poison(v, &f, a, d);
            }
        }
        if (g_rf_undo[n].cap < words) {
            uint32_t *nv = realloc(g_rf_undo[n].val, (size_t) words * 4u);
            if (nv) { g_rf_undo[n].val = nv; g_rf_undo[n].cap = words; }
        }
    }
}
static void
osa_rf_depth_note(int n, uint32_t val)
{
    static int said;
    if (osa_rf_on && (val & 0xffff) && said++ < 4)
        serial_printf("[banshee] §ramfifo ★CMDFIFO %d depth written directly = %u (words written before it count — poisoned at enable?)\n",
                      (uint64_t) n, (uint64_t) (val & 0xffff));
}
static void
osa_rf_cmdw_note(uint32_t addr, uint32_t val)
{
    static int k;
    const uint32_t r = addr & 0x1fc;
    if (g_rf_dbg && (k++ < 60 || ((r == 0x2c || r == 0x34 || r == 0x3c || r == 0x44 || r == 0x20 || r == 0x24) && k < 2000)))
        serial_printf("[rfdbg] cmd reg %x = %x\n", (uint64_t) r, (uint64_t) val);
}
void
osa_rf_jmp_note(voodoo_t *v, int n, uint32_t at, uint32_t to)
{
    static int k;
    if (g_rf_dbg && v == g_core.voodoo && k++ < 2000)
        serial_printf("[rfdbg] engine JMP fifo %d at %x -> %x\n", (uint64_t) n, (uint64_t) at, (uint64_t) to);
}
