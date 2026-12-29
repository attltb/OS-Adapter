/*
 * vmsvga.c — §x3 VMware SVGA II, 2D only (docs/device/DESIGN-PARAVIRT-DEVICES.md X3).
 *
 * The card is the basic card (VGA + Bochs DISPI · vga_device.c) wearing VMware's identity, as QEMU's vmware-svga is
 * (hw/display/vmware_vga.c — the reference; the register map is VMware's svga_reg.h):
 *   PCI 15AD:0405 (subsystem the same) · class 0300h
 *   BAR0  I/O, 16 ports: +0 index · +1 value (32-bit) · +2 BIOS · +8 IRQ status (SVGA II: SVGA_IO_MUL = 1)
 *   BAR1  VRAM, 16 MB, prefetchable — the framebuffer (FB_OFFSET 0)
 *   BAR2  the command FIFO, RAM (the guest writes it directly), prefetchable
 * Its VBIOS is QEMU's: SeaVGABIOS bochsvga.c with CONFIG_VGA_BOCHS_VMWARE (DISPI on the ports, the LFB at BAR1).
 *
 * The SVGA mode registers (WIDTH · HEIGHT · BITS_PER_PIXEL) drive DISPI: while ENABLE and CONFIG_DONE are both set
 * the mode is programmed into DISPI (ENABLE 0 · XRES · YRES · BPP · ENABLE|LFB|NOCLEARMEM), so the picture, the LFB
 * mapping at BAR1, the snapshot of the screen and the 8-bit palette all stay the basic card's.  ENABLE 0 turns DISPI
 * off: the VGA half (text, mode 13h …) is what shows, as on VMware.
 *
 * The FIFO is processed on a SYNC write, a BUSY read and every 10 ms (QEMU: SYNC and each display refresh).  UPDATE
 * needs nothing (every frame is drawn whole); RECT_FILL / RECT_COPY draw into VRAM; DEFINE_CURSOR / DEFINE_ALPHA_
 * CURSOR set the hardware cursor drawn over each frame (vmsvga_draw_cursor); FENCE writes FIFO[FENCE].  Everything
 * else 3D (SVGA3D, GMR, screen objects) is not offered — CAPABILITIES says which.
 *
 * Card 0 only (vga_device.c).  VGA state is BSP-owned (DESIGN-DEVICE-LOCKING): the port handlers, the timer
 * (timer_register_bsp) and the snapshot run there; the render worker only reads VRAM and the cursor.
 */
#include "guest/vga/vmsvga.h"
#include "guest/vga/vga_state.h"
#include "guest/vga/vga_device.h"
#include "guest/pci/pci_emu.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/timer.h"
#include "tools/pmm.h"
#include "fs/meta.h"
#include "vm.h"
#include <string.h>
#include <stdlib.h>

extern UINT16 vbe_dispi_reg_read(UINT16 idx);
extern void   vbe_dispi_reg_write(UINT16 idx, UINT16 val);

/* ---- svga_reg.h ---- */
enum {
    R_ID = 0, R_ENABLE, R_WIDTH, R_HEIGHT, R_MAX_WIDTH, R_MAX_HEIGHT, R_DEPTH, R_BPP, R_PSEUDOCOLOR,
    R_RED_MASK, R_GREEN_MASK, R_BLUE_MASK, R_BYTES_PER_LINE, R_FB_START, R_FB_OFFSET, R_VRAM_SIZE, R_FB_SIZE,
    R_CAPABILITIES, R_MEM_START, R_MEM_SIZE, R_CONFIG_DONE, R_SYNC, R_BUSY, R_GUEST_ID, R_CURSOR_ID, R_CURSOR_X,
    R_CURSOR_Y, R_CURSOR_ON, R_HOST_BPP, R_SCRATCH_SIZE, R_MEM_REGS, R_NUM_DISPLAYS, R_PITCHLOCK,
};
#define R_PALETTE_BASE  1024u
#define R_PALETTE_END   (R_PALETTE_BASE + 768u)
#define R_SCRATCH_BASE  R_PALETTE_END
#define SCRATCH_SIZE    64u
#define SVGA_ID_0 0x90000000u
#define SVGA_ID_1 0x90000001u
#define SVGA_ID_2 0x90000002u
#define CAP_RECT_FILL       (1u << 0)
#define CAP_RECT_COPY       (1u << 1)
#define CAP_CURSOR          (1u << 5)
#define CAP_CURSOR_BYPASS   (1u << 6)
#define CAP_CURSOR_BYPASS_2 (1u << 7)
#define CAP_8BIT_EMULATION  (1u << 8)
#define CAP_PITCHLOCK       (1u << 17)  /* Linux vmwgfx refuses a device without it («Hardware has no pitchlock») */
enum { F_MIN = 0, F_MAX, F_NEXT_CMD, F_STOP };
enum { C_UPDATE = 1, C_RECT_FILL = 2, C_RECT_COPY = 3, C_DEFINE_BITMAP = 4, C_DEFINE_BITMAP_SCANLINE = 5,
       C_DEFINE_PIXMAP = 6, C_DEFINE_PIXMAP_SCANLINE = 7, C_RECT_BITMAP_FILL = 8, C_RECT_PIXMAP_FILL = 9,
       C_RECT_BITMAP_COPY = 10, C_RECT_PIXMAP_COPY = 11, C_FREE_OBJECT = 12, C_RECT_ROP_FILL = 13,
       C_RECT_ROP_COPY = 14, C_DEFINE_CURSOR = 19, C_DISPLAY_CURSOR = 20, C_MOVE_CURSOR = 21,
       C_DEFINE_ALPHA_CURSOR = 22, C_DRAW_GLYPH = 23, C_DRAW_GLYPH_CLIPPED = 24, C_UPDATE_VERBOSE = 25,
       C_SURFACE_FILL = 26, C_SURFACE_COPY = 27, C_SURFACE_ALPHA_BLEND = 28, C_FRONT_ROP_FILL = 29, C_FENCE = 30,
       C_ESCAPE = 33 };
#define F_FENCE 6               /* FIFO register: the last fence passed (extended FIFO — written anyway) */

#define VMSVGA_IO_SIZE   16u
#define VMSVGA_FIFO_SIZE (256u * 1024)
#define VMSVGA_MAX_W     VBE_DISPI_MAX_XRES   /* what DISPI takes */
#define VMSVGA_MAX_H     VBE_DISPI_MAX_YRES
#define CUR_MAX          256u

/* ---- state (what the snapshot carries, but the FIFO memory and the cursor image) ---- */
typedef struct {
    UINT32 index, id, enable, config, width, height, bpp, guest, sync;
    UINT32 cur_id, cur_x, cur_y, cur_on;
    UINT32 pitch;                                   /* PITCHLOCK — bytes a line (0 = width × bytes a pixel) */
    UINT32 scratch[SCRATCH_SIZE];
    UINT32 dirty;                                   /* a mode register changed since the last apply */
} vmsvga_regs_t;
static vmsvga_regs_t g;
static BOOLEAN       g_on;
static pci_device_t *g_pci;
static UINT32       *g_fifo;                        /* VMSVGA_FIFO_SIZE bytes, page-aligned */
static BOOLEAN       g_fifo_mapped;
static UINT64        g_fifo_base;

/* The cursor, converted at definition: per pixel a 0x00RRGGBB value and a mode.  Two buffers: the BSP fills the one
 * not shown and flips g_cur_show; the render worker reads the shown one. */
enum { CM_CLEAR = 0, CM_SET, CM_XOR, CM_ALPHA };
typedef struct {
    UINT32 w, h, hx, hy;
    UINT32 px[CUR_MAX * CUR_MAX];
    UINT8  mode[CUR_MAX * CUR_MAX];
} cursor_t;
static cursor_t        g_cur[2];
static volatile UINT32 g_cur_show;   /* which g_cur[] is live */
static volatile UINT32 g_cur_valid;  /* a cursor has been defined */

BOOLEAN vmsvga_on(void) { return g_on; }
void    vmsvga_select(BOOLEAN on) { g_on = on; }

static UINT32 bytes_pp(UINT32 bpp) { return (bpp + 7u) / 8u; }
static UINT32 line_bytes(void) { UINT32 n = g.width * bytes_pp(g.bpp); return g.pitch >= n ? g.pitch : n; }

/* ------------------------------------------------------------------ */
/* mode → DISPI                                                         */
/* ------------------------------------------------------------------ */
static void apply_mode(void)
{
    if (!g.dirty) return;
    g.dirty = 0;
    if (!(g.enable && g.config)) {
        if (vs.vbe.enabled) vbe_dispi_reg_write(VBE_DISPI_INDEX_ENABLE, 0);
        return;
    }
    if (!g.width || !g.height) return;
    if (vs.vbe.enabled && vs.vbe.xres == g.width && vs.vbe.yres == g.height && vs.vbe.bpp == g.bpp &&
        vs.line_offset == line_bytes()) return;
    vbe_dispi_reg_write(VBE_DISPI_INDEX_ENABLE, 0);
    vbe_dispi_reg_write(VBE_DISPI_INDEX_XRES, (UINT16)g.width);
    vbe_dispi_reg_write(VBE_DISPI_INDEX_YRES, (UINT16)g.height);
    vbe_dispi_reg_write(VBE_DISPI_INDEX_BPP, (UINT16)g.bpp);
    vbe_dispi_reg_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED | VBE_DISPI_NOCLEARMEM |
                                                (g.bpp == 8 ? VBE_DISPI_8BIT_DAC : 0));
    if (line_bytes() != g.width * bytes_pp(g.bpp))   /* a locked pitch wider than the line: DISPI's virtual width */
        vbe_dispi_reg_write(VBE_DISPI_INDEX_VIRT_WIDTH, (UINT16)(line_bytes() / bytes_pp(g.bpp)));
    serial_printf("[vmsvga] mode %ux%ux%u\n", (UINT64)g.width, (UINT64)g.height, (UINT64)g.bpp);
}

/* ------------------------------------------------------------------ */
/* 2D commands                                                          */
/* ------------------------------------------------------------------ */
/* The current SVGA mode's surface, or FALSE if a rectangle cannot be drawn in it. */
static BOOLEAN rect_ok(UINT32 x, UINT32 y, UINT32 w, UINT32 h)
{
    return g.enable && g.config && vs.memory && w && h && x < g.width && y < g.height &&
           w <= g.width - x && h <= g.height - y &&
           (UINT64)g.height * line_bytes() <= vs.memsize;
}
static void rect_fill(UINT32 color, UINT32 x, UINT32 y, UINT32 w, UINT32 h)
{
    if (!rect_ok(x, y, w, h)) return;
    UINT32 bp = bytes_pp(g.bpp), pitch = line_bytes();
    for (UINT32 r = 0; r < h; r++) {
        UINT8 *p = vs.memory + (UINTN)(y + r) * pitch + (UINTN)x * bp;
        switch (bp) {
        case 1: memset(p, (int)(color & 0xFF), w); break;
        case 2: for (UINT32 i = 0; i < w; i++) ((UINT16 *)p)[i] = (UINT16)color; break;
        default: for (UINT32 i = 0; i < w; i++) ((UINT32 *)p)[i] = color; break;
        }
    }
}
static void rect_copy(UINT32 sx, UINT32 sy, UINT32 dx, UINT32 dy, UINT32 w, UINT32 h)
{
    if (!rect_ok(sx, sy, w, h) || !rect_ok(dx, dy, w, h)) return;
    UINT32 bp = bytes_pp(g.bpp), pitch = line_bytes(), n = w * bp;
    if (dy > sy) {                                   /* overlapping, downwards: bottom row first */
        for (UINT32 r = h; r-- > 0;)
            memmove(vs.memory + (UINTN)(dy + r) * pitch + (UINTN)dx * bp, vs.memory + (UINTN)(sy + r) * pitch + (UINTN)sx * bp, n);
    } else {
        for (UINT32 r = 0; r < h; r++)
            memmove(vs.memory + (UINTN)(dy + r) * pitch + (UINTN)dx * bp, vs.memory + (UINTN)(sy + r) * pitch + (UINTN)sx * bp, n);
    }
}

/* A framebuffer-format pixel → 0x00RRGGBB. */
static UINT32 fb_rgb(UINT32 v, UINT32 bpp)
{
    switch (bpp) {
    case 8: {
        UINT32 i = v & 0xFF, sh = vs.vbe.dac_8bit ? 0 : 2;
        return ((UINT32)vs.pel.data[i].red << sh << 16) | ((UINT32)vs.pel.data[i].green << sh << 8) |
               ((UINT32)vs.pel.data[i].blue << sh);
    }
    case 15: return ((v >> 10 & 0x1F) * 255 / 31) << 16 | ((v >> 5 & 0x1F) * 255 / 31) << 8 | (v & 0x1F) * 255 / 31;
    case 16: return ((v >> 11 & 0x1F) * 255 / 31) << 16 | ((v >> 5 & 0x3F) * 255 / 63) << 8 | (v & 0x1F) * 255 / 31;
    default: return v & 0xFFFFFFu;
    }
}
static cursor_t *cur_back(void) { return &g_cur[g_cur_show ^ 1u]; }
static void cur_flip(void)
{
    __atomic_store_n(&g_cur_show, g_cur_show ^ 1u, __ATOMIC_RELEASE);
    g_cur_valid = 1;
}

/* ------------------------------------------------------------------ */
/* the FIFO                                                             */
/* ------------------------------------------------------------------ */
typedef struct { UINT32 min, max, next, stop; } fifo_t;
static UINT32 fifo_take(fifo_t *f)
{
    UINT32 v = g_fifo[f->stop >> 2];
    f->stop += 4;
    if (f->stop >= f->max) f->stop = f->min;
    return v;
}
static UINT32 fifo_avail(const fifo_t *f)
{
    INT64 n = (INT64)f->next - (INT64)f->stop;
    if (n < 0) n += (INT64)f->max - f->min;
    return (UINT32)(n >> 2);
}
static void fifo_run(void)
{
    if (!g_fifo || !g.enable || !g.config) { g.sync = 0; return; }
    apply_mode();
    fifo_t f = { g_fifo[F_MIN], g_fifo[F_MAX], g_fifo[F_NEXT_CMD], g_fifo[F_STOP] };
    if ((f.min | f.max | f.next | f.stop) & 3u || f.min < 16u || f.max > VMSVGA_FIFO_SIZE || f.min >= f.max ||
        f.next < f.min || f.next >= f.max || f.stop < f.min || f.stop >= f.max) {
        g.sync = 0;
        return;
    }
    for (UINT32 guard = 0; guard < 65536u; guard++) {
        UINT32 len = fifo_avail(&f);
        if (!len) break;
        UINT32 start = f.stop, cmd = fifo_take(&f), args = 0;
        UINT32 a[8];
        len--;
#define NEED(n) do { if (len < (n)) goto rewind; for (UINT32 i_ = 0; i_ < (n); i_++) a[i_] = fifo_take(&f); len -= (n); } while (0)
        switch (cmd) {
        case C_UPDATE:         NEED(4); break;
        case C_UPDATE_VERBOSE: NEED(5); break;
        case C_RECT_FILL:      NEED(5); rect_fill(a[0], a[1], a[2], a[3], a[4]); break;
        case C_RECT_COPY:      NEED(6); rect_copy(a[0], a[1], a[2], a[3], a[4], a[5]); break;
        case C_FENCE:          NEED(1); g_fifo[F_FENCE] = a[0]; break;
        case C_DEFINE_CURSOR: {
            NEED(7);   /* id · hot x · hot y · w · h · AND depth · XOR depth */
            UINT32 w = a[3], h = a[4], ad = a[5], xd = a[6];
            if (w > CUR_MAX || h > CUR_MAX || ad > 32 || xd > 32 || !ad || !xd) { f.stop = f.next; goto out; }
            UINT32 an = ((w * ad + 31u) >> 5) * h, xn = ((w * xd + 31u) >> 5) * h;
            if (len < an + xn) goto rewind;
            /* the masks are read straight out of the FIFO (they may wrap) into a scratch copy */
            static UINT32 am[CUR_MAX * CUR_MAX], xm[CUR_MAX * CUR_MAX];
            for (UINT32 i = 0; i < an; i++) am[i] = fifo_take(&f);
            for (UINT32 i = 0; i < xn; i++) xm[i] = fifo_take(&f);
            len -= an + xn;
            cursor_t *c = cur_back();
            c->w = w; c->h = h; c->hx = a[1]; c->hy = a[2];
            UINT32 apitch = ((w * ad + 31u) >> 5) * 4u, xpitch = ((w * xd + 31u) >> 5) * 4u;
            const UINT8 *ab = (const UINT8 *)am, *xb = (const UINT8 *)xm;
            for (UINT32 y = 0; y < h; y++)
                for (UINT32 x = 0; x < w; x++) {
                    UINT32 andv, xorv;
                    /* AND: 1 bit (MSB first) or a pixel the depth of the mask */
                    if (ad == 1) andv = (ab[y * apitch + (x >> 3)] >> (7 - (x & 7))) & 1u;
                    else andv = (ab[y * apitch + x * (ad / 8)] != 0);
                    if (xd == 1) xorv = ((xb[y * xpitch + (x >> 3)] >> (7 - (x & 7))) & 1u) ? 0xFFFFFFu : 0;
                    else {
                        UINT32 bp = (xd + 7u) / 8u, v = 0;
                        for (UINT32 k = 0; k < bp && k < 4; k++) v |= (UINT32)xb[y * xpitch + x * bp + k] << (8 * k);
                        xorv = fb_rgb(v, xd == 24 ? 32 : xd);
                    }
                    UINT32 i = y * w + x;
                    c->px[i] = xorv;
                    c->mode[i] = andv ? (xorv ? CM_XOR : CM_CLEAR) : CM_SET;
                }
            cur_flip();
            break;
        }
        case C_DEFINE_ALPHA_CURSOR: {
            NEED(5);   /* id · hot x · hot y · w · h, then w*h premultiplied 0xAARRGGBB */
            UINT32 w = a[3], h = a[4];
            if (w > CUR_MAX || h > CUR_MAX) { f.stop = f.next; goto out; }   /* not a cursor we can hold — the rest dropped */
            if (len < w * h) goto rewind;
            cursor_t *c = cur_back();
            c->w = w; c->h = h; c->hx = a[1]; c->hy = a[2];
            for (UINT32 i = 0; i < w * h; i++) { c->px[i] = fifo_take(&f); c->mode[i] = CM_ALPHA; }
            len -= w * h;
            cur_flip();
            break;
        }
        /* known lengths, not offered (CAPABILITIES) — skipped so the FIFO stays in step */
        case C_RECT_ROP_FILL:       args = 6;  goto bad;
        case C_RECT_ROP_COPY:       args = 7;  goto bad;
        case C_SURFACE_ALPHA_BLEND: args = 12; goto bad;
        case C_DRAW_GLYPH_CLIPPED:   /* as QEMU counts it */
            NEED(3);
            args = 7 + (a[2] >> 2);
            goto bad;
        case C_ESCAPE:
            NEED(2);   /* nsid · size (bytes) · the payload */
            args = (a[1] + 3u) >> 2;
            goto bad;
        default:
            serial_printf("[vmsvga] unknown FIFO command %u — the rest dropped\n", (UINT64)cmd);
            f.stop = f.next;
            goto out;
        bad:
            if (len < args) goto rewind;
            for (UINT32 i = 0; i < args; i++) (void)fifo_take(&f);
            break;
        rewind:
            f.stop = start;
            goto out;
        }
#undef NEED
    }
out:
    g_fifo[F_STOP] = f.stop;
    g.sync = 0;
}

static void tick(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if (!g_on) return;
    apply_mode();
    if (g.enable && g.config) fifo_run();
}

/* ------------------------------------------------------------------ */
/* registers (BAR0)                                                     */
/* ------------------------------------------------------------------ */
static UINT32 reg_read(UINT32 idx)
{
    switch (idx) {
    case R_ID:             return g.id;
    case R_ENABLE:         return g.enable;
    case R_WIDTH:          return g.width;
    case R_HEIGHT:         return g.height;
    case R_MAX_WIDTH:      return VMSVGA_MAX_W;
    case R_MAX_HEIGHT:     return VMSVGA_MAX_H;
    case R_DEPTH:          return g.bpp == 32 ? 24 : g.bpp;
    case R_BPP:            return g.bpp;
    case R_HOST_BPP:       return 32;
    case R_PSEUDOCOLOR:    return g.bpp == 8;
    case R_RED_MASK:       return g.bpp == 32 ? 0xFF0000u : g.bpp == 16 ? 0xF800u : g.bpp == 15 ? 0x7C00u : 0;
    case R_GREEN_MASK:     return g.bpp == 32 ? 0x00FF00u : g.bpp == 16 ? 0x07E0u : g.bpp == 15 ? 0x03E0u : 0;
    case R_BLUE_MASK:      return g.bpp == 32 ? 0x0000FFu : g.bpp == 16 ? 0x001Fu : g.bpp == 15 ? 0x001Fu : 0;
    case R_BYTES_PER_LINE: return line_bytes();
    case R_FB_START:       return g_pci ? pci_cfg_read32(g_pci->config, PCI_BAR1) & ~0xFu : 0;
    case R_FB_OFFSET:      return 0;
    case R_VRAM_SIZE:      return vs.memsize;
    case R_FB_SIZE:        return vs.memsize;
    case R_CAPABILITIES:   return CAP_RECT_FILL | CAP_RECT_COPY | CAP_CURSOR | CAP_CURSOR_BYPASS | CAP_CURSOR_BYPASS_2 |
                                  CAP_8BIT_EMULATION | CAP_PITCHLOCK;
    case R_MEM_START:      return g_pci ? pci_cfg_read32(g_pci->config, PCI_BAR2) & ~0xFu : 0;
    case R_MEM_SIZE:       return VMSVGA_FIFO_SIZE;
    case R_CONFIG_DONE:    return g.config;
    case R_SYNC:           return g.sync;
    case R_BUSY:           if (g.sync) fifo_run(); return g.sync;
    case R_GUEST_ID:       return g.guest;
    case R_CURSOR_ID:      return g.cur_id;
    case R_CURSOR_X:       return g.cur_x;
    case R_CURSOR_Y:       return g.cur_y;
    case R_CURSOR_ON:      return g.cur_on;
    case R_SCRATCH_SIZE:   return SCRATCH_SIZE;
    case R_PITCHLOCK:      return g.pitch;
    case R_NUM_DISPLAYS:   return 1;
    case R_MEM_REGS:       return 0;
    default: break;
    }
    if (idx >= R_PALETTE_BASE && idx < R_PALETTE_END) {
        UINT32 e = (idx - R_PALETTE_BASE) / 3, c = (idx - R_PALETTE_BASE) % 3;
        UINT8 v = c == 0 ? vs.pel.data[e].red : c == 1 ? vs.pel.data[e].green : vs.pel.data[e].blue;
        return vs.vbe.dac_8bit ? v : (UINT32)v << 2;
    }
    if (idx >= R_SCRATCH_BASE && idx < R_SCRATCH_BASE + SCRATCH_SIZE) return g.scratch[idx - R_SCRATCH_BASE];
    return 0;
}
static void reg_write(UINT32 idx, UINT32 v)
{
    if (idx == R_ID || idx == R_ENABLE || idx == R_CONFIG_DONE || idx == R_GUEST_ID || idx == R_WIDTH || idx == R_HEIGHT ||
        idx == R_BPP || idx == R_PITCHLOCK) {
        static UINT32 last[R_PITCHLOCK + 1];
        static UINT64 seen;
        if (!(seen & (1ull << idx)) || last[idx] != v)
            serial_printf("[vmsvga] reg %u <- %x\n", (UINT64)idx, (UINT64)v);
        seen |= 1ull << idx; last[idx] = v;
    }
    switch (idx) {
    case R_ID:          if (v == SVGA_ID_0 || v == SVGA_ID_1 || v == SVGA_ID_2) g.id = v; return;
    case R_ENABLE:      g.enable = !!v; g.dirty = 1; apply_mode(); return;
    case R_WIDTH:       if (v && v <= VMSVGA_MAX_W) { g.width = v; g.dirty = 1; } return;
    case R_HEIGHT:      if (v && v <= VMSVGA_MAX_H) { g.height = v; g.dirty = 1; } return;
    case R_BPP:         if (v == 8 || v == 15 || v == 16 || v == 32) { g.bpp = v; g.dirty = 1; }
                        else serial_printf("[vmsvga] bits per pixel %u refused\n", (UINT64)v);
                        return;
    case R_CONFIG_DONE: g.config = !!v; g.dirty = 1; apply_mode(); return;
    case R_SYNC:        g.sync = 1; fifo_run(); return;
    case R_GUEST_ID:    g.guest = v; return;
    case R_PITCHLOCK:   if (v <= 4u * VMSVGA_MAX_W) { g.pitch = v; g.dirty = 1; } return;
    case R_CURSOR_ID:   g.cur_id = v; return;
    case R_CURSOR_X:    g.cur_x = v; return;
    case R_CURSOR_Y:    g.cur_y = v; return;
    case R_CURSOR_ON:   if (v == 1) g.cur_on = 1; else if (v == 0) g.cur_on = 0; return;   /* 2/3 (fb remove/restore): no-op */
    default: break;
    }
    if (idx >= R_PALETTE_BASE && idx < R_PALETTE_END) {
        UINT32 e = (idx - R_PALETTE_BASE) / 3, c = (idx - R_PALETTE_BASE) % 3;
        UINT8 b = vs.vbe.dac_8bit ? (UINT8)v : (UINT8)((v & 0xFF) >> 2);
        if (c == 0) vs.pel.data[e].red = b; else if (c == 1) vs.pel.data[e].green = b; else vs.pel.data[e].blue = b;
        return;
    }
    if (idx >= R_SCRATCH_BASE && idx < R_SCRATCH_BASE + SCRATCH_SIZE) g.scratch[idx - R_SCRATCH_BASE] = v;
}

static int g_trace = -1;   /* VMSVGA_TRACE=1 — every register access to the log (debug knob) */
static BOOLEAN tracing(void) { if (g_trace < 0) { const char *e = getenv("VMSVGA_TRACE"); g_trace = e && *e == '1'; } return g_trace; }
static UINT32 io_read32(UINT16 port)
{
    UINT32 r;
    switch (port & 0xF) {
    case 0:  r = g.index; break;
    case 1:  r = reg_read(g.index); break;
    default: r = 0; break;   /* BIOS · IRQ status: no IRQs offered */
    }
    if (tracing()) serial_printf("[vmsvga] rd %x idx %u = %x\n", (UINT64)port, (UINT64)g.index, (UINT64)r);
    return r;
}
static void io_write32(UINT16 port, UINT32 v)
{
    if (tracing() && (port & 0xF) != 0) serial_printf("[vmsvga] wr %x idx %u <- %x\n", (UINT64)port, (UINT64)g.index, (UINT64)v);
    switch (port & 0xF) {
    case 0: g.index = v; break;
    case 1: reg_write(g.index, v); break;
    default: break;
    }
}
static UINT16 io_read16(UINT16 port) { return (UINT16)io_read32(port); }
static void   io_write16(UINT16 port, UINT16 v) { io_write32(port, v); }
static UINT8  io_read8(UINT16 port) { return (UINT8)io_read32(port); }
static void   io_write8(UINT16 port, UINT8 v) { io_write32(port, v); }

/* ------------------------------------------------------------------ */
/* BAR2 — the FIFO                                                      */
/* ------------------------------------------------------------------ */
static void fifo_bar_changed(void)
{
    if (!g_pci || !g_fifo) return;
    const UINT8 *c = g_pci->config;
    UINT32 base = pci_cfg_read32(c, PCI_BAR2) & ~0xFu;
    BOOLEAN probe = base == ((UINT32)~(VMSVGA_FIFO_SIZE - 1u) & ~0xFu);
    BOOLEAN on = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && base && !probe;
    if (on && g_fifo_mapped && base == g_fifo_base) return;
    if (g_fifo_mapped) {
        vm_map_region_n(vcpu, VM_REGION_VMSVGA, g_fifo_base, 0, 0, FALSE);
        guest_himap_replace(g_fifo_base, VMSVGA_FIFO_SIZE, 0, 0);
        g_fifo_mapped = FALSE;
    }
    if (!on) return;
    vm_map_region_n(vcpu, VM_REGION_VMSVGA, base, (UINT64)(UINTN)g_fifo, VMSVGA_FIFO_SIZE, TRUE);
    guest_himap_replace(base, VMSVGA_FIFO_SIZE, (UINT64)(UINTN)g_fifo, GUEST_PERM_R | GUEST_PERM_W);
    g_fifo_mapped = TRUE; g_fifo_base = base;
    serial_printf("[vmsvga] FIFO BAR2 @%lx (%u KB)\n", (UINT64)base, (UINT64)(VMSVGA_FIFO_SIZE >> 10));
}

/* the card's own callbacks, chained */
static pci_config_write_cb g_next_write;
static void (*g_next_loaded)(pci_device_t *);
static void pci_write(pci_device_t *d, UINT8 reg, UINT8 o, UINT8 n)
{
    if (reg == PCI_COMMAND || (reg >= PCI_BAR2 && reg < PCI_BAR2 + 4)) fifo_bar_changed();
    if (g_next_write) g_next_write(d, reg, o, n);
}
static void pci_loaded(pci_device_t *d)
{
    fifo_bar_changed();
    if (g_next_loaded) g_next_loaded(d);
}

/* ------------------------------------------------------------------ */
/* the cursor over a frame (render worker)                              */
/* ------------------------------------------------------------------ */
BOOLEAN vmsvga_pointer(INT32 *x, INT32 *y)      /* the pointer itself, not the image's corner */
{
    if (!g_on || !g_cur_valid || !g.cur_on || !g.enable || !g.config) return FALSE;
    *x = (INT32)g.cur_x; *y = (INT32)g.cur_y;
    return TRUE;
}
void vmsvga_draw_cursor(surface_t *dst)
{
    if (!g_on || !g_cur_valid || !g.cur_on || !g.enable || !g.config) return;
    const cursor_t *c = &g_cur[__atomic_load_n(&g_cur_show, __ATOMIC_ACQUIRE)];
    INT32 ox = (INT32)g.cur_x - (INT32)c->hx, oy = (INT32)g.cur_y - (INT32)c->hy;
    UINT32 W = vs.vbe.xres < dst->w ? vs.vbe.xres : dst->w, H = vs.vbe.yres < dst->h ? vs.vbe.yres : dst->h;
    for (UINT32 y = 0; y < c->h; y++) {
        INT32 sy = oy + (INT32)y;
        if (sy < 0 || (UINT32)sy >= H) continue;
        UINT32 *row = dst->pixels + (UINTN)sy * dst->stride;
        for (UINT32 x = 0; x < c->w; x++) {
            INT32 sx = ox + (INT32)x;
            if (sx < 0 || (UINT32)sx >= W) continue;
            UINT32 i = y * c->w + x, s = c->px[i], *p = &row[sx];
            switch (c->mode[i]) {
            case CM_SET: *p = s; break;
            case CM_XOR: *p ^= s; break;
            case CM_ALPHA: {
                UINT32 a = s >> 24, d = *p, ia = 255u - a;
                if (!a) break;
                UINT32 r = ((s >> 16) & 0xFF) + (((d >> 16) & 0xFF) * ia + 127u) / 255u;
                UINT32 gg = ((s >> 8) & 0xFF) + (((d >> 8) & 0xFF) * ia + 127u) / 255u;
                UINT32 b = (s & 0xFF) + ((d & 0xFF) * ia + 127u) / 255u;
                *p = (r > 255 ? 255 : r) << 16 | (gg > 255 ? 255 : gg) << 8 | (b > 255 ? 255 : b);
                break;
            }
            default: break;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* snapshot                                                             */
/* ------------------------------------------------------------------ */
static UINT32 snap_size(void) { return sizeof g + VMSVGA_FIFO_SIZE + 4 + sizeof(cursor_t); }
static EFI_STATUS snap_save(struct meta_file *f)
{
    UINT32 valid = g_cur_valid;
    EFI_STATUS st = meta_write(f, &g, sizeof g);
    if (!EFI_ERROR(st)) st = meta_write(f, g_fifo, VMSVGA_FIFO_SIZE);
    if (!EFI_ERROR(st)) st = meta_write(f, &valid, 4);
    if (!EFI_ERROR(st)) st = meta_write(f, &g_cur[g_cur_show], sizeof(cursor_t));
    return st;
}
static EFI_STATUS rd(struct meta_file *f, void *p, UINTN n)
{
    UINTN got = 0;
    return EFI_ERROR(meta_read(f, p, n, &got)) || got != n ? EFI_COMPROMISED_DATA : EFI_SUCCESS;
}
static EFI_STATUS snap_load(struct meta_file *f, UINT32 size)
{
    UINT32 valid = 0;
    if (size != snap_size()) return EFI_COMPROMISED_DATA;
    if (EFI_ERROR(rd(f, &g, sizeof g)) || EFI_ERROR(rd(f, g_fifo, VMSVGA_FIFO_SIZE)) || EFI_ERROR(rd(f, &valid, 4)) ||
        EFI_ERROR(rd(f, &g_cur[0], sizeof(cursor_t))))
        return EFI_COMPROMISED_DATA;
    g_cur_show = 0; g_cur_valid = valid;
    g.dirty = 0;   /* the DISPI mode itself comes back with the VGA module (vs.vbe) — nothing to re-apply */
    return EFI_SUCCESS;
}
static snapshot_device_ops_t k_snap = {
    .name = "vmware-svga", .magic = 0x56534D56U /* 'VMSV' */, .version = 1,
    .size = snap_size, .save_stream = snap_save, .load_stream = snap_load,
};

/* ------------------------------------------------------------------ */
/* PCI setup                                                            */
/* ------------------------------------------------------------------ */
void vmsvga_pci_setup(pci_device_t *d)
{
    UINT8 *c = d->config;
    g_pci = d;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x15AD);
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x0405);
    pci_cfg_write16(c, PCI_SUBSYSTEM_VENDOR, 0x15AD);
    pci_cfg_write16(c, PCI_SUBSYSTEM_ID, 0x0405);
    c[PCI_REVISION_ID] = 0;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0300);
    /* BAR0: 16 I/O ports */
    pci_cfg_write32(c, PCI_BAR0, 0x1);
    pci_set_writable(d, PCI_BAR0,     0xF0);
    pci_set_writable(d, PCI_BAR0 + 1, 0xFF);
    pci_set_writable(d, PCI_BAR0 + 2, 0xFF);
    pci_set_writable(d, PCI_BAR0 + 3, 0xFF);
    pci_register_io_bar(d, 0, VMSVGA_IO_SIZE);
    pci_bar_set_read8  (d, 0, io_read8);   pci_bar_set_write8 (d, 0, io_write8);
    pci_bar_set_read16 (d, 0, io_read16);  pci_bar_set_write16(d, 0, io_write16);
    pci_bar_set_read32 (d, 0, io_read32);  pci_bar_set_write32(d, 0, io_write32);
    /* BAR1: VRAM, 16 MB, memory · 32-bit · prefetchable */
    pci_cfg_write32(c, PCI_BAR1, 0x8);
    pci_set_writable(d, PCI_BAR1,     0x00);
    pci_set_writable(d, PCI_BAR1 + 1, 0x00);
    pci_set_writable(d, PCI_BAR1 + 2, (UINT8)(~((VMSVGA_VRAM_BYTES - 1u) >> 16) & 0xFF));
    pci_set_writable(d, PCI_BAR1 + 3, (UINT8)(~((VMSVGA_VRAM_BYTES - 1u) >> 24) & 0xFF));
    /* BAR2: the FIFO, memory · 32-bit · prefetchable */
    pci_cfg_write32(c, PCI_BAR2, 0x8);
    pci_set_writable(d, PCI_BAR2,     0x00);
    pci_set_writable(d, PCI_BAR2 + 1, (UINT8)(~((VMSVGA_FIFO_SIZE - 1u) >> 8) & 0xFF));
    pci_set_writable(d, PCI_BAR2 + 2, (UINT8)(~((VMSVGA_FIFO_SIZE - 1u) >> 16) & 0xFF));
    pci_set_writable(d, PCI_BAR2 + 3, 0xFF);

    g_next_write = d->write_cb;       d->write_cb = pci_write;
    g_next_loaded = d->on_config_loaded; d->on_config_loaded = pci_loaded;

    if (!g_fifo) g_fifo = (UINT32 *)(UINTN)pmm_alloc_pages(VMSVGA_FIFO_SIZE / 4096u);
    if (!g_fifo) serial_print("[vmsvga] ★no memory for the FIFO\n");
    memset(&g, 0, sizeof g);
    g.id = SVGA_ID_2; g.bpp = 32; g.width = 1024; g.height = 768;
    static BOOLEAN once;
    if (!once) {
        once = TRUE;
        snapshot_register(&k_snap);
        timer_register_bsp(tick, NULL, 10000);
    }
    serial_print("[vmsvga] VMware SVGA II (15AD:0405) — 2D: RECT_FILL · RECT_COPY · cursor · FIFO 256 KB · VRAM 16 MB\n");
}
