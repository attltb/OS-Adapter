/*
 * guest_view.c — see guest_view.h.  Not a card source (compiled once).
 */
#include "render/guest_view.h"
#include "render/render_ctx.h"
#include "guest/vga/vga_device.h"
#include "guest/vga/vga_card1.h"

/* card 1 — the c1_ copy (vmm.mk vga1.o) */
surface_t c1_guest_present_current(void);
void      c1_guest_present_release(void);
UINT32    c1_guest_present_seq(void);
BOOLEAN   c1_vga_mode_settling(void);
BOOLEAN   c1_vga_render_try_lock(void);
void      c1_vga_render_unlock(void);

static volatile UINT32 g_view;            /* written by the hotkey, read by the presenter */
static UINT32          g_held;            /* the card the presenter's current() borrowed from */

UINT32 guest_view_card(void) { return __atomic_load_n(&g_view, __ATOMIC_ACQUIRE); }

static volatile BOOLEAN g_head2;
void    guest_view_set_head2(BOOLEAN on)
{
    if (on) __atomic_store_n(&g_view, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_head2, on, __ATOMIC_RELEASE);
}
BOOLEAN guest_view_head2(void) { return __atomic_load_n(&g_head2, __ATOMIC_ACQUIRE); }

BOOLEAN guest_view_set(UINT32 card)
{
    if (card > 1 || (card == 1 && (!vga_card_dual() || guest_view_head2()))) return FALSE;
    __atomic_store_n(&g_view, card, __ATOMIC_RELEASE);
    return TRUE;
}

surface_t gv_present_current(void)
{
    g_held = guest_view_card();
    return g_held ? c1_guest_present_current() : guest_present_current();
}
void    gv_present_release(void)  { if (g_held) c1_guest_present_release(); else guest_present_release(); }
UINT32  gv_present_seq(void)      { return guest_view_card() ? c1_guest_present_seq()   : guest_present_seq(); }
BOOLEAN gv_mode_settling(void)    { return g_held ? c1_vga_mode_settling()   : vga_mode_settling(); }
BOOLEAN gv_render_try_lock(void)  { return g_held ? c1_vga_render_try_lock() : vga_render_try_lock(); }
void    gv_render_unlock(void)    { if (g_held) c1_vga_render_unlock(); else vga_render_unlock(); }
