/*
 * src/guest/port/superio.c — Winbond W83877F Super I/O.
 *
 * Reference: 86Box sio/sio_w83877.c.  Variant modelled: `W83877F | W83877_3F0`,
 * the one m_at_socket7.c hangs on the p65up5 board.  Scope table:
 * docs/device/DESIGN-SERIAL-LPT.md §2.3.
 *
 * WHAT THIS CHIP IS FOR, in one line: the ports know how to decode at an
 * address, and this decides which one.
 */

#include "guest/port/superio.h"
#include "guest/port/com.h"
#include "guest/port/lpt.h"
#include "guest/ioport.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/snapshot.h"

/* Register-field accessors, named as in the datasheet (and as 86Box spells
 * them) so the two can be read side by side. */
#define HEFERE  ((g.regs[0x0C] >> 5) & 1)
#define HEFRAS  (g.regs[0x16] & 1)
#define PRTIQS  (g.regs[0x27] & 0x0F)

typedef struct {
    BOOLEAN present;
    UINT8   regs[256];

    /* Unlock state machine.  `unlocked` is 86Box's `locked`, renamed: there
     * the flag means "the configuration window is open", which reads backwards
     * every single time. */
    BOOLEAN unlocked;
    UINT8   tries;          /* consecutive key bytes seen so far */
    UINT8   cur_reg;
    UINT8   key;            /* the byte that opens the window */
    UINT8   key_times;      /* how many times in a row it must be written */
    BOOLEAN rw_locked;      /* CR09 bit 6: registers below 0x18 read as 0xFF */
    UINT16  base;           /* configuration window base (0x3F0 or 0x250) */

    /* Board-level wiring: the chip's IRQ/DMA selector values are indices into
     * a map the BOARD provides, not IRQ numbers.  Same table as 86Box's
     * w83877_init builds for every machine except FIC PA-2012. */
    UINT8   irq_map[16];
    UINT8   dma_map[4];
} superio_t;

static superio_t g;

static UINT8 superio_io_read(UINT16 port);
static void  superio_io_write(UINT16 port, UINT8 val);

/* ------------------------------------------------------------------ */
/* Address decoding                                                    */
/* ------------------------------------------------------------------ */

/* LPT decode width: 4 ports normally, 8 in EPP mode; the ECP flag rides in
 * bit 7 of the return the way 86Box's get_lpt_length does. */
static UINT8 lpt_length(void)
{
    UINT8 length = 4;
    if (g.regs[0x09] & 0x80) {
        if (g.regs[0x00] & 0x04) length = 8;        /* EPP */
        if (g.regs[0x00] & 0x08) length |= 0x80;    /* ECP */
    }
    return length;
}

/* Turn a base-address register into an I/O address.
 *
 * ★The registers hold the address shifted right by two, so every one of these
 * is a `<< 2` followed by an alignment mask that differs per function, and an
 * out-of-range value falls back to the legacy address rather than decoding
 * somewhere absurd.  Copied field-for-field from 86Box's make_port(); the
 * clamps are the part worth not re-deriving. */
static UINT16 make_port(UINT8 reg)
{
    UINT16 p = 0;
    UINT8  l;

    switch (reg) {
        case 0x20:                                  /* FDC */
            p = (UINT16)(((UINT16)(g.regs[reg] & 0xFC)) << 2) & 0x0FF0;
            if (p < 0x0100 || p > 0x03F0) p = 0x03F0;
            break;
        case 0x23:                                  /* LPT */
            l = lpt_length();
            p = (UINT16)(((UINT16)g.regs[reg]) << 2);
            p &= ((l & 0x0F) == 8) ? 0x03F8 : 0x03FC;
            if (p < 0x0100 || p > 0x03FF) p = LPT1_ADDR;
            break;
        case 0x24:                                  /* COM1 */
            p = (UINT16)(((UINT16)(g.regs[reg] & 0xFE)) << 2) & 0x0FF8;
            if (p < 0x0100 || p > 0x03F8) p = COM1_ADDR;
            break;
        case 0x25:                                  /* COM2 */
            p = (UINT16)(((UINT16)(g.regs[reg] & 0xFE)) << 2) & 0x0FF8;
            if (p < 0x0100 || p > 0x03F8) p = COM2_ADDR;
            break;
        default:
            break;
    }
    return p;
}

/* ------------------------------------------------------------------ */
/* Function handlers — push the chip's decisions into the ports         */
/* ------------------------------------------------------------------ */

static void serial_handler(int uart)
{
    com_port_t *p = com_port_get(uart);
    if (!p) return;

    const UINT8 enable_mask = uart ? 0x10 : 0x20;   /* CR04 */
    const UINT8 reg_id      = uart ? 0x25 : 0x24;
    const UINT8 irq_sel     = uart ? (UINT8)(g.regs[0x28] & 0x0F)
                                   : (UINT8)(g.regs[0x28] >> 4);

    com_port_remove(p);

    /* Two independent ways to turn a port off, and both are used: a power-down
     * bit in CR04, and an all-zero base register.  A guest that clears either
     * expects the address to stop answering. */
    if (!(g.regs[0x04] & enable_mask) && (g.regs[reg_id] & 0xC0))
        com_port_setup(p, make_port(reg_id), g.irq_map[irq_sel & 0x0F]);
    else
        debug_printf(DBG_CLS_PORT, "[SIO] com%d disabled cr04=%x cr%x=%x\n",
                     (INT64)(uart + 1), (INT64)g.regs[0x04],
                     (INT64)reg_id, (INT64)g.regs[reg_id]);
}

static void lpt_handler(void)
{
    lpt_port_t *p = lpt_port_get(0);
    if (!p) return;

    lpt_port_remove(p);

    /* ★The MODE has to be set before the address is claimed: it decides how
     * many addresses the port decodes (ECP adds a second window 0x400 above
     * the base).  Setting it after would register the SPP-width span and then
     * change the mode underneath it. */
    lpt_set_ext(p, TRUE);
    lpt_set_epp(p, (g.regs[0x09] & 0x80) && (g.regs[0x00] & 0x04));
    lpt_set_ecp(p, (g.regs[0x09] & 0x80) && (g.regs[0x00] & 0x08));

    /* CNFGB (ECP base+0x401) is OURS to answer, not the generic port's: its
     * bits 5:3 are this chip's ECP-IRQ selector and bits 2:0 read as 111.
     * Same expression as the reference (86Box sio_w83877.c:206), off the same
     * register we already keep — CR27 bits 7:5, reset 0x65 => CNFGB 0x1F. */
    lpt_set_cnfgb_readout(p, (UINT8)(((g.regs[0x27] & 0xE0) >> 2) | 0x07));

    /* ECP FIFO service threshold — CR05 bits 3:0, same as the reference
     * (86Box sio_w83877.c:198).  Resets to 0, which is why one byte in the
     * test FIFO is already "service needed". */
    lpt_set_fifo_threshold(p, (UINT8)(g.regs[0x05] & 0x0F));

    if (!(g.regs[0x04] & 0x80) && (g.regs[0x23] & 0xC0))
        lpt_port_setup(p, make_port(0x23), g.irq_map[PRTIQS]);
    else
        debug_printf(DBG_CLS_PORT, "[SIO] lpt disabled cr04=%x cr23=%x\n",
                     (INT64)g.regs[0x04], (INT64)g.regs[0x23]);
}

/* The FDC is the third function behind this chip, and we can only half-honour
 * it: our floppy controller is fixed at 0x3F2-0x3F7 / IRQ6 / DMA2 and has no
 * relocation API.
 *
 * ★So this REPORTS rather than pretends.  The board's power-on values put the
 * FDC exactly where ours already is, so silence is the normal case; if a guest
 * ever moves it, the log says the machine and the model have parted company
 * instead of the guest quietly talking to a controller that is not there.
 * Building a relocation path we cannot test would be worse — nothing in the
 * target era moves the FDC, so there is no way to exercise it. */
static void fdc_handler(void)
{
    BOOLEAN on   = !(g.regs[0x06] & 0x08) && (g.regs[0x20] & 0xC0);
    UINT16  addr = make_port(0x20);
    UINT8   irq  = g.irq_map[g.regs[0x29] >> 4];
    UINT8   dma  = g.dma_map[(g.regs[0x26] >> 4) & 0x03];

    if (on && addr == 0x03F0 && irq == 6 && dma == 2)
        return;                                     /* where our FDC already is */

    serial_printf("[SIO] ⚠ FDC programmed to %a addr=%x irq=%d dma=%d — our FDC "
                  "is fixed at 3F0/IRQ6/DMA2 and did not move\n",
                  on ? "enabled" : "DISABLED",
                  (UINT64)addr, (INT64)irq, (INT64)dma);
}

/* ------------------------------------------------------------------ */
/* Configuration window                                                 */
/* ------------------------------------------------------------------ */

/* How wide the configuration window is at `base` — the ONE ledger.
 *
 * At 0x250 the chip decodes index/data/EFIR-mirror = 3 ports.  At 0x3F0 it
 * decodes index/data only: the third address there is 0x3F2, the FDC's Digital
 * Output Register, which belongs to fdc.c and not to us.
 *
 * ★The width used to be spelled out at each site, and the snapshot loader's
 * copy said 3 for BOTH windows.  Every resume therefore cleared 0x3F2 and then
 * re-registered only two ports, so the FDC lost its DOR for the rest of the run
 * — motor, reset and the DMA gate all writing into nothing.  Found 2026-08-17
 * by the port-stream census on win95-postpart-cdboot-trio64: our axis answered
 * `unclaimed` to all four of the BIOS's DOR writes (F000:CDB6 / B0E1 / B0F3)
 * while the oracle's FDC took every one, and 0x3F4/0x3F5 in the same run were
 * fine — which is what named the single port instead of the whole controller.
 * Cold boots never showed it: remap() below cleared the right two. */
static UINT16 cfg_window_ports(UINT16 base)
{
    return (base == SUPERIO_CFG_INDEX) ? 2 : 3;
}

/* Claim or release the configuration window at `base`, always at its own
 * width.  Release takes a base rather than "wherever we are now" because both
 * callers must drop the window they are NOT moving to as well. */
static void cfg_window_claim(UINT16 base, BOOLEAN on)
{
    UINT16 count = cfg_window_ports(base);
    for (UINT16 i = 0; i < count; i++) {
        ioport_set_read8 ((UINT16)(base + i), on ? superio_io_read  : NULL);
        ioport_set_write8((UINT16)(base + i), on ? superio_io_write : NULL);
    }
}

/* Recompute where the configuration window lives and what opens it.
 *
 * ★The key is DERIVED, not a constant: 0x86 or 0x88 depending on HEFRAS, OR'd
 * with HEFERE.  With this board's power-on values that lands on 0x87 written
 * twice — which is exactly the sequence measured coming out of the period BIOS
 * on our axis and going nowhere (DESIGN-SERIAL-LPT §0).  Hardcoding 0x87 would
 * have worked today and broken the moment a guest touched CR0C or CR16. */
static void remap(void)
{
    UINT8 hefras = HEFRAS;

    cfg_window_claim(0x250, FALSE);
    cfg_window_claim(SUPERIO_CFG_INDEX, FALSE);

    g.base      = hefras ? SUPERIO_CFG_INDEX : 0x250;
    g.key_times = (UINT8)(hefras + 1);
    g.key       = (UINT8)((hefras ? 0x86 : 0x88) | HEFERE);

    cfg_window_claim(g.base, TRUE);

    debug_printf(DBG_CLS_PORT, "[SIO] remap base=%x key=%x times=%d\n",
                 (INT64)g.base, (INT64)g.key, (INT64)g.key_times);
}

/* Apply every register that has a downstream effect. */
static void apply_all(void)
{
    fdc_handler();
    lpt_handler();
    serial_handler(0);
    serial_handler(1);
}

static void reg_write(UINT8 reg, UINT8 val)
{
    UINT8 valxor = (UINT8)(val ^ g.regs[reg]);
    g.regs[reg] = val;

    switch (reg) {
        case 0x00: if (valxor & 0x0C) lpt_handler(); break;
        case 0x03:
            if (valxor & 0x02) serial_handler(0);
            if (valxor & 0x01) serial_handler(1);
            break;
        case 0x04:
            if (valxor & 0x10) serial_handler(1);
            if (valxor & 0x20) serial_handler(0);
            if (valxor & 0x80) lpt_handler();
            break;
        case 0x05: if (valxor & 0x0F) lpt_handler(); break;
        case 0x06: if (valxor & 0x08) fdc_handler(); break;
        case 0x09:
            if (valxor & 0x40) g.rw_locked = !!(val & 0x40);
            if (valxor & 0x80) lpt_handler();
            break;
        case 0x0C: if (valxor & 0x20) remap(); break;
        case 0x16:
            /* ★CR16 bit 1 is a master reload, not a flag: clearing it zeroes
             * every base/IRQ/DMA register, setting it restores the board's
             * power-on map.  A guest uses it to put the chip back to a known
             * state, so all four functions have to be re-applied after. */
            if (valxor & 0x02) {
                BOOLEAN on = !!(val & 0x02);
                g.regs[0x1E] = on ? 0x81 : 0x00;
                g.regs[0x20] = on ? 0xFC : 0x00;
                g.regs[0x21] = on ? 0x7C : 0x00;
                g.regs[0x22] = on ? 0xFD : 0x00;
                g.regs[0x23] = on ? 0xDE : 0x00;
                g.regs[0x24] = on ? 0xFE : 0x00;
                g.regs[0x25] = on ? 0xBE : 0x00;
                g.regs[0x26] = on ? 0x23 : 0x00;
                g.regs[0x27] = on ? 0x65 : 0x00;
                g.regs[0x28] = on ? 0x43 : 0x00;
                g.regs[0x29] = on ? 0x62 : 0x00;
                apply_all();
            }
            if (valxor & 0x01) remap();
            break;
        case 0x19:
            if (valxor & 0x02) serial_handler(0);
            if (valxor & 0x01) serial_handler(1);
            break;
        case 0x20: if (valxor) fdc_handler(); break;
        case 0x23: if (valxor) lpt_handler(); break;
        case 0x24: if (valxor & 0xFE) serial_handler(0); break;
        case 0x25: if (valxor & 0xFE) serial_handler(1); break;
        case 0x26:
            if (valxor & 0x0F) lpt_handler();
            if (valxor & 0xF0) fdc_handler();
            break;
        case 0x27: if (valxor & 0xEF) lpt_handler(); break;
        case 0x28:
            /* An all-zero nibble is not a legal selection, and the part
             * substitutes a default rather than leaving the UART unrouted. */
            if (valxor & 0x0F) {
                if ((g.regs[0x28] & 0x0F) == 0) g.regs[0x28] |= 0x03;
                serial_handler(1);
            }
            if (valxor & 0xF0) {
                if ((g.regs[0x28] & 0xF0) == 0) g.regs[0x28] |= 0x40;
                serial_handler(0);
            }
            break;
        case 0x29: if (valxor & 0xF0) fdc_handler(); break;
        default: break;
    }
}

static UINT8 superio_io_read(UINT16 port)
{
    UINT8 ret = 0xFF;

    if (!g.unlocked)
        return 0xFF;                        /* the window is shut */

    if (port == g.base) {
        ret = g.cur_reg;
    } else if (port == (UINT16)(g.base + 1)) {
        /* CR09 bit 6 hides the low registers from reads; 0x18 and up stay
         * visible so a guest can still identify the part. */
        if (g.cur_reg >= 0x18 || !g.rw_locked)
            ret = g.regs[g.cur_reg];
    }
    debug_printf(DBG_CLS_PORT, "[SIO] read port=%x reg=%x val=%x\n",
                 (INT64)port, (INT64)g.cur_reg, (INT64)ret);
    return ret;
}

static void superio_io_write(UINT16 port, UINT8 val)
{
    if (port == g.base) {
        /* ★The unlock is a REPEAT COUNT, not a two-byte sequence: this variant
         * wants the key byte twice in a row, and any other byte in between
         * resets the count.  Modelling it as "0x87 then 0x87" would also
         * accept "0x87, 0x12, 0x87". */
        if (val == g.key && !g.unlocked) {
            if (g.key_times == 2) {
                if (g.tries) { g.unlocked = TRUE; g.tries = 0; }
                else          g.tries++;
            } else {
                g.unlocked = TRUE;
                g.tries = 0;
            }
            if (g.unlocked)
                debug_printf(DBG_CLS_PORT, "[SIO] unlocked key=%x\n", (INT64)g.key);
        } else if (g.unlocked) {
            g.cur_reg = val;
            if (val == 0xAA) {              /* the documented way back out */
                g.unlocked = FALSE;
                debug_printf(DBG_CLS_PORT, "[SIO] locked\n");
            }
        } else {
            g.tries = 0;
        }
        return;
    }

    if (port == (UINT16)(g.base + 1)) {
        if (!g.unlocked || g.rw_locked)
            return;
        debug_printf(DBG_CLS_PORT, "[SIO] write reg=%x val=%x\n",
                     (INT64)g.cur_reg, (INT64)val);
        reg_write(g.cur_reg, val);
    }
}

/* ------------------------------------------------------------------ */

BOOLEAN superio_present(void) { return g.present; }

/* ------------------------------------------------------------------ */
/* Snapshot                                                             */
/*                                                                      */
/* The register file is the whole point: a period BIOS programs this    */
/* chip once during POST and never looks at it again, so a resume that  */
/* dropped it would put a machine back with ECP off and the ports at    */
/* their power-on addresses — with a guest that had been told otherwise */
/* half an hour earlier.  ★The saved-state hole is invisible from       */
/* inside: nothing re-reads these registers, so nothing self-heals      */
/* (feedback_a_stale_derived_cache_lies_longest_when_rarely_refreshed). */
/*                                                                      */
/* irq_map / dma_map are NOT saved — they are BOARD wiring, a constant  */
/* of the machine we build, and re-derived by init.  Copying them would */
/* let an old asset pin down a fact about the board.                    */
/*                                                                      */
/* The downstream port addresses are not re-applied here either: com.c  */
/* and lpt.c carry their own decode as state.  Both sides come from the */
/* same instant of the same machine, so they cannot disagree — and the  */
/* port modules have to carry it anyway for the machines that have no   */
/* super I/O at all (our product machine runs SeaBIOS and never         */
/* programs one).                                                       */
/* ------------------------------------------------------------------ */

#define SIO_SNAP_SIZE  (256 + 16)

static UINT32 sio_snap_size(void) { return SIO_SNAP_SIZE; }

/* Presence is the chassis fact — a save from a board with this chip must not
 * load into one without it. */
static UINT32 sio_snap_fingerprint(void) { return g.present ? 1u : 0u; }

static void sio_snap_save(void *buf)
{
    UINT8 *b = (UINT8 *)buf;
    for (UINTN i = 0; i < SIO_SNAP_SIZE; i++) b[i] = 0;
    for (UINTN i = 0; i < 256; i++) b[i] = g.regs[i];
    b[256] = g.present   ? 1 : 0;
    b[257] = g.unlocked  ? 1 : 0;
    b[258] = g.tries;
    b[259] = g.cur_reg;
    b[260] = g.key;
    b[261] = g.key_times;
    b[262] = g.rw_locked ? 1 : 0;
    b[263] = (UINT8)(g.base & 0xFF);
    b[264] = (UINT8)(g.base >> 8);
}

static EFI_STATUS sio_snap_load(const void *buf, UINT32 size)
{
    if (size != SIO_SNAP_SIZE) return EFI_COMPROMISED_DATA;
    const UINT8 *b = (const UINT8 *)buf;

    /* Drop the configuration window wherever it currently sits before moving
     * it: HEFRAS can differ between the two machines, and a stale claim at
     * 0x250 would answer for a chip that no longer decodes there.  ★Each window
     * at its OWN width — see cfg_window_ports(); clearing three at 0x3F0 took
     * the FDC's DOR with it. */
    cfg_window_claim(0x250, FALSE);
    cfg_window_claim(SUPERIO_CFG_INDEX, FALSE);

    for (UINTN i = 0; i < 256; i++) g.regs[i] = b[i];
    g.present   = b[256] ? TRUE : FALSE;
    g.unlocked  = b[257] ? TRUE : FALSE;
    g.tries     = b[258];
    g.cur_reg   = b[259];
    g.key       = b[260];
    g.key_times = b[261];
    g.rw_locked = b[262] ? TRUE : FALSE;
    g.base      = (UINT16)(b[263] | ((UINT16)b[264] << 8));

    if (g.present)
        cfg_window_claim(g.base, TRUE);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t sio_snap_ops = {
    .name        = "sio",
    .magic       = 0x204F4953U,      /* 'SIO ' */
    .version     = 1,
    .size        = sio_snap_size,
    .fingerprint = sio_snap_fingerprint,
    .save        = sio_snap_save,
    .load        = sio_snap_load,
};

void superio_w83877_init(void)
{
    for (UINTN i = 0; i < sizeof g; i++) ((UINT8 *)&g)[i] = 0;

    /* Board wiring: selector index -> actual IRQ / DMA channel.  0 means "not
     * routed" in both maps.  86Box builds the same table (w83877_init). */
    for (int i = 0; i < 16; i++) g.irq_map[i] = 0xFF;
    g.irq_map[1] = 5;  g.irq_map[2] = 2;  g.irq_map[3] = 3;  g.irq_map[4] = 4;
    g.irq_map[5] = 7;  g.irq_map[6] = 6;  g.irq_map[7] = 9;  g.irq_map[8] = 10;
    g.dma_map[0] = 4;  /* 4 = none */
    g.dma_map[1] = 1;  g.dma_map[2] = 2;  g.dma_map[3] = 3;

    /* Power-on register file for `W83877F | W83877_3F0` (reg_init = 0x0A05).
     * ★These are not decoration — they are what puts COM1 at 0x3F8, COM2 at
     * 0x2F8 and LPT1 at 0x378 before any firmware runs, which is why a machine
     * with this chip boots with ports even if the BIOS never configures it. */
    g.regs[0x03] = 0x30;
    g.regs[0x07] = 0xF5;
    g.regs[0x09] = 0x0A;                    /* (reg_init >> 8) — ECP/EPP off */
    g.regs[0x0A] = 0x1F;
    g.regs[0x0C] = 0x28;                    /* HEFERE = 1 */
    g.regs[0x0D] = 0xA3;
    g.regs[0x16] = 0x05 | 0x02;             /* (reg_init & 0xff) | 2 — HEFRAS=1 */
    g.regs[0x1E] = 0x81;
    g.regs[0x20] = 0xFC;                    /* FDC  0x3F0 */
    g.regs[0x21] = 0x7C;
    g.regs[0x22] = 0xFD;
    g.regs[0x23] = 0xDE;                    /* LPT  0x378 */
    g.regs[0x24] = 0xFE;                    /* COM1 0x3F8 */
    g.regs[0x25] = 0xBE;                    /* COM2 0x2F8 */
    g.regs[0x26] = 0x23;                    /* DMA: LPT 3, FDC 2 */
    g.regs[0x27] = 0x65;                    /* LPT IRQ selector 5 -> IRQ7 */
    g.regs[0x28] = 0x43;                    /* COM1 sel 4 -> IRQ4, COM2 sel 3 -> IRQ3 */
    g.regs[0x29] = 0x62;                    /* FDC  sel 6 -> IRQ6 */

    g.present   = TRUE;
    g.unlocked  = FALSE;
    g.rw_locked = FALSE;
    remap();
    apply_all();

    snapshot_register(&sio_snap_ops);

    serial_printf("[SIO] W83877F at %x/%x (key %x x%d) — COM1 %x/IRQ%d, "
                  "COM2 %x/IRQ%d, LPT1 %x/IRQ%d\n",
                  (UINT64)g.base, (UINT64)(g.base + 1),
                  (UINT64)g.key, (INT64)g.key_times,
                  (UINT64)make_port(0x24), (INT64)g.irq_map[g.regs[0x28] >> 4],
                  (UINT64)make_port(0x25), (INT64)g.irq_map[g.regs[0x28] & 0x0F],
                  (UINT64)make_port(0x23), (INT64)g.irq_map[PRTIQS]);
}
