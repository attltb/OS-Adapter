/*
 * cirrus_gd54xx.h — Cirrus Logic GD54xx card layer on the svga_core engine.
 *
 * Models 86Box's gd54xx_t (tools/86box/src/src/video/vid_cl54xx.c): embeds
 * an svga_core_t by value and adds Cirrus-only state — dual-bank register
 * derivation (GR09/0A/0B), hidden-DAC, the BitBLT engine (GR20-3F / MMIO
 * 0xB8000), the hardware cursor, and the linear-framebuffer aperture.
 *
 * Selected at runtime when setup_cfg video_card == cirrus (see the
 * vga_card_ops dispatch in vga_device.c).  During the rewrite transition
 * the S3/VBE path is untouched and keeps using the legacy vga_mem.c engine.
 */

#ifndef CIRRUS_GD54XX_H
#define CIRRUS_GD54XX_H

#include <efi.h>
#include "guest/vga/svga_core.h"

/* Chip IDs (86Box CIRRUS_ID_*, surfaced in CRTC 0x27).  Ordered as 86Box compares them
 * (`>= 5429` etc.) — 0x98 < 0x9c < 0xa0 < 0xa8 < 0xac < 0xb8. */
#define CIRRUS_ID_CLGD5428      0x98
#define CIRRUS_ID_CLGD5429      0x9c
#define CIRRUS_ID_CLGD5430      0xa0
#define CIRRUS_ID_CLGD5434      0xa8
#define CIRRUS_ID_CLGD5436      0xac
#define CIRRUS_ID_CLGD5446      0xb8

/* Banking control (GR0B) bits. */
#define CIRRUS_BANKING_DUAL             0x01
#define CIRRUS_BANKING_GRANULARITY_16K  0x20

typedef struct gd54xx {
    svga_core_t svga;          /* embedded engine (86Box: gd54xx_t.svga)   */

    UINT8  unlocked;           /* SR06 unlock latch                        */

    /* hidden DAC (0x3c6): armed by 4 consecutive reads, then a write. */
    UINT8  ramdac_ctrl;
    UINT8  ramdac_state;

    /* linear framebuffer aperture (PCI BAR0). */
    UINT32 lfb_base;

    /* --- later phases (P4 BLT / P5 cursor) grow here --- */
} gd54xx_t;

/* The single Cirrus instance lives in vga_state_t as `vs.gd54xx` (folded in
 * at P0 with the snapshot-v2 bump so it is serialized). */

/* Forward-declared so this header — pulled into vga_state.h for the embedded
 * gd54xx_t member — doesn't drag the full PCI emulation header (pci_emu.h)
 * into everything that includes VGA state.  The definition is in pci_emu.h. */
struct pci_device;

/* Card-layer entry points (dispatched from vga_device.c's card-ops seam). */
void  cirrus_pci_init(struct pci_device *d);   /* P0: PCI identity 0x1013/0x00b8 */
void  gd54xx_recalc_banking(gd54xx_t *gd);
/* ★§sync-dirty (2026-09-21) — 「레거시 레지스터 → 엔진 상태」 동기화(gd54xx_sync_from_legacy)는
 *   «입력이 바뀐 뒤 첫 접근» 에만 돈다.  입력 = vs 의 GC/SEQ/Cirrus 확장 레지스터·vram 별칭.
 *   그것을 바꾸는 자리(포트 쓰기 깔때기 vga_io_write · 리셋/스냅샷 적재 · BLT 상태 비트)가 이 플래그를
 *   세운다.  전에는 A0000 바이트마다 돌아 Doom timedemo vCPU 의 4 % 였다. */
void gd54xx_mark_sync_dirty(void);   /* ★세우는 유일한 입구 */
/* §cl-shadow — 평범한 13h 의 A0000 그림자 RAM (cirrus_gd54xx.c 끝 절) */
void cirrus_shadow_init(void);       /* VRAM 할당 뒤 한 번 */
void cirrus_shadow_flush(void);      /* 그림자 → VRAM (아무 스레드 · 꺼져 있으면 아무것도 안 함) */
void cirrus_shadow_off(void);        /* 내보내고 덫으로 (BLT 시작 · 스냅샷 저장) */
void cirrus_shadow_drop(void);       /* 안 내보내고 덫으로 (스냅샷 적재) */
UINT64 cirrus_shadow_orig_hva(UINT64 hva);   /* 그림자 버퍼 안이면 그 쪽의 원래 사상 · 아니면 0 (스냅샷 크기 어림) */
void cirrus_shadow_recheck(void);    /* VGA 포트 쓰기 뒤 — 모양·은행이 바뀌었으면 끈다 */

/* P1 A0000 datapath dispatch (card-ops mem_ept slot).  Returns TRUE and
 * full-traps 0xA0000-0xBFFFF through the interleaved engine ONLY in the
 * graphics/SVGA modes the engine must own (planar graphics = the 640x480x16
 * desktop, or SR07 packed).  In text mode it returns FALSE (releasing any
 * trap it held) so the caller falls through to the legacy EPT-direct path —
 * text rendering and boot stay exactly as before the rewrite (P2 moves text
 * onto the engine + new renderer).  Full-trap clears R+W on all 32 pages:
 * RMW latch consistency requires trapping reads too, and the plane-interleaved
 * store cannot be a page remap (plan R3). */
BOOLEAN cirrus_mem_mapping_update(void);

/* TRUE only for planar VGA graphics (the 640x480x16 desktop) — the one mode
 * the interleaved engine owns (graphics mode, chain-4 off, SR07-packed off).
 * Shared by the A0000 trap and the render arm so the write layout (interleaved)
 * and the read layout always agree.  Chain-4 (mode 13h) and packed/hi-colour
 * SVGA stay on the legacy EPT-direct + legacy-renderer path. */
BOOLEAN cirrus_engine_owns_mode(void);
/* §linear-aperture: SR07 upper nibble + packed SVGA — the framebuffer has moved
 * to the linear aperture and the legacy A0000 window is not decoded at all. */
BOOLEAN cirrus_linear_aperture(void);
BOOLEAN cirrus_engine_mapped(void);   /* §layout-SSOT: installed A0000 representation */
int     cirrus_mmio_slot(void);       /* engine A0000 registration slot, -1 = none */
/* §display-wrap: the address the SCAN-OUT counter wraps at, as a mask.  CR1B
 * bit1 picks full VRAM or the legacy 256K aperture — see the definition. */
UINT32  cirrus_display_mask(void);

/* Cirrus chip identity (86Box CIRRUS_ID_*).  Hardwired on real silicon, so it
 * is NOT in the register file: writes to CRTC 0x27 are ignored and the read
 * path answers with this constant (vga_regs.c §chip-id).  Anything that has to
 * BRANCH on the part — the overlay's address shift is the first — must ask
 * here, because vs.CRTC.reg[0x27] reads back 0 and every `>= 5446` test
 * against it silently takes the older-card arm. */
/* Which part this machine's card is — set ONCE at board build (vga_device_*_init via
 * cirrus_set_model): the GD5446 on PCI, or the GD5428 on the 486 board's VL-Bus. */
extern UINT8 g_cirrus_chip_id;
static inline UINT8 cirrus_chip_id(void) { return g_cirrus_chip_id; }
void cirrus_set_model(UINT8 chip_id);
/* 86Box gd54xx_is_5434 / the «<= 5429» arms, named once. */
static inline BOOLEAN cirrus_is_5434(void) { return g_cirrus_chip_id >= CIRRUS_ID_CLGD5434; }
static inline BOOLEAN cirrus_has_mmio(void) { return g_cirrus_chip_id >= CIRRUS_ID_CLGD5429; }
/* SR6 key (86Box gd54xx->unlocked): the 5429+ never lock; below that the extended
 * registers answer only while SR6 holds 12h. */
BOOLEAN cirrus_locked(void);
/* GRE power management (DPMS · host-access gates · GRE[5]) — 86Box honours it only on
 * the 5429 and up (gd54xx_out 0x3cf case 0x0e); on the GD5428 the byte is stored and
 * has no effect.  Every CONSUMER reads it through here. */
UINT8 cirrus_gre(void);

/* §start-latch (cirrus_gd54xx.c) — the display start latch and the row step,
 * with this card's extended CRTC bits folded in.  One reader for both the
 * standard-VGA renderers and the packed-SVGA geometry. */
UINT32  cirrus_start_latch(void);
UINT32  cirrus_rowoffset(void);

/* §one-decision (86Box svga_recalctimings → svga->render): the ONE place that
 * decides how the Cirrus scan-out is read.  The render loop must not re-derive
 * this from registers — overlapping predicates evaluated at two different
 * instants are what let a fix for one app silently steal another app's mode. */
typedef enum {
    CIRRUS_RENDER_TEXT = 0,     /* alphanumeric (GR06 bit0 = 0)                  */
    CIRRUS_RENDER_PLANAR16,     /* 16-colour planar, shift_reg = 0               */
    CIRRUS_RENDER_PACKED_VGA,   /* standard-VGA 256-colour: mode 13h chain-4 / Mode X */
    CIRRUS_RENDER_PACKED_SVGA,  /* Cirrus extended packed (SR07 bit0): 8/15/16/24/32 */
    CIRRUS_RENDER_CGA           /* CGA graphics: shift_reg==1, or CRTC17 bit0 clear    */
} cirrus_render_mode_t;

void                 cirrus_recalctimings(void);   /* decide, once per settle    */
cirrus_render_mode_t cirrus_render_mode(void);     /* read the decision          */
/* §hwc-base — hardware-cursor pattern address for the CURRENT mode (see .c).
 * 16-colour planar takes a fixed 2 MB-relative base, every other depth the
 * memory-size-relative top.  Evaluated at draw time. */
UINT32 cirrus_hwc_addr(void);

/* Banked MMIO funnel (86Box gd54xx_write/read): the SR07/GR06 gate picks the
 * non-linear planar path (svga_write, decode_addr) vs the SVGA banked-linear
 * path (extra_banks + svga_write_linear). */
void  gd54xx_write(gd54xx_t *gd, UINT32 addr, UINT8 val);
/* §vram-watch — "which write path landed on THIS VRAM offset?" (VRAM_WATCH).
 *
 * `g_vram_watch_on` is the HOT-PATH gate.  The blit engine calls the probe once
 * per PIXEL, and vram_watch_hit lives in another translation unit, so an unarmed
 * run would still pay a real call per pixel.  vram_watch_init() parses the env
 * once at VGA init so callers in tight loops can test this flag inline and skip
 * the call entirely — an unarmed run costs one predicted branch. */
extern BOOLEAN g_vram_watch_on;
void    vram_watch_init(void);
BOOLEAN vram_watch_hit(UINT32 off);
/* §read-ring — last-N guest reads, dumped at a landmark (cirrus_gd54xx.c). */
void osa_rd_push(char k, UINT32 a, UINT32 v);
void osa_rd_dump(const char *why);
extern UINT32 g_vram_watch;
UINT8 gd54xx_read (gd54xx_t *gd, UINT32 addr);

#endif /* CIRRUS_GD54XX_H */
