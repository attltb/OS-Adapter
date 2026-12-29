/*
 * banshee.h — 3dfx Banshee / Voodoo3 («Avenger») card layer (docs/device/DESIGN-P4-CLASS.md §4).
 *
 * The standard VGA part of the chip runs on our VGA core (vga_regs · vga_mem) like every
 * other card; this module owns what is the card's own: PCI identity and the three BARs
 * (memBaseAddr0 = registers · memBaseAddr1 = linear frame buffer · ioBaseAddr = the I/O
 * register file), the init / PLL / DAC / video-processor registers, DDC, and the LFB's
 * tiled region.  2D (V3) and 3D (V4) are not here yet.
 *
 * Model: 86Box vid_voodoo_banshee.c (oracle — so agreement with it is not independent
 * evidence) checked against the Voodoo3 spec r1.0 (docs/ref/datasheets/3dfx-Voodoo3-Spec-*).
 */
#ifndef BANSHEE_H
#define BANSHEE_H

#include <efi.h>
#include "guest/pci/pci_emu.h"

#define BANSHEE_VRAM_BYTES  (16u << 20)   /* Voodoo3 2000: 16 MB SDRAM (86Box: SDRAM parts are 16 MB) */

BOOLEAN vga_card_is_banshee(void);

/* vga_device_pci_init: the card was chosen (its ROM is at hand). */
void    banshee_select(void);
/* PCI identity, BARs, capabilities — after the shared VGA PCI programming. */
void    banshee_pci_setup(pci_device_t *d);
/* A config byte changed (vga_pci_write_cb). */
void    banshee_pci_written(pci_device_t *d, UINT8 reg);
/* vga_device_init: start the 86Box 2D / 3D engine over the VRAM (V3). */
void    banshee_engine_start(void);

/* 3C2 read (Input Status 0): monitor sense against the card's own threshold. */
UINT8   banshee_isr0(void);
/* The vertical-retrace interrupt may drive INTA# (pciInit0 bit 18 — 86Box banshee_vga_vsync_enabled). */
BOOLEAN banshee_vint_gate(void);

/* vbe_lfb_reeval: the linear window (BAR1) — where it is and how much of it is a plain
 * VRAM alias (below lfbMemoryConfig's tile base).  FALSE = not decoded. */
BOOLEAN banshee_lfb(UINT64 *base, UINT32 *direct_len);
/* vbe_lfb_reeval: the slot settled — re-place the trapped part of the window. */
void    banshee_lfb_trap_update(UINT64 base, BOOLEAN on);
/* vbe_lfb_reeval, after the slot settles: carve the CMDFIFO pages out of it (§lfb-cmdfifo). */
void    banshee_lfb_carve(BOOLEAN slot_on, UINT64 slot_base);
/* The carved ranges as offsets in the slot, ascending, clipped to [0, len) — returns how many (vbe.c §lfb-pace). */
UINT32  banshee_lfb_carves(UINT32 lo[2], UINT32 hi[2], UINT32 len);

/* ---- the display side (V2) ---- */
#define BANSHEE_VIDPROC_ENABLE   (1u << 0)
#define BANSHEE_CURSOR_X11       (1u << 1)
#define BANSHEE_HALF_MODE        (1u << 4)
#define BANSHEE_DESK_CLUT_BYPASS (1u << 10)
#define BANSHEE_DESK_CLUT_SEL    (1u << 12)
#define BANSHEE_DESK_TILE        (1u << 24)
#define BANSHEE_2X_MODE          (1u << 26)
#define BANSHEE_HWCURSOR_ENA     (1u << 27)
#define BANSHEE_CHROMA_ENA       (1u << 5)
#define BANSHEE_CHROMA_INVERT    (1u << 6)
#define BANSHEE_OVL_ENA          (1u << 8)
#define BANSHEE_OVL_CLUT_BYPASS  (1u << 11)
#define BANSHEE_OVL_CLUT_SEL     (1u << 13)
#define BANSHEE_OVL_HSCALE       (1u << 14)
#define BANSHEE_OVL_VSCALE       (1u << 15)
#define BANSHEE_OVL_FILTER_BILIN (3u << 16)
#define BANSHEE_OVL_TILE         (1u << 25)

typedef struct {
    UINT32 start;        /* vidDesktopStartAddr (bytes) */
    UINT32 stride;       /* bytes per memory row (linear) · bytes per 32-row tile band (tiled) */
    UINT32 bpp;          /* 8 · 16 · 24 · 32 (vidProcCfg 20:18) */
    UINT32 vidproc;      /* vidProcCfg (flags above) */
    UINT32 cur_pat, cur_loc, cur_c0, cur_c1;   /* hwCurPatAddr · hwCurLoc · hwCurC0/1 */
} banshee_desktop_t;

/* §banshee-ovl — the overlay surface (V4 · V3 spec §11.1.3 · §11.1.15-24).  3D (Glide · D3D) is scanned out
 * through it: the swap at vertical retrace moves `addr` to the front buffer (86Box banshee_set_overlay_addr). */
typedef struct {
    BOOLEAN on;          /* vidProcCfg b8 and a non-empty window */
    UINT32 x, y, w, h;   /* screen window: vidOverlayStartCoords .. vidOverlayEndScreenCoord, inclusive */
    UINT32 addr;         /* source surface (leftOverlayBuf as of the last swap) */
    UINT32 pitch;        /* bytes per source row (linear) · bytes per 32-row tile band (tiled) */
    UINT32 fmt;          /* vidProcCfg 23:21 */
    UINT32 src_bytes;    /* vidOverlayDudxOffsetSrcWidth 31:19 */
    UINT32 dudx, dudx0;  /* 0.20 step · initial offset (0.19 in the register, 0.20 here) */
    UINT32 dvdy, dvdy0;
    UINT32 ckey_min, ckey_max;   /* vidChromaKeyMin/Max (desktop format) */
} banshee_overlay_t;
void    banshee_overlay(banshee_overlay_t *o);
/* Vertical retrace began, n times since the last call (vbe.c §virge-irq tick) — the 3D swap (86Box vsync_callback). */
void    banshee_vsync(UINT32 n);
/* Snapshot (V6) — block [5] of the VGA module (vga_device.c). */
struct meta_file;
BOOLEAN    banshee_snap_present(void);
void       banshee_snap_vram(BOOLEAN before);   /* around the VGA module's VRAM write (§whpx-ramfifo) */
void       banshee_snap_load_fence(BOOLEAN end);   /* around the VGA module's whole load: the engine stopped before VRAM comes in */
UINT32     banshee_snap_size(void);
EFI_STATUS banshee_snap_save(struct meta_file *f);
EFI_STATUS banshee_snap_load(struct meta_file *f, UINT64 avail, BOOLEAN *taken);
void       banshee_snap_post_load(void);
/* §pci-loaded — after the PCI module's load (BARs back): register space · linear window again. */
void       banshee_config_loaded(void);

/* vgaInit0 b12 «extended shift out» — the picture is the desktop, not the VGA shifter. */
BOOLEAN banshee_desktop_on(void);
/* The desktop registers, read once per frame. */
void    banshee_desktop(banshee_desktop_t *d);
/* CLUT entry 0-511 as 0x00RRGGBB (0-255 = the VGA DAC · 256-511 the second table). */
UINT32  banshee_clut(UINT32 idx);
const UINT32 *banshee_clut_table(void);   /* the 512 entries (8 bpp desktop) */
void    banshee_pel_written(UINT32 idx);  /* vga_regs.c: 3C9 finished entry idx */

/* Timing (vga_regs.c calculate_retrace_timing / vga_dot_clock). */
BOOLEAN banshee_vidproc_on(void);       /* character clock 8 dots, never 9 */
BOOLEAN banshee_2x_mode(void);          /* CRTC horizontal counters at half the pixel rate */
UINT32  banshee_pll_hz(void);           /* pllCtrl0 (miscout clock select 3) */
/* CR1A/CR1B high bits, in the layout of the S3 CR5D/CR5E the shared decode reads. */
UINT8   banshee_ovf_h(void);
UINT8   banshee_ovf_v(void);

/* vgaInit1 banks — byte offsets of the 0xA0000 window (32 KB units). */
UINT32  banshee_write_bank(void);
UINT32  banshee_read_bank(void);

#endif /* BANSHEE_H */
