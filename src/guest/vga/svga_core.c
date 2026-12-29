/*
 * svga_core.c — card-agnostic 86Box-faithful SVGA memory engine.
 *
 * The plane-interleaved write/read engine, ported line-for-line from 86Box
 * tools/86box/src/src/video/vid_svga.c (svga_decode_addr:1801,
 * svga_write_common:1838, svga_read_common:2073).  VRAM is stored
 * PLANE-INTERLEAVED: a decoded offset `o` addresses four bytes
 * vram[(o<<2)|plane], and every access here shares that one representation.
 *
 * Stripped of 86Box host infrastructure that has no analogue here: the
 * `cycles`/monitor timing accounting, `xga_*_test`, and the `changedvram`
 * frame-dirty array (our renderers redraw whole frames — no dirty state).  Vendor hooks (translate_address for Cirrus BLT
 * remap, ven_write for write-modes 4/5) are function pointers, NULL until a
 * card layer installs them.  Nothing is on the datapath until P1 wires the
 * Cirrus A0000 full-trap funnel to gd54xx_write -> svga_write_linear.
 *
 * Parts from 86Box vid_svga.c, Copyright 2008-2019 Sarah Walker, 2016-2019 Miran Grca (GPL-2.0-or-later).
 */

#include "guest/vga/svga_core.h"
#include "guest/vga/cirrus_gd54xx.h"   /* vram_watch_hit — §vram-watch */
#include "tools/serial.h"              /* serial_printf — §vram-watch */
#include "guest/vga/vga_state.h"       /* vs.sequencer — SR4 b1 */

/* 86Box svga_decode_addr (vid_svga.c:1801): banked-window offset decode.
 * memory_map_mode = GR06[3:2]; returns 0xffffffff for an access outside the
 * currently mapped window (128k/64k/32k), else the pre-interleave offset with
 * the read/write bank folded in for the A0000 128k/64k windows. */
UINT32 svga_decode_addr(svga_core_t *svga, UINT32 addr, BOOLEAN write)
{
    int memory_map_mode = (svga->gdcreg[6] >> 2) & 3;

    addr &= 0x1ffff;

    switch (memory_map_mode) {
        case 0:
            break;
        case 1:
            if (addr >= 0x10000)
                return 0xffffffff;
            break;
        case 2:
            addr -= 0x10000;
            if (addr >= 0x8000)
                return 0xffffffff;
            break;
        default:
        case 3:
            addr -= 0x18000;
            if (addr >= 0x8000)
                return 0xffffffff;
            break;
    }

    /* SR4 b1 = 0: 16 KB per plane / 32 KB odd-even (see vga_mem.c
     * vga_window_decodes for the book lines). */
    if (!vs.sequencer.extended_mem && !vs.sequencer.chain_four &&
        addr >= (vs.sequencer.odd_even ? 0x4000u : 0x8000u))
        return 0xffffffff;

    if (memory_map_mode <= 1) {
        if (write)
            addr += svga->write_bank;
        else
            addr += svga->read_bank;
    }

    return addr;
}

/* 86Box svga_write_common (vid_svga.c:1838): the plane-interleaved write
 * engine — address transform (chain4/chain2/packed/ADDR_BY8/16), then the
 * write-mode 0-3 set/reset + logical-op (AND/OR/XOR) + bitmask pipeline into
 * vram[(o<<2)|plane].  Write modes >=4 defer to the vendor hook (Cirrus). */
void svga_write_common(svga_core_t *svga, UINT32 addr, UINT8 val, BOOLEAN linear)
{
    int          writemask2 = svga->writemask;
    int          reset_wm   = 0;
    svga_latch_t vall;
    UINT8        wm = svga->writemask;
    UINT8        count;
    UINT8        i;

    if (svga->adv_flags & SVGA_FLAG_ADDR_BY8)
        writemask2 = svga->seqregs[2];

    if (!linear) {
        addr = svga_decode_addr(svga, addr, TRUE);
        if (addr == 0xffffffff)
            return;
    }

    if ((svga->adv_flags & SVGA_FLAG_ADDR_BY16) && (svga->writemode == 4 || svga->writemode == 5))
        addr <<= 4;
    else if ((svga->adv_flags & SVGA_FLAG_ADDR_BY8) && (svga->writemode < 4))
        addr <<= 3;
    else if (((svga->chain4 && (svga->packed_chain4 || svga->force_old_addr)) || svga->fb_only) && (svga->writemode < 4)) {
        writemask2 = 1 << (addr & 3);
        addr &= ~3;
    } else if (svga->chain4 && (svga->writemode < 4)) {
        writemask2 = 1 << (addr & 3);
        if (!linear)
            addr &= ~3;
        addr = ((addr & 0xfffc) << 2) | ((addr & 0x30000) >> 14) | (addr & ~0x3ffff);
    } else if (svga->chain2_write) {
        writemask2 &= 0x5 << (addr & 1);
        addr &= ~1;
        addr <<= 2;
    } else
        addr <<= 2;

    addr &= svga->decode_mask;

    if (svga->translate_address)
        addr = svga->translate_address(addr, svga->priv);

    if (addr >= svga->vram_max)
        return;

    addr &= svga->vram_mask;

    /* §vram-watch — the write-mode pipeline's own store address.  Callers log
     * the address they HAND US; the transforms above (chain4/chain2/<<2,
     * decode_mask) can move it, so a probe upstream names a different byte than
     * the one that lands.  86Box mirror: svga_write_common's osa_vramw. */
    if (g_vram_watch_on && vram_watch_hit(addr))
        serial_printf("[vramw] svga-wc%s vram=%x val=%02x wmode=%d wmask=%02x\n",
                      linear ? "-lin" : "", (UINT64)addr, (UINT64)val,
                      (UINT64)svga->writemode, (UINT64)writemask2);

    count = 4;
    if (svga->adv_flags & SVGA_FLAG_LATCH8)
        count = 8;

    /* Undocumented Cirrus behaviour: with EXT_WRITE + ADDR_BY8 the byte write
     * mask affects all write modes, not just 1/4/5 (per the CL-GD542x Win3.1
     * 8bpp drivers) — hence the (0x80 >> i) mask arm below. */
    switch (svga->writemode) {
        case 0:
            val = ((val >> (svga->gdcreg[3] & 7)) | (val << (8 - (svga->gdcreg[3] & 7))));
            if ((svga->gdcreg[8] == 0xff) && !(svga->gdcreg[3] & 0x18) && (!svga->gdcreg[1] || svga->set_reset_disabled)) {
                for (i = 0; i < count; i++) {
                    if ((svga->adv_flags & SVGA_FLAG_EXT_WRITE) && (svga->adv_flags & SVGA_FLAG_ADDR_BY8)) {
                        if (writemask2 & (0x80 >> i))
                            svga->vram[addr | i] = val;
                    } else {
                        if (writemask2 & (1 << i))
                            svga->vram[addr | i] = val;
                    }
                }
                return;
            } else {
                for (i = 0; i < count; i++) {
                    if (svga->gdcreg[1] & (1 << i))
                        vall.b[i] = !!(svga->gdcreg[0] & (1 << i)) * 0xff;
                    else
                        vall.b[i] = val;
                }
            }
            break;
        case 1:
            for (i = 0; i < count; i++) {
                if ((svga->adv_flags & SVGA_FLAG_EXT_WRITE) && (svga->adv_flags & SVGA_FLAG_ADDR_BY8)) {
                    if (writemask2 & (0x80 >> i))
                        svga->vram[addr | i] = svga->latch.b[i];
                } else {
                    if (writemask2 & (1 << i))
                        svga->vram[addr | i] = svga->latch.b[i];
                }
            }
            return;
        case 2:
            for (i = 0; i < count; i++)
                vall.b[i] = !!(val & (1 << i)) * 0xff;

            if (!(svga->gdcreg[3] & 0x18) && (!svga->gdcreg[1] || svga->set_reset_disabled)) {
                for (i = 0; i < count; i++) {
                    if ((svga->adv_flags & SVGA_FLAG_EXT_WRITE) && (svga->adv_flags & SVGA_FLAG_ADDR_BY8)) {
                        if (writemask2 & (0x80 >> i))
                            svga->vram[addr | i] = (vall.b[i] & svga->gdcreg[8]) | (svga->latch.b[i] & ~svga->gdcreg[8]);
                    } else {
                        if (writemask2 & (1 << i))
                            svga->vram[addr | i] = (vall.b[i] & svga->gdcreg[8]) | (svga->latch.b[i] & ~svga->gdcreg[8]);
                    }
                }
                return;
            }
            break;
        case 3:
            val = ((val >> (svga->gdcreg[3] & 7)) | (val << (8 - (svga->gdcreg[3] & 7))));
            wm  = svga->gdcreg[8];
            svga->gdcreg[8] &= val;

            for (i = 0; i < count; i++)
                vall.b[i] = !!(svga->gdcreg[0] & (1 << i)) * 0xff;

            reset_wm = 1;
            break;
        default:
            if (svga->ven_write)
                svga->ven_write(svga, val, addr);
            return;
    }

    switch (svga->gdcreg[3] & 0x18) {
        case 0x00: /* Set */
            for (i = 0; i < count; i++) {
                if ((svga->adv_flags & SVGA_FLAG_EXT_WRITE) && (svga->adv_flags & SVGA_FLAG_ADDR_BY8)) {
                    if (writemask2 & (0x80 >> i))
                        svga->vram[addr | i] = (vall.b[i] & svga->gdcreg[8]) | (svga->latch.b[i] & ~svga->gdcreg[8]);
                } else {
                    if (writemask2 & (1 << i))
                        svga->vram[addr | i] = (vall.b[i] & svga->gdcreg[8]) | (svga->latch.b[i] & ~svga->gdcreg[8]);
                }
            }
            break;
        case 0x08: /* AND */
            for (i = 0; i < count; i++) {
                if ((svga->adv_flags & SVGA_FLAG_EXT_WRITE) && (svga->adv_flags & SVGA_FLAG_ADDR_BY8)) {
                    if (writemask2 & (0x80 >> i))
                        svga->vram[addr | i] = (vall.b[i] | ~svga->gdcreg[8]) & svga->latch.b[i];
                } else {
                    if (writemask2 & (1 << i))
                        svga->vram[addr | i] = (vall.b[i] | ~svga->gdcreg[8]) & svga->latch.b[i];
                }
            }
            break;
        case 0x10: /* OR */
            for (i = 0; i < count; i++) {
                if ((svga->adv_flags & SVGA_FLAG_EXT_WRITE) && (svga->adv_flags & SVGA_FLAG_ADDR_BY8)) {
                    if (writemask2 & (0x80 >> i))
                        svga->vram[addr | i] = (vall.b[i] & svga->gdcreg[8]) | svga->latch.b[i];
                } else {
                    if (writemask2 & (1 << i))
                        svga->vram[addr | i] = (vall.b[i] & svga->gdcreg[8]) | svga->latch.b[i];
                }
            }
            break;
        case 0x18: /* XOR */
            for (i = 0; i < count; i++) {
                if ((svga->adv_flags & SVGA_FLAG_EXT_WRITE) && (svga->adv_flags & SVGA_FLAG_ADDR_BY8)) {
                    if (writemask2 & (0x80 >> i))
                        svga->vram[addr | i] = (vall.b[i] & svga->gdcreg[8]) ^ svga->latch.b[i];
                } else {
                    if (writemask2 & (1 << i))
                        svga->vram[addr | i] = (vall.b[i] & svga->gdcreg[8]) ^ svga->latch.b[i];
                }
            }
            break;

        default:
            break;
    }

    if (reset_wm)
        svga->gdcreg[8] = wm;
}

/* 86Box svga_read_common (vid_svga.c:2073): loads the 4/8-byte plane latch
 * and returns either the selected plane's byte or the read-mode-1 colour-
 * compare result.  colourcompare/colournocare are read straight from
 * GR02/GR07 (svga->gdcreg[2]/[7]) rather than cached separately. */
UINT8 svga_read_common(svga_core_t *svga, UINT32 addr, BOOLEAN linear)
{
    UINT32 latch_addr = 0;
    int    readplane  = svga->readplane;
    UINT8  count;
    UINT8  temp;
    UINT8  ret = 0x00;

    if (svga->adv_flags & SVGA_FLAG_ADDR_BY8)
        readplane = svga->gdcreg[4] & 7;

    if (!linear) {
        addr = svga_decode_addr(svga, addr, FALSE);
        if (addr == 0xffffffff)
            return 0xff;
    }

    count = 2;
    if (svga->adv_flags & SVGA_FLAG_LATCH8)
        count = 3;

    latch_addr = (addr << count) & svga->decode_mask;
    count      = (1 << count);

    if (svga->adv_flags & SVGA_FLAG_ADDR_BY16)
        addr <<= 4;
    else if (svga->adv_flags & SVGA_FLAG_ADDR_BY8)
        addr <<= 3;
    else if ((svga->chain4 && (svga->packed_chain4 || svga->force_old_addr)) || svga->fb_only) {
        addr &= svga->decode_mask;
        if (svga->translate_address)
            addr = svga->translate_address(addr, svga->priv);
        if (addr >= svga->vram_max)
            return 0xff;
        latch_addr = (addr & svga->vram_mask) & ~3;
        for (UINT8 i = 0; i < count; i++)
            svga->latch.b[i] = svga->vram[latch_addr | i];
        return svga->vram[addr & svga->vram_mask];
    } else if (svga->chain4 && !svga->force_old_addr) {
        readplane = addr & 3;
        addr      = ((addr & 0xfffc) << 2) | ((addr & 0x30000) >> 14) | (addr & ~0x3ffff);
    } else if (svga->chain2_read) {
        readplane = (readplane & 2) | (addr & 1);
        addr &= ~1;
        addr <<= 2;
    } else
        addr <<= 2;

    addr &= svga->decode_mask;

    if (svga->translate_address) {
        latch_addr = svga->translate_address(latch_addr, svga->priv);
        addr       = svga->translate_address(addr, svga->priv);
    }

    /* standard VGA latched access */
    if (latch_addr >= svga->vram_max) {
        for (UINT8 i = 0; i < count; i++)
            svga->latch.b[i] = 0xff;
    } else {
        latch_addr &= svga->vram_mask;

        for (UINT8 i = 0; i < count; i++)
            svga->latch.b[i] = svga->vram[latch_addr | i];
    }

    if (addr >= svga->vram_max)
        return 0xff;

    addr &= svga->vram_mask;

    if (svga->readmode) {
        temp = 0xff;

        for (UINT8 pixel = 0; pixel < 8; pixel++) {
            for (UINT8 plane = 0; plane < count; plane++) {
                if (svga->gdcreg[7] & (1 << plane)) {
                    /* Care about this plane: clear the pixel's bit on a mismatch. */
                    if (((svga->latch.b[plane] >> pixel) & 1) != ((svga->gdcreg[2] >> plane) & 1))
                        temp &= ~(1 << pixel);
                }
            }
        }

        ret = temp;
    } else
        ret = svga->vram[addr | readplane];

    return ret;
}
