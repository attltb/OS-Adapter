/*
 * sis471.c — SiS 85C407/85C471 (486 VLB core logic), the 486 Class board's chipset.
 * docs/device/DESIGN-486-CLASS.md §3.
 *
 * Reference: 86Box src/chipset/sis_85c4xx.c (`sis_85c471_device`: reg_base 0x50,
 * reg_last 0x76) — ported register by register; the differences are named where
 * they are.
 *
 * Programming model: an index/data pair at 22h/23h.  Write 22h = index; an access
 * to 23h reads or writes the register if the index is 50h-76h, and EITHER access
 * resets the index to 0 (so every data access needs its own index write).  E1h/E2h
 * are two scratch bytes.
 *
 * What the registers DO here:
 *   02h (+03h/08h)  shadow RAM over C0000-FFFFF in 32 KB steps — guest/chipset/shadow.c
 *   09h             DRAM bank configuration — stored; the bank address scramble 86Box
 *                   models during the BIOS's sizing (sis_85c471_read_ram) is NOT
 *                   modelled until a comparison shows the BIOS needs it (§3)
 *   22h bit 0       port 92h decodes (guest/a20.c)
 *   13h · 0Bh/14h/15h/18h  SMRAM and the soft-SMI port — stored only.  The part this
 *                   board ships with (486DX2, 86Box CPU_i486DX) has no SMM, so a
 *                   BIOS that arms them gets nothing on the real board either;
 *                   logged so a comparison sees it.
 *   01h · 10h       cache enable · ISA clock divider — timing only, stored.
 */
#include "guest/chipset/sis471.h"
#include "guest/chipset/shadow.h"
#include "tools/hyb_meter.h"
#include "guest/a20.h"
#include "guest/ioport.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "vm.h"

#define SIS_REG_BASE  0x50
#define SIS_REG_LAST  0x76
#define SIS_NREGS     (SIS_REG_LAST - SIS_REG_BASE + 1)

static UINT8 g_idx;                 /* 22h — current index */
static UINT8 g_regs[SIS_NREGS];     /* 50h..76h, by (index - 50h) */
static UINT8 g_scratch[2];          /* E1h/E2h */

#define R(n) g_regs[(n)]            /* by RELATIVE number, as 86Box writes them */

/* ---- shadow ------------------------------------------------------------- */

/* 86Box sis_85c4xx_recalcmapping: eight 32 KB regions from C0000.  Regions 6/7
 * (F0000/F8000) are always under the read/write bits; 0-5 only when their bit
 * of 02h is set.  02h bit 7 = reads from DRAM, bit 6 = writes PROTECTED. */
static void sis_recalc_shadow(void)
{
    /* Regions 6 and 7 (F0000 · F8000) always carry the same bits, so they are
     * set as the one 64 KB unit the shadow engine has there (its F region is a
     * single PAM-sized region — a 32 KB set would not cover it). */
    for (int i = 0; i < 7; i++) {
        UINT32 base = 0xC0000u + ((UINT32)i << 15);
        UINT8  attr = 0;
        if (i > 5 || (R(0x02) & (1u << i))) {
            if (R(0x02) & 0x80)    attr |= SHADOW_RD_DRAM;
            if (!(R(0x02) & 0x40)) attr |= SHADOW_WR_DRAM;
        }
        shadow_set_range(base, i == 6 ? 0x10000u : 0x8000u, attr);
    }
}

/* ---- DRAM bank code at reset (86Box ram_asus[], this board's table) ------ */

static const UINT8 g_ram_asus[64] = {
    0x00, 0x00, 0x01, 0x10, 0x10, 0x20, 0x03, 0x11, 0x11, 0x05, 0x05, 0x12, 0x12, 0x13, 0x13, 0x13,
    0x13, 0x21, 0x06, 0x14, 0x14, 0x15, 0x15, 0x15, 0x15, 0x1d, 0x1d, 0x1d, 0x1d, 0x1d, 0x1d, 0x1d,
    0x1d, 0x16, 0x16, 0x16, 0x16, 0x17, 0x17, 0x17, 0x17, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f };

static UINT8 g_bank_code;           /* the installed configuration (86Box ram_banks_val) */

/* ---- I/O ---------------------------------------------------------------- */

static BOOLEAN in_range(UINT8 idx) { return idx >= SIS_REG_BASE && idx <= SIS_REG_LAST; }

static void sis_write(UINT8 rel, UINT8 val)
{
    UINT8 old = R(rel);
    R(rel) = val;
    switch (rel) {
    case 0x02: case 0x03: case 0x08:
        if (old != val) {
            sis_recalc_shadow();
            serial_printf("[SIS471] shadow reg %x: %x -> %x\n", (UINT64)(rel + SIS_REG_BASE),
                          (UINT64)old, (UINT64)val);
        }
        break;
    case 0x09:
        hyb_post_begin(FALSE);            /* §post-jit — DRAM set-up: the board's BIOS is starting (again) */
        if ((val & 0x3F) != g_bank_code)
            serial_printf("[SIS471] DRAM bank config %x written (installed %x) — bank "
                          "scramble not modelled (DESIGN-486-CLASS §3)\n",
                          (UINT64)val, (UINT64)g_bank_code);
        break;
    case 0x13:
        if ((old ^ val) & 0xF0)
            serial_printf("[SIS471] SMRAM control %x (stored; no SMM on a 486DX2)\n", (UINT64)val);
        break;
    case 0x0B: case 0x14: case 0x15: case 0x18:
        if ((R(0x0B) & 0x80) && (R(0x18) & 0x02))
            serial_printf("[SIS471] soft-SMI port %x armed (stored; no SMM on a 486DX2)\n",
                          (UINT64)(R(0x14) | (R(0x15) << 8)));
        break;
    case 0x22:
        if ((old ^ val) & 0x01) port92_attach((val & 0x01) != 0);
        break;
    default:
        break;
    }
}

static void sis_out(UINT16 port, UINT8 val)
{
    switch (port) {
    case 0x22:
        g_idx = val;
        break;
    case 0x23:
        if (in_range(g_idx)) sis_write((UINT8)(g_idx - SIS_REG_BASE), val);
        g_idx = 0;
        break;
    case 0xE1: case 0xE2:
        g_scratch[port - 0xE1] = val;
        break;
    }
}

static UINT8 sis_in(UINT16 port)
{
    UINT8 ret = 0xFF;
    switch (port) {
    case 0x23:
        /* 86Box also does inb(0x70) on a read of index 1Ch — the CMOS index port
         * reads back 0xFF there, so nothing observable; not reproduced. */
        if (in_range(g_idx)) ret = R(g_idx - SIS_REG_BASE);
        g_idx = 0;
        break;
    case 0xE1: case 0xE2:
        ret = g_scratch[port - 0xE1];
        break;
    }
    return ret;
}

/* ---- reset -------------------------------------------------------------- */

static void sis_reset(void)
{
    for (UINTN i = 0; i < SIS_NREGS; i++) g_regs[i] = 0;
    /* 86Box: regs[0x08] = 0x80 when the CPU runs below 25 MHz — a DX2-66 does not. */
    UINT32 mb = (UINT32)(g_guest_ram_size >> 20);
    g_bank_code = (mb >= 64) ? 0x1F : g_ram_asus[mb];
    R(0x09) = 0x00;          /* 86Box computes 0x40 | code, keeps the code, then clears */
    R(0x11) = 0x09;
    R(0x12) = 0xFF;
    R(0x1F) = 0x20;          /* video access enabled */
    R(0x23) = 0xF0;
    R(0x26) = 0x01;
    g_scratch[0] = g_scratch[1] = 0xFF;
    g_idx = 0;
    port92_attach(FALSE);
    sis_recalc_shadow();
}

/* ---- snapshot ----------------------------------------------------------- */

typedef struct __attribute__((packed)) {
    UINT8 idx;
    UINT8 regs[SIS_NREGS];
    UINT8 scratch[2];
    UINT8 port92;
} sis471_snap_t;

static UINT32 sis_snap_size(void) { return (UINT32)sizeof(sis471_snap_t); }

static void sis_snap_save(void *buf)
{
    sis471_snap_t *s = (sis471_snap_t *)buf;
    s->idx = g_idx;
    for (UINTN i = 0; i < SIS_NREGS; i++) s->regs[i] = g_regs[i];
    s->scratch[0] = g_scratch[0];
    s->scratch[1] = g_scratch[1];
    s->port92 = port92_latch();
}

static EFI_STATUS sis_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(sis471_snap_t)) return EFI_COMPROMISED_DATA;
    const sis471_snap_t *s = (const sis471_snap_t *)buf;
    g_idx = s->idx;
    for (UINTN i = 0; i < SIS_NREGS; i++) g_regs[i] = s->regs[i];
    g_scratch[0] = s->scratch[0];
    g_scratch[1] = s->scratch[1];
    port92_attach((R(0x22) & 0x01) != 0);
    port92_restore(s->port92);
    /* The shadow window's own state is restored by shadow.c (its TLV). */
    return EFI_SUCCESS;
}

static snapshot_device_ops_t sis_snap_ops = {
    .name        = "sis471",
    .magic       = 0x31375453U,    /* 'ST71' */
    .version     = 1,
    .size        = sis_snap_size,
    .fingerprint = NULL,
    .save        = sis_snap_save,
    .load        = sis_snap_load,
};

void sis471_init(void)
{
    ioport_set_read8 (0x22, sis_in);  ioport_set_write8(0x22, sis_out);
    ioport_set_read8 (0x23, sis_in);  ioport_set_write8(0x23, sis_out);
    ioport_set_read8 (0xE1, sis_in);  ioport_set_write8(0xE1, sis_out);
    ioport_set_read8 (0xE2, sis_in);  ioport_set_write8(0xE2, sis_out);
    sis_reset();
    snapshot_register(&sis_snap_ops);
    serial_printf("[SIS471] SiS 85C471 up — %d MB, bank code %x\n",
                  (INT64)(g_guest_ram_size >> 20), (UINT64)g_bank_code);
}
