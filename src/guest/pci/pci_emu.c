/*
 * Virtual PCI bus emulation — Configuration Mechanism #1.
 *
 * Emulates 0xCF8 (CONFIG_ADDRESS) and 0xCFC-0xCFF (CONFIG_DATA).
 *
 * Each chipset/device module registers its device via pci_add_device()
 * and sets up writable masks and write callbacks.  This file only
 * handles the config space access mechanism — no device-specific
 * logic lives here.
 *
 * References:
 *   PCI Local Bus Specification 2.1, §3.7 (Configuration Mechanism #1)
 *   Bochs iodev/devices.cc (pci config space access)
 */

#include "guest/chipset/shadow.h"  /* shadow_recapture_rom_backing — legacy ROM window overlaps the shadow window */
#include "guest/pci/pci_emu.h"
#include "guest/ioport.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/debug/debug_printf.h"

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t pci_emu_snap_ops;

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

static pci_device_t pci_devices[PCI_MAX_DEVICES];
static UINTN pci_device_count;

/* CONFIG_ADDRESS register (port 0xCF8): written as 32-bit dword.
 * Bit 31    = enable, bits 23:16 = bus, 15:11 = dev, 10:8 = func, 7:2 = reg */
static UINT32 config_address;

/* ================================================================== */
/* Device registration                                                 */
/* ================================================================== */

pci_device_t *pci_add_device(UINT8 bus, UINT8 dev, UINT8 func)
{
    if (pci_device_count >= PCI_MAX_DEVICES)
        return NULL;
    pci_device_t *d = &pci_devices[pci_device_count++];
    d->bus  = bus;
    d->dev  = dev;
    d->func = func;
    for (int i = 0; i < PCI_CONFIG_SIZE; i++) {
        d->config[i]   = 0;
        d->writable[i] = 0;
    }
    d->write_cb = NULL;
    d->opaque   = NULL;
    d->on_config_loaded = NULL;
    d->parent   = NULL;
    d->present  = TRUE;          /* §func-present — hidden is the exception */
    return d;
}

/* ---- §pci-bridge (P0) ---------------------------------------------------- */
pci_device_t *pci_add_device_behind(pci_device_t *bridge, UINT8 dev, UINT8 func)
{
    if (!bridge) return pci_add_device(0, dev, func);
    pci_device_t *d = pci_add_device(0xFF, dev, func);
    if (d) d->parent = bridge;
    return d;
}

pci_device_t *pci_add_bridge(UINT8 dev, UINT8 func, UINT16 vendor, UINT16 device)
{
    pci_device_t *b = pci_add_device(0, dev, func);
    if (!b) return NULL;
    UINT8 *c = b->config;
    c[0x00] = (UINT8)vendor; c[0x01] = (UINT8)(vendor >> 8);
    c[0x02] = (UINT8)device; c[0x03] = (UINT8)(device >> 8);
    c[PCI_CLASS_PROG] = 0x00; c[PCI_CLASS_DEVICE] = 0x04; c[PCI_CLASS_DEVICE + 1] = 0x06;   /* 06/04: PCI-PCI */
    c[PCI_HEADER_TYPE] = 0x01;
    pci_set_writable(b, PCI_COMMAND, 0x07);                  /* I/O · memory · bus master */
    pci_set_writable_range(b, PCI_PRIMARY_BUS, 3, 0xFF);     /* primary · secondary · subordinate */
    pci_set_writable(b, 0x1B, 0xF8);                         /* secondary latency */
    c[0x1C] = 0x01; c[0x1D] = 0x01;                          /* I/O base/limit: 32-bit I/O (b3-0 = 1) */
    pci_set_writable(b, 0x1C, 0xF0); pci_set_writable(b, 0x1D, 0xF0);
    pci_set_w1c(b, 0x1F, 0xF9);                              /* secondary status — error bits */
    pci_set_writable(b, 0x20, 0xF0); pci_set_writable(b, 0x21, 0xFF);   /* memory base */
    pci_set_writable(b, 0x22, 0xF0); pci_set_writable(b, 0x23, 0xFF);   /* memory limit */
    c[0x24] = 0x01; c[0x26] = 0x01;                          /* prefetchable: 64-bit capable */
    pci_set_writable(b, 0x24, 0xF0); pci_set_writable(b, 0x25, 0xFF);
    pci_set_writable(b, 0x26, 0xF0); pci_set_writable(b, 0x27, 0xFF);
    pci_set_writable_range(b, 0x28, 8, 0xFF);                /* prefetchable base/limit upper 32 */
    pci_set_writable_range(b, 0x30, 4, 0xFF);                /* I/O base/limit upper 16 */
    pci_set_writable(b, PCI_INTERRUPT_LINE, 0xFF);
    pci_set_writable(b, PCI_BRIDGE_CONTROL, 0xFF);           /* parity · SERR · ISA · VGA · master abort · reset */
    pci_set_writable(b, PCI_BRIDGE_CONTROL + 1, 0x0F);
    return b;
}

static BOOLEAN dev_reachable(const pci_device_t *d)
{
    for (const pci_device_t *p = d->parent; p; p = p->parent)
        if (!p->present || p->config[PCI_SECONDARY_BUS] == 0) return FALSE;
    return TRUE;
}

UINT8 pci_dev_bus(const pci_device_t *d)
{
    return d->parent ? d->parent->config[PCI_SECONDARY_BUS] : d->bus;
}

UINTN pci_device_index(const pci_device_t *d)
{
    return (UINTN)(d - pci_devices);
}

void pci_set_present(pci_device_t *dev, BOOLEAN on)
{
    if (dev) dev->present = !!on;
}

pci_device_t *pci_find_device(UINT8 bus, UINT8 dev, UINT8 func)
{
    for (UINTN i = 0; i < pci_device_count; i++) {
        pci_device_t *d = &pci_devices[i];
        if (d->dev == dev && d->func == func && pci_dev_bus(d) == bus && dev_reachable(d))
            return d;
    }
    return NULL;
}

UINTN pci_device_total(void) { return pci_device_count; }

extern UINT32 g_guest_ram_mb;   /* vm.h — included further down */

UINT64 pci_mem32_window(void)
{
    UINT64 ram = (UINT64)g_guest_ram_mb << 20;
    UINT64 start = ram <= 0xC0000000ull ? 0xE0000000ull : ram;
    return start < 0xFEC00000ull ? 0xFEC00000ull - start : 0;
}

/* One memory BAR as the BIOS sizes it: 0 = not there / I/O · *pref = prefetchable · *is64 = takes two dwords. */
static UINT64 bar_bytes(const pci_device_t *d, UINT8 off, BOOLEAN rom, BOOLEAN *pref, BOOLEAN *is64)
{
    *pref = FALSE; *is64 = FALSE;
    UINT32 m = d->bar_probe ? d->bar_probe(d, off)
             : (UINT32)d->writable[off] | (UINT32)d->writable[off + 1] << 8 | (UINT32)d->writable[off + 2] << 16 |
               (UINT32)d->writable[off + 3] << 24;
    if (rom) m &= PCI_ROM_ADDRESS_MASK;
    else {
        if (d->config[off] & 1u) return 0;                       /* I/O */
        *is64 = ((d->config[off] >> 1) & 3u) == 2u;
        *pref = (d->config[off] & 8u) != 0;
        m &= ~0xFu;
        if (*is64 && !m && d->writable[off + 4]) return 1ull << 32;  /* ≥ 4 GB */
    }
    return m ? (UINT64)(UINT32)(~m + 1u) : 0;
}

static BOOLEAN counted(const pci_device_t *d, const pci_device_t *skip)
{
    if (d == skip || !d->present || pci_cfg_read16(d->config, PCI_VENDOR_ID) == 0xFFFFu) return FALSE;
    for (const pci_device_t *p = d->parent; p; p = p->parent) if (!p->present) return FALSE;
    return TRUE;
}

#define ALIGN_UP(x, a) (((x) + (a) - 1) & ~((a) - 1))

/* The region `pref` (prefetchable or not) of the bus under `bus` (NULL = bus 0): its sum and largest alignment. */
static void region(const pci_device_t *bus, BOOLEAN pref, const pci_device_t *skip, UINT64 *sum, UINT64 *align)
{
    *sum = 0; *align = 0;
    for (UINTN i = 0; i < pci_device_count; i++) {
        const pci_device_t *d = &pci_devices[i];
        if (d->parent != bus || !counted(d, skip)) continue;
        BOOLEAN bridge = (d->config[PCI_HEADER_TYPE] & 0x7Fu) == 1u, p, is64;
        for (UINT8 b = 0; b < (bridge ? 2 : 6); b++) {
            UINT64 n = bar_bytes(d, (UINT8)(PCI_BAR0 + 4 * b), FALSE, &p, &is64);
            if (n && p == pref) { *sum += n; if (n > *align) *align = n; }
            if (is64) b++;
        }
        if (!pref) {
            UINT64 n = bar_bytes(d, bridge ? 0x38 : PCI_ROM_ADDRESS, TRUE, &p, &is64);
            if (n) { *sum += n; if (n > *align) *align = n; }
        }
        if (bridge) {
            UINT64 s, a;
            region(d, pref, skip, &s, &a);
            if (s) {
                if (a < (2ull << 20)) a = 2ull << 20;              /* PCI_BRIDGE_MEM_MIN */
                *sum += ALIGN_UP(s, a);
                if (a > *align) *align = a;
            }
        }
    }
}

UINT64 pci_mem32_demand(const pci_device_t *skip)
{
    UINT64 ms, ma, ps, pa;
    region(NULL, FALSE, skip, &ms, &ma);
    region(NULL, TRUE,  skip, &ps, &pa);
    UINT64 w0 = 0xFEC00000ull - pci_mem32_window();
    /* r_start = the region with the larger alignment (SeaBIOS swaps mem / prefmem so) — bottom-up from the window start */
    UINT64 s_sum = ma >= pa ? ms : ps, s_al = ma >= pa ? ma : pa, e_sum = ma >= pa ? ps : ms, e_al = ma >= pa ? pa : ma;
    if (!s_al) s_al = 1;
    if (!e_al) e_al = 1;
    UINT64 sb = ALIGN_UP(w0, s_al), eb = ALIGN_UP(sb + s_sum, e_al);
    return eb + e_sum - w0;
}

const pci_device_t *pci_device_at(UINTN idx)
{
    return (idx < pci_device_count) ? &pci_devices[idx] : NULL;
}

/* ================================================================== */
/* Inventory hash — FNV-1a 32-bit                                      */
/* ================================================================== */

UINT32 pci_inventory_hash(void)
{
    UINT32 h = 0x811C9DC5U;  /* FNV-1a offset basis */
    for (UINTN i = 0; i < pci_device_count; i++) {
        const pci_device_t *d = &pci_devices[i];
        /* §pci-bridge — a bridged function by its parent's index, never by the bus number the
         * guest assigns (a root function's bytes are what they always were) */
        UINT8 bdf[3] = { d->parent ? (UINT8)(0xC0u | pci_device_index(d->parent)) : d->bus, d->dev, d->func };
        for (UINTN k = 0; k < 3; k++) {
            h ^= bdf[k]; h *= 0x01000193U;
        }
        /* vendor_id @ 0x00 (lo,hi), device_id @ 0x02 (lo,hi) — read after
         * the device's _init has filled them.  Setup-time toggles like
         * NIC disable that flip vendor_id to 0xFFFF show up here. */
        for (UINTN k = 0; k < 4; k++) {
            h ^= d->config[k]; h *= 0x01000193U;
        }
    }
    return h;
}

/* ================================================================== */
/* Trace helpers — current guest CS:IP                                 */
/* ================================================================== */
/*
 * 86Box's ENABLE_IO_LOG prefixes every line with the CS:PC that issued the
 * cycle.  We mirror that, because it is what turns a two-axis comparison from
 * "same ports in the same order?" into "same CODE took the same branch?" —
 * and when both axes run the SAME period BIOS ROM the addresses correspond
 * directly, so a divergence points at an exact instruction.
 *
 * Reached through the same ops vtable GET_RAX uses, so during JIT execution
 * it sees the live jit_cpu_t rather than a stale VMCB.  Only evaluated when
 * the class is on: debug_printf checks dbg_class_enabled BEFORE evaluating its
 * arguments, so the disabled path stays a single byte load.
 */
extern vcpu_t *vcpu;
static UINT64 trace_cs(void) { return vcpu ? (UINT64)vcpu_seg(vcpu, VM_SEG_CS).selector : 0; }
static UINT64 trace_ip(void) { return vcpu ? (UINT64)(vcpu_rip(vcpu) & 0xFFFFu)          : 0; }

/* ================================================================== */
/* I/O port handlers (0xCF8 and 0xCFC-0xCFF)                           */
/* ================================================================== */

static UINT8 pci_cf8_read(UINT16 port)
{
    UINT8 off = (UINT8)(port - 0x0CF8);
    return (UINT8)(config_address >> (off * 8));
}

static void pci_cf8_write(UINT16 port, UINT8 val)
{
    UINT8 off = (UINT8)(port - 0x0CF8);
    UINT32 mask = ~(0xFFU << (off * 8));
    config_address = (config_address & mask) | ((UINT32)val << (off * 8));
}

/*
 * 32-bit CONFIG_ADDRESS access.  Guests (and every PCI BIOS in practice)
 * touch 0xCF8 as a dword — we claim the full dword here so the PIIX3
 * reset stub registered at byte 0xCF9 doesn't swallow the high bits of
 * the BDF field.  Byte / word access still flows through pci_cf8_read/
 * pci_cf8_write above, which is the real-hardware behavior for RST_CNT.
 */
static UINT32 pci_cf8_read32(UINT16 port)
{
    (void)port;
    return config_address;
}

static void pci_cf8_write32(UINT16 port, UINT32 val)
{
    (void)port;
    config_address = val;
    /* Format mirrors 86Box's ENABLE_IO_LOG (`outl(0CF8, ...)`) on purpose: the
     * 86Box oracle runs the same period BIOSes, so a line-for-line diff of the
     * two config sequences is the fastest way to find where our chipset answers
     * differently.  Class is off by default — `log pci` in the debug console. */
    debug_printf(DBG_CLS_PCI, "[%x:%x] outl(0CF8, %x)\n",
                 trace_cs(), trace_ip(), (UINT64)val);
}

static UINT8 pci_cfc_read(UINT16 port)
{
    if (!(config_address & 0x80000000))
        return 0xFF;  /* enable bit not set */

    UINT8 bus  = (UINT8)((config_address >> 16) & 0xFF);
    UINT8 dev  = (UINT8)((config_address >> 11) & 0x1F);
    UINT8 func = (UINT8)((config_address >> 8)  & 0x07);
    UINT8 reg  = (UINT8)((config_address & 0xFC) | (port - 0x0CFC));

    pci_device_t *d = pci_find_device(bus, dev, func);
    /* §func-present — a hidden function is indistinguishable from an empty
     * slot on the bus, which is the whole point: the guest must read all-1s
     * until the chipset enables it. */
    if (d && !d->present) d = NULL;
    if (!d) {
        debug_printf(DBG_CLS_PCI, "[%x:%x] in b(0CF%x) = FF  %x:%x.%x reg=%x (no device)\n",
                     trace_cs(), trace_ip(),
                     (UINT64)(port & 0xF), (UINT64)bus, (UINT64)dev,
                     (UINT64)func, (UINT64)reg);
        return 0xFF;  /* non-existent device */
    }

    debug_printf(DBG_CLS_PCI, "[%x:%x] in b(0CF%x) = %x  %x:%x.%x reg=%x\n",
                 trace_cs(), trace_ip(),
                 (UINT64)(port & 0xF), (UINT64)d->config[reg],
                 (UINT64)bus, (UINT64)dev, (UINT64)func, (UINT64)reg);
    return d->config[reg];
}

/* Forward — implemented later alongside the option-ROM machinery. */
static void pci_option_rom_notify_write(pci_device_t *d, UINT8 reg);

/* ★§cfg-atomic-dword — 32/16 비트 config 쓰기는 «한 번의 쓰기» 다.
 *
 * 우리는 그것을 바이트로 분해해 매 바이트마다 write_cb 와 옵션 ROM 재평가를 돌렸다.
 * 실제 카드는 중간 상태를 한 번도 디코드하지 않는다.  그게 낸 결함 —
 * 실측 2026-08-18, Win95 1차 부팅 trio64 (io-6.log / src2/log-1.txt):
 *
 *   게스트:  outl(cf8, 80004830) / outl(cfc, 000c0001)   ← VGA ROM 을 C0000 으로, 한 번
 *   우리:    byte0 → BAR=e7ff0001   map @E7FF0000
 *            byte2 → BAR=e70c0001   unmap → map @E70C0000   ★선형 프레임버퍼 한가운데
 *                    [himap] WARN: re-remap gpa=e70c0000 … ignored   ← 매핑은 거부됐는데
 *            byte3 → BAR=000c0001   unmap @E70C0000               ★거부된 적 없는 듯이
 *                                                                    LFB 16 페이지의
 *                                                                    R/W/X 를 지운다
 *                    map @C0000
 *
 * 게스트가 낸 적 없는 주소에 잠깐 매핑했다가, 그 뒷정리로 살아 있는 VRAM 애퍼처에
 * 64 KB 구멍을 냈다.  BAR0 이 «LFB slot unmapped / mapped #2» 로 펄럭인 것도 같은 뿌리다.
 *
 * 고침: 배치 안에서는 콜백을 미루고, 바이트를 전부 적용한 뒤 **레지스터당 한 번**
 * (배치 시작값 → 최종값) 으로 부른다.  중간에 흔들렸다 제자리로 온 레지스터는 아예
 * 안 부른다.  옵션 ROM 재평가는 장치당 한 번. */
#define CFG_BATCH_MAX 8
static int   cfg_batch_depth;
static UINTN cfg_batch_n;
static struct { pci_device_t *d; UINT8 reg; UINT8 old; } cfg_batch_ent[CFG_BATCH_MAX];

static void cfg_batch_begin(void) { cfg_batch_depth++; }

static void cfg_batch_end(void)
{
    if (--cfg_batch_depth > 0) return;
    UINTN n = cfg_batch_n;
    cfg_batch_n = 0;

    for (UINTN i = 0; i < n; i++) {
        pci_device_t *d   = cfg_batch_ent[i].d;
        UINT8         reg = cfg_batch_ent[i].reg;
        UINT8         old = cfg_batch_ent[i].old;
        if (d->config[reg] == old) continue;      /* 흔들렸다 제자리 — 사건 아님 */
        if (d->write_cb) d->write_cb(d, reg, old, d->config[reg]);
    }

    pci_device_t *done[CFG_BATCH_MAX];
    UINTN ndone = 0;
    for (UINTN i = 0; i < n; i++) {
        UINT8 reg = cfg_batch_ent[i].reg;
        if (!((reg >= PCI_ROM_ADDRESS && reg < PCI_ROM_ADDRESS + 4) ||
              reg == PCI_COMMAND))
            continue;
        pci_device_t *d = cfg_batch_ent[i].d;
        BOOLEAN dup = FALSE;
        for (UINTN j = 0; j < ndone; j++) if (done[j] == d) dup = TRUE;
        if (dup) continue;
        done[ndone++] = d;
        pci_option_rom_notify_write(d, reg);
    }
}

static void pci_cfc_write(UINT16 port, UINT8 val)
{
    if (!(config_address & 0x80000000))
        return;  /* enable bit not set */

    UINT8 bus  = (UINT8)((config_address >> 16) & 0xFF);
    UINT8 dev  = (UINT8)((config_address >> 11) & 0x1F);
    UINT8 func = (UINT8)((config_address >> 8)  & 0x07);
    UINT8 reg  = (UINT8)((config_address & 0xFC) | (port - 0x0CFC));

    pci_device_t *d = pci_find_device(bus, dev, func);
    if (d && !d->present) d = NULL;          /* §func-present */
    if (!d) {
        debug_printf(DBG_CLS_PCI, "[%x:%x] outb(0CF%x, %x) %x:%x.%x reg=%x DROPPED (no device)\n",
                     trace_cs(), trace_ip(),
                     (UINT64)(port & 0xF), (UINT64)val, (UINT64)bus,
                     (UINT64)dev, (UINT64)func, (UINT64)reg);
        return;
    }

    UINT8 wmask = d->writable[reg];
    UINT8 w1c   = d->w1c[reg];
    /* ★A write the guest expects to stick but we drop is invisible without this:
     * a real BIOS programs chipset registers and then reads them back to decide
     * what to do next, so a silently read-only register desynchronises it. */
    debug_printf(DBG_CLS_PCI, "[%x:%x] outb(0CF%x, %x) %x:%x.%x reg=%x wmask=%x%a\n",
                 trace_cs(), trace_ip(),
                 (UINT64)(port & 0xF), (UINT64)val, (UINT64)bus, (UINT64)dev,
                 (UINT64)func, (UINT64)reg, (UINT64)wmask,
                 (wmask || w1c) ? "" : " DROPPED (read-only)");
    if (wmask == 0 && w1c == 0)
        return;  /* entirely read-only */

    UINT8 old_val = d->config[reg];
    UINT8 new_val = (old_val & ~wmask) | (val & wmask);
    /* W1C last, and only ever clearing: the bits stay out of `writable`, so
     * they arrive here straight from old_val, and a written 1 knocks them
     * down.  Ordering matters — doing this before the normal merge would let
     * a writable bit resurrect a condition the guest just acknowledged. */
    new_val &= (UINT8)~(val & w1c);

    if (new_val == old_val)
        return;  /* no change */

    d->config[reg] = new_val;

    /* §cfg-atomic-dword — 넓은 접근의 한 바이트라면 여기서 끝낸다.  콜백은
     * 배치가 닫힐 때 「시작값 → 최종값」으로 한 번만 나간다. */
    if (cfg_batch_depth) {
        for (UINTN i = 0; i < cfg_batch_n; i++)
            if (cfg_batch_ent[i].d == d && cfg_batch_ent[i].reg == reg)
                return;                    /* 이미 기록 — 시작값을 지킨다 */
        if (cfg_batch_n < CFG_BATCH_MAX) {
            cfg_batch_ent[cfg_batch_n].d   = d;
            cfg_batch_ent[cfg_batch_n].reg = reg;
            cfg_batch_ent[cfg_batch_n].old = old_val;
            cfg_batch_n++;
            return;
        }
        /* 자리가 없으면 즉시 부른다 — 원자성보다 «빠뜨리지 않음» 이 위다. */
    }

    if (d->write_cb)
        d->write_cb(d, reg, old_val, new_val);

    /* Expansion ROM BAR (0x30-0x33) and PCI_COMMAND.MEMORY bit (byte
     * at 0x04) both affect whether the ROM is currently decoded.
     * Re-evaluate after either. */
    if ((reg >= PCI_ROM_ADDRESS && reg < PCI_ROM_ADDRESS + 4) ||
        reg == PCI_COMMAND)
        pci_option_rom_notify_write(d, reg);
}

/* §s3-carry — a config write as the guest's CF8/CFC would make it (masks · W1C · one callback per register · the
 * option-ROM re-evaluation), from the host: the S3 wake replays what the BIOS's resume path restores. */
void pci_cfg_replay(pci_device_t *d, UINT8 off, UINT32 val, UINT32 size)
{
    const UINT32 save = config_address;
    config_address = 0x80000000u | ((UINT32)pci_dev_bus(d) << 16) | ((UINT32)d->dev << 11) |
                     ((UINT32)d->func << 8) | (off & 0xFCu);
    cfg_batch_begin();
    for (UINT32 i = 0; i < size; i++)
        pci_cfc_write((UINT16)(0x0CFC + (off & 3) + i), (UINT8)(val >> (8 * i)));
    cfg_batch_end();
    config_address = save;
}

/* 16/32-bit CONFIG_DATA access.  Wraps the byte-level pci_cfc_read/
 * pci_cfc_write — the ports from 0xCFC to 0xCFF are all pci_emu-owned
 * (no cross-device decomposition hazard) and each byte cycles through
 * the same per-register access path via (config_address & 0xFC |
 * (port & 0x03)).  Adding explicit wide-size handlers keeps the
 * dispatch strict: size-matched calls only, never silent decomposition. */
static UINT16 pci_cfc_read16(UINT16 port)
{
    return (UINT16)pci_cfc_read(port)
         | ((UINT16)pci_cfc_read((UINT16)(port + 1)) << 8);
}

static void pci_cfc_write16(UINT16 port, UINT16 val)
{
    cfg_batch_begin();                       /* §cfg-atomic-dword */
    pci_cfc_write(port,              (UINT8)val);
    pci_cfc_write((UINT16)(port + 1),(UINT8)(val >> 8));
    cfg_batch_end();
}

static UINT32 pci_cfc_read32(UINT16 port)
{
    return (UINT32)pci_cfc_read16(port)
         | ((UINT32)pci_cfc_read16((UINT16)(port + 2)) << 16);
}

static void pci_cfc_write32(UINT16 port, UINT32 val)
{
    cfg_batch_begin();                       /* §cfg-atomic-dword */
    pci_cfc_write16(port,              (UINT16)val);
    pci_cfc_write16((UINT16)(port + 2),(UINT16)(val >> 16));
    cfg_batch_end();
}

/* ================================================================== */
/* PCI I/O BAR dispatch                                                */
/* ================================================================== */

#include "vm.h"       /* GET_RAX/SET_RAX/GET_CX/SET_CX */

typedef struct {
    pci_device_t      *dev;
    UINT8              bar_num;
    UINT16             size;
    pci_io_read8_fn    read8_fn;
    pci_io_write8_fn   write8_fn;
    pci_io_read16_fn   read16_fn;
    pci_io_write16_fn  write16_fn;
    pci_io_read32_fn   read32_fn;
    pci_io_write32_fn  write32_fn;
    BOOLEAN            decode_enabled;
} pci_io_bar_t;

static pci_io_bar_t io_bars[PCI_MAX_IO_BARS];
static UINTN io_bar_count;

void pci_register_io_bar(pci_device_t *dev, UINT8 bar_num, UINT16 size)
{
    if (io_bar_count >= PCI_MAX_IO_BARS)
        return;
    pci_io_bar_t *b = &io_bars[io_bar_count++];
    b->dev            = dev;
    b->bar_num        = bar_num;
    b->size           = size;
    b->read8_fn       = NULL;
    b->write8_fn      = NULL;
    b->read16_fn      = NULL;
    b->write16_fn     = NULL;
    b->read32_fn      = NULL;
    b->write32_fn     = NULL;
    b->decode_enabled = TRUE;
}

static pci_io_bar_t *find_bar_entry(pci_device_t *dev, UINT8 bar_num)
{
    for (UINTN i = 0; i < io_bar_count; i++) {
        pci_io_bar_t *b = &io_bars[i];
        if (b->dev == dev && b->bar_num == bar_num)
            return b;
    }
    return NULL;
}

void pci_bar_set_read8 (pci_device_t *d, UINT8 n, pci_io_read8_fn  fn) { pci_io_bar_t *b = find_bar_entry(d, n); if (b) b->read8_fn  = fn; }
void pci_bar_set_write8(pci_device_t *d, UINT8 n, pci_io_write8_fn fn) { pci_io_bar_t *b = find_bar_entry(d, n); if (b) b->write8_fn = fn; }
void pci_bar_set_read16 (pci_device_t *d, UINT8 n, pci_io_read16_fn  fn) { pci_io_bar_t *b = find_bar_entry(d, n); if (b) b->read16_fn  = fn; }
void pci_bar_set_write16(pci_device_t *d, UINT8 n, pci_io_write16_fn fn) { pci_io_bar_t *b = find_bar_entry(d, n); if (b) b->write16_fn = fn; }
void pci_bar_set_read32 (pci_device_t *d, UINT8 n, pci_io_read32_fn  fn) { pci_io_bar_t *b = find_bar_entry(d, n); if (b) b->read32_fn  = fn; }
void pci_bar_set_write32(pci_device_t *d, UINT8 n, pci_io_write32_fn fn) { pci_io_bar_t *b = find_bar_entry(d, n); if (b) b->write32_fn = fn; }

void pci_set_bar_decode(pci_device_t *dev, UINT8 bar_num, BOOLEAN enabled)
{
    pci_io_bar_t *b = find_bar_entry(dev, bar_num);
    if (b) b->decode_enabled = enabled;
}

/*
 * Get the current I/O base address from a BAR register.
 * I/O BARs have bit 0 = 1; the base address is bits [15:2].
 */
static UINT16 bar_io_base(const pci_io_bar_t *b)
{
    UINT8 cfg_off = (UINT8)(PCI_BAR0 + b->bar_num * 4);
    UINT32 bar_val = pci_cfg_read32(b->dev->config, cfg_off);
    return (UINT16)(bar_val & 0xFFFC);
}

static pci_io_bar_t *find_io_bar(UINT16 port)
{
    for (UINTN i = 0; i < io_bar_count; i++) {
        pci_io_bar_t *b = &io_bars[i];

        if (!b->decode_enabled)
            continue;
        if (!(b->dev->config[PCI_COMMAND] & PCI_CMD_IO))
            continue;

        UINT16 base = bar_io_base(b);
        if (base == 0)
            continue;

        if (port >= base && port < base + b->size)
            return b;
    }
    return NULL;
}

BOOLEAN pci_io_port_claimed(UINT16 port)
{
    return find_io_bar(port) != NULL;
}

/*
 * PCI I/O BAR dispatch.  Strict (size, direction) matching — no
 * cross-size decomposition.  A BAR that wants to expose multiple
 * access widths must register each one explicitly, matching the
 * real-hardware decoder model.  Unregistered (size, direction) is
 * unclaimed: reads return all-1s, writes drop.
 */
void pci_io_dispatch(const ioport_io_t *io)
{
    pci_io_bar_t *b = find_io_bar(io->port);
    if (!b) {
        /* Port was claimed by pci_io_port_claimed but BAR state changed
         * between the check and now — unclaimed. */
        if (io->is_in) {
            UINT64 rax = GET_RAX();
            UINT64 mask = (io->size == 1) ? 0xFFULL
                        : (io->size == 2) ? 0xFFFFULL
                        :                   0xFFFFFFFFULL;
            SET_RAX((rax & ~mask) | mask);
        }
        return;
    }

    /* --- Normal I/O --- */
    if (io->is_in) {
        UINT32 val;
        switch (io->size) {
        case 1: val = b->read8_fn  ? b->read8_fn (io->port) : 0xFFu;       break;
        case 2: val = b->read16_fn ? b->read16_fn(io->port) : 0xFFFFu;     break;
        case 4: val = b->read32_fn ? b->read32_fn(io->port) : 0xFFFFFFFFu; break;
        default: val = 0xFFFFFFFFu; break;
        }
        UINT64 rax = GET_RAX();
        UINT64 mask = (io->size == 1) ? 0xFFULL
                    : (io->size == 2) ? 0xFFFFULL
                    :                   0xFFFFFFFFULL;
        SET_RAX((rax & ~mask) | ((UINT64)val & mask));
    } else {
        UINT64 rax = GET_RAX();
        switch (io->size) {
        case 1: if (b->write8_fn ) b->write8_fn (io->port, (UINT8 )rax); break;
        case 2: if (b->write16_fn) b->write16_fn(io->port, (UINT16)rax); break;
        case 4: if (b->write32_fn) b->write32_fn(io->port, (UINT32)rax); break;
        default: break;
        }
    }
}

/* ================================================================== */
/* PCI expansion ROM (config 0x30)                                     */
/*                                                                     */
/* A registered ROM lives in host memory at a known HPA.  The guest    */
/* BIOS probes size via the writable mask on 0x30, allocates a base    */
/* address in the PCI memory space, and toggles the ENABLE bit to map  */
/* the ROM.  Real chipsets route the BAR address to the card's ROM     */
/* chip; we emulate that by installing NPT/EPT entries that point the  */
/* GPA pages at the ROM blob's host pages.                             */
/* ================================================================== */

#define PCI_MAX_OPTION_ROMS      4
#define PCI_OPTION_ROM_MAX_SIZE  (256U * 1024)
#define PCI_OPTION_ROM_MAX_PAGES (PCI_OPTION_ROM_MAX_SIZE / GUEST_PAGE_SIZE)

typedef struct {
    pci_device_t *dev;
    const void   *rom_data;
    UINT32        rom_size;
    BOOLEAN       mapped;
    UINT32        mapped_base;
} pci_option_rom_t;

static pci_option_rom_t option_roms[PCI_MAX_OPTION_ROMS];
static UINTN option_rom_count;

static pci_option_rom_t *pci_find_option_rom(pci_device_t *dev)
{
    for (UINTN i = 0; i < option_rom_count; i++) {
        if (option_roms[i].dev == dev)
            return &option_roms[i];
    }
    return NULL;
}

static void pci_option_rom_unmap(pci_option_rom_t *r)
{
    if (!r->mapped) return;
    UINT32 pages = r->rom_size / GUEST_PAGE_SIZE;
    for (UINT32 i = 0; i < pages; i++) {
        UINT64 gpa = r->mapped_base + i * GUEST_PAGE_SIZE;
        /* Clear R/W/X → functionally not-present in the PCI MMIO PT. */
        vm_set_page_perm(vcpu, gpa, FALSE, FALSE, FALSE);
    }
    r->mapped = FALSE;
}

static void pci_option_rom_map(pci_option_rom_t *r, UINT32 base)
{
    UINT32 pages = r->rom_size / GUEST_PAGE_SIZE;
    UINT64 rom_hpa = (UINT64)(UINTN)r->rom_data;
    serial_print("[PCI] option ROM map @0x");
    serial_print_hex(base);
    serial_print(" <- hpa=0x");
    serial_print_hex(rom_hpa);
    serial_print("\n");
    for (UINT32 i = 0; i < pages; i++) {
        UINT64 gpa = base + i * GUEST_PAGE_SIZE;
        /* Read + execute, no write: ROM is immutable, and SeaBIOS
         * occasionally fetches instructions directly out of it before
         * the copy to shadow RAM. */
        vm_remap_page(vcpu, gpa, rom_hpa + i * GUEST_PAGE_SIZE,
                      TRUE, FALSE, TRUE);
    }
    r->mapped      = TRUE;
    r->mapped_base = base;
}

/* Only the PCI MMIO window (NPT/EPT pt_pci coverage) is a valid
 * target for ROM BAR mapping.  SeaBIOS writes the 4-byte BAR value
 * byte-by-byte via pci_cfc_write32 → per-byte callbacks, so intermediate
 * states (e.g., 0xFFFF0000 after only byte 0 has flipped) can fall
 * outside our PT coverage — and worse, land in the pt_hi range where
 * the SeaBIOS shadow-BIOS alias lives.  Mapping there would clobber
 * those entries.  Filter to the sparse PT range we actually own. */
/* The whole SeaBIOS 32-bit PCI window (BUILD_PCIMEM_START..END).  Once the
 * VGA BAR0 is advertised at its true 8MB (D5), SeaBIOS re-lays the PCI hole
 * and the SeaVGABIOS option ROM shifts well below the old narrow window,
 * causing a POST NPF (DESIGN-VBE-LFB.md D6).  Covering the full SeaBIOS
 * window admits the ROM wherever it lands while still excluding the high
 * shadow-BIOS alias (0xFFFC0000+) and the platform MMIO at/above 0xFEC00000
 * (IOAPIC/HPET/LAPIC), so intermediate byte-write bases are still rejected. */
#define PCI_MMIO_WINDOW_BASE  0xE0000000U
#define PCI_MMIO_WINDOW_END   0xFEC00000U

/* ...and the LEGACY option-ROM window, which is where a PERIOD BIOS puts them.
 *
 * The window above was written against SeaBIOS, which lays option ROMs high in
 * the 32-bit PCI hole.  A period BIOS does the opposite: the VGA ROM decodes at
 * 0xC0000 on every PC ever built, and Award writes exactly that into the ROM
 * BAR.  Rejecting it meant the video BIOS was never mapped, so it never ran —
 * measured 2026-08-04 on the p65up5 Award ROM:
 *
 *     outl(cf8, 80001030) / outl(cfc, 000C0001)   ← VGA ROM BAR = 0xC0000, enable
 *     (no map)
 *     outb(43,b6) / outb(42,33) / outb(42,05) / outb(61,33)   ← PIT ch2 + speaker
 *
 * i.e. the very next thing the BIOS did was beep: 1 long + 2 short, Award's
 * "video adapter error", then its fatal handler ("PRESS A KEY TO REBOOT" at
 * F000:EAA8) — with no video, so nothing was on screen to say so.  The same
 * ROM on a boot where it happened to assign 0xE7FF0000 mapped fine and POSTed,
 * which is why this only showed up on some boots.
 *
 * 0xC0000-0xEFFFF is the ISA option-ROM region; the C-segment is the VGA slot.
 * Intermediate byte-write states still get filtered because a partial value has
 * to land inside one of these two windows AND be page-aligned to be accepted. */
#define PCI_LEGACY_ROM_BASE   0x000C0000U
#define PCI_LEGACY_ROM_END    0x000F0000U

static BOOLEAN rom_base_in_mmio_window(UINT32 base, UINT32 size)
{
    if (base + size < base) return FALSE;  /* overflow */
    if (base & (GUEST_PAGE_SIZE - 1)) return FALSE;

    if (base >= PCI_MMIO_WINDOW_BASE && base + size <= PCI_MMIO_WINDOW_END)
        return TRUE;
    /* ...and anywhere above guest RAM: Windows 98 re-assigns ROM BARs from its own
     * pool right above RAM (measured 2026-11-20: the primary VGA's ROM probed at
     * 0x08000000 on a 128 MB guest, and refused here it read open bus — the
     * §dual-head second card was then judged multi-monitor-incompatible).  Byte-
     * write transients still fail the alignment and the window end. */
    if (base >= g_guest_ram_size && base >= PCI_LEGACY_ROM_END && base + size <= PCI_MMIO_WINDOW_END)
        return TRUE;
    if (base >= PCI_LEGACY_ROM_BASE && base + size <= PCI_LEGACY_ROM_END)
        return TRUE;
    return FALSE;
}

/* Mapping into the legacy window moves backing that the i440FX PAM captured at
 * init: those GPAs are inside PAM's shadow regions, and its rom_hpa[] still
 * points at whatever was there before.  Leave it stale and the BIOS's own
 * ROM→shadow copy reads the wrong pages.  Re-capture (it skips any region the
 * guest has already transitioned, so this is a no-op once shadowing starts). */
static BOOLEAN rom_base_is_legacy(UINT32 base)
{
    return base >= PCI_LEGACY_ROM_BASE && base < PCI_LEGACY_ROM_END;
}

static void pci_option_rom_notify_write(pci_device_t *d, UINT8 reg)
{
    (void)reg;
    pci_option_rom_t *r = pci_find_option_rom(d);
    if (!r) return;

    UINT32 bar = pci_cfg_read32(d->config, PCI_ROM_ADDRESS);
    BOOLEAN new_enable = (bar & PCI_ROM_ADDRESS_ENABLE) != 0;
    UINT32  new_base   = bar & PCI_ROM_ADDRESS_MASK;

    /* PCI_COMMAND.MEMORY must also be set for memory BARs to decode;
     * without it, treat the BAR as disabled. */
    UINT16 cmd = pci_cfg_read16(d->config, PCI_COMMAND);
    BOOLEAN should_map = new_enable
                       && (cmd & PCI_CMD_MEMORY)
                       && new_base != 0
                       && rom_base_in_mmio_window(new_base, r->rom_size);

    /* A ROM the guest enabled (decode on, a complete base) that we will not map —
     * say so: the guest then reads open bus where its ROM should be. */
    if (new_enable && (cmd & PCI_CMD_MEMORY) && new_base != 0 && !should_map && (new_base & 0x7FF) == 0)
        serial_printf("[PCI] option ROM of %x:%x.%x enabled at %x — outside the windows we map, not mapped\n",
                      (UINT64)d->bus, (UINT64)d->dev, (UINT64)d->func, (UINT64)new_base);

    BOOLEAN touched_legacy = FALSE;
    if (r->mapped && (!should_map || r->mapped_base != new_base)) {
        UINT32 old_base = r->mapped_base;
        BOOLEAN was_legacy = rom_base_is_legacy(old_base);
        touched_legacy |= was_legacy;
        pci_option_rom_unmap(r);
        /* The overlay is gone; the host bridge decodes this range again.  Hand
         * it back to PAM instead of leaving the hole pci_option_rom_unmap just
         * punched (R/W/X cleared, no MMIO owner) — a native instruction FETCH
         * into that hole is unrecoverable for the kernel.  Done HERE, before
         * the map below, so a BAR that merely MOVES still ends with the new
         * mapping winning at its new base. */
        if (was_legacy)
            shadow_reassert(old_base, r->rom_size);
    }
    if (should_map && !r->mapped) {
        pci_option_rom_map(r, new_base);
        touched_legacy |= rom_base_is_legacy(new_base);
    }
    if (touched_legacy)
        shadow_recapture_rom_backing();
}

void pci_register_option_rom(pci_device_t *dev, const void *rom_data,
                             UINT32 rom_size)
{
    if (!dev || !rom_data) return;
    if (option_rom_count >= PCI_MAX_OPTION_ROMS) return;
    if (pci_find_option_rom(dev)) return;  /* one ROM per device */

    /* Size must be power of two, in range, and page-aligned */
    if (rom_size < 2048 || rom_size > PCI_OPTION_ROM_MAX_SIZE) return;
    if (rom_size & (rom_size - 1)) return;
    if (rom_size % GUEST_PAGE_SIZE) return;

    /* Host pointer must be page-aligned so HPA == VA is page-aligned */
    if (((UINT64)(UINTN)rom_data) & (GUEST_PAGE_SIZE - 1)) return;

    pci_option_rom_t *r = &option_roms[option_rom_count++];
    r->dev         = dev;
    r->rom_data    = rom_data;
    r->rom_size    = rom_size;
    r->mapped      = FALSE;
    r->mapped_base = 0;

    /* Writable mask for BAR size probe:
     *   bit 0 (ENABLE): always writable
     *   bits [10:1]:    reserved, fixed 0
     *   bits log2(sz)-1 .. 11: fixed 0 (size probe sees them as 0)
     *   bits 31 .. log2(sz):   writable address bits
     * addr_mask has 1s in writable address positions. */
    UINT32 addr_mask = ~(rom_size - 1U);
    dev->writable[PCI_ROM_ADDRESS + 0] = 0x01;  /* ENABLE only */
    dev->writable[PCI_ROM_ADDRESS + 1] = (UINT8)((addr_mask >> 8)  & 0xFF);
    dev->writable[PCI_ROM_ADDRESS + 2] = (UINT8)((addr_mask >> 16) & 0xFF);
    dev->writable[PCI_ROM_ADDRESS + 3] = (UINT8)((addr_mask >> 24) & 0xFF);

    /* Reset BAR to disabled/unallocated */
    pci_cfg_write32(dev->config, PCI_ROM_ADDRESS, 0);
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void pci_emu_init(void)
{
    pci_device_count = 0;
    io_bar_count     = 0;
    option_rom_count = 0;
    config_address   = 0;

    /* PCI Configuration Mechanism #1 ports.
     *
     * CF8 CONFIG_ADDRESS: dword register.  The host bridge claims
     * dword cycles at CF8.  Byte cycles on CF8-CFB are a legacy access
     * path supported by most chipsets — we keep them so BIOSes that
     * set the address byte-by-byte still work — but CF9 specifically
     * is NOT handed to us at byte granularity; it's owned by PIIX3
     * (RST_CNT) for byte cycles.  A guest doing outl(CF8) hits our
     * write32, which updates the entire config_address atomically;
     * a guest doing outb(CF9) hits the PIIX3 reset handler with no
     * config_address side-effect.
     *
     * CFC CONFIG_DATA: byte-accessible (even though most code uses
     * dword/word outl/outw on 4-byte-aligned offsets).  Byte cycles
     * at CFC..CFF carry distinct register offsets (reg & 0xFC | (port
     * - CFC)), so per-byte handlers are the natural surface here —
     * no 32-bit handler needed, since SeaBIOS byte-slicing works
     * correctly within the same device (pci_emu) at adjacent bytes. */
    ioport_set_read8 (0x0CF8, pci_cf8_read);
    ioport_set_write8(0x0CF8, pci_cf8_write);
    ioport_set_read8 (0x0CFA, pci_cf8_read);
    ioport_set_write8(0x0CFA, pci_cf8_write);
    ioport_set_read8 (0x0CFB, pci_cf8_read);
    ioport_set_write8(0x0CFB, pci_cf8_write);
    /* Deliberately no byte handler at 0x0CF9 — PIIX3 owns it. */
    ioport_set_read32 (0x0CF8, pci_cf8_read32);
    ioport_set_write32(0x0CF8, pci_cf8_write32);

    ioport_set_read8 (0x0CFC, pci_cfc_read); ioport_set_write8(0x0CFC, pci_cfc_write);
    ioport_set_read8 (0x0CFD, pci_cfc_read); ioport_set_write8(0x0CFD, pci_cfc_write);
    ioport_set_read8 (0x0CFE, pci_cfc_read); ioport_set_write8(0x0CFE, pci_cfc_write);
    ioport_set_read8 (0x0CFF, pci_cfc_read); ioport_set_write8(0x0CFF, pci_cfc_write);
    /* Word accesses at CFC/CFE (2-byte aligned within the 4-byte register). */
    ioport_set_read16 (0x0CFC, pci_cfc_read16); ioport_set_write16(0x0CFC, pci_cfc_write16);
    ioport_set_read16 (0x0CFE, pci_cfc_read16); ioport_set_write16(0x0CFE, pci_cfc_write16);
    /* Dword access at CFC. */
    ioport_set_read32 (0x0CFC, pci_cfc_read32);
    ioport_set_write32(0x0CFC, pci_cfc_write32);

    /* Host-bridge internal config mechanism (incl. 0xCF9 RST_CNT) —
     * chipset-paced, no ISA cycle involved. */
    ioport_set_bus(0x0CF8, 8, TRUE);

    snapshot_register(&pci_emu_snap_ops);
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* Saves the per-device config[256] for every registered PCI device,   */
/* keyed by (bus, dev, func), plus the CONFIG_ADDRESS latch (0xCF8).   */
/* writable[] mask, write_cb, opaque are NOT saved — those are wired   */
/* by each module's _init at boot and hold function pointers / host    */
/* addresses that can't survive across a reload.                       */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    UINT8  bus;          /* 0xFF = unused slot */
    UINT8  dev;
    UINT8  func;
    /* §func-present 를 싣는 자리.  이 바이트는 원래 reserved 였고 언제나 0 으로
     * 저장됐다 — 그래서 «0 = present» 로 인코딩한다: 옛 페이로드는 전부 0 이고
     * 그때는 숨은 함수가 없었으니, 그 해석이 옛 파일에도 그대로 맞다.  숨김을
     * 1 로 두는 쪽이 기본값을 뒤집지 않는 유일한 방향이다
     * ([[feedback_zero_is_never_a_which_axis_sentinel]] 의 짝: 0 이 «없음» 이
     *  아니라 «흔한 쪽» 을 뜻하게 고른다). */
    UINT8  flags;        /* bit 0: 1 = hidden (0 = present) · bit 1: behind a bridge (§pci-bridge) */
#define PCI_SNAP_F_HIDDEN 0x01
#define PCI_SNAP_F_BRIDGED 0x02   /* `bus` = the parent's registry index, not a bus number */
    UINT8  config[PCI_CONFIG_SIZE];
} pci_dev_snap_t;

typedef struct __attribute__((packed)) {
    UINT32         config_address;
    UINT32         reserved;
    pci_dev_snap_t devices[PCI_MAX_DEVICES];
} pci_emu_snap_v1_t;

/* §pci-bridge (P0) — the record count is max(16, devices): a machine of 16 or fewer
 * functions writes the same bytes it always did (16 was the old fixed table), and a load
 * takes any whole number of records up to the table (an old file = 16). */
#define PCI_SNAP_OLD_RECS 16u
static UINTN snap_recs(void) { return pci_device_count > PCI_SNAP_OLD_RECS ? pci_device_count : PCI_SNAP_OLD_RECS; }
static UINT32 pci_emu_snap_size_fn(void)
{
    return (UINT32)(8u + snap_recs() * sizeof(pci_dev_snap_t));
}

static void pci_emu_snap_save(void *buf)
{
    pci_emu_snap_v1_t *s = (pci_emu_snap_v1_t *)buf;
    s->config_address = config_address;
    s->reserved       = 0;
    for (UINTN i = 0; i < snap_recs(); i++) {
        if (i < pci_device_count) {
            s->devices[i].bus      = pci_devices[i].parent ? (UINT8)pci_device_index(pci_devices[i].parent)
                                                           : pci_devices[i].bus;
            s->devices[i].dev      = pci_devices[i].dev;
            s->devices[i].func     = pci_devices[i].func;
            s->devices[i].flags    = (UINT8)((pci_devices[i].present ? 0 : PCI_SNAP_F_HIDDEN)
                                             | (pci_devices[i].parent ? PCI_SNAP_F_BRIDGED : 0));
            for (UINTN k = 0; k < PCI_CONFIG_SIZE; k++)
                s->devices[i].config[k] = pci_devices[i].config[k];
        } else {
            s->devices[i].bus      = 0xFF;
            s->devices[i].dev      = 0xFF;
            s->devices[i].func     = 0xFF;
            s->devices[i].flags    = 0;
            for (UINTN k = 0; k < PCI_CONFIG_SIZE; k++)
                s->devices[i].config[k] = 0;
        }
    }
}

static EFI_STATUS pci_emu_snap_load(const void *buf, UINT32 size)
{
    if (size < 8u || (size - 8u) % sizeof(pci_dev_snap_t) != 0
        || (size - 8u) / sizeof(pci_dev_snap_t) > PCI_MAX_DEVICES) return EFI_COMPROMISED_DATA;
    const UINTN nrec = (size - 8u) / sizeof(pci_dev_snap_t);
    const pci_emu_snap_v1_t *s = (const pci_emu_snap_v1_t *)buf;

    config_address = s->config_address;
    for (UINTN i = 0; i < nrec; i++) {
        if (s->devices[i].bus == 0xFF && !(s->devices[i].flags & PCI_SNAP_F_BRIDGED)) continue;
        pci_device_t *d = NULL;
        if (s->devices[i].flags & PCI_SNAP_F_BRIDGED) {          /* §pci-bridge — by parent index */
            for (UINTN k = 0; k < pci_device_count && !d; k++) {
                pci_device_t *c = &pci_devices[k];
                if (c->parent && pci_device_index(c->parent) == s->devices[i].bus
                    && c->dev == s->devices[i].dev && c->func == s->devices[i].func) d = c;
            }
        } else {
            for (UINTN k = 0; k < pci_device_count && !d; k++) {  /* a root function by its fixed bus (0) */
                pci_device_t *c = &pci_devices[k];
                if (!c->parent && c->bus == s->devices[i].bus
                    && c->dev == s->devices[i].dev && c->func == s->devices[i].func) d = c;
            }
        }
        if (!d) {
            serial_printf("[SNAP] pci: saved BDF %d:%d.%d not registered\n",
                          (INT64)s->devices[i].bus,
                          (INT64)s->devices[i].dev,
                          (INT64)s->devices[i].func);
            return EFI_INCOMPATIBLE_VERSION;
        }
        /* ★Hardwired identity is a property of the SILICON, never of the run,
         * so a load must not import it.  These bytes are read-only on real PCI
         * and no module of ours makes them writable — every one is stamped by
         * the device's _init from this run's configuration (the ini + Setup).
         *
         * Restoring them verbatim is harmless same-axis (the file says what
         * init already said) and wrong across axes, where the other emulator
         * derives them differently.  Measured 2026-08-12: 86Box keeps the
         * Cirrus part number in svga->crtc[0x27] and reads the PCI device ID
         * out of it, so a graft handed us 0x1013:0x0000 — and we adopted it,
         * silently, into the live config space.  The damage surfaced much
         * later and somewhere else, as our own pci-inventory gate rejecting a
         * snapshot taken on top of that graft (3c4c62f6).
         *
         * That writer-side bug is fixed (656014f0).  This is the other half:
         * a foreign payload disagreeing about who we ARE is a topology
         * mismatch to report, not a value to take.  Say it out loud — silence
         * is what made the last one cost a session. */
        static const UINT8 ro[] = { 0x00, 0x01, 0x02, 0x03,  /* vendor/device */
                                    0x08,                    /* revision      */
                                    0x09, 0x0A, 0x0B,        /* class code    */
                                    0x0E,                    /* header type   */
                                    0x2C, 0x2D, 0x2E, 0x2F };/* subsystem ID  */
        /* Subsystem ID joined the list on 2026-08-13, and its absence is what
         * the list is FOR.  `fix(ne2k)` (14b46c25) gave the RTL8029AS the
         * subsystem pair its EEPROM supplies (10EC:8029, matching the oracle),
         * and the fix was invisible: every existing asset carries a saved 0
         * from before it, and the load imported that over this run's value.
         * It reads as "the fix did not take" — I chased it as one.
         *
         * Nothing writes 0x2C-0x2F: they are stamped by the device's _init
         * exactly like vendor/device above, so they are silicon, not run
         * state, by the same argument.  The run-state half of config space
         * (BAR addresses, command, interrupt line, latency) still comes from
         * the file, which is the whole point of the split. */
        UINT8 keep[sizeof(ro)];
        for (UINTN k = 0; k < sizeof(ro); k++)
            keep[k] = d->config[ro[k]];
        UINT8 keep_bar_type[6];
        for (UINTN k = 0; k < 6; k++)
            keep_bar_type[k] = d->config[PCI_BAR0 + k * 4];

        for (UINTN k = 0; k < PCI_CONFIG_SIZE; k++)
            d->config[k] = s->devices[i].config[k];

        /* Same rule, one level down: a BAR's low bits are its TYPE, not its
         * address, and they are read-only on real silicon (PCI 2.1 §6.2.5.1)
         * — memory BARs own bits [3:0] (type + prefetchable), I/O BARs bits
         * [1:0].  The guest can move an aperture; it can never re-type one.
         * Our writable masks already say so for guest writes, and a load must
         * not be the back door around them: a file written before the card
         * typed its aperture would otherwise silently un-prefetch it for the
         * rest of the session.  Address bits still come from the file — that
         * part IS run state. */
        for (UINT8 bar = PCI_BAR0; bar <= PCI_BAR0 + 5 * 4; bar += 4) {
            UINT8 type_mask = (keep_bar_type[(bar - PCI_BAR0) / 4] & 0x01)
                            ? 0x03    /* I/O BAR   */
                            : 0x0F;   /* memory BAR */
            d->config[bar] = (UINT8)((d->config[bar] & ~type_mask) |
                                     (keep_bar_type[(bar - PCI_BAR0) / 4] & type_mask));
        }

        for (UINTN k = 0; k < sizeof(ro); k++) {
            if (d->config[ro[k]] != keep[k])
                serial_printf("[SNAP] ★ pci %d:%d.%d: saved config[0x%x]=0x%x is "
                              "read-only identity — keeping this machine's 0x%x\n",
                              (INT64)d->bus, (INT64)d->dev, (INT64)d->func,
                              (INT64)ro[k], (INT64)d->config[ro[k]], (INT64)keep[k]);
            d->config[ro[k]] = keep[k];
        }

        /* §func-present — 이것은 config 바이트가 아니라 «이 함수가 버스에
         * 응답하나» 이고, 복원 안 하면 저장 당시 켜져 있던 함수가 숨은 채로
         * 되살아난다.  게스트는 있다고 믿는 함수에서 0xFFFFFFFF 를 읽게 된다.
         *
         * ★write_cb 를 다시 부르는 것으로는 안 된다 — 복원은 버스를 타면 안
         * 되고(모듈 순서 의존이 생긴다), 그 콜백은 «값이 바뀔 때» 만 울리므로
         * 로드가 같은 값을 복사한 경우 아예 안 불린다.  그래서 상태를 직접
         * 싣는다. */
        pci_set_present(d, !(s->devices[i].flags & PCI_SNAP_F_HIDDEN));
    }

    /* Re-derive option-ROM mapping state from the just-restored config
     * bytes.  option_roms[].mapped is host-side (not snapshotted), so
     * fresh boot starts mapped=FALSE for every device — but the saved
     * PCI config may have ROM BAR enable + PCI_CMD_MEMORY set, putting
     * config and host state out of sync.  EPT itself is correct
     * (ept_shadow handles it), but a later guest disable transition
     * would early-return in pci_option_rom_unmap on the !mapped check
     * and leave EPT pointing to ROM forever.  Re-trigger the notify
     * callback for each registered ROM so internal state matches. */
    for (UINTN i = 0; i < option_rom_count; i++) {
        pci_option_rom_notify_write(option_roms[i].dev, 0);
    }
    /* §pci-loaded — devices whose host state follows a BAR re-derive it now (pci_emu.h). */
    for (UINTN k = 0; k < pci_device_count; k++)
        if (pci_devices[k].on_config_loaded) pci_devices[k].on_config_loaded(&pci_devices[k]);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t pci_emu_snap_ops = {
    .name        = "pci",
    .magic       = 0x20494350U,    /* 'PCI ' */
    .version     = 1,
    .size        = pci_emu_snap_size_fn,
    .fingerprint = NULL,
    .save        = pci_emu_snap_save,
    .load        = pci_emu_snap_load,
};

/* ================================================================== */
/* Temporary default device registration                               */
/*                                                                     */
/* This function registers the standard i440FX virtual devices with    */
/* basic writable masks.  It will be removed once each device has its  */
/* own module (i440fx.c, piix3.c, piix3_ide.c, vga).                  */
/* ================================================================== */

void pci_register_default_devices(void)
{
    /* All i440FX standard devices now have their own modules:
     *   0:0.0 — i440fx.c  (i440fx_init)
     *   0:1.0 — piix3.c   (piix3_init)
     *   0:1.1 — piix3_ide.c (piix3_ide_init)
     *   0:2.0 — vga_device.c (vga_device_pci_init)
     *
     * This function is kept as a placeholder until it can be removed
     * from the init sequence entirely.
     */
}
