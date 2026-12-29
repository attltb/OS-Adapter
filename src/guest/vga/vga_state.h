/*
 * vga_state.h — VGA device state structure.
 *
 * Complete register-level state for a standard VGA controller with
 * Bochs VBE (DISPI) extensions.  Translated from Bochs vgacore.h.
 *
 * All five register groups (Sequencer, Graphics Controller, CRTC,
 * Attribute Controller, DAC/PEL) plus VBE state and tile-based
 * dirty tracking for the renderer.
 */

#ifndef VGA_STATE_H
#define VGA_STATE_H

#include <efi.h>
#include "guest/vga/cirrus_gd54xx.h"   /* gd54xx_t (embedded below) */


/* ================================================================== */
/* VBE (Bochs DISPI) constants                                         */
/* ================================================================== */

#define VBE_DISPI_IOPORT_INDEX      0x01CE
#define VBE_DISPI_IOPORT_DATA       0x01CF

#define VBE_DISPI_INDEX_ID          0x00
#define VBE_DISPI_INDEX_XRES        0x01
#define VBE_DISPI_INDEX_YRES        0x02
#define VBE_DISPI_INDEX_BPP         0x03
#define VBE_DISPI_INDEX_ENABLE      0x04
#define VBE_DISPI_INDEX_BANK        0x05
#define VBE_DISPI_INDEX_VIRT_WIDTH  0x06
#define VBE_DISPI_INDEX_VIRT_HEIGHT 0x07
#define VBE_DISPI_INDEX_X_OFFSET    0x08
#define VBE_DISPI_INDEX_Y_OFFSET    0x09
#define VBE_DISPI_INDEX_VIDEO_MEMORY_64K 0x0A
#define VBE_DISPI_INDEX_DDC         0x0B

#define VBE_DISPI_ID0               0xB0C0
#define VBE_DISPI_ID1               0xB0C1
#define VBE_DISPI_ID2               0xB0C2
#define VBE_DISPI_ID3               0xB0C3
#define VBE_DISPI_ID4               0xB0C4
#define VBE_DISPI_ID5               0xB0C5

#define VBE_DISPI_DISABLED          0x00
#define VBE_DISPI_ENABLED           0x01
#define VBE_DISPI_GETCAPS           0x02
#define VBE_DISPI_8BIT_DAC          0x20
#define VBE_DISPI_LFB_ENABLED       0x40
#define VBE_DISPI_NOCLEARMEM        0x80

/* 게스트에게 선언되는 VBE 상한 (카드마다 · vs.vbe.max_xres/yres).
 * VBE_DISPI_MAX_* = 당대 카드들 — 1990s 말 최상급 CRT (Sony Trinitron GDM-F500 등) 실효 상한 기준.
 * VBE_DISPI_STD_MAX_* = std 카드 (§std-16m · 2026-12-06 사용자: 16 MB · 2560×1600 — QEMU std VGA 의 메모리 기본).
 * GUEST_SURFACE_W/H (render/surface.h) = 가장 큰 쪽 (STD) 과 동기화 — surface 크기 ≡ VBE 선언 최대 ≡ 에뮬 가능한 최대. */
#define VBE_DISPI_MAX_XRES          1600
#define VBE_DISPI_MAX_YRES          1200
#define VBE_DISPI_STD_MAX_XRES      2560
#define VBE_DISPI_STD_MAX_YRES      1600
#define VBE_DISPI_STD_VIDEO_MEMORY_MB 16
#define VBE_DISPI_MAX_BPP           32

#define VBE_DISPI_TOTAL_VIDEO_MEMORY_MB  4
#define VBE_DISPI_TOTAL_VIDEO_MEMORY_KB  (VBE_DISPI_TOTAL_VIDEO_MEMORY_MB * 1024)
#define VBE_DISPI_TOTAL_VIDEO_MEMORY_BYTES (VBE_DISPI_TOTAL_VIDEO_MEMORY_KB * 1024)

#define VBE_DISPI_LFB_PHYSICAL_ADDRESS   0xE0000000

/* 4bpp VBE plane shift (smaller than standard VGA) */
#define VBE_DISPI_4BPP_PLANE_SHIFT  22

/* ================================================================== */
/* VGA state structure                                                 */
/* ================================================================== */

typedef struct {
    /* ---- Misc Output Register ---- */
    struct {
        UINT8 color_emulation;      /* 1=color (3Dx), 0=mono (3Bx) */
        UINT8 enable_ram;           /* enable CPU access to video memory */
        UINT8 clock_select;         /* 0=25MHz, 1=28MHz */
        UINT8 select_high_bank;     /* odd/even high 64K bank select */
        UINT8 horiz_sync_pol;       /* bit6: negative if set */
        UINT8 vert_sync_pol;        /* bit7: negative if set */
    } misc_output;

    /* ---- CRTC (CRT Controller) ---- */
    struct {
        UINT8 address;              /* current register index */
        UINT8 reg[0x80];            /* 0x00-0x18 std VGA; 0x19-0x27 Cirrus ext
                                     * (0x27 = read-only chip ID, GD5446=0xb8);
                                     * 0x50-0x5E the GD5446 video-capture file.
                                     * ★0x80, not 0x40 — the index is 7 bits on
                                     * this part (§crtc-index-width). */
        UINT8 write_protect;        /* reg[0x11] bit 7 */
    } CRTC;

    /* ---- Attribute Controller ---- */
    struct {
        UINT8  flip_flop;           /* 0=address, 1=data-write */
        UINT8  address;             /* register number (bits 0-4) */
        UINT8  video_enabled;       /* bit 5 of address byte */
        UINT8  palette_reg[16];     /* internal palette registers */
        UINT8  overscan_color;
        UINT8  color_plane_enable;  /* 4-bit plane enable mask */
        UINT8  horiz_pel_panning;
        UINT8  color_select;        /* bits 2-3 of DAC index */
        struct {
            UINT8 graphics_alpha;        /* 0=text, 1=graphics */
            UINT8 display_type;          /* 0=color, 1=mono */
            UINT8 enable_line_graphics;  /* 9th column for chars C0-DF */
            UINT8 blink_intensity;       /* 0=intensity, 1=blink */
            UINT8 pixel_panning_compat;
            UINT8 pixel_clock_select;    /* 0=normal, 1=divide by 2 */
            UINT8 internal_palette_size; /* 0=6-bit, 1=8-bit */
        } mode_ctrl;
    } attribute_ctrl;

    /* ---- DAC / PEL ---- */
    struct {
        UINT8 write_data_register;  /* current write address */
        UINT8 write_data_cycle;     /* 0, 1, 2 (R, G, B) */
        UINT8 read_data_register;   /* current read address */
        UINT8 read_data_cycle;      /* 0, 1, 2 (R, G, B) */
        UINT8 dac_state;            /* 0x00=write, 0x03=read */
        struct {
            UINT8 red;
            UINT8 green;
            UINT8 blue;
        } data[256];                /* 256-entry color palette */
        UINT8 mask;                 /* PEL mask register (0x3C6) */
    } pel;

    /* ---- Graphics Controller ---- */
    struct {
        UINT8  index;               /* current register index */
        UINT8  set_reset;           /* reg 0: 4-bit set/reset value */
        UINT8  enable_set_reset;    /* reg 1: 4-bit enable mask */
        UINT8  color_compare;       /* reg 2: 4-bit compare value */
        UINT8  data_rotate;         /* reg 3 bits 0-2: rotation count */
        UINT8  raster_op;           /* reg 3 bits 3-4: 0=NOP,1=AND,2=OR,3=XOR */
        UINT8  read_map_select;     /* reg 4: which plane to read */
        UINT8  write_mode;          /* reg 5 bits 0-1: write mode 0-3 */
        UINT8  read_mode;           /* reg 5 bit 3: 0=plane, 1=compare */
        UINT8  odd_even;            /* reg 5 bit 4 / reg 6 bit 1 */
        UINT8  chain_odd_even;      /* reg 6 bit 1 */
        UINT8  shift_reg;           /* reg 5 bits 5-6: 0=planar,1=CGA,2=256col */
        UINT8  graphics_alpha;      /* reg 6 bit 0: 0=text, 1=graphics */
        UINT8  memory_mapping;      /* reg 6 bits 2-3:
                                     *   0=A0000-BFFFF (128K)
                                     *   1=A0000-AFFFF (64K EGA/VGA)
                                     *   2=B0000-B7FFF (32K mono)
                                     *   3=B8000-BFFFF (32K CGA) */
        UINT8  color_dont_care;     /* reg 7: 4-bit mask for read mode 1 */
        UINT8  bitmask;             /* reg 8: bit mask for writes */
        UINT8  latch[4];            /* internal plane latches */
    } graphics_ctrl;

    /* ---- Sequencer ---- */
    struct {
        UINT8 index;                /* current register index */
        UINT8 map_mask;             /* reg 2: 4-bit plane write enable */
        UINT8 seq2_raw;             /* reg 2: full 8-bit value — Cirrus ADDR_BY8 uses
                                     * all 8 bits as the byte write-mask (86Box
                                     * svga_write_common: writemask2 = seqregs[2]) */
        UINT8 reset1;               /* reg 0 bit 0: async reset */
        UINT8 reset2;               /* reg 0 bit 1: sync reset */
        UINT8 reg1;                 /* reg 1: clocking mode (raw byte) */
        UINT8 char_map_select;      /* reg 3: character map select */
        UINT8 extended_mem;         /* reg 4 bit 1: >64K memory */
        UINT8 odd_even;             /* reg 4 bit 2: odd/even disable */
        UINT8 chain_four;           /* reg 4 bit 3: chain-4 enable */
        UINT8 seq4_raw;             /* reg 4: the byte as WRITTEN.  Bits 0 and 7:4
                                     * decode to nothing, but the register is a
                                     * latch on the card and a guest reads them
                                     * back — 86Box keeps the whole byte
                                     * (vid_svga.c:357/602), Bochs rebuilds the
                                     * three decoded bits and returns 0 for the
                                     * rest (vgacore.cc:606), and we inherited
                                     * the Bochs side.  Measured cost: the real
                                     * GD5446 ROM leaves bit0 set in text mode,
                                     * so SR04 read back 0x02 here against 0x03
                                     * on the reference for EVERY text row. */
        UINT8 clear_screen;         /* reg 1 bit 5: screen off */
    } sequencer;

    /* ---- VBE (Bochs DISPI) ---- */
    struct {
        UINT16 cur_dispi;           /* current DISPI version (B0C0-B0C5) */
        UINT16 curindex;            /* current DISPI register index */
        UINT16 xres;                /* horizontal resolution */
        UINT16 yres;                /* vertical resolution */
        UINT16 bpp;                 /* bits per pixel (4,8,15,16,24,32) */
        UINT16 max_xres;            /* max supported X */
        UINT16 max_yres;            /* max supported Y */
        UINT16 max_bpp;             /* max supported BPP */
        UINT16 bank;                /* current 64K bank */
        UINT8  enabled;             /* VBE mode active */
        UINT16 offset_x;            /* display X offset (panning) */
        UINT16 offset_y;            /* display Y offset (panning) */
        UINT16 virtual_xres;        /* virtual screen width */
        UINT16 virtual_yres;        /* virtual screen height */
        UINT32 virtual_start;       /* byte offset to visible start */
        UINT32 visible_screen_size; /* bytes for current mode */
        UINT8  bpp_multiplier;      /* bytes per pixel */
        UINT8  lfb_enabled;         /* linear framebuffer active */
        UINT8  get_capabilities;    /* in GETCAPS mode */
        UINT8  dac_8bit;            /* 8-bit DAC mode */
        UINT8  ddc_enabled;         /* DDC support */
        UINT32 base_address;        /* LFB physical address */
    } vbe;

    /* ---- Cirrus Logic GD5446 SVGA extensions ---- */
    /* Cirrus adds extended Sequencer (0x06-0x1F), Graphics (0x09-0x3F)
     * and CRTC (0x19-0x1D, stored in CRTC.reg) registers on top of the
     * standard VGA file.  SR06 gates access: writing (val & 0x17)==0x12
     * unlocks the extensions (SR06 reads 0x12); any other value locks
     * (SR06 reads 0x0F).  Pixel depth in packed/direct modes comes from
     * SR07 (bit0 = extended-mode enable, bits[3:1] select bpp), NOT DISPI.
     * Bank switching uses GR09/GR0A (offsets) + GR0B (dual-bank +
     * granularity).  The pixel format for hi-color is refined by the
     * hidden DAC register behind port 0x3C6 (armed by 4 consecutive
     * reads).  See third_party/seabios/vgasrc/clext.c (the driver that
     * programs all of this). */
    struct {
        UINT8  active;              /* Cirrus VGABIOS present (blob profile) */
        UINT8  sr[0x20];            /* extended sequencer regs (idx 0x05-0x1F raw) */
        UINT8  gr[0x40];            /* extended graphics regs (idx 0x09-0x3F raw) */
        UINT8  hidden_dac;          /* 0x3C6 hidden DAC register (pixel format) */
        UINT8  hidden_dac_lockidx;  /* 0x3C6 consecutive-read arming counter */
        UINT32 bank_base[2];        /* computed VRAM byte offset for window A/B */
        /* GD54xx hardware cursor (86Box svga->hwcursor).  Programmed via SR10-13:
         * SR10/SR11 = X/Y position (val<<3 | index-high-3-bits), SR12 bit0 = show,
         * SR12 bit2 = 64x64 (else 32x32), SR13 = pattern location.  The 2bpp
         * AND/XOR bitmap lives in VRAM; WHERE is mode-dependent and therefore not
         * stored here — cirrus_hwc_addr() answers it at draw time (§hwc-base).
         * Rendered as an overlay by cirrus_draw_hwcursor (Win3.1 uses this, not a
         * software cursor — the desktop's mouse pointer). */
        UINT16 hwc_x, hwc_y;        /* cursor position, screen pixels           */
        UINT8  hwc_ena;             /* SR12 bit0 = CIRRUS_CURSOR_SHOW            */
        UINT8  hwc_xsize;           /* 32 or 64 (SR12 bit2 = CIRRUS_CURSOR_LARGE)*/
        /* Cirrus extended palette (16 entries, 6-bit r/g/b).  When SR12 bit1 is
         * set the DAC data port (0x3C9) writes here instead of the main RAMDAC.
         * The HW cursor colours come from it: bg = entry 0, fg = entry 0x0F
         * (86Box extpallook[0x00] / [0x0f]). */
        struct { UINT8 r, g, b; } ext_pal[16];
        /* 0xB8000 MMIO BitBLT register window (86Box gd543x_mmio_write).  Opened
         * in packed/hi-colour SVGA mode when SR17 bit2 (MMIO_ENABLE) is set and
         * bit6 (USE_PCIADDR) is clear; the Win3.1 256-colour driver drives the
         * whole desktop through it.  mmio_register() handle, -1 = not registered
         * (vs is zero-init, so this must be set to -1 explicitly at boot). */
        int    mmio_blt_handle;
    } cirrus;

    /* ---- S3 ViRGE/DX SVGA extensions ---- */
    /* S3 adds an extended CRTC bank (idx 0x30-0x6F) + extended sequencer on
     * top of the standard VGA file.  CRTC 0x38 (reg_lock1) / 0x39 (reg_lock2)
     * gate access; the driver writes those before touching S3 registers.
     * Raw store/readback of the extended index spaces first; mode-set
     * semantics (memory config, pixel format, linear FB) layer on later.
     * Reference: 86Box vid_s3_virge.c. */
    struct {
        UINT8  active;              /* S3 VBIOS present + selected */
        UINT8  reg_lock1;           /* CRTC 0x38 — extended-register unlock */
        UINT8  reg_lock2;           /* CRTC 0x39 — CR40+ / system-config unlock */
        UINT8  crtc[0x100];         /* extended CRTC index space (raw) */
        UINT8  seq[0x100];          /* extended sequencer index space (raw) */
        /* GDC indices 0x09-0x0F.  Not an S3 extension — they are simply the
           part of the graphics-controller index space above the eight standard
           registers, and 86Box's shared path stores the whole 0x00-0x0F range
           (vid_svga.c: gdcreg[gdcaddr & 0xf]) for any card that does not claim
           them.  We had them reachable only behind vs.cirrus.active, so on an
           S3 a write was swallowed and the read returned 0. */
        UINT8  gr[0x10];
        UINT32 linear_base;         /* linear-FB window base (CR59/CR5A) */
        /* MMIO windows (86Box s3_virge_updatemapping).  CR53[4] "old MMIO"
         * turns the 0xA0000 legacy window into the 2D-engine register file
         * (the framebuffer aperture there is disabled while it is on);
         * CR53[3] "new MMIO" exposes the same file at linear_base+0x1000000.
         * Handles are mmio_register() results, -1 = not registered. */
        int    mmio_old_handle;
        int    mmio_new_handle;
        UINT32 mmio_new_base;       /* base the new-MMIO handle is registered at */

        /* ---- Streams processor, PRIMARY stream (86Box `streams`).  Enabled by
         * CR67[3:2]=11 (video overlay mode: MCIAVI drives it for HW video).  In
         * that mode the primary scan-out no longer comes from CRTC start/CR13
         * but from these registers (86Box s3_virge_recalctimings streams path).
         * We render only the PRIMARY plane so far — the desktop shows correctly
         * instead of the standard-VGA fallback distortion; the SECONDARY video
         * overlay (colour-keyed) is not yet composited.  MMIO offsets:
         *   0x8180 pri_ctrl (bpp = [26:24]) · 0x81c0/c4 pri_fb0/1 (byte base,
         *   masked to VRAM) · 0x81c8 pri_stride · 0x81cc buffer_ctrl[0]=fb sel ·
         *   0x81f4 pri_w=[26:16] pri_h=[10:0]. */
        UINT32 str_pri_ctrl;
        UINT32 str_pri_fb0, str_pri_fb1;
        UINT32 str_pri_stride;
        UINT32 str_buffer_ctrl;
        UINT16 str_pri_w, str_pri_h;

        /* SECONDARY stream (video overlay) — 86Box `streams` sec_* + chroma.
         * The video codec (MCIAVI/WinG) decodes each frame into sec_fb0/1 and
         * the streams processor composites it over the primary via colour-key
         * (chroma_ctrl): where the primary pixel matches the key, the (format-
         * converted, scaled) secondary pixel shows.  Without this the primary's
         * colour-key fill shows through as a solid block (the magenta window).
         * MMIO: 0x81d0/d4 sec_fb0/1 · 0x81d8 sec_stride · 0x8190 sec_ctrl
         * (sdif=[26:24] input format, dda_h=[10:0]) · 0x81f8 sec_start
         * (sec_x/y) · 0x81fc sec_size (sec_w/h) · 0x8184 chroma_ctrl (key) ·
         * 0x81a0 blend_ctrl (overlay enable). */
        UINT32 str_sec_fb0, str_sec_fb1;
        UINT32 str_sec_stride;
        UINT32 str_sec_ctrl;        /* sdif format in [26:24] */
        UINT16 str_sec_x, str_sec_y;
        UINT16 str_sec_w, str_sec_h;
        UINT32 str_chroma_ctrl;     /* colour-key value + enable */
        UINT32 str_blend_ctrl;
        INT32  str_k1_v, str_k2_v, str_dda_v;   /* vertical scale */
        INT32  str_dda_h;                        /* horizontal scale accum */
        UINT32 str_sec_filter;                   /* k1/k2 horiz scale */
        /* Raw register shadows.  Four of these the renderer never interprets
         * (86Box does not either, beyond storing them) and three are the raw
         * form of registers we keep DECODED above — pri_size -> pri_w/pri_h,
         * sec_start -> sec_x/sec_y, sec_size -> sec_w/sec_h.
         *
         * They are here, in device state, rather than in a file-static in
         * vbe.c for two reasons.  A read-modify-write of an undecoded register
         * has to round-trip (S3VIRGE.DRV does exactly that), and — the reason
         * they moved — anything outside vga_state_t is outside our snapshot:
         * the four shadows used to be a plain global and vanished on every
         * save/load, silently, because the round-trip gate only ever compares
         * bytes we wrote.  Raw is the ledger; the decoded halves above are
         * re-derived from it by s3_streams_write(). */
        UINT32 str_chroma_upper;    /* 8194 */
        UINT32 str_overlay_ctrl;    /* 81DC */
        UINT32 str_fifo_ctrl;       /* 81EC */
        UINT32 str_pri_start;       /* 81F0 */
        UINT32 str_pri_size;        /* 81F4 */
        UINT32 str_sec_start;       /* 81F8 */
        UINT32 str_sec_size;        /* 81FC */

        /* ---- Hardware cursor (86Box s3_virge_hwcursor_draw + the CR45-CR4F
         * write path).  64x64, two 1bpp planes interleaved 16 bytes per row:
         * the AND plane selects transparent-vs-drawn, the XOR plane picks
         * fg/bg (or inverts the destination where AND is set).  The colours
         * arrive a byte at a time through a 3-deep "colour stack" at CR4A/CR4B
         * whose position resets on a CR45 read. */
        UINT8  hwc_ena;
        UINT16 hwc_x, hwc_y;        /* screen position (11 bits)             */
        UINT8  hwc_xoff, hwc_yoff;  /* skip within the 64x64 bitmap (6 bits) */
        UINT32 hwc_addr;            /* VRAM byte address of the bitmap       */
        UINT32 hwc_fg_col, hwc_bg_col;
        UINT8  hwc_col_stack_pos;
        /* Per-frame latch.  86Box copies the whole cursor block into
         * hwcursor_latch once per frame (vid_svga.c: `hwcursor_latch =
         * hwcursor`) and the draw reads ONLY the latch, so a driver that
         * rewrites the registers mid-frame cannot be observed half-updated.
         * Our renderer runs on its own thread, so without this it samples
         * live state at an arbitrary instant. */
        UINT8  hwcl_ena;
        UINT16 hwcl_x, hwcl_y;
        UINT8  hwcl_xoff, hwcl_yoff;
        UINT32 hwcl_addr;
        UINT32 hwcl_fg_col, hwcl_bg_col;

        /* ---- 2D drawing engine (86Box vid_s3_virge.c s3d + s3_virge_bitblt).
         * Register file at MMIO 0xA4xx/0xA8xx/0xACxx; a write to the dest
         * coordinate (0xA50C) triggers the command when CMD_SET_AE is set,
         * otherwise the CMD_SET write itself does.  src_/dest_ x,y,w,h are the
         * running cursor; the r* fields are the programmed origin it reloads
         * from at each row. */
        struct {
            UINT32 src_base, dest_base;
            UINT32 src_str,  dest_str;      /* byte strides */
            UINT16 clip_l, clip_r, clip_t, clip_b;
            UINT32 mono_pat_0, mono_pat_1;
            UINT32 pat_bg_clr, pat_fg_clr;
            UINT32 src_bg_clr, src_fg_clr;
            UINT32 cmd_set;
            UINT16 r_width, r_height;
            UINT16 rsrc_x, rsrc_y, rdest_x, rdest_y;
            INT32  src_x, src_y, dest_x, dest_y;   /* running cursor */
            INT32  w, h;                            /* remaining counts */
            UINT8  rop;
            UINT32 data_left;                       /* partial CPU dword */
            INT32  data_left_count;
            /* The 256-byte colour pattern RAM as the three per-format 8x8
             * views 86Box maintains (pattern_8/16/24): one dword write fills
             * all of them at their respective cell positions, and the blit
             * indexes the view matching CMD_SET's destination format. */
            UINT32 pattern_8[64];
            UINT32 pattern_16[64];
            UINT32 pattern_24[64];
        } d;
        UINT8  bank;                /* composite 0xA0000 bank: CR6A (full) +
                                     * CR35 (low 4) + CR51[3:2] (bits 5:4),
                                     * updated statefully like 86Box.  A VGA
                                     * mode-set writes CR35=0 → clears the low
                                     * bits → bank 0, undoing a prior CR6A. */
        UINT8  ma_ext;              /* display-start bits 16-20 (86Box ma_ext):
                                     * CR69[4:0] (full) + CR31[5:4] (bits 1:0)
                                     * + CR51[1:0] (bits 3:2), stateful like
                                     * bank.  Without it any start >= 64K
                                     * dwords (256KB) wraps — every VESA page
                                     * flip at 800x600+ (Duke3D drift). */

        /* ---- Legacy "Enhanced Commands" register file (86Box s3->accel).
         * The 8514/A-derived engine every S3 from the 911 to the Trio64
         * carries at I/O 0x*2E8; the ViRGE's MMIO S3D engine above (`d`) is a
         * different, later register file and the two coexist on the die.
         * This one is not optional decoration: the shipping Trio64 VBIOS
         * clears the screen through it on every VESA mode set
         * (project_s3_vbios_clears_via_legacy_engine).  s3_accel.c owns it. */
        struct {
            UINT16 cur_x, cur_y;            /* 82E8 / 86E8 (12-bit)          */
            UINT16 cur_x2, cur_y2;          /* 82EA / 86EA                   */
            UINT16 cur_x_overflow;          /* untruncated CUR_X (911 16bpp) */
            UINT16 destx_overflow;
            INT16  desty_axstp, desty_axstp2;   /* 8AE8 / 8AEA               */
            INT16  destx_distp;                 /* 8EE8                      */
            UINT16 x2;                          /* 8EEA                      */
            INT16  err_term, err_term2;         /* 92E8 / 92EA               */
            INT16  maj_axis_pcnt, maj_axis_pcnt2; /* 96E8 / 96EA             */
            UINT16 cmd, cmd2;                   /* 9AE8 / 9AEA               */
            UINT16 short_stroke;                /* 9EE8                      */
            UINT32 bkgd_color, frgd_color;      /* A2E8 / A6E8               */
            UINT32 wrt_mask, rd_mask;           /* AAE8 / AEE8               */
            UINT32 color_cmp;                   /* B2E8                      */
            UINT8  bkgd_mix, frgd_mix;          /* B6E8 / BAE8               */
            UINT16 multifunc_cntl;              /* BEE8 index+data           */
            UINT16 multifunc[16];               /* the indexed file itself   */
            UINT16 read_sel_reg;                /* BEE8 read-back cursor     */
            UINT8  multifunc_phase;
            UINT16 height;                      /* multifunc[0] shadow       */
            UINT8  pix_trans[4];                /* E2E8 image transfer       */
            UINT8  advfunc_cntl;                /* 4AE8                      */
            UINT16 subsys_cntl, setup_md;       /* 42E8 / 46E8               */
            UINT8  subsys_stat;
            UINT8  data_available;
            /* §force-busy — 명령을 낸 직후 한 번은 «엔진 busy» 로 답한다.
             * 정본(vid_s3.c:5623)의 FIFO 팔이 그 모양이고 Trio64 는 언제나 그
             * 팔을 탄다(s3_enable_fifo 가 1 고정).  우리는 동기로 그리므로 FIFO 가
             * 늘 비어 있어 «busy» 를 낼 수단이 없었고, 그 결과 GP_STAT 가 0x0400
             * 에 고정됐다 — 실측: 우리 0400 ×62 뿐, 오라클은 0200 ×166 / 0400 ×108.
             * VBIOS 초기화의 2D 엔진 시험이 이 값을 보고 판정한다. */
            UINT8  force_busy;
            /* Running cursor / geometry the command walks (86Box keeps these
             * in the same struct because a CPU-fed blit resumes across many
             * port writes — they are engine state, not registers). */
            INT16  sx, sy, cx, cy, dx, dy;
            UINT32 src, dest, pattern;
            UINT16 width;                       /* dest stride in pixels     */
            /* Short-stroke vector state (NOP command). */
            UINT8  ssv_state, ssv_dir, ssv_draw;
            INT32  ssv_len;
            /* Polygon edge walkers.  poly_cx/cx2 carry 20 fractional bits so
             * the per-scanline x step is exact; poly_x is the integer part. */
            INT32  poly_cx, poly_cx2, poly_cy, poly_cy2;
            INT32  poly_dx1, poly_dx2, poly_x;
            UINT8  point_1_updated, point_2_updated;
            UINT32 dat_buf;
            INT32  dat_count;
        } accel;
    } s3;

    /* ---- Device-wide state ---- */
    UINT8   vga_enabled;            /* VGA enable (port 0x3C3) */
    UINT32  line_offset;            /* bytes per display line */
    UINT32  line_compare;           /* split-screen line */
    UINT32  vertical_display_end;   /* last displayed scanline */
    UINT16  charmap_address;        /* offset to active character map in plane 2 */
    UINT8   x_dotclockdiv2;        /* pixel clock divide by 2 */
    UINT8   y_doublescan;           /* scanline doubling */
    UINT32  plane_offset;           /* plane-space base (VBE 4bpp bank); see
                                     * vga_plane_addr() — added BEFORE the
                                     * interleave, so it counts plane offsets,
                                     * not bytes */
    UINT8   dac_shift;              /* DAC value shift (2=6-bit, 0=8-bit) */
    UINT8   last_bpp;               /* last active BPP */

    /* ---- Blink / retrace / cursor ---- */
    UINT32  blink_counter;          /* blink period in frames (~16 at 60Hz = 1.875Hz) */
    UINT32  cs_counter;             /* blink countdown (decrements each frame) */
    UINT8   cs_visible;             /* cursor currently visible (toggles at blink rate) */
    UINT16  last_xres;              /* last rendered pixel width */
    UINT16  last_yres;              /* last rendered pixel height */
    UINT8   last_fw;                /* last font width */
    UINT8   last_fh;                /* last font height */
    UINT32  htotal_usec;            /* horizontal total in microseconds */
    UINT32  hbstart_usec;           /* horizontal blanking start */
    UINT32  hbend_usec;             /* horizontal blanking end */
    UINT32  vtotal_usec;            /* vertical total in microseconds */
    UINT32  vblank_usec;            /* vertical blanking start */
    UINT32  vrstart_usec;           /* vertical retrace start */
    UINT32  vrend_usec;             /* vertical retrace end */
    UINT16  border_unused[4];       /* was the overscan widths — now vga_border_geometry; kept: snapshots hold this struct as is */

    /* ---- VRAM ---- */
    UINT8  *memory;                 /* video RAM pointer (up to 8MB for VBE) */
    UINT32  memsize;                /* allocated VRAM size in bytes */

    /* ---- Text mode charmap (font data from plane 2) ---- */
    UINT8   vga_charmap[0x2000];    /* 32 bytes × 256 chars (Bochs vga_charmap) */

    /* ---- Cirrus GD54xx SVGA engine (86Box-model rewrite, WIP) ----
     * New card layer with an embedded plane-interleaved svga_core.  Placed
     * inside the serialized snapshot head (VGA_SNAP_HEAD_BYTES = offsetof(vtotal_lines)) — this is why the VGA
     * snapshot version bumps 1 -> 2.  P0: present but OFF the datapath; the
     * memory engine (P1) and renderer (P2) fill it in.  svga.vram will alias
     * `memory` once wired; the embedded host pointers (svga.vram/priv/render)
     * are nulled on save for A/B determinism. */
    gd54xx_t gd54xx;

    /* ---- Derived, NOT serialized (from here on = outside the snapshot head,
     * VGA_SNAP_HEAD_BYTES; recomputed by calculate_retrace_timing, which a load runs) ----
     * §raster (DESIGN-VGA-RASTER.md §2-c) — the same CRTC decode in SCANLINES,
     * for the raster driver that walks vc.  Written next to the microsecond
     * values so the two can never disagree.  ★Anything added ABOVE
     * vtotal_lines lands in the snapshot head. */
    UINT32  vtotal_lines;           /* vc wraps here (CR06/07/5E decode + 2) */
    UINT32  vrstart_line;           /* vc == this → vertical retrace starts */
} vga_state_t;

extern vga_state_t vs;

/* ------------------------------------------------------------------ */
/* DAC component -> 8-bit                                              */
/* ------------------------------------------------------------------ */
/*
 * A 6-bit DAC value drives the full analog range: 63 is maximum beam, i.e.
 * 255 in 8-bit terms.  The expansion is bit replication, (v<<2)|(v>>4),
 * which maps 63->255 and 0->0 and matches the real DAC's transfer curve to
 * within one count everywhere (86Box computes (v/63.0)*255 for the same
 * curve; DOSBox and VMware do the same thing).
 *
 * This used to be a plain `v << vs.dac_shift`, which topped out at 252 --
 * the display could not produce full white, every non-black pixel was a
 * little dark, and the `if (r > 255)` clamps that followed it were dead
 * code.  Found by CRC-comparing our screen against the 86Box oracle
 * (guest/debug/unittester.c): every pixel differed.
 *
 * §oracle-exact: the replacement (bit replication, `(c<<2)|(c>>4)`) fixed the
 * top of the range but still disagreed with the oracle in the middle -- 30 of
 * the 64 levels came out one step high (c=16 -> 65 vs 64, c=32 -> 130 vs 129).
 * A real DAC is analogue, so neither formula is "the" hardware answer and the
 * error is invisible on screen; what it is NOT invisible to is a differential
 * test.  Every displayed-pixel CRC differed from 86Box's, down to a flat
 * mode-13h fill, which makes screen-CRC comparison useless -- and screen CRCs
 * are the only thing that tests the RENDER path, where our bugs live.
 *
 * So we take 86Box's curve exactly (video.c calc_6to8: `(int)((c/63.0)*255)`).
 * The integer form below is equal to it for all 64 inputs (checked), and needs
 * no floating point in the render loop.
 *
 * In 8-bit DAC mode (VBE, dac_shift == 0) the value is already 8 bits.
 */
static inline UINT32 vga_dac8(UINT8 v)
{
    if (vs.dac_shift == 0)
        return (UINT32)v;
    UINT32 c = (UINT32)(v & 0x3F);
    return (c * 255u) / 63u;
}


/* ================================================================== */
/* Character map offset table (plane 2)                                */
/* ================================================================== */

static const UINT16 charmap_offset[8] = {
    0x0000, 0x4000, 0x8000, 0xC000,
    0x2000, 0x6000, 0xA000, 0xE000
};

/* Character-map A / B byte offsets inside plane 2, decoded from Sequencer index
 * 3 (Character Map Select).  When the two differ the adapter is in 512-character
 * mode: attribute bit 3 stops being an intensity bit and selects WHICH font the
 * cell is drawn from.  (Software compensates by programming the attribute
 * palette so entries 8-15 mirror 0-7 — which is why the COLOUR path must keep
 * using the full 4-bit attribute.)  Derived on demand from state the snapshot
 * already carries, so vga_state_t — whose head is serialized as a raw byte
 * image — gains no new fields. */
void vga_text_charmap_addrs(UINT32 *map_a, UINT32 *map_b);

/* ================================================================== */
/* Initialization                                                      */
/* ================================================================== */

/* Set VGA state to power-on defaults (Bochs init_standard_vga). */
void vga_state_init(void);

/* Register all VGA I/O port handlers (0x3B4-0x3DA). */
void vga_regs_init(void);

/* The (start_addr, pan) pair for the frame being drawn — the CRTC walk's own
 * (vga_raster.c §edge-latch: start address as of the last vertical retrace,
 * pan as of the frame top).  Outside the walk (the init paint) it is the live
 * registers.  Call once per frame, never per scanline. */
void vga_effective_scroll(UINT32 *sa_out, UINT8 *pan_out);
/* §start-latch — recompute vs.line_offset from cirrus_rowoffset() + CR14/CR17.
 * Call after ANY write that moves those, including the extended CR1B. */
void vga_recalc_line_offset(void);

/* VRAM memory access (for EPT violation handler or software emulation).
 * size-aware (1/2/4 bytes); see mmio.h for the contract. */
JIT_ABI UINT32 vga_mem_read (void *ctx, UINT32 w, UINT32 size);                 /* w = gpa − 0xA0000 (window offset) */
JIT_ABI void   vga_mem_write(void *ctx, UINT32 w, UINT32 value, UINT32 size);

/* Update EPT permissions for the VGA legacy window (0xA0000-0xAFFFF).
 * Called when mode-affecting registers change (graphics_alpha, chain_four). */
void vga_mem_ept_update(void);
void vga_wpipe_recalc(void);   /* §uvga — 쓰기 파이프라인 입력(SR02 · GR00/01/03/05/08)을 쓴 뒤 부른다 */

/* Re-map the legacy window's 0xB0000-0xBFFFF backing (VRAM vs 0xFF hole) per the
 * current GR06/CR31 window.  Called on GR06 / CR31 / S3-bank changes. */
void vga_update_legacy_window(void);

/* Initialize VBE (Bochs DISPI) I/O ports. */
void vbe_init(void);

/* TRUE on the single scanline that starts vertical retrace (vga_regs.c
 * §vsync-first-line).  Narrower than the 0x3DA bit-3 window on purpose — the
 * 8514/A DISP_STAT at 0x02E8 is a one-line flag. */
BOOLEAN vga_in_vsync_first_line(void);
void vbe_lfb_reeval(void);   /* (re)map the LFB slot to BAR0; DESIGN-VBE-LFB */

/* Recompute Cirrus bank offsets from GR09/GR0A/GR0B and remap the legacy
 * 0xA0000-0xAFFFF window to the selected VRAM bank(s).  Called from the
 * Cirrus GR bank-register write path. */
void cirrus_update_bank(void);
void cirrus_blt_start(void);    /* GR31 BLT START → run the hardware blitter */
/* Cirrus 0xB8000 MMIO BitBLT window (86Box gd543x_mmio_write).  cirrus_update_mmio()
 * registers/unregisters it against SR07/SR17; called from cirrus_mem_mapping_update()
 * and the SR17 write path.  cirrus_mmio_owns_b8000() reports whether it is active. */
void    cirrus_update_mmio(void);
/* §clmmio-pciaddr — drop the linear-aperture BLT MMIO window.  Host-side
 * handle lives in a vbe.c static (NOT in vs: this struct is serialized and
 * mid-struct growth desynchronises the exchange stream), so a snapshot load
 * has to be told to let go of it.  Mirrors §load-mmio-teardown. */
void    cirrus_mmio_lin_teardown(void);
BOOLEAN cirrus_mmio_owns_b8000(void);
/* The BLT window's own callbacks, exported so the B-window region can forward
 * the shared 0xB8000 page to them instead of depending on which of the two
 * overlapping regions mmio_dispatch happened to pick (§one-representation). */
JIT_ABI void    cirrus_blt_mmio_write(void *ctx, UINT32 w, UINT32 value, UINT32 size);
JIT_ABI UINT32  cirrus_blt_mmio_read(void *ctx, UINT32 w, UINT32 size);
void    cirrus_memsys_reset(void);   /* abort any in-flight MEMSYS-SRC stream */
void    cirrus_blt_status_write(UINT8 val);  /* §blt-busy: BLT status reg (GR31 / MMIO 0x40) */
void s3_update_bank(void);   /* S3 CR6A 64KB bank -> 0xA0000 window remap */

/* S3 ViRGE MMIO windows (86Box s3_virge_updatemapping).  s3_update_mapping()
 * re-evaluates both CR53-gated windows and is called from the CR53/58/59/5A
 * write path and after a BAR0 relocation.  s3_mmio_owns_a0000() tells the VGA
 * aperture logic to keep off the legacy window while the 2D register file is
 * mapped there; vga_mem_ept_release() drops the VGA trap for that handover. */
void    s3_update_mapping(void);
BOOLEAN s3_mem_ept_update(void);   /* card-ops mem_ept slot — claims the B window */
BOOLEAN s3_mmio_owns_a0000(void);
/* Does the S3 currently NOT decode the banked 0xA0000 framebuffer window?
 * Linear-framebuffer mode takes the aperture away from the card entirely
 * (86Box s3_updatemapping: `mem_mapping_disable(&svga->mapping)`), so an
 * access there reaches nothing — reads float to 0xFF, writes vanish.  This is
 * a decode question the shared GR06 gate cannot answer, and it is REAL: the
 * shipping Trio64 VBIOS turns linear addressing on for its VESA modes. */
BOOLEAN s3_banked_window_dark(void);
/* §aperture-bank — the displacement the S3 bank registers add to an offset in
 * the 0xA0000 window (86Box svga->write_bank/read_bank, added by
 * svga_decode_addr for memory-map modes 0 and 1).  0 on any other card. */
UINT32  s3_aperture_bank_offset(void);
void    vga_mem_ept_release(void);
UINT8   vga_port_read(UINT16 port);          /* VGA I/O, for the MMIO 0x83xx alias */
void    vga_port_write(UINT16 port, UINT8 val);
/* ★★§shared-layer — THE READERS BELOW ARE SHARED BY EVERY CARD.
 *
 * Cirrus GD5446 and S3 ViRGE are both LAYERS on top of this file and the legacy
 * render paths; S3 Trio64 is expected to be a third.  Reusing the bottom rather
 * than copying it is right — but that makes it a shared resource, and it is
 * known to work with Cirrus GD5446 as it stands.
 *
 * SO: a symptom on ONE card is not a licence to change or delete anything here.
 * Unless the defect is SHOWN to be shared by the other cards too, the branch
 * belongs in that card's own layer (cirrus_gd54xx.c / the S3 path), not below.
 * The burden of proof is on whoever wants to touch the bottom: "it does not
 * match on my card" can equally mean that card's layer is missing a branch.
 *
 * What "shown to be shared" looked like the one time it was met — the interlace
 * rule (`vga_interlace`, 8fed2e6): the reference draws the same conclusion in
 * its SHARED scan loop (vid_svga.c:1490), and the per-card difference was only
 * WHICH BIT says so (Cirrus CR1A[0] / S3 CR42[5]) while the consequence was
 * identical.  So only the bit selection is per-card and the effect is common.
 * Without all three of those, it is an upper-layer branch.
 *
 * And note what it cost even then: touching the bottom put every render path
 * under judgement at once, and the differential fuzz caught a missing clause on
 * the first cycle.  A change here is never a one-card change.
 */
/* §one-representation — the ONE address function into VRAM.
 *
 * VRAM is a single plane-INTERLEAVED array: plane p of plane-offset o is the
 * byte at `(o << 2) | p`.  That is the reference's own store and the only one
 * it has — svga_write_common ends every non-chain-4 branch with `addr <<= 2`
 * and then writes `vram[addr | i]` for the enabled planes (vid_svga.c:1938-1968),
 * and svga_read_common loads the latches from `vram[latch_addr | i]` with
 * `latch_addr = addr << 2` (vid_svga.c:2110).
 *
 * The legacy path used to keep the planes 64 KB apart instead
 * (`(p << plane_shift) + plane_offset`), which made the card's memory TWO
 * layouts: chain-4 wrote linearly at `vram[a]` (S3 force_old_addr / packed
 * chain-4 are the identity, so the aperture can stay EPT-direct) while planar
 * wrote 64 KB apart.  A mode that crossed between them read the other layout's
 * bytes as picture — measured on vgafuzz-trio64 case 005, where the rows that
 * differ from the reference are EXACTLY the rows whose fetch address enters our
 * old plane-1 / plane-2 regions at 0x10000 / 0x20000.  In one array that class
 * cannot exist.
 *
 * plane_offset is a PLANE-space base (the VBE 4bpp bank), so it is added before
 * the interleave, not after. */
static inline UINT32 vga_plane_addr(UINT32 plane_off, UINT32 plane)
{
    return ((vs.plane_offset + plane_off) << 2) | (plane & 3u);
}

BOOLEAN vga_alphanumeric(void);   /* §one reader — GR06 bit0 AND AR10 bit0 */
int     vga_aperture_trapped(void);
int     vga_mem_mmio_slot(void);   /* legacy A0000 registration slot, -1 = none */

/* Scanlines the CRT actually paints, which is NOT simply vertical_display_end.
 * The picture also ends when the vertical retrace or the vertical blank starts,
 * and a CRTC may be programmed with either of those BEFORE the display end —
 * then the field is short and the rest of the programmed height is never
 * scanned.  One reader for all render paths: text and graphics derive their
 * height from the same timing chain, so they must not disagree about where it
 * stops. */
UINT32  vga_vdisplay_end(void);
/* §border-edge — overscan widths (raster pixels) around an aw x ah image, from the CRTC blank timings (vga_regs.c). */
void    vga_border_geometry(UINT32 aw, UINT32 ah, UINT32 *l, UINT32 *r, UINT32 *t, UINT32 *b);

/* §one reader — is the card scanning INTERLACED?  The bit is per-card (Cirrus
 * CR1A bit0, S3 CR42 bit5), and what it means is uniform: the CRTC carries the
 * timings of ONE FIELD, so the frame on the glass is twice as tall as the
 * vertical display end says.  Definition and history: vga_regs.c. */
BOOLEAN vga_interlace(void);
UINT32  vga_line_compare(void);   /* §one reader — split compare + S3 override */
/* The split in DISPLAY lines, which is what every renderer's loop index is.
 * The raw compare above is in FIELD lines and must not be compared against a
 * doubled index — see vga_regs.c for the 1600x1200 interlaced case that made
 * the bottom of the screen a copy of the top. */
UINT32  vga_split_display_line(void);

/* §one reader — dots per character clock (SR01 bit0 = 8/9, bit3 = doubled, and
 * the 9 only applies while both alpha bits say text).  Every path that sizes a
 * raster horizontally must ask this, or two of them disagree about how wide the
 * same machine is.  Definition and the measurement that motivated it: vga_regs.c. */
UINT32  vga_dots_per_clock(void);

#endif /* VGA_STATE_H */
