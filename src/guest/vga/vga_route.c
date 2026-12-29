/*
 * vga_route.c — the two video cards on one bus (§dual-head).
 * See vga_card_shim.h for what goes through here and docs/device/DESIGN-DUAL-HEAD.md
 * §3.3 for why: the same legacy addresses decoded by two cards behave as in
 * 86Box (io.c inb/outb) — every card that decodes sees a write, a read returns
 * the AND of their answers.  Each card's handler already drops a cycle while its
 * own PCI COMMAND b0 is off (vga_regs.c vga_io_read/write, s3_accel.c), so the
 * router does not look at the decode bits itself.
 *
 * Not a card source: compiled once, no shim.
 */
#include <efi.h>
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "guest/vga/vga_card.h"
#include "tools/serial.h"

/* the cards' own decode bits — card 0 is the plain build, card 1 the c1_ copy */
BOOLEAN vga_pci_mem_on(void);
BOOLEAN c1_vga_pci_mem_on(void);

static BOOLEAN g_dual;
BOOLEAN vga_card_dual(void) { return g_dual; }
void    vga_card_set_dual(BOOLEAN on)
{
    g_dual = on;
    if (on) serial_print("[VGA] §dual-head: two video cards — legacy ports routed (write both · read AND)\n");
}

/* ---- ports ---------------------------------------------------------------- */

typedef struct {
    ioport_read8_fn   r8[VGA_MAX_CARDS];
    ioport_write8_fn  w8[VGA_MAX_CARDS];
    ioport_read16_fn  r16[VGA_MAX_CARDS];
    ioport_write16_fn w16[VGA_MAX_CARDS];
    ioport_read32_fn  r32[VGA_MAX_CARDS];
    ioport_write32_fn w32[VGA_MAX_CARDS];
} route_t;

#define ROUTE_MAX 1024
static route_t g_rt[ROUTE_MAX];
static UINT16  g_rt_n;
static UINT16  g_rt_of[65536];          /* port → 1 + index into g_rt; 0 = no route */

static route_t *rt_of(UINT16 port) { UINT16 i = g_rt_of[port]; return i ? &g_rt[i - 1] : NULL; }
static route_t *rt_get(UINT16 port)
{
    route_t *r = rt_of(port);
    if (r) return r;
    if (g_rt_n >= ROUTE_MAX) {
        serial_printf("[VGA] §dual-head: port route table full at %x — routing stops\n", (UINT64)port);
        return NULL;
    }
    g_rt_of[port] = (UINT16)(++g_rt_n);
    return &g_rt[g_rt_n - 1];
}

/* One card's view of a wide cycle when it registered only bytes: the bus splits
 * it (ioport.c §wide-decompose), so do the same per card. */
static UINT32 card_read_bytes(int c, UINT16 port, UINT32 n)
{
    UINT32 v = 0;
    for (UINT32 i = 0; i < n; i++) {
        route_t *q = rt_of((UINT16)(port + i));
        UINT8 b = (q && q->r8[c]) ? q->r8[c]((UINT16)(port + i)) : 0xFF;
        v |= (UINT32)b << (8u * i);
    }
    return v;
}
static BOOLEAN card_has_bytes(int c, UINT16 port, UINT32 n)
{
    for (UINT32 i = 0; i < n; i++) {
        route_t *q = rt_of((UINT16)(port + i));
        if (q && (q->r8[c] || q->w8[c])) return TRUE;
    }
    return FALSE;
}
static void card_write_bytes(int c, UINT16 port, UINT32 v, UINT32 n)
{
    for (UINT32 i = 0; i < n; i++) {
        route_t *q = rt_of((UINT16)(port + i));
        if (q && q->w8[c]) q->w8[c]((UINT16)(port + i), (UINT8)(v >> (8u * i)));
    }
}

static UINT8 rt_r8(UINT16 port)
{
    route_t *r = rt_of(port);
    UINT8 v = 0xFF;
    for (int c = 0; c < VGA_MAX_CARDS; c++) if (r->r8[c]) v &= r->r8[c](port);
    return v;
}
static void rt_w8(UINT16 port, UINT8 val)
{
    route_t *r = rt_of(port);
    for (int c = 0; c < VGA_MAX_CARDS; c++) if (r->w8[c]) r->w8[c](port, val);
}
static UINT16 rt_r16(UINT16 port)
{
    route_t *r = rt_of(port);
    UINT16 v = 0xFFFF;
    for (int c = 0; c < VGA_MAX_CARDS; c++) {
        if (r->r16[c])                     v &= r->r16[c](port);
        else if (card_has_bytes(c, port, 2)) v &= (UINT16)card_read_bytes(c, port, 2);
    }
    return v;
}
static void rt_w16(UINT16 port, UINT16 val)
{
    route_t *r = rt_of(port);
    for (int c = 0; c < VGA_MAX_CARDS; c++) {
        if (r->w16[c]) r->w16[c](port, val);
        else           card_write_bytes(c, port, val, 2);
    }
}
static UINT32 rt_r32(UINT16 port)
{
    route_t *r = rt_of(port);
    UINT32 v = 0xFFFFFFFFu;
    for (int c = 0; c < VGA_MAX_CARDS; c++) {
        if (r->r32[c])                     v &= r->r32[c](port);
        else if (card_has_bytes(c, port, 4)) v &= card_read_bytes(c, port, 4);
    }
    return v;
}
static void rt_w32(UINT16 port, UINT32 val)
{
    route_t *r = rt_of(port);
    for (int c = 0; c < VGA_MAX_CARDS; c++) {
        if (r->w32[c]) r->w32[c](port, val);
        else           card_write_bytes(c, port, val, 4);
    }
}

/* A port some other device registered before the first card did would be lost
 * under the router — say so (none is known; the check is the guard). */
static void rt_check_foreign(UINT16 port, BOOLEAN fresh)
{
    if (!fresh) return;
    if ((ioport_get_read8(port)  && ioport_get_read8(port)  != rt_r8) ||
        (ioport_get_write8(port) && ioport_get_write8(port) != rt_w8))
        serial_printf("[VGA] §dual-head: port %x already had a non-card handler — replaced by the card router\n",
                      (UINT64)port);
}

#define ROUTE_SET(W, T, fld, rfn, setter)                                          \
void vga_card_ioport_set_##W(int card, UINT16 port, T fn)                         \
{                                                                                 \
    if (!g_dual) { setter(port, fn); return; }                                    \
    BOOLEAN fresh = rt_of(port) == NULL;                                          \
    route_t *r = rt_get(port);                                                    \
    if (!r) return;                                                               \
    rt_check_foreign(port, fresh);                                                \
    r->fld[card] = fn;                                                            \
    setter(port, rfn);                                                            \
}
ROUTE_SET(read8,   ioport_read8_fn,   r8,  rt_r8,  ioport_set_read8)
ROUTE_SET(write8,  ioport_write8_fn,  w8,  rt_w8,  ioport_set_write8)
ROUTE_SET(read16,  ioport_read16_fn,  r16, rt_r16, ioport_set_read16)
ROUTE_SET(write16, ioport_write16_fn, w16, rt_w16, ioport_set_write16)
ROUTE_SET(read32,  ioport_read32_fn,  r32, rt_r32, ioport_set_read32)
ROUTE_SET(write32, ioport_write32_fn, w32, rt_w32, ioport_set_write32)

/* ---- MMIO ----------------------------------------------------------------- */

int vga_card_mmio_register(int card, UINT64 base, UINT64 size, UINT32 ibase, void *ctx,
                           mmio_read_fn read, mmio_write_fn write)
{
    int h = mmio_register(base, size, ibase, ctx, read, write);
    if (g_dual && h >= 0)
        mmio_set_decode(h, card ? c1_vga_pci_mem_on : vga_pci_mem_on, (UINT8)card);
    return h;
}

void vga_card_decode_changed(void)
{
    if (g_dual) mmio_decode_changed();
}
