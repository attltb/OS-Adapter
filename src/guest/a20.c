/* A20 gate — see a20.h for the model and docs/cpu/DESIGN-A20.md for the design. */

#include "guest/a20.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "guest/ioport.h"
#include "vm.h"               /* vm_request_reset — port 92h bit 0 */

/* Declared here rather than by including jit_internal.h: that header is the
 * JIT's private decode/TLB vocabulary and has no business in a device
 * module.  The dependency itself is real and unavoidable — the TLB caches
 * translations that were produced under the previous mask, so opening or
 * closing the gate must invalidate them.  86Box does exactly this
 * (mem_a20_recalc → flushmmucache). */
void tlb_flush_all(void);

UINT32 g_a20_mask = A20_MASK_CLOSED;   /* power-on: gate closed (see a20.h) */

static BOOLEAN src_kbc;      /* KBC output port bit 1 */
static BOOLEAN src_port92;   /* port 0x92 bit 1       */

static void a20_recalc(void)
{
    UINT32 want = (src_kbc || src_port92) ? A20_MASK_OPEN : A20_MASK_CLOSED;
    if (want == g_a20_mask) return;
    g_a20_mask = want;
    tlb_flush_all();
    debug_printf(DBG_CLS_GENERIC, "a20 open=%d (kbc=%d port92=%d)\n",
                 (UINT64)(want == A20_MASK_OPEN), (UINT64)src_kbc, (UINT64)src_port92);
}

void a20_set_kbc(BOOLEAN on)    { src_kbc    = on ? TRUE : FALSE; a20_recalc(); }
void a20_set_port92(BOOLEAN on) { src_port92 = on ? TRUE : FALSE; a20_recalc(); }

BOOLEAN a20_kbc_bit(void)    { return src_kbc; }
BOOLEAN a20_port92_bit(void) { return src_port92; }

void a20_reset(void)
{
    src_kbc = src_port92 = FALSE;
    g_a20_mask = A20_MASK_OPEN;   /* force a20_recalc to see a change and flush */
    a20_recalc();
}

/* ================================================================== */
/*
 * System Control Port A (port 0x92) — bit 0 = CPU_RST, bit 1 = A20.
 * Bochs iodev/devices.cc:475-484 and QEMU hw/i386/port92.c:28-40.
 * We honor QEMU's rising-edge semantics on bit 0 (transition 0→1
 * triggers reset) which is the datasheet behavior; a sustained
 * high doesn't keep asserting RESET#.  Bit 1 is the "fast A20" source — one
 * of the two inputs to the shared gate (guest/a20.h); it really does mask
 * address bit 20 now, where it used to be readback-only.
 *
 * Bit 1 reads back from the gate's OWN source bit rather than from the byte
 * last written here, which is what 86Box does (port_92.c returns
 * (reg & ~3) | (mem_a20_alt & 2) | ...): the two are the same value in
 * practice, but the source is the authority.
 */
static UINT8 port92_state = 0x00;  /* power-on: A20 closed (see guest/a20.h) */

static UINT8 port92_read(UINT16 port)
{
    (void)port;
    return (UINT8)((port92_state & ~0x02u) | (a20_port92_bit() ? 0x02u : 0x00u));
}

static void port92_write(UINT16 port, UINT8 val)
{
    (void)port;
    UINT8 old = port92_state;
    port92_state = val;
    a20_set_port92((val & 0x02) != 0);
    /* Rising edge on bit 0 → fast CPU reset (soft). */
    if ((val & 0x01) && !(old & 0x01)) {
        serial_printf("[RESET SRC] 0x92 ← %x (A20=%s, RST edge)\n",
                      (UINT64)val, (val & 0x02) ? "on" : "off");
        vm_request_reset(VM_RESET_SOFT);
    }
}

UINT8 port92_latch(void) { return port92_state; }

void port92_restore(UINT8 v)
{
    port92_state = v;
    a20_set_port92((v & 0x02) != 0);
}

/* Who decodes 0x92 is the chipset's business: PIIX3 always; the SiS 471 only
 * while its reg 22h bit 0 is set (86Box port_92_add/remove).  Off = open bus,
 * and the gate source drops with it (86Box port_92_remove leaves mem_a20_alt,
 * but nothing can reach it again until re-added — we keep the latch). */
void port92_attach(BOOLEAN on)
{
    ioport_set_read8 (0x92, on ? port92_read  : NULL);
    ioport_set_write8(0x92, on ? port92_write : NULL);
}
