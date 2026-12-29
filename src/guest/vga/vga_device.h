#ifndef VGA_DEVICE_H
#define VGA_DEVICE_H

#include <efi.h>
#include "render/surface.h"   /* rect_t */
#include "guest/pci/pci_emu.h"  /* pci_device_t — vga_device_pci() */

/*
 * Virtual VGA device.
 *
 * Emulates a VGA card: autonomously scans VRAM at ~60 Hz and writes
 * the decoded image into guest_surface.  Does not touch the GOP
 * framebuffer — display output is the presenter's responsibility
 * (src/render/present.h).
 *
 * Call vga_device_init() during device initialization (after fb_init).
 * Periodic rendering is registered on the GUEST timer clock; frozen
 * during checkpoint / UI pause.
 */

/* TRUE if the guest is running the S3 ViRGE/DX card (resolved at
 * vga_device_pci_init from setup_cfg video_card).  FALSE = Cirrus. */
BOOLEAN vga_card_is_s3(void);
BOOLEAN vga_card_is_std(void);   /* basic card — no vendor extension file, VBE 3.0 */
UINT16  vga_dispi_max_x(void);     /* §std-16m — DISPI limits of this card (std 2560 × 1600 · 16 MB, the rest 1600 × 1200 · 4 MB) */
UINT16  vga_dispi_max_y(void);
UINT32  vga_dispi_vram_kb(void);
/* §v2 — the basic card's paravirt variant: QEMU bochs-display (DISPI behind BAR2 MMIO, no legacy VGA at all).
 * vga_card_is_std() is TRUE on it too — the DISPI state machine is the same. */
BOOLEAN vga_card_is_bdisp(void);
BOOLEAN vga_card_is_vmsvga(void);   /* §x3 VMware SVGA II — its LFB is BAR1 (vmsvga.c) */
/* §v2 virtio-vga: the virtio-gpu scanout is what the screen shows (not the VGA) — no VGA blanking applies. */
BOOLEAN vga_paravirt_scanout(void);
UINT32  vga_vram_alloc_mb(void);  /* card 0 host VRAM allocation (MB) — snapshot header vga_vram_mb */

/* Card-ops A0000 dispatch (Cirrus 86Box-model rewrite).  Runs the active
 * card's aperture mapping updater if it owns the A0000 datapath (Cirrus new
 * engine → full-trap) and returns TRUE; returns FALSE for S3, whose legacy
 * vga_mem.c EPT body then runs.  Called from vga_mem_ept_update and the
 * Cirrus bank-write path (which must NOT re-install the old EPT-direct map). */
BOOLEAN vga_card_try_mem_ept(void);
BOOLEAN vga_s3_is_trio64(void);   /* which S3 — identity only, see vga_device.c */
/* Input Status 1 (0x3DA/0x3BA) reads since power-on, wrapping — how hard the
 * guest polls retrace.  Read from any thread (relaxed).  §mouse-auto (i8042.c). */
UINT32 vga_stat1_reads(void);
/* CR67 b3-2 = 11 — the ViRGE streams processor owns the scan-out (DB019-B
 * 3916-3922).  On the Trio64 those bits are reserved (DB014-B 11071-11076). */
BOOLEAN s3_streams_mode(void);
BOOLEAN vga_pci_io_on(void);    /* PCI04 b0 */
BOOLEAN vga_pci_cmd_io(void);   /* PCI04 b0 alone — no I/O cycle at all when clear (46E8/102 included) */
BOOLEAN vga_pci_mem_on(void);
BOOLEAN vga_dispmem_on(void);   /* PCI04 b1 */

/* §virge-locks / §virge-dclk (vga_regs.c) — the snapshot replay writes through
 * the ports with the guest's register locks lifted, then takes the restored
 * SR12/SR13 as the loaded DCLK. */
extern BOOLEAN g_vga_lock_bypass;
void s3v_dclk_snap_loaded(void);

/* Register VGA as PCI device 0:2.0.  Call after pci_emu_init(). */
void vga_device_pci_init(void);
/* No-PCI board (486 Class): the basic card on ISA, its ROM at C0000.  Before shadow_init(). */
void vga_device_isa_init(void);
/* The card is on the VL-Bus (no PCI function; LFB from CR59/CR5A). */
BOOLEAN vga_card_is_vlb(void);

/* The card's PCI device as registered by vga_device_pci_init(), or NULL before
 * it runs.  ★The ONE way to reach the video card's config space — do not
 * pci_find_device() it by BDF, which is how the linear framebuffer got lost
 * when the card moved to the board's real slot (see vga_device.c). */
pci_device_t *vga_device_pci(void);

/* Initialize VGA device: register periodic rendering with thread system. */
void vga_device_init(void);
/* §pacer — VRAM 접근 버스 시간 표를 «빠른 경로 / 바이트 쪼갬» 중 하나로 (카드의 쓰기 모양 분류가 부른다). */
void vga_bus_timing_update(BOOLEAN byte_split);
void *vga_bus_win_ctx(void);      /* §s3-banked-real — §win-pace 영역의 버스 시간 문맥 */
void  vga_bus_win_check(void);
void  vga_s3_bus_split_update(void);   /* §s3-planar-real — S3 평면 경로면 체인-4 값의 두 배 */     /* 창 모드 (S3 뱅크 SVGA 인가) 가 바뀌었으면 창 표를 다시 단다 */

/* Number of frames actually rendered (for diagnostics). */
UINT32 vga_device_render_count(void);

/* Return host-virtual pointer to VGA VRAM (8MB, legacy window at 0xA0000). */
UINT8 *vga_device_get_vram(void);
UINT32 vga_device_get_vram_size(void);   /* bytes behind vga_device_get_vram (vramdump) */

/* Read-side rendezvous with vga_render — used by the compositor to keep
 * its guest_surface blit out of the window where vga_render is mid-write
 * on another CPU.  Both sides take the same non-blocking test-and-set;
 * the loser skips this frame and the next periodic firing picks it up.
 * Returns TRUE on acquire, FALSE if the writer (or another reader) is
 * already inside the render path. */
BOOLEAN vga_render_try_lock(void);

/* Where the active image sits inside guest_surface.used.  They differ when
 * the mode has an overscan border: used is the whole raster the CRT scans,
 * this is the part of it the guest's video memory drives.  For the 86Box
 * unit tester, which reports both. */
void vga_active_image(rect_t *out);

/* TRUE for a few frames after a raster geometry change, while the guest has
 * not yet drawn the new mode.  The presenter shows black through it, the way
 * a monitor blanks while it re-locks to changed timings.  See vga_device.c. */
BOOLEAN vga_mode_settling(void);
void    vga_render_unlock(void);

/* ---- Mode descriptor ---- *
 *
 * 현재 활성 디스플레이 모드를 사람이 읽기 좋은 형태로 요약.  Snapshot UI 가
 * "Mode" 필드 표시 + 헤더에 보존하기 위해 사용.  VM 가 아직 시작되지 않은
 * 단계 (pre-VM 등) 에서 호출되면 kind=UNKNOWN. */
typedef enum {
    VGA_MODE_KIND_UNKNOWN = 0,
    VGA_MODE_KIND_VBE     = 1,   /* Bochs DISPI (8/15/16/24/32 bpp) */
    VGA_MODE_KIND_VGA_GFX = 2,   /* Standard VGA graphics (planar / Mode 13h) */
    VGA_MODE_KIND_VGA_TXT = 3,   /* VGA text */
} vga_mode_kind_t;

typedef struct {
    UINT8  kind;     /* vga_mode_kind_t */
    UINT8  bpp;      /* bits per pixel; 0 = N/A (text) */
    UINT16 w;        /* pixels (VBE/gfx); columns (text) */
    UINT16 h;        /* pixels (VBE/gfx); rows (text) */
} vga_mode_info_t;

void vga_describe_mode(vga_mode_info_t *out);

#endif /* VGA_DEVICE_H */

/* §raster (DESIGN-VGA-RASTER.md) — vga_render in three pieces, so the raster
 * driver (vga_raster.c) can run them at their own instants: begin at the frame
 * top (vc == 0), dispatch to probe which arm the frame takes or to draw the arms
 * that are still frame-at-once, end at vertical retrace start (publish).
 * Caller holds vga_render_try_lock(). */
#include "render/surface.h"
typedef enum { FRAME_DRAW = 0, FRAME_PROBE = 1, FRAME_DRAW_NON_INDEXED = 2 } frame_mode_t;
typedef struct {
    UINT32    bl, br, bt, bb;
    surface_t inner;
} vga_frame_t;
void  vga_frame_begin(vga_frame_t *f);
UINT8 vga_frame_dispatch(vga_frame_t *f, frame_mode_t mode, BOOLEAN *indexed);
void  vga_frame_end(vga_frame_t *f, UINT8 tr_kind);
BOOLEAN vga_passthru_owns(void);   /* §passthru-owns — a pass-through card owns monitor 1: the raster draws no VGA picture */
void  vga_frame_indexed_finish(vga_frame_t *f, UINT8 tr_kind);   /* §raster-cirrus-il */
/* §blank-active — blank interval inside the display area painted black per line. */
void  vga_blank_frame_begin(surface_t *s);
void  vga_blank_line(surface_t *s, UINT32 y, UINT32 w, UINT32 vline);
void  vga_blank_all(surface_t *s);
