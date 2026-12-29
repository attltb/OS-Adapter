//  QEMU Cirrus CLGD 54xx VGABIOS Extension.
//
// Copyright (C) 2009  Kevin O'Connor <kevin@koconnor.net>
//  Copyright (c) 2004 Makoto Suzuki (suzu)
//
// This file may be distributed under the terms of the GNU LGPLv3 license.

#include "biosvar.h" // GET_GLOBAL
#include "bregs.h" // struct bregs
#include "hw/pci.h" // pci_config_readl
#include "hw/pci_regs.h" // PCI_BASE_ADDRESS_0
#include "output.h" // dprintf
#include "stdvga.h" // VGAREG_SEQU_ADDRESS
#include "string.h" // memset16_far
#include "vgabios.h" // SET_VGA
#include "vgautil.h" // VBE_total_memory


/****************************************************************
 * Cirrus mode tables
 ****************************************************************/

/* The tables live in cirrusmodes.inc and are GENERATED — every register value
 * in them is one the real GD5446 ROM (5446bv.vbi) was observed to program for
 * that mode.  Recipe: tools/tests/device/clvdump.c under
 * experiments/ini/video/clvdump.ini produces docs/ref/vbios/cirrus-vbios-regdump.log,
 * and tools/gen-cirrus-modes.py turns it into the .inc.  Same construction as
 * the S3 backend (s3virgemodes.inc); no VBIOS code is copied, only the values,
 * which are facts about the programming model.
 *
 * WHY THEY ARE NOT HAND-MAINTAINED ANY MORE.  What was here came from QEMU and
 * was written against QEMU's Cirrus model, and every divergence from the card's
 * own ROM stayed invisible for exactly as long as our device ignored the field
 * in question:
 *
 *   - SR07's upper nibble was set in every SVGA table, declaring the 0xA0000
 *     window undecoded while Windows' SVGA256.DRV was banking through it;
 *   - SR01 kept bit5 (screen off) after the mode set, and a renderer that takes
 *     that bit literally shows a black screen;
 *   - the 24bpp row offset was the tight pitch where the ROM pads to 1024;
 *   - MISC (0x3c2) was never programmed at all, so a mode inherited the
 *     previous mode's sync polarity and clock select;
 *   - all four VCLK numerators were written with one value (0x58), reassigning
 *     clocks a driver may later select by index;
 *   - and the attribute file was touched exactly twice per mode set —
 *     attr_mask(0x10, 0x01, on) then index 0x20 — so AR10 carried the previous
 *     mode's bits into the new one (blink surviving into packed 8bpp) and AR13
 *     was never written at all.  That last one is what put speckle through
 *     Duke3D's textures at 640x480x8 while flat surfaces stayed clean.
 *
 * Each was found by a user looking at a broken screen, and each fix was one
 * more hand-edit to a table nobody could audit.  Deriving the whole file from
 * the ROM's own register dump ends the class rather than the case: what the
 * mode set programs is now, by construction, what the card's ROM programs, and
 * re-deriving it is one command.
 */

struct cirrus_mode_s {
    u16 mode;           /* native INT10 AH=00 number */
    u16 vesamode;
    struct vgamode_s info;

    u8 misc;            /* 0x3c2 */
    u8 hidden_dac;      /* 0x3c6 */
    u16 *seq;           /* 0x3c4, (val<<8)|idx pairs */
    u16 *graph;         /* 0x3ce */
    u16 *crtc;          /* 0x3d4, standard + Cirrus extended */
    u8 *attr;           /* 0x3c0, values for index 0x00-0x14 */
};

/* The GD5428 VLB card (486 board, .config-vga-cl-isa) has its own ROM's tables —
 * a different mode set (132-column text 109h/10Ah/14h · no 32 bpp · nothing past
 * 2 MB) and different register values; the GD5446 keeps its own. */
#if CONFIG_VGA_CIRRUS_5428
#include "cirrusmodes5428.inc"
#else
#include "cirrusmodes.inc"
#endif

/* Every entry point that reads or writes an extended register runs behind
 * cirrus_unlock() (defined below) — the rule cirrus_unlock's own comment states,
 * now applied to the window / line-length / display-start / 1012h entries too:
 * a GD5428 (the 486 board's VLB card) answers FFh and drops writes past SR6 /
 * GR8 while SR6 is not 12h, and a guest may relock it at any point.  The 5446
 * never locks.  No measured consumer yet (2026-11-20: VBETEST's banked draw is
 * broken on this VBIOS on BOTH cards, and these calls did not change it). */
static void cirrus_unlock(void);


int
is_cirrus_mode(struct vgamode_s *vmode_g)
{
    return (vmode_g >= &cirrus_modes[0].info
            && vmode_g <= &cirrus_modes[ARRAY_SIZE(cirrus_modes)-1].info);
}

struct vgamode_s *
clext_find_mode(int mode)
{
    struct cirrus_mode_s *table_g = cirrus_modes;
    while (table_g < &cirrus_modes[ARRAY_SIZE(cirrus_modes)]) {
        if (GET_GLOBAL(table_g->mode) == mode
            || GET_GLOBAL(table_g->vesamode) == mode)
            return &table_g->info;
        table_g++;
    }
    return stdvga_find_mode(mode);
}

void
clext_list_modes(u16 seg, u16 *dest, u16 *last)
{
    int i;
    for (i=0; i<ARRAY_SIZE(cirrus_modes) && dest<last; i++) {
        u16 mode = GET_GLOBAL(cirrus_modes[i].vesamode);
        if (mode == 0xffff)
            continue;
        SET_FARVAR(seg, *dest, mode);
        dest++;
    }
    /* Only the Cirrus VESA modes belong in this list.  Upstream appended
     * stdvga_list_modes() here, which leaks the legacy VGA mode numbers
     * (0x00-0x13) into the VBE mode list.  vbe_104f01() then describes
     * mode 0x13 as a 320x200x8 packed mode with a linear framebuffer at
     * the PCI BAR, while a 4F02 on it falls back to stdvga and programs
     * plain chained mode 13h behind the 0xA0000 window -- so a program
     * that picks 320x200 off the list (Duke3D) renders into the LFB and
     * gets garbage.  The real GD5446 VBIOS lists no mode below 0x100, so
     * 86Box rejects 320x200 the same way it already rejects 320x400.
     * clext_find_mode() keeps its stdvga fallback, so software that asks
     * for 0x13 by number still works -- only enumeration changes. */
    SET_FARVAR(seg, *dest, 0xffff);
}


/****************************************************************
 * helper functions
 ****************************************************************/

int
clext_get_window(struct vgamode_s *curmode_g, int window)
{
    cirrus_unlock();
    return stdvga_grdc_read(window + 9);
}

int
clext_set_window(struct vgamode_s *curmode_g, int window, int val)
{
    /* Only DL is the bank: GR09/GR0A are 8 bits and the card ROMs write DL and
     * ignore DH.  Refusing val >= 0x100 (upstream) broke SciTech VBETEST's banked
     * draw: it calls 4F05 with junk in DH (DX=4630h, 47B0h, 4B00h, ... — 3642
     * calls, all refused), so only the ~170 calls made with DH=0 reached GR09 and
     * the 1024x768x8 picture came out as two 64 KB bands.  The card ROMs
     * («CL-GD542X VGA BIOS 1.41» on the GD5428, the GD5446's) draw it whole —
     * measured 2026-11-20 on both cards with this VBIOS. */
    cirrus_unlock();
    stdvga_grdc_write(window + 9, val & 0xff);
    return 0;
}

int
clext_get_linelength(struct vgamode_s *curmode_g)
{
    cirrus_unlock();
    u16 crtc_addr = stdvga_get_crtc();
    u8 reg13 = stdvga_crtc_read(crtc_addr, 0x13);
    u8 reg1b = stdvga_crtc_read(crtc_addr, 0x1b);
    return (((reg1b & 0x10) << 4) + reg13) * 8 / stdvga_vram_ratio(curmode_g);
}

// Framebuffer bytes between vertical lines that clext_set_mode() will actually
// program for this mode.  Read out of the mode's OWN CRTC table, so the number
// VBE reports (4F01 bytes_per_scanline, before the mode is set and CR13 can be
// read back) and the number the CRTC ends up holding cannot drift apart.  The
// stdvga default -- width * bpp / 8 -- is the TIGHT pitch, and the 24bpp modes
// are programmed padded (see ccrtc_800x600x24), so it would under-report those
// by up to a third and every VBE client would stride its rows wrong.
// Deliberate deviation from the card ROM (5446bv): its 4F01 reports width * 4
// for every 16KB-granular mode, which for 1024x768x24 (0x118) is 4096, while its
// own mode set programs CR13 = 80h for that mode (3072).  The offset register is
// 9 bits (CR13 + CR1B[4], max 4088 bytes), so 4096 cannot be programmed at all;
// the ROM's number is unreachable and we report the pitch the card scans.
//
// VBE window granularity (KB) for a mode — the unit 4F05 / the window function
// take a bank number in.  It has to be the unit the hardware banks in once the
// mode is set, and that is the mode table's own GR0B bit 5 (16KB on the modes
// whose framebuffer outgrows 256 * 4KB; 4KB everywhere else).  A single global
// 4 made a VBE client step 800x600x24 in 4KB units while GR09 counted 16KB —
// every 64KB window landed four times too far (Bolitare: horizontal bands).
int
clext_win_granularity(struct vgamode_s *vmode_g)
{
    if (!is_cirrus_mode(vmode_g))
        return GET_GLOBAL(VBE_win_granularity);
    struct cirrus_mode_s *table_g = container_of(
        vmode_g, struct cirrus_mode_s, info);
    u16 *graph_g = GET_GLOBAL(table_g->graph);
    for (;;) {
        u16 val = GET_GLOBAL(*graph_g);
        if (val == 0xffff)
            break;
        // table entries are (value << 8) | register
        if ((val & 0xff) == 0x0b)
            return (val & 0x2000) ? 16 : 4;
        graph_g++;
    }
    return 4;
}

int
clext_minimum_linelength(struct vgamode_s *vmode_g)
{
    if (!is_cirrus_mode(vmode_g))
        return stdvga_minimum_linelength(vmode_g);
    struct cirrus_mode_s *table_g = container_of(
        vmode_g, struct cirrus_mode_s, info);
    u16 *crtc_g = GET_GLOBAL(table_g->crtc);
    int rowoffset = 0;
    for (;;) {
        u16 val = GET_GLOBAL(*crtc_g);
        if (val == 0xffff)
            break;
        // table entries are (value << 8) | register
        if ((val & 0xff) == 0x13)
            rowoffset |= val >> 8;
        else if ((val & 0xff) == 0x1b)
            rowoffset |= ((val >> 8) & 0x10) << 4;
        crtc_g++;
    }
    if (!rowoffset)
        return stdvga_minimum_linelength(vmode_g);
    return rowoffset * 8 / stdvga_vram_ratio(vmode_g);
}

int
clext_set_linelength(struct vgamode_s *curmode_g, int val)
{
    cirrus_unlock();
    u16 crtc_addr = stdvga_get_crtc();
    val = DIV_ROUND_UP(val * stdvga_vram_ratio(curmode_g), 8);
    stdvga_crtc_write(crtc_addr, 0x13, val);
    stdvga_crtc_mask(crtc_addr, 0x1b, 0x10, (val & 0x100) >> 4);
    return 0;
}

int
clext_get_displaystart(struct vgamode_s *curmode_g)
{
    cirrus_unlock();
    u16 crtc_addr = stdvga_get_crtc();
    u8 b2 = stdvga_crtc_read(crtc_addr, 0x0c);
    u8 b1 = stdvga_crtc_read(crtc_addr, 0x0d);
    u8 b3 = stdvga_crtc_read(crtc_addr, 0x1b);
    u8 b4 = stdvga_crtc_read(crtc_addr, 0x1d);
    int val = (b1 | (b2<<8) | ((b3 & 0x01) << 16) | ((b3 & 0x0c) << 15)
               | ((b4 & 0x80) << 12));
    return val * 4 / stdvga_vram_ratio(curmode_g);
}

int
clext_set_displaystart(struct vgamode_s *curmode_g, int val)
{
    cirrus_unlock();
    u16 crtc_addr = stdvga_get_crtc();
    val = val * stdvga_vram_ratio(curmode_g) / 4;
    stdvga_crtc_write(crtc_addr, 0x0d, val);
    stdvga_crtc_write(crtc_addr, 0x0c, val >> 8);
    // Display-start address bits 16-19 live in the Cirrus extension regs
    // (CR1D bit7 = bit19, CR1B bits 0/2/3 = bits 16/17/18) — matching
    // clext_get_displaystart() and the GD5446 hardware.  Upstream wrote
    // val bits 8-11 here instead, silently corrupting any start >= 64K
    // dwords (256KB) and losing bit 16 entirely, which broke VESA page
    // flipping at 640x480+ (e.g. Duke3D).  [OS-Adapter fix]
    stdvga_crtc_mask(crtc_addr, 0x1d, 0x80, (val & 0x80000) >> 12);
    stdvga_crtc_mask(crtc_addr, 0x1b, 0x0d
                     , ((val & 0x10000) >> 16) | ((val & 0x60000) >> 15));
    return 0;
}

int
clext_save_restore(int cmd, u16 seg, void *data)
{
    if (cmd & SR_REGISTERS)
        return -1;
    return stdvga_save_restore(cmd, seg, data);
}


/****************************************************************
 * Mode setting
 ****************************************************************/

static void
cirrus_switch_mode_setregs(u16 *data, u16 port)
{
    for (;;) {
        u16 val = GET_GLOBAL(*data);
        if (val == 0xffff)
            return;
        outw(val, port);
        data++;
    }
}

/* Unlock the Cirrus extended register file (SR07-SR1F and the extended
 * GR/CR).  A guest may have relocked it at any point, so every entry point
 * that touches an extension runs behind this. */
static void
cirrus_unlock(void)
{
    stdvga_sequ_write(0x06, 0x12);
}

/* The hidden DAC / pixel-format register at 0x3c6: four consecutive reads arm
 * it, the next write lands on it, and a following pel-mask write disarms and
 * restores the mask. */
static void
cirrus_hidden_dac_write(u8 val)
{
    stdvga_pelmask_write(0x00);
    stdvga_pelmask_read();
    stdvga_pelmask_read();
    stdvga_pelmask_read();
    stdvga_pelmask_read();
    stdvga_pelmask_write(val);
    stdvga_pelmask_write(0xff);
}

/* SR0F is the DRAM control register, and a mode set must not write it whole:
 * bits [4:3] are the memory-size strap and bit7 is set by POST.  The only
 * mode-dependent bit is bit5, and across all 24 dumped register files it
 * tracks SR07 bit0 exactly — set in every extended mode, clear in every
 * legacy one (gen-cirrus-modes.py re-checks that invariant on every
 * regeneration and refuses to emit tables that break it).  So it is
 * programmed as one masked bit rather than carried in the tables. */
static void
cirrus_set_dram_control(int extended)
{
    stdvga_sequ_mask(0x0f, 0x20, extended ? 0x20 : 0x00);
}

static void
cirrus_switch_mode(struct cirrus_mode_s *table)
{
    cirrus_unlock();

    /* MISC first: it carries the clock select (bits [3:2]), which decides
     * whether the CRTC chain about to be written is clocked from VCLK0 or the
     * VCLK3 divisor the sequencer table programs. */
    stdvga_misc_write(GET_GLOBAL(table->misc));
    cirrus_switch_mode_setregs(GET_GLOBAL(table->seq), VGAREG_SEQU_ADDRESS);
    /* The ROM's extended mode set leaves the hardware cursor OFF: SR12 = 00
     * (cursor enable, 64x64 size, DAC extended-colour access all clear).
     * Observed on the real 5446bv.vbi (video_bios = real, 2026-11-01): the
     * Win98 desktop's SR12=05 went 05->00 inside the mode set to Pandemonium's
     * DirectDraw 640x400.  The Win98 driver does not touch SR12 after that set,
     * so with our VBIOS — which left SR12 alone — the desktop's cursor stayed
     * lit over the game.  (The regdump's per-mode SR12=00 could not show this:
     * the dump tool never lights the cursor.)  Only the extended path: what
     * the ROM does to SR12 on a standard VGA mode set was not observed. */
    stdvga_sequ_write(0x12, 0x00);
    cirrus_switch_mode_setregs(GET_GLOBAL(table->crtc), stdvga_get_crtc());
    cirrus_switch_mode_setregs(GET_GLOBAL(table->graph), VGAREG_GRDC_ADDRESS);
    cirrus_set_dram_control(stdvga_sequ_read(0x07) & 0x01);

    cirrus_hidden_dac_write(GET_GLOBAL(table->hidden_dac));

    /* THE WHOLE ATTRIBUTE FILE, from the table.  What used to be here was
     * `attr_mask(0x10, 0x01, on)` plus the index-0x20 unblank, and that is a
     * mode set only for the bits it happens to name: AR10 kept whatever the
     * previous mode left in it (0x0c from text, so blink stayed lit under
     * packed 8bpp) and AR13 was never written, so the text pan value 0x08
     * survived into every SVGA mode and shifted pixels by half a byte.  The
     * real ROM reprograms AR00-AR14 — including the identity palette that a
     * graphics mode needs where text wants the EGA one — and these values are
     * that file, read off the card. */
    u8 *attrs = GET_GLOBAL(table->attr);
    int i;
    for (i = 0; i <= 0x14; i++)
        stdvga_attr_write(i, GET_GLOBAL(attrs[i]));
    stdvga_attrindex_write(0x20);

    /* No explicit unblank: the tables carry the ROM's own SR01, which leaves
     * bit5 (screen off) CLEAR.  clext's tables held 0x21 and relied on a mask
     * here to undo it, and before that mask existed every SVGA mode was handed
     * back with the sequencer's display output still disabled — invisible only
     * because our renderer exempted packed SVGA from the blank decision.  86Box
     * takes the bit literally (`svga->scrblank = seqregs[1] & 0x20`,
     * vid_svga.c:329) and so does the hardware. */
}

static void
cirrus_enable_16k_granularity(void)
{
    stdvga_grdc_mask(0x0b, 0x00, 0x20);
}

static void
cirrus_clear_vram(u16 fill)
{
    cirrus_enable_16k_granularity();
    int count = GET_GLOBAL(VBE_total_memory) / (16 * 1024);
    int i;
    for (i=0; i<count; i++) {
        stdvga_grdc_write(0x09, i);
        memset16_far(SEG_GRAPH, 0, fill, 16 * 1024);
    }
    stdvga_grdc_write(0x09, 0x00);
}

/* Extended-register switchback: before delegating a standard VGA mode to
 * stdvga_set_mode, put the extended file back the way the ROM leaves it for a
 * legacy mode (extensions off, banks at 0, 4KB granularity, hidden DAC
 * neutral), so a prior SVGA mode cannot leak depth or geometry bits into mode
 * 03h/13h.  The values are the ones common to the ROM's own 03h/12h/13h
 * register files. */
static void
cirrus_switchback(void)
{
    cirrus_unlock();
    cirrus_switch_mode_setregs(cseq_switchback, VGAREG_SEQU_ADDRESS);
    cirrus_switch_mode_setregs(ccrtc_switchback, stdvga_get_crtc());
    cirrus_switch_mode_setregs(cgraph_switchback, VGAREG_GRDC_ADDRESS);
    cirrus_set_dram_control(0);
    cirrus_hidden_dac_write(0x00);
}

/* VBE/PM (INT 10h AX=4F10h) as the CL-GD5436/46 PCI VGA BIOS 1.25 does it
 * (5446bv.vbi 0x2d64-0x2de1): BL=0 reports BX=0710h (standby, suspend, off;
 * VBE/PM 1.0) and fails unless ES:DI = 0; BL=1 takes BH = 0/1/2/4, keeps it in
 * SR14[2:0] (Scratch Pad 2) and sets GRE[2:1] — standby = static HSYNC (01),
 * suspend = static VSYNC (10), off = both (11) (TRM §9.10 Table 9-41,
 * 15923-15947); BL=2 returns BH = SR14[2:0].  Any other BL leaves AX alone
 * (function not supported).  A mode set turns the syncs back on. */
void
clext_vbe_pm(struct bregs *regs)
{
    u8 bh = regs->bh, cl;
    switch (regs->bl) {
    case 0x00:
        if (regs->es || regs->di) { regs->ax = 0x014f; return; }
        regs->bx = 0x0710;
        break;
    case 0x01:
        if ((bh & 0xf8) || bh >= 5 || bh == 3) { regs->ax = 0x014f; return; }
        cl = bh << 1;
        if (cl & 0x08)
            cl = 0x06;
        stdvga_sequ_write(0x14, (stdvga_sequ_read(0x14) & 0xf8) | bh);
        stdvga_grdc_write(0x0e, (stdvga_grdc_read(0x0e) & 0xf9) | cl);
        break;
    case 0x02:
        regs->bh = stdvga_sequ_read(0x14) & 0x07;
        break;
    default:
        return;
    }
    regs->ax = 0x004f;
}

int
clext_set_mode(struct vgamode_s *vmode_g, int flags)
{
    /* the ROM's mode set clears GRE[2:1] (5446bv.vbi 0x3365-0x3370) */
    stdvga_grdc_write(0x0e, stdvga_grdc_read(0x0e) & 0xf9);
    if (!is_cirrus_mode(vmode_g)) {
        cirrus_switchback();
        dprintf(1, "cirrus mode switch regular\n");
        return stdvga_set_mode(vmode_g, flags);
    }
    struct cirrus_mode_s *table_g = container_of(
        vmode_g, struct cirrus_mode_s, info);
    cirrus_switch_mode(table_g);
    u8 memmodel = GET_GLOBAL(vmode_g->memmodel);
    if (!(flags & MF_NOPALETTE)) {
        if (memmodel == MM_PACKED)
            stdvga_set_packed_palette();
        else if (memmodel == MM_PLANAR || memmodel == MM_TEXT)
            /* The ROM offers 800x600x4, 1024x768x4 and 1280x1024x4, which
             * clext's tables did not have at all.  A planar mode indexes the
             * DAC through the attribute file, so it wants the EGA palette
             * where a packed mode wants the linear one. */
            stdvga_set_ega_palette();
        /* MM_DIRECT bypasses the DAC. */
    }
    if (memmodel == MM_TEXT) {
        /* The GD5428 ROM's 132-column text modes (109h 132x25 · 10Ah 132x43 ·
         * 14h): blank cells in the B800 buffer and the font the table's CR09
         * asks for (14 / 8 / 16 lines), as s3trio64.c does for its own. */
        if (!(flags & MF_NOCLEARMEM))
            memset16_far(SEG_CTEXT, 0, 0x0720, 32*1024);
        u8 cheight = GET_GLOBAL(vmode_g->cheight);
        u8 *font = (cheight == 8)  ? vgafont8
                 : (cheight == 14) ? vgafont14
                                   : vgafont16;
        stdvga_load_font(get_global_seg(), font, 0x100, 0, 0, cheight);
    } else if (!(flags & MF_NOCLEARMEM))
        // fill with 0xff to keep win 2K happy
        cirrus_clear_vram(flags & MF_LEGACY ? 0xffff : 0x0000);
    /* Put the bank window back the way this mode's table asks for it.
     * cirrus_clear_vram() switches to 16KB granularity for its bank-stepped
     * clear, and leaving that set was the 256-colour desktop's x4 spread: the
     * Windows and SciTech drivers program GR09 assuming the 4KB granularity the
     * mode was handed over in.  It cannot be restored to a constant either —
     * GR09 is eight bits, so 4KB reaches only 256 * 4KB = 1MB through the
     * window and a framebuffer larger than that needs 16KB or its top is simply
     * unreachable.  The mode tables carry the ROM's own GR0B (16KB on exactly
     * the modes over 1MB), so re-running the graph table states the answer
     * instead of recomputing it. */
    cirrus_switch_mode_setregs(GET_GLOBAL(table_g->graph), VGAREG_GRDC_ADDRESS);
    return 0;
}


/****************************************************************
 * extbios
 ****************************************************************/

static void
clext_101280(struct bregs *regs)
{
    cirrus_unlock();
    u8 v = stdvga_crtc_read(stdvga_get_crtc(), 0x27);
    if (v == 0xa0)
        // 5430
        regs->ax = 0x0032;
    else if (v == 0xb8)
        // 5446
        regs->ax = 0x0039;
    else if (v == 0x98)
        // 5428 — the card ROM (CL-GD542X 1.41) answers 0018h, measured
        // 2026-11-20.  With 00FFh (unknown) the Win95 Cirrus driver
        // (CIRRUS.DRV/.VXD 4.03.00.2030) left the adapter unconfigured.
        regs->ax = 0x0018;
    else
        regs->ax = 0x00ff;
    regs->bx = 0x00;
    return;
}

static void
clext_101281(struct bregs *regs)
{
    /* BIOS version.  The GD5428 card ROM answers 0141h (1.41); what the 5446 ROM
     * answers has not been measured, so it keeps upstream's 0100h. */
    regs->ax = CONFIG_VGA_CIRRUS_5428 ? 0x0141 : 0x0100;
}

static void
clext_101282(struct bregs *regs)
{
    cirrus_unlock();
    regs->al = stdvga_crtc_read(stdvga_get_crtc(), 0x27) & 0x03;
    /* the GD5428 card ROM answers AH=00 (AX=0000h, measured); 5446 unmeasured */
    regs->ah = CONFIG_VGA_CIRRUS_5428 ? 0x00 : 0xAF;
}

static void
clext_101285(struct bregs *regs)
{
    regs->al = GET_GLOBAL(VBE_total_memory) / (64*1024);
}

static void
clext_10129a(struct bregs *regs)
{
    regs->ax = 0x4060;
    regs->cx = 0x1132;
}

extern void a0h_callback(void);
ASM16(
    // fatal: not implemented yet
    "a0h_callback:"
    "cli\n"
    "hlt\n"
    "lretw");

static void
clext_1012a0(struct bregs *regs)
{
    struct vgamode_s *table_g = clext_find_mode(regs->al & 0x7f);
    regs->ah = (table_g ? 1 : 0);
    regs->bx = (u32)a0h_callback;
    regs->ds = regs->si = regs->es = regs->di = 0xffff;
}

static void
clext_1012a1(struct bregs *regs)
{
    regs->bx = 0x0e00; // IBM 8512/8513, color
}

static void
clext_1012a2(struct bregs *regs)
{
    regs->al = 0x07; // HSync 31.5 - 64.0 kHz
}

static void
clext_1012ae(struct bregs *regs)
{
    regs->al = 0x01; // High Refresh 75Hz
}

static void
clext_1012XX(struct bregs *regs)
{
    debug_stub(regs);
}

void
clext_1012(struct bregs *regs)
{
    switch (regs->bl) {
    case 0x80: clext_101280(regs); break;
    case 0x81: clext_101281(regs); break;
    case 0x82: clext_101282(regs); break;
    case 0x85: clext_101285(regs); break;
    case 0x9a: clext_10129a(regs); break;
    case 0xa0: clext_1012a0(regs); break;
    case 0xa1: clext_1012a1(regs); break;
    case 0xa2: clext_1012a2(regs); break;
    case 0xae: clext_1012ae(regs); break;
    default:   clext_1012XX(regs); break;
    }
}


/****************************************************************
 * init
 ****************************************************************/

static int
cirrus_check(void)
{
    stdvga_sequ_write(0x06, 0x92);
    return stdvga_sequ_read(0x06) == 0x12;
}

static u8
cirrus_get_memsize(void)
{
    // get DRAM band width
    u8 v = stdvga_sequ_read(0x0f);
    u8 x = (v >> 3) & 0x03;
    if (x == 0x03 && v & 0x80)
        // 4MB
        return 0x40;
    return 0x04 << x;
}

int
clext_setup(void)
{
    int ret = stdvga_setup();
    if (ret)
        return ret;

    dprintf(1, "cirrus init\n");
    if (! cirrus_check())
        return -1;
    dprintf(1, "cirrus init 2\n");

    // memory setup
    stdvga_sequ_write(0x0a, stdvga_sequ_read(0x0f) & 0x18);

    /* MCLK.  SR1F is the memory clock divisor and nothing in this file ever
     * wrote it, so it read back as ZERO — and a driver that asks the card how
     * fast its memory is and divides by the answer takes #DE.
     *
     * Measured: Win3.1(kr) + CL-GD5436/46 v1.14 + DCI54X6.DRV (the Cirrus DCI
     * provider).  Media Player opening any .avi raised the Windows divide
     * overflow box before a single frame; with `video_bios = real` the same
     * guest on the same device model played it.  Bisecting the register state
     * the two firmwares leave behind (tools/tests/device/clregs.c) put it on
     * this one write: SR1F alone, nothing else changed, and it plays.
     *
     * The value is not invented.  docs/ref/vbios/cirrus-vbios-regdump.log is the real
     * GD5446 ROM's own dump and carries SR1F=0x2d in ALL 22 of its modes —
     * it is board configuration set once at POST, not per-mode state, which is
     * exactly why generating the mode tables from that dump (6bdc531) could
     * not pick it up.  MCLK = 0x2d * 14.31818MHz / 8 = 80.5 MHz.
     *
     * ★Four more POST-time constants in that dump are still ours-0 / ROM-set
     * and are left alone deliberately: SR09=0x44 SR0A=0x40 SR14=0x08
     * SR17=0x21 (SR0A being ours-0x18 from the line above).  They are the same
     * class of gap, but no measured consumer names them yet, and this file has
     * a history of rules put in without one.  clregs.c reports all five on
     * every run, so they stay visible.  docs/oracle/UPSTREAM-DEFECTS.md §3. */
    stdvga_sequ_write(0x1f, CIRRUS_POST_SR1F);   /* 2Dh on the 5446 · 1Ch on the 5428 */
    // set vga mode
    stdvga_sequ_write(0x07, 0x00);
    // reset bitblt
    stdvga_grdc_write(0x31, 0x04);
    stdvga_grdc_write(0x31, 0x00);

    if (GET_GLOBAL(HaveRunInit))
        return 0;

    u32 lfb_addr = 0;
    int bdf = GET_GLOBAL(VgaBDF);
    if (CONFIG_VGA_PCI && bdf >= 0)
        lfb_addr = (pci_config_readl(bdf, PCI_BASE_ADDRESS_0)
                    & PCI_BASE_ADDRESS_MEM_MASK);
    SET_VGA(VBE_framebuffer, lfb_addr);
    u16 totalmem = cirrus_get_memsize();
    SET_VGA(VBE_total_memory, totalmem * 64 * 1024);
    /* Report 4KB window granularity, matching the GR0B-bit5-clear (4KB) bank
     * state we now hand off in.  This keeps a ROM-VBE guest's 4F05 window
     * math (bank = offset / granularity → GR09) consistent with the 4KB
     * hardware banking, the same convention external providers (SDD/UniVBE)
     * and Windows Cirrus drivers assume. */
    SET_VGA(VBE_win_granularity, 4);

    return 0;
}
