/*
 * msix.c — PCI MSI-X (msix.h).  Moved out of virtio_pci.c (V0c) when IVSHMEM (§v4) became its second user.
 */
#include "guest/pci/msix.h"
#include "guest/mmio.h"
#include "guest/irq/apic_bus.h"
#include "guest/irq/lapic.h"
#include "tools/serial.h"
#include <string.h>

static BOOLEAN fmask(const msix_t *m) { return (m->pci->config[m->cap + 3] & 0x40) != 0; }

BOOLEAN msix_enabled(const msix_t *m) { return m->cap && (m->pci->config[m->cap + 3] & 0x80); }

static void fire(msix_t *m, UINT16 v)
{
    UINT64 addr = m->tab[v][0] | ((UINT64)m->tab[v][1] << 32);
    UINT32 data = m->tab[v][2];
    if ((addr & 0xFFFFFFFFFFF00000ull) != 0xFEE00000ull) {
        static BOOLEAN said;
        if (!said) { said = TRUE; serial_printf("[msix] %a: ★vector %u address %lx is not the APIC window — dropped\n",
                                                m->name, (UINT64)v, addr); }
        return;
    }
    apic_bus_deliver((UINT8)(addr >> 12), (addr >> 2) & 1, (UINT8)((data >> 8) & 7), (UINT8)data, FALSE, FALSE);   /* MSI = edge */
}

BOOLEAN msix_notify(msix_t *m, UINT16 v)
{
    if (!msix_enabled(m) || v >= m->nvec) return FALSE;
    if (fmask(m) || (m->tab[v][3] & 1)) { m->pba |= 1ull << v; return TRUE; }   /* masked → pending */
    fire(m, v);
    return TRUE;
}

static void flush(msix_t *m)
{
    if (!msix_enabled(m) || fmask(m)) return;
    for (UINT16 v = 0; v < m->nvec; v++)
        if ((m->pba >> v) & 1 && !(m->tab[v][3] & 1)) { m->pba &= ~(1ull << v); fire(m, v); }
}

static UINT32 JIT_ABI win_read(void *ctx, UINT32 addr, UINT32 size)
{
    msix_t *m = (msix_t *)ctx;
    UINT64 r = 0;
    if (m->lk) pthread_mutex_lock(m->lk);
    if (addr < (UINT32)m->nvec * 16u) r = m->tab[addr / 16][(addr % 16) / 4] >> (8 * (addr & 3));
    else if (addr >= MSIX_PBA_OFF && addr < MSIX_PBA_OFF + 8) r = m->pba >> (8 * (addr - MSIX_PBA_OFF));
    if (m->lk) pthread_mutex_unlock(m->lk);
    return size == 4 ? (UINT32)r : (UINT32)(r & ((1u << (8 * size)) - 1));
}
static void JIT_ABI win_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    msix_t *m = (msix_t *)ctx;
    if (addr >= (UINT32)m->nvec * 16u || size != 4 || (addr & 3)) return;     /* table only · dword (PCI 3.0 §6.8.2.9) */
    UINT32 v = addr / 16, w = (addr % 16) / 4;
    if (w == 3) val &= 1;                                                       /* vector control: mask bit only */
    if (m->lk) pthread_mutex_lock(m->lk);
    m->tab[v][w] = val;
    if (w == 3 && !val) flush(m);                                               /* unmasked: a pending message goes now */
    if (m->lk) pthread_mutex_unlock(m->lk);
}

static void bar_changed(msix_t *m)
{
    const UINT8 *c = m->pci->config;
    UINT32 base = pci_cfg_read32(c, (UINT8)(PCI_BAR0 + 4 * m->bar)) & ~0xFu;
    BOOLEAN on = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && base && m->pci->present;
    if (on && m->mmio >= 0 && base == m->base) return;
    if (m->mmio >= 0) { mmio_unregister(m->mmio); m->mmio = -1; }
    if (!on) return;
    m->mmio = mmio_register(base, MSIX_BAR_SIZE, 0, m, win_read, win_write);
    m->base = base;
}

void msix_cfg_write(msix_t *m, UINT8 reg)
{
    if (!m->cap) return;
    UINT8 xb = (UINT8)(PCI_BAR0 + 4 * m->bar);
    if (reg == PCI_COMMAND || (reg >= xb && reg < xb + 4)) bar_changed(m);
    if (reg == m->cap + 3) flush(m);                                            /* Enable / Function Mask */
}
void msix_cfg_loaded(msix_t *m) { if (m->cap) bar_changed(m); }

BOOLEAN msix_init(msix_t *m, pci_device_t *pci, const char *name, UINT8 at, UINT8 prev, UINT8 bar, UINT16 nvec)
{
    memset(m, 0, sizeof *m);
    m->pci = pci; m->name = name; m->bar = bar; m->mmio = -1;
    if (!lapic_present() || !nvec || nvec > MSIX_VEC_MAX) return FALSE;
    UINT8 *c = pci->config;
    m->nvec = nvec; m->cap = at;
    if (prev) c[prev + 1] = at; else c[0x34] = at;
    c[at] = 0x11; c[at + 1] = 0;
    pci_cfg_write16(c, (UINT8)(at + 2), (UINT16)(nvec - 1));            /* table size − 1 · enable / mask clear */
    pci_set_writable(pci, (UINT8)(at + 3), 0xC0);
    pci_cfg_write32(c, (UINT8)(at + 4), 0x000 | bar);                    /* table at +0 */
    pci_cfg_write32(c, (UINT8)(at + 8), MSIX_PBA_OFF | bar);             /* PBA at +800h */
    pci_cfg_write16(c, PCI_STATUS, (UINT16)(pci_cfg_read16(c, PCI_STATUS) | 0x0010));   /* capabilities list */
    for (UINT16 v = 0; v < nvec; v++) m->tab[v][3] = 1;                 /* entries start masked */
    UINT8 xb = (UINT8)(PCI_BAR0 + 4 * bar);
    c[xb] = 0x00;                                                        /* 32-bit memory 4 KB */
    pci_set_writable(pci, xb,     0x00);
    pci_set_writable(pci, (UINT8)(xb + 1), 0xF0);
    pci_set_writable(pci, (UINT8)(xb + 2), 0xFF);
    pci_set_writable(pci, (UINT8)(xb + 3), 0xFF);
    return TRUE;
}
