/*
 * ivshmem.c — §v4 IVSHMEM (ivshmem.h · QEMU hw/misc/ivshmem-pci.c · docs/specs/ivshmem-spec.rst).
 *
 * PCI 1af4:1110 rev 1 · class 0500h (RAM) · subsystem 1af4:1100 · no INTx (rev 1: a doorbell device always has MSI-X).
 *   BAR0  256 B registers — IntrMask · IntrStatus (read clears) · IVPosition (plain 0 · doorbell = our peer ID) ·
 *         Doorbell (write: bits 31–16 peer, bits 7–0 vector — QEMU masks the vector to 8 bits)
 *   BAR1  MSI-X table + PBA (doorbell only · guest/pci/msix.c)
 *   BAR2  the shared memory — prefetchable, sized to the object (a power of two) — 64-bit as QEMU on a long-mode part,
 *         ★32-bit on today's 32-bit classes (§bar32 · DESIGN-PARAVIRT-DEVICES §8.7.3 의 3) — mapped straight into the
 *         guest: a KVM memslot (VM_REGION_IVSHMEM) and the JIT's high map (guest_himap) on the same host pages.
 *
 * Interrupts in: the host thread (host/shmem.c) sees one of our eventfds, sets its bit and makes a BSP timer
 * urgent; the timer sends the MSI-X vectors (QEMU ivshmem_vector_notify: MSI-X off → dropped).
 * Snapshot: registers + MSI-X.  The shared memory is the host's object (like a disk) — not in the snapshot; a
 * doorbell connection is the live one (its peer ID may differ from the saved run's).
 *
 * §ivsh-share (DESIGN-PARAVIRT-DEVICES §8.7.3 의 1 · 사용자 12-03) — IVSHMEM is a shared resource of the chipset, like DMA:
 * each consumer gets its own device (its own share).  The user's Host Connection is one (ivshmem_init · [ports]
 * ivshmem); an internal consumer — the Glide pass-through (guest/glidept) — fits another with ivshmem_create: its own
 * subsystem ID, memory, VM region, and a doorbell the VMM serves itself (no server, no interrupts).
 */
#include "guest/ivshmem/ivshmem.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/msix.h"
#include "guest/machine.h"
#include "guest/cpuid/cpuid.h"
#include "guest/mmio.h"
#include "config/setup_cfg.h"
#include "host/shmem.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/timer.h"
#include "vm.h"
#include "kvm.h"                   /* §bell-ioev — kvm_backend_ioeventfd */
#include <string.h>

#define IVSH_VENDOR    0x1AF4
#define IVSH_DEVICE    0x1110
#define IVSH_SUBSYS    0x1100
#define IVSH_REG_SIZE  0x100u

enum { INTRMASK = 0, INTRSTATUS = 4, IVPOSITION = 8, DOORBELL = 12 };

struct ivshmem_s {
    const char   *tag;             /* log name */
    pci_device_t *pci;
    UINT32        vm_region;       /* VM_REGION_* of its BAR2 */
    UINT16        subsys;
    void        (*bell)(void *ctx, UINT32 val);   /* §ivsh-share — an internal consumer's doorbell (vCPU thread) */
    void         *bell_ctx;
    int           ioev_fd;         /* §bell-ioev — KVM signals this for a Doorbell write of ioev_val (-1 = none) */
    UINT32        ioev_val;
    BOOLEAN       ioev_on;
    BOOLEAN       doorbell;
    host_ivsh_t  *ivsh;
    UINT8        *mem;
    UINT64        size;            /* BAR2 bytes (a power of two) */
    BOOLEAN       bar64;           /* §bar32: BAR2 is 64-bit (long-mode part) · else 32-bit */
    UINT32        intrmask, intrstatus;
    msix_t        mx;
    int           reg_mmio;
    UINT32        reg_base;
    BOOLEAN       mapped;
    UINT64        map_base;
    int           tick;            /* BSP timer — delivers rung vectors */
    UINT32        urgent;
    UINT64        rx, tx;
};
#define IVSH_MAX 2
static struct ivshmem_s g_dev[IVSH_MAX];
static UINT32 g_ndev;
#define g (*d)

/* ------------------------------------------------------------------ */
/* registers (BAR0)                                                     */
/* ------------------------------------------------------------------ */
static UINT32 reg_read32(ivshmem_t *d, UINT32 off)
{
    switch (off) {
    case INTRMASK:   return g.intrmask;
    case INTRSTATUS: { UINT32 r = g.intrstatus; g.intrstatus = 0; return r; }   /* reading clears */
    case IVPOSITION: return g.ivsh ? (UINT32)host_ivsh_id(g.ivsh) : 0;            /* plain: zero (spec) */
    default:         return 0;
    }
}
static void reg_write32(ivshmem_t *d, UINT32 off, UINT32 val)
{
    switch (off) {
    case INTRMASK:   g.intrmask = val; break;
    case INTRSTATUS: g.intrstatus = val; break;
    case DOORBELL:
        if (g.bell) { g.bell(g.bell_ctx, val); g.tx++; break; }                       /* §ivsh-share — served here */
        if (g.ivsh) { host_ivsh_ring(g.ivsh, val >> 16, val & 0xFF); g.tx++; }      /* plain: ignored (spec) */
        break;
    }
}
/* QEMU's ops are 4-byte only (impl min = max = 4): a narrower access is the containing dword, shifted. */
static UINT32 JIT_ABI reg_read(void *ctx, UINT32 addr, UINT32 size)
{
    ivshmem_t *d = ctx;
    UINT32 v = reg_read32(d, addr & 0xFC) >> (8 * (addr & 3));
    return size >= 4 ? v : v & ((1u << (8 * size)) - 1);
}
static void JIT_ABI reg_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    ivshmem_t *d = ctx;
    if (size != 4 || (addr & 3)) return;
    reg_write32(d, addr, val);
}

/* ------------------------------------------------------------------ */
/* BARs                                                                 */
/* ------------------------------------------------------------------ */
static void bar0_changed(ivshmem_t *d)
{
    const UINT8 *c = g.pci->config;
    UINT32 base = pci_cfg_read32(c, PCI_BAR0) & ~0xFu;
    BOOLEAN on = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && base && base != (UINT32)~(IVSH_REG_SIZE - 1) && g.pci->present;
    if (on && g.reg_mmio >= 0 && base == g.reg_base) return;
    if (g.ioev_on) { kvm_backend_ioeventfd(g.reg_base + DOORBELL, g.ioev_val, g.ioev_fd, FALSE); g.ioev_on = FALSE; }
    if (g.reg_mmio >= 0) { mmio_unregister(g.reg_mmio); g.reg_mmio = -1; }
    if (!on) return;
    g.reg_mmio = mmio_register(base, IVSH_REG_SIZE, 0, d, reg_read, reg_write);
    g.reg_base = base;
    if (g.ioev_fd >= 0) g.ioev_on = kvm_backend_ioeventfd(base + DOORBELL, g.ioev_val, g.ioev_fd, TRUE);
}

static void unmap_mem(ivshmem_t *d)
{
    if (!g.mapped) return;
    vm_map_region_n(vcpu, g.vm_region, g.map_base, 0, 0, FALSE);
    guest_himap_replace(g.map_base, g.size, 0, 0);                 /* JIT: reads 0 · writes dropped */
    g.mapped = FALSE;
}
static void bar2_changed(ivshmem_t *d)
{
    const UINT8 *c = g.pci->config;
    UINT32 lo = pci_cfg_read32(c, (UINT8)(PCI_BAR0 + 8)), hi = g.bar64 ? pci_cfg_read32(c, (UINT8)(PCI_BAR0 + 12)) : 0;
    UINT64 base = ((UINT64)hi << 32) | (lo & ~0xFu);
    /* the sizing probe (all ones written) is not a placement: the low dword's writable bits all set, or hi all ones */
    BOOLEAN probe = (lo & ~0xFu) == ((UINT32)~(g.size - 1) & ~0xFu) || hi == 0xFFFFFFFFu;
    BOOLEAN on = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && base && !probe && g.pci->present;
    if (on && g.mapped && base == g.map_base) return;
    unmap_mem(d);
    if (!on) return;
    vm_map_region_n(vcpu, g.vm_region, base, (UINT64)(UINTN)g.mem, g.size, TRUE);
    guest_himap_replace(base, g.size, (UINT64)(UINTN)g.mem, GUEST_PERM_R | GUEST_PERM_W);   /* RW, no exec */
    g.mapped = TRUE; g.map_base = base;
    serial_printf("[%a] shared memory BAR2 @%lx (%lu MB)\n", g.tag, base, g.size >> 20);
}

static void cfg_write_cb(pci_device_t *pci, UINT8 reg, UINT8 old_val, UINT8 new_val)
{
    ivshmem_t *d = pci->opaque;
    (void)old_val; (void)new_val;
    if (reg == PCI_COMMAND || (reg >= PCI_BAR0 && reg < PCI_BAR0 + 4)) bar0_changed(d);
    if (reg == PCI_COMMAND || (reg >= PCI_BAR0 + 8 && reg < PCI_BAR0 + 16)) bar2_changed(d);
    if (g.mx.nvec) msix_cfg_write(&g.mx, reg);
}
static void cfg_loaded(pci_device_t *pci)
{
    ivshmem_t *d = pci->opaque;
    bar0_changed(d); bar2_changed(d); if (g.mx.nvec) msix_cfg_loaded(&g.mx);
}

/* ------------------------------------------------------------------ */
/* interrupts in (doorbell)                                             */
/* ------------------------------------------------------------------ */
static ivshmem_t *g_user;                               /* the Host Connection (doorbell interrupts · snapshot) */
static void wake(void)                                   /* host thread */
{
    ivshmem_t *d = g_user; if (!d) return;
    if (g.tick >= 0 && !__atomic_exchange_n(&g.urgent, 1, __ATOMIC_SEQ_CST)) timer_fire_now(g.tick);   /* §fire-now */
}
static void tick(void *arg, UINT64 sched)                /* BSP */
{
    ivshmem_t *d = arg; (void)sched;
    if (__atomic_load_n(&g.urgent, __ATOMIC_SEQ_CST)) {      /* ★before the take: a ring after it fires us again */
        timer_set_lazy(g.tick, TRUE);
        __atomic_store_n(&g.urgent, 0, __ATOMIC_SEQ_CST);
    }
    UINT64 bits = host_ivsh_take(g.ivsh);
    for (UINT16 v = 0; v < g.mx.nvec && v < 64; v++)
        if ((bits >> v) & 1) { msix_notify(&g.mx, v); g.rx++; }   /* MSI-X off → dropped (QEMU) */
}

/* ------------------------------------------------------------------ */
/* snapshot                                                             */
/* ------------------------------------------------------------------ */
typedef struct { UINT32 intrmask, intrstatus; UINT32 tab[MSIX_VEC_MAX][4]; UINT64 pba; } isnap_t;
static UINT32 snap_size(void) { return (UINT32)sizeof(isnap_t); }
static void snap_save(void *buf)
{
    ivshmem_t *d = g_user;
    isnap_t s; memset(&s, 0, sizeof s);
    s.intrmask = g.intrmask; s.intrstatus = g.intrstatus;
    memcpy(s.tab, g.mx.tab, sizeof s.tab); s.pba = g.mx.pba;
    memcpy(buf, &s, sizeof s);
}
static EFI_STATUS snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(isnap_t)) return EFI_COMPROMISED_DATA;
    isnap_t s; memcpy(&s, buf, sizeof s);
    ivshmem_t *d = g_user; if (!d) return EFI_COMPROMISED_DATA;
    g.intrmask = s.intrmask; g.intrstatus = s.intrstatus;
    memcpy(g.mx.tab, s.tab, sizeof g.mx.tab); g.mx.pba = s.pba;
    return EFI_SUCCESS;                                  /* BAR windows: cfg_loaded */
}
static snapshot_device_ops_t k_snap = {
    .name = "ivshmem", .magic = 0x48535649U /* 'IVSH' */, .version = 1,
    .size = snap_size, .save = snap_save, .load = snap_load,
};

/* ------------------------------------------------------------------ */
/* init                                                                 */
/* ------------------------------------------------------------------ */
/* The PCI function for an instance whose memory is ready (g.mem · g.size). */
static BOOLEAN fit(ivshmem_t *d, UINT8 vectors)
{
    UINT8 slot = machine_pci_free_slot();
    if (slot == 0xFF) { serial_printf("[%a] no free PCI slot — not fitted\n", g.tag); return FALSE; }
    pci_device_t *pci = pci_add_device_behind(machine_pci_slot_parent(), slot, 0);
    if (!pci) { serial_printf("[%a] PCI table full — not fitted\n", g.tag); return FALSE; }
    g.pci = pci;
    pci->opaque = d;

    UINT8 *c = pci->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, IVSH_VENDOR);
    pci_cfg_write16(c, PCI_DEVICE_ID, IVSH_DEVICE);
    c[PCI_REVISION_ID] = 0x01;
    c[PCI_CLASS_PROG]  = 0x00;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0500);               /* memory controller · RAM */
    pci_cfg_write16(c, PCI_SUBSYSTEM_VENDOR, IVSH_VENDOR);
    pci_cfg_write16(c, PCI_SUBSYSTEM_ID, g.subsys);
    c[PCI_INTERRUPT_PIN] = 0;                                    /* rev 1: no INTx */
    pci_set_writable(pci, PCI_COMMAND, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);

    /* BAR0 — 256 B registers, 32-bit memory */
    c[PCI_BAR0] = 0x00;
    pci_set_writable(pci, PCI_BAR0,     0x00);
    pci_set_writable(pci, PCI_BAR0 + 1, 0xFF);
    pci_set_writable(pci, PCI_BAR0 + 2, 0xFF);
    pci_set_writable(pci, PCI_BAR0 + 3, 0xFF);
    /* BAR2 — the shared memory, prefetchable.  §bar32: 64-bit (BAR2/3, QEMU's shape) only on a long-mode part — on a
     * 32-bit class it is a 32-bit BAR (BAR3 reads 0), so a full 32-bit window fails the placement instead of the
     * BIOS lifting it above 4 GB where the guest cannot map it.  (The window itself is guarded: ivshmem_fit_window.) */
    g.bar64 = cpuid_long_mode();
    {   UINT32 m = (UINT32)~(g.size - 1);
        c[PCI_BAR0 + 8] = g.bar64 ? 0x0C : 0x08;                 /* prefetchable · 64-bit / 32-bit */
        pci_set_writable(pci, PCI_BAR0 + 8,  (UINT8)(m & 0xF0));
        pci_set_writable(pci, PCI_BAR0 + 9,  (UINT8)(m >> 8));
        pci_set_writable(pci, PCI_BAR0 + 10, (UINT8)(m >> 16));
        pci_set_writable(pci, PCI_BAR0 + 11, (UINT8)(m >> 24));
        if (g.bar64) for (UINT8 i = 12; i < 16; i++) pci_set_writable(pci, (UINT8)(PCI_BAR0 + i), 0xFF); }
    /* BAR1 — MSI-X (doorbell) */
    if (vectors && !msix_init(&g.mx, pci, g.tag, 0x40, 0, 1, vectors))
        serial_printf("[%a] no local APIC — doorbell without interrupts in\n", g.tag);

    pci->write_cb = cfg_write_cb;
    pci->on_config_loaded = cfg_loaded;
    return TRUE;
}

static ivshmem_t *new_dev(const char *tag, UINT16 subsys, UINT32 vm_region)
{
    if (g_ndev >= IVSH_MAX) { serial_printf("[%a] ★no IVSHMEM instance left\n", tag); return NULL; }
    ivshmem_t *d = &g_dev[g_ndev];
    memset(d, 0, sizeof *d);
    g.tag = tag; g.subsys = subsys; g.vm_region = vm_region;
    g.reg_mmio = -1; g.ioev_fd = -1; g.tick = -1; g.mx.mmio = -1;
    return d;
}

void ivshmem_init(void)
{
    const setup_cfg_t *sc = setup_cfg_get();
    if (!setup_ivshmem_on(sc) || machine_get()->bus != MACHINE_BUS_PCI) return;
    ivshmem_t *d = new_dev("ivshmem", IVSH_SUBSYS, VM_REGION_IVSHMEM);
    if (!d) return;
    g.doorbell = sc->ivshmem_mode == SETUP_IVSHMEM_DOORBELL;

    if (g.doorbell) {
        g.ivsh = host_ivsh_connect(sc->ivshmem_server, sc->ivshmem_vectors, wake);
        if (!g.ivsh) { serial_printf("[ivshmem] doorbell: no server — not fitted\n"); return; }
        g.mem = (UINT8 *)host_ivsh_mem(g.ivsh, &g.size);
        if (!g.size || (g.size & (g.size - 1)) || g.size < 4096 || g.size > (1ull << 30)) {
            serial_printf("[ivshmem] ★server memory is %lu bytes — a power of two 4 KB–1 GB is needed — not fitted\n", g.size);
            return;
        }
    } else {
        g.size = (UINT64)sc->ivshmem_mb << 20;
        g.mem = (UINT8 *)host_shmem_open(sc->ivshmem_name, g.size);
        if (!g.mem) { serial_printf("[ivshmem] plain: no shared memory — not fitted\n"); return; }
    }
    g_user = d;                                     /* wake() may fire from now on */
    if (!fit(d, g.doorbell ? sc->ivshmem_vectors : 0)) { g_user = NULL; return; }
    g_ndev++;

    if (g.doorbell) g.tick = timer_register_bsp(tick, d, 1000);   /* fired by the ring (§fire-now) · lazy otherwise */
    if (g.tick >= 0) timer_set_lazy(g.tick, TRUE);
    snapshot_register(&k_snap);
    if (g.doorbell)
        serial_printf("[ivshmem] ivshmem-doorbell 1af4:1110 · peer ID %d · %lu MB from %a · %u vector(s) (MSI-X)\n",
                      (INT64)host_ivsh_id(g.ivsh), g.size >> 20, sc->ivshmem_server, (UINT64)sc->ivshmem_vectors);
    else
#ifdef _WIN32
        serial_printf("[ivshmem] ivshmem-plain 1af4:1110 · Local\\%a · %lu MB\n", sc->ivshmem_name, g.size >> 20);   /* host/win/shmem_win.c */
#else
        serial_printf("[ivshmem] ivshmem-plain 1af4:1110 · /dev/shm/%a · %lu MB\n", sc->ivshmem_name, g.size >> 20);
#endif
}

/* §ivsh-share — an internal consumer's own IVSHMEM: `mem` (size = a power of two) is the consumer's, BAR0 Doorbell
 * writes go to bell() on the vCPU thread that wrote (IVPosition reads 0 · no MSI-X · no snapshot — the consumer
 * keeps its own). */
ivshmem_t *ivshmem_create(const char *tag, UINT16 subsys, UINT32 vm_region, void *mem, UINT64 size,
                          void (*bell)(void *ctx, UINT32 val), void *ctx)
{
    if (machine_get()->bus != MACHINE_BUS_PCI || !mem || !size || (size & (size - 1))) return NULL;
    ivshmem_t *d = new_dev(tag, subsys, vm_region);
    if (!d) return NULL;
    g.mem = mem; g.size = size; g.bell = bell; g.bell_ctx = ctx;
    if (!fit(d, 0)) return NULL;
    g_ndev++;
    serial_printf("[%a] IVSHMEM 1af4:1110 subsystem 1af4:%04x · %lu MB (internal)\n", tag, (UINT64)subsys, size >> 20);
    return d;
}

/* §bell-ioev — before the guest places BAR0 */
void ivshmem_bell_eventfd(ivshmem_t *d, UINT32 val, int fd) { if (d) { g.ioev_val = val; g.ioev_fd = fd; } }

BOOLEAN ivshmem_present(const ivshmem_t *d) { return d && d->pci && d->pci->present; }

/* §bar32 — after every PCI function is fitted (machine.c): if the 32-bit window cannot hold what the board asks for,
 * the IVSHMEM devices (sizes the user picks) are taken off the bus — the Host Connection first, then the others —
 * rather than left for a BIOS that would either lift them above 4 GB or stop.  The Setup offers only sizes that fit
 * (ivshmem_window_left). */
void ivshmem_fit_window(void)
{
    for (UINT32 i = 0; i < g_ndev; i++) {
        ivshmem_t *d = &g_dev[i];
        if (!g.pci || !g.pci->present) continue;
        UINT64 win = pci_mem32_window(), all = pci_mem32_demand(NULL);
        if (all <= win) return;
        pci_set_present(g.pci, FALSE);
        unmap_mem(d);
        serial_printf("[%a] ★not fitted: the board asks for %lu MB of PCI memory with it (%lu MB without) — "
                      "the 32-bit window is %lu MB.  Pick a smaller size in Setup (Devices ▶ Host Connection).\n",
                      g.tag, all >> 20, pci_mem32_demand(g.pci) >> 20, win >> 20);
    }
}

/* What the user's IVSHMEM BAR may take on this board: the window less everything else (bytes · 0 = none). */
UINT64 ivshmem_window_left(void)
{
    UINT64 win = pci_mem32_window(), other = pci_mem32_demand(g_user ? g_user->pci : NULL);
    return other < win ? win - other : 0;
}
