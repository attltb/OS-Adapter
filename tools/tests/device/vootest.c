/*
 * tools/tests/device/vootest.c
 *
 * 3dfx Voodoo through its MMIO window (docs/device/DESIGN-DEVICE-OPTIONS.md §1.2.1).  Real-mode .COM
 * with a 4 GB FS (big real mode), so it needs a boot without a V86 memory manager.
 *
 * Printed and diffed between the axes: PCI identity · BAR · status · a CRC of the frame buffer
 * after each drawing step, read back through the LFB:
 *   fill        fastfill to one colour
 *   flat        Gouraud triangle with zero gradients
 *   gouraud     red ramp across x
 *   zbuf        two overlapping triangles with depth test
 *   lfbw        16-bit LFB writes then read back
 *   tex         texture uploaded through the texture window, point sampled
 *   swap        swapbufferCMD: the counter runs and the drawn buffer becomes the visible one
 *
 * The last picture stays on the monitor with pass-through on, for a screenshot.
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[VOO] "

extern unsigned int smsw_(void);
#pragma aux smsw_ = 0x0F 0x01 0xE0 value [ax] modify exact [ax];

extern void bigreal(void *gdtr);
#pragma aux bigreal =                   \
    0xFA                                \
    0x0F 0x01 0x14                      \
    0x0F 0x20 0xC0                      \
    0x0C 0x01                           \
    0x0F 0x22 0xC0                      \
    0xEB 0x00                           \
    0xB8 0x08 0x00                      \
    0x8E 0xE0                           \
    0x24 0xFE                           \
    0x0F 0x22 0xC0                      \
    0xEB 0x00                           \
    0x31 0xC0                           \
    0x8E 0xE0                           \
    0xFB                                \
    parm [si] modify [ax];

extern unsigned long peek32(unsigned long a);
#pragma aux peek32 =                    \
    0x52 0x50 0x66 0x5F                 \
    0x64 0x67 0x66 0x8B 0x07            \
    0x66 0x50 0x58 0x5A                 \
    parm [dx ax] value [dx ax] modify [di];

extern void poke32(unsigned long a, unsigned long v);
#pragma aux poke32 =                    \
    0x52 0x50 0x66 0x5F                 \
    0x51 0x53 0x66 0x5B                 \
    0x64 0x67 0x66 0x89 0x1F            \
    parm [dx ax] [cx bx] modify [di bx];

extern unsigned int peek16(unsigned long a);
#pragma aux peek16 =                    \
    0x52 0x50 0x66 0x5F                 \
    0x64 0x67 0x8B 0x07                 \
    parm [dx ax] value [ax] modify [di];

extern void poke16(unsigned long a, unsigned int v);
#pragma aux poke16 =                    \
    0x52 0x50 0x66 0x5F                 \
    0x64 0x67 0x89 0x1F                 \
    parm [dx ax] [bx] modify [di];

extern void outl_(unsigned int port, unsigned long v);
#pragma aux outl_ = 0x51 0x53 0x66 0x58 0x66 0xEF parm [dx] [cx bx] modify [ax];
extern unsigned long inl_(unsigned int port);
#pragma aux inl_ = 0x66 0xED 0x66 0x50 0x58 0x5A parm [dx] value [dx ax];

static void kv(const char *k, unsigned long v)
{
    log_str(TAG); log_str(k); log_str("="); log_hex32(v); log_nl();
}

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) { } }

static unsigned long g_bar;
static unsigned int  g_cfg;       /* bus/dev/fn */
#define R(off) (g_bar + (unsigned long)(off))

static unsigned long pci_rd(unsigned int off) { outl_(0xCF8, 0x80000000UL | ((unsigned long)g_cfg << 8) | (off & 0xFC)); return inl_(0xCFC); }
static void pci_wr(unsigned int off, unsigned long v) { outl_(0xCF8, 0x80000000UL | ((unsigned long)g_cfg << 8) | (off & 0xFC)); outl_(0xCFC, v); }

#define W(off, v) poke32(R(off), (unsigned long)(v))

static void idle(void)
{
    unsigned long t0 = ticks();
    W(0x120, 0);                       /* nopCMD */
    while ((peek32(R(0x000)) & 0x280) && ticks() - t0 < 36) { }
}

static unsigned long g_crc;
static void crc_w(unsigned int w)
{
    unsigned int i;
    g_crc ^= w;
    for (i = 0; i < 16; i++)
        g_crc = (g_crc >> 1) ^ ((g_crc & 1) ? 0xEDB88320UL : 0);
}

#define LFB   0x400000UL
#define TEX   0x800000UL
#define WID 64
#define HEI 48

/* the back buffer's top-left 64×48, 16 bits a pixel, through the LFB */
static void crc_shot(const char *k, unsigned long read_mode)
{
    unsigned int x, y;
    idle();
    W(0x114, read_mode);               /* lfbMode: 565 · read buffer */
    idle();
    g_crc = 0xFFFFFFFFUL;
    for (y = 0; y < HEI; y++)
        for (x = 0; x < WID; x++)
            crc_w(peek16(R(LFB + ((unsigned long)y << 11) + ((unsigned long)x << 1))));
    kv(k, g_crc);
    log_str(TAG); log_str("  px0="); log_hex16(peek16(R(LFB))); log_str(" mid="); log_hex16(peek16(R(LFB + (24UL << 11) + (32UL << 1)))); log_nl();
}

#define LFB_BACK 0x40UL
#define FZ_RGB_DRAW_BACK (0x200UL | 0x4000UL)

/* A triangle: 12.4 vertices, 12.12 colours; gradients as set. */
static void tri(int ax, int ay, int bx, int by, int cx, int cy, unsigned long sign)
{
    W(0x008, (long)ax * 16); W(0x00C, (long)ay * 16);
    W(0x010, (long)bx * 16); W(0x014, (long)by * 16);
    W(0x018, (long)cx * 16); W(0x01C, (long)cy * 16);
    W(0x080, sign);
}

static void color(unsigned int r, unsigned int g, unsigned int b)
{
    W(0x020, (unsigned long)r << 12); W(0x024, (unsigned long)g << 12); W(0x028, (unsigned long)b << 12);
    W(0x030, 0xFFUL << 12);
    W(0x040, 0); W(0x044, 0); W(0x048, 0); W(0x050, 0);
    W(0x060, 0); W(0x064, 0); W(0x068, 0); W(0x070, 0);
    W(0x04C, 0); W(0x06C, 0); W(0x02C, 0);
}

int main(void)
{
    static struct { unsigned int lim; unsigned long base; } gdtr;
    static unsigned char gdt[16] = { 0,0,0,0,0,0,0,0, 0xFF,0xFF,0,0,0,0x92,0xCF,0 };
    unsigned int d, i, x, y;
    unsigned long id = 0;

    log_str(TAG); log_str("begin\n");
    if (smsw_() & 1) { log_str(TAG); log_str("V86: no big real mode\n"); return 1; }
    gdtr.lim = 15;
    gdtr.base = ((unsigned long)FP_SEG((void __far *)gdt) << 4) + FP_OFF((void __far *)gdt);
    bigreal(&gdtr);

    for (d = 0; d < 32; d++) {
        g_cfg = d << 3;
        id = pci_rd(0);
        if ((id & 0xFFFF) == 0x121A) break;
    }
    if (d == 32) { log_str(TAG); log_str("no card\n"); return 1; }
    kv("id", id);
    kv("class", pci_rd(8));
    g_bar = pci_rd(0x10) & 0xFF000000UL;
    log_str(TAG); log_str("bar_nonzero="); log_hex16(g_bar != 0); log_nl();
    pci_wr(0x04, pci_rd(0x04) | 2);
    /* a BAR at a size-aligned place */
    kv("cmd", pci_rd(0x04) & 0xFFFF);
    pci_wr(0x40, 0x00000001UL);        /* initEnable: fbiInit writes */

    W(0x210, 0x00000002UL);            /* fbiInit0: graphics reset */
    wait_ticks(1);
    W(0x210, 0x00000001UL);            /* pass-through on, out of reset */
    W(0x21C, 0x00000040UL);
    /* a 640x480 video timing */
    W(0x220, (96UL << 16) | 704UL | 0);          /* hSync */
    W(0x224, (2UL << 16) | 523UL);               /* vSync */
    W(0x208, (33UL << 16) | 48UL);               /* backPorch */
    W(0x20C, (480UL << 16) | 640UL);             /* videoDimensions */
    W(0x214, (10UL << 4) | 0x00000100UL);        /* fbiInit1: 640/64 tiles */
    W(0x218, 0x00000040UL);
    W(0x200, 0);
    idle();

    /* a linear gamma: without one every pixel scans out black */
    for (i = 0; i < 33; i++) {
        unsigned long v = (i >= 32) ? 255UL : (unsigned long)i * 8UL;
        W(0x228, ((unsigned long)i << 24) | (v << 16) | (v << 8) | v);
    }

    kv("status_idle", peek32(R(0x000)) & 0x3C0UL);

    W(0x118, 640UL);                   /* clipLeftRight */
    W(0x11C, 480UL);                   /* clipLowYHighY */
    W(0x110, FZ_RGB_DRAW_BACK);
    W(0x104, 0);                       /* fbzColorPath: iterated RGB */
    W(0x10C, 0); W(0x108, 0);

    /* fill */
    W(0x148, 0x00102030UL);            /* color1 */
    W(0x124, 0);                       /* fastfillCMD */
    crc_shot("fill", LFB_BACK);

    /* flat */
    color(255, 128, 0);
    tri(4, 4, 60, 4, 32, 44, 0);
    crc_shot("flat", LFB_BACK);

    /* gouraud: red 0→255 over 64 px */
    color(0, 64, 200);
    W(0x040, 4UL << 12);
    tri(0, 0, 63, 0, 0, 47, 0);
    crc_shot("gouraud", LFB_BACK);

    /* depth: far then near, overlapping */
    W(0x124, 0);
    idle();
    W(0x110, FZ_RGB_DRAW_BACK | 0x10UL | (1UL << 5) | 0x400UL | 0x20000UL * 0);
    color(0, 255, 0);
    W(0x02C, 0x8000UL << 12);
    tri(0, 0, 40, 0, 0, 40, 0);
    color(255, 0, 255);
    W(0x02C, 0x4000UL << 12);
    tri(20, 8, 60, 8, 20, 47, 0);
    crc_shot("zbuf", LFB_BACK);
    W(0x110, FZ_RGB_DRAW_BACK);

    /* LFB writes: 565 to the back buffer */
    W(0x114, 0x10UL | 0x40UL);         /* write back · read back · 565 */
    idle();
    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++)
            poke16(R(LFB + ((unsigned long)y << 11) + ((unsigned long)x << 1)), (unsigned int)((y << 11) | (x << 1)));
    crc_shot("lfbw", LFB_BACK | 0x10UL);

    /* texture: 16×16 RGB565 checker, point sampled, replace */
    W(0x300, (10UL << 8) | 0x0UL);     /* textureMode: 565 */
    W(0x304, 0x00000000UL);            /* tLOD */
    W(0x30C, 0);                       /* texBaseAddr */
    for (y = 0; y < 16; y++)
        for (x = 0; x < 8; x++) {
            unsigned long a = ((x & 1) ^ (y >> 2 & 1)) ? 0xF800F800UL : 0x001F001FUL;
            poke32(R(TEX + ((unsigned long)y << 9) + ((unsigned long)x << 2)), a);
        }
    idle();
    W(0x104, 0x08000000UL | 1UL);      /* fbzColorPath: texture enable · RGB from texture */
    color(255, 255, 255);
    W(0x034, 0); W(0x038, 0); W(0x03C, 1UL << 30);
    W(0x054, 0x20000UL * 8); W(0x058, 0); W(0x05C, 0);
    W(0x074, 0); W(0x078, 0x20000UL * 8); W(0x07C, 0);
    tri(0, 0, 63, 0, 0, 47, 0);
    crc_shot("tex", LFB_BACK);
    W(0x104, 0);

    /* swap */
    kv("swaps_before", (peek32(R(0x000)) >> 28) & 7);
    W(0x128, 1);                       /* swapbufferCMD, on vretrace */
    wait_ticks(4);
    idle();
    kv("swaps_after", (peek32(R(0x000)) >> 28) & 7);
    crc_shot("front", 0x00UL);

    /* a picture for the monitor */
    W(0x148, 0x00203040UL);
    W(0x124, 0);
    color(255, 128, 0);
    tri(100, 60, 540, 60, 320, 420, 0);
    idle();
    W(0x128, 1);
    wait_ticks(9);
    kv("hv_moves", (peek32(R(0x204)) & 0x1FFF) != 0xFFFFFFFFUL);
    log_str(TAG); log_str("end\n");
    wait_ticks(18 * 8);
    return 0;
}
