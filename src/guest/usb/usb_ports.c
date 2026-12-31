/*
 * The guest's USB ports, live — §usb-live (docs/device/DESIGN-P4-CLASS.md §3 U8).
 *
 * A USB port is a thing one plugs into while the machine runs, so what Setup puts on a port (a keyboard, a mouse, a
 * disk) goes in and comes out without a restart, and a passed-through stick follows the real one: pulled out of the
 * computer it leaves the guest's port, put back it returns.
 *
 * One rule, run on the vCPU between guest instructions: what the settings want on each port is compared with what is
 * plugged in; what differs is unplugged, and what is missing is plugged in GAP later, so that the guest sees an empty
 * port in between.  A storage port whose disk is not here is an empty port, not a drive without a medium.  Nothing is
 * polled: usb_ports_kick says that something changed.
 *
 * A `device` port (usb_host.c) is the same with any other USB device: usb_host_ready says that the real one is here and
 * taken from this computer.
 *
 * The controllers themselves (Onboard USB · the USB 2.0 card) are PCI devices and still wait for a reset.
 */
#include "guest/usb/usb_ports.h"
#include "guest/usb/usb_auto.h"
#include "guest/usb/uhci.h"
#include "guest/usb/ehci.h"
#include "guest/usb/usb_hid.h"
#include "guest/usb/usb_host.h"
#include "guest/usb/usb_msc.h"
#include "guest/disk/disk_internal.h"
#include "guest/disk/disk_pool.h"
#include "guest/disk/topology.h"
#include "driver/kbd_dev.h"
#include "driver/mouse_dev.h"
#include "tools/gtime.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/timer.h"
#include "tools/tsc.h"
#include "ui/ui_toast.h"
#include <stdio.h>
#include <string.h>

#define PORTS     SETUP_USB_PORTS
#define TICK_US   100000u
#define GAP_TICKS 10                      /* 1 s empty between two devices on one port */

static struct { uhci_t *u; ehci_t *e; int n; } g_hc[PORTS];
static struct { UINT8 kind; usb_device_t *dev; int gap; } g_now[PORTS];
/* §usb-auto — what usb_auto.c put on each «Host USB Device / (auto)» port: a disk, or another device by its id.  They are plugged in once the BIOS has started an
 * operating system, so the BIOS never makes a hard disk of one (2026-12-26 user):
 *   · Windows 98 takes the controller away from the BIOS and goes on reading the BIOS's disk — 5 s of time-out per read,
 *     ~4 min to the logon box, over a minute frozen when Explorer opens (seen).  A 1997 BIOS had no USB disks at all.
 *   · without a hard disk of the machine's own the stick would be C: (2026-11-18 user: it does not become C:).
 * DOS therefore does not see them; a disk chosen by name (Storage) is there from power-on, and DOS reaches that one. */
static usb_auto_at_t g_auto[PORTS];
static UINT32       g_bios_hold;                    /* ticks left at most · 0 = no waiting */
static BOOLEAN      g_quiet;                        /* the machine is starting */
#define BIOS_HOLD_TICKS 600
int vmm_guest_os_started(void);                     /* host/vmm_test.c */
static BOOLEAN g_started;
static UINT32  g_want_gen = 1, g_seen_gen;          /* kicks · the last one acted on */

/* The settings in force (usb_ports_input_cfg): two copies, so that a reader on another thread keeps a whole one. */
static setup_cfg_t g_boot, g_cfg[2];
static int         g_cfg_at = -1;
static UINT32      g_cfg_gen;

void usb_ports_add_uhci(int port, uhci_t *u, int n) { g_hc[port].u = u; g_hc[port].n = n; }
void usb_ports_add_ehci(int port, ehci_t *e, int n) { g_hc[port].e = e; g_hc[port].n = n; }
void usb_ports_kick(void) { __atomic_add_fetch(&g_want_gen, 1, __ATOMIC_RELEASE); }

static int  g_up, g_again;
void usb_ports_again(void) { __atomic_store_n(&g_again, 1, __ATOMIC_RELEASE); }
int  usb_ports_up(void)    { return __atomic_load_n(&g_up, __ATOMIC_ACQUIRE); }

const setup_cfg_t *usb_ports_input_cfg(UINT32 *gen)
{
    if (gen) *gen = __atomic_load_n(&g_cfg_gen, __ATOMIC_ACQUIRE);
    int at = __atomic_load_n(&g_cfg_at, __ATOMIC_ACQUIRE);
    return at < 0 ? setup_cfg_get() : &g_cfg[at];
}

static void cfg_refresh(void)
{
    const setup_cfg_t *live = setup_cfg_get();
    if (!live) return;
    int at = g_cfg_at == 0 ? 1 : 0;
    setup_cfg_t *c = &g_cfg[at];
    *c = *live;
    c->machine        = g_boot.machine;             /* the ports this machine has */
    c->usb_controller = g_boot.usb_controller;
    c->usb2_card      = g_boot.usb2_card;
    memcpy(c->ps2_kbd_dev,   g_boot.ps2_kbd_dev,   sizeof c->ps2_kbd_dev);
    memcpy(c->ps2_mouse_dev, g_boot.ps2_mouse_dev, sizeof c->ps2_mouse_dev);
    c->usb_kbd_ps2    = g_boot.usb_kbd_ps2;
    c->usb_mouse_ps2  = g_boot.usb_mouse_ps2;
    __atomic_store_n(&g_cfg_at, at, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_cfg_gen, 1, __ATOMIC_RELEASE);
    /* Sources with no device of their own (SDL window, test harness) feed the (auto) owner. */
    kbd_dev_set_default_sink(setup_input_default_sink(c, 0));
    mouse_dev_set_default_sink(setup_input_default_sink(c, 1));
}

static BOOLEAN is_auto(int p)
{
    const setup_cfg_t *c = &g_cfg[g_cfg_at];
    return (g_hc[p].u || g_hc[p].e) && setup_usb_port_live(c, p) && c->usb_port[p] == SETUP_USB_DEVICE && !c->usb_port_dev[p][0];
}

/* The disk on port p is the one that belongs there. */
static BOOLEAN disk_right(int p)
{
    if (!is_auto(p)) return disk_usb_current(p);
    const emu_disk_t *d = disk_usb_get(p);
    return d && g_auto[p].hd == d->host && d->host->present;
}

BOOLEAN usb_ports_auto_has(const host_disk_t *hd)
{
    for (int p = 0; hd && p < PORTS; p++) if (g_auto[p].hd == hd) return TRUE;
    return FALSE;
}

int usb_ports_auto_state(int p)
{
    const setup_cfg_t *c = setup_cfg_get();
    if (!c || (!g_hc[p].u && !g_hc[p].e) || !setup_usb_port_live(c, p) || c->usb_port[p] != SETUP_USB_DEVICE || c->usb_port_dev[p][0]) return -1;
    return !g_auto[p].hd && !g_auto[p].dev[0];
}

BOOLEAN usb_ports_any(void)
{
    for (int p = 0; p < PORTS; p++) if (g_hc[p].u || g_hc[p].e) return TRUE;
    return FALSE;
}

void usb_port_label(int p, char *out, UINTN cap)
{
    snprintf(out, cap, p < 4 ? "USB Port %d" : "USB 2.0 Port %d", p < 4 ? p + 1 : p - 3);
}

/* §usb-pass — the device this port is set to, or has by itself ("" = none). */
static const char *dev_want(int p)
{
    const setup_cfg_t *c = &g_cfg[g_cfg_at];
    if (is_auto(p)) return g_auto[p].dev;
    return (g_hc[p].u || g_hc[p].e) && setup_usb_port_live(c, p) && c->usb_port[p] == SETUP_USB_DEVICE ? c->usb_port_dev[p] : "";
}

static UINT8 want_kind(int p)
{
    const setup_cfg_t *c = &g_cfg[g_cfg_at];
    if (!g_hc[p].u && !g_hc[p].e) return SETUP_USB_NONE;
    if (setup_usb_port_input(c, p, 0)) return SETUP_USB_KEYBOARD;
    if (setup_usb_port_input(c, p, 1)) return SETUP_USB_MOUSE;
    if (dev_want(p)[0]) return usb_host_ready(p) ? SETUP_USB_DEVICE : SETUP_USB_NONE;
    if (is_auto(p)) return g_auto[p].hd ? SETUP_USB_STORAGE : SETUP_USB_NONE;
    return setup_usb_port_live(c, p) && c->usb_port[p] == SETUP_USB_STORAGE ? SETUP_USB_STORAGE : SETUP_USB_NONE;
}

static const char *kind_name(UINT8 k)
{
    return k == SETUP_USB_KEYBOARD ? "keyboard" : k == SETUP_USB_MOUSE ? "mouse" : k == SETUP_USB_STORAGE ? "disk" : k == SETUP_USB_DEVICE ? "device" : "nothing";
}

static BOOLEAN hc_connected(int p)
{
    return g_hc[p].e ? ehci_port_connected(g_hc[p].e, g_hc[p].n) : g_hc[p].u ? uhci_port_connected(g_hc[p].u, g_hc[p].n) : FALSE;
}

static void hc_detach(int p)
{
    if (g_hc[p].e)      ehci_detach(g_hc[p].e, g_hc[p].n);
    else if (g_hc[p].u) uhci_detach(g_hc[p].u, g_hc[p].n);
}

/* The user pulled it out (2026-12-27 user): said like the plug-in is.  Not when the port or the disk was changed here. */
static void say_pulled(int p)
{
    char name[48], where[24], msg[128];
    if (g_now[p].kind == SETUP_USB_STORAGE) {
        const emu_disk_t *d = disk_usb_get(p);
        if (!d || !d->host || d->host->present) return;
        usb_auto_name(d->host, name, sizeof name);
    } else if (g_now[p].kind == SETUP_USB_DEVICE && dev_want(p)[0] && !usb_host_ready(p))
        usb_host_name(p, name, sizeof name);
    else return;
    usb_port_label(p, where, sizeof where);
    snprintf(msg, sizeof msg, "%s unplugged from the guest, %s", name, where);
    ui_toast_show(msg);
}

static void unplug(int p, const char *why)
{
    say_pulled(p);
    hc_detach(p);
    if (g_now[p].kind == SETUP_USB_STORAGE) {
        usb_msc_bind(p, NULL);
        usb_msc_remove(p);
        disk_usb_unbind(p);
    } else if (g_now[p].kind == SETUP_USB_DEVICE)
        usb_host_remove(p);
    else if (g_now[p].kind)
        usb_hid_remove(p);
    serial_printf("[usb-port] %d: %a out%a\n", (INT64)(p + 1), kind_name(g_now[p].kind), why);
    g_now[p].kind = SETUP_USB_NONE;
    g_now[p].dev  = NULL;
    g_now[p].gap  = GAP_TICKS;
}

static void plug(int p, UINT8 kind)
{
    usb_device_t *d;
    if (kind == SETUP_USB_STORAGE) {
        char why[120];
        if (is_auto(p)) {
            if (!disk_usb_bind_host(p, g_auto[p].hd)) { usb_auto_keep(g_auto[p].hd); g_auto[p].hd = NULL; return; }
        } else if (!disk_usb_bind(p, why, sizeof why)) {
            if (why[0]) { serial_printf("[usb-port] %a\n", why); ui_toast_show(why); }
            return;
        }
        d = usb_msc_device(p);
        usb_msc_bind(p, disk_usb_get(p));
    } else if (kind == SETUP_USB_DEVICE)
        d = usb_host_device(p);
    else
        d = usb_hid_device(p, kind == SETUP_USB_MOUSE);
    if (!d) return;
    g_now[p].kind = kind;
    g_now[p].dev  = d;
    if (g_hc[p].e) ehci_attach(g_hc[p].e, g_hc[p].n, d);
    else           uhci_attach(g_hc[p].u, g_hc[p].n, d);
    serial_printf("[usb-port] %d: %a in\n", (INT64)(p + 1), kind_name(kind));
    if (kind == SETUP_USB_DEVICE) {
        char name[48], where[24], msg[96];
        usb_host_name(p, name, sizeof name);
        usb_port_label(p, where, sizeof where);
        snprintf(msg, sizeof msg, "%s -> guest, %s", name, where);
        if (!usb_auto_said_in_front(name)) ui_toast_show(msg);
    }
}

static void settle(void)
{
    BOOLEAN autos[PORTS];
    for (int p = 0; p < PORTS; p++) autos[p] = is_auto(p);
    usb_auto_meet();                                         /* also while the BIOS runs: gone and back by the OS is not «plugged in» */
    usb_auto_drop(g_auto, autos);
    for (int p = 0; p < PORTS; p++) usb_host_want(p, dev_want(p));
    for (int p = 0; p < PORTS; p++) {
        UINT8 want = want_kind(p);
        if (g_now[p].kind && (g_now[p].kind != want || (want == SETUP_USB_STORAGE && !disk_right(p))))
            unplug(p, "");
    }
    if (!g_bios_hold) {
        usb_auto_assign(g_auto, autos, g_quiet);
        for (int p = 0; p < PORTS; p++) usb_host_want(p, dev_want(p));
    }
    /* after every unplug: a disk moved from one port to another is free by now */
    for (int p = 0; p < PORTS; p++) {
        UINT8 want = want_kind(p);
        if (!g_now[p].kind && want && !g_now[p].gap) plug(p, want);
    }
}

static void tick(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    BOOLEAN run = FALSE;
    for (int p = 0; p < PORTS; p++) {
        if (g_now[p].gap && --g_now[p].gap == 0) run = TRUE;
        /* A real stick has a write when the command ends, and a guest that unmounts one says nothing more: ours must
         * not sit in this computer's page cache until somebody pulls it. */
        if (g_now[p].kind == SETUP_USB_STORAGE && usb_msc_flush_due(p)) {
            emu_disk_t *d = disk_usb_get(p);
            if (!d || d->host->is_guest_image || host_blockdev_flush_async(d->host)) usb_msc_flushing(p);
        }
    }
    if (g_bios_hold && (vmm_guest_os_started() || !--g_bios_hold)) { g_bios_hold = 0; settle(); g_quiet = FALSE; }
    UINT32 gen = __atomic_load_n(&g_want_gen, __ATOMIC_ACQUIRE);
    if (gen != g_seen_gen) { g_seen_gen = gen; cfg_refresh(); run = TRUE; }
    run |= __atomic_exchange_n(&g_again, 0, __ATOMIC_ACQ_REL) != 0;
    if (run) settle();
}

/* ------------------------------------------------------------------ */
/* Snapshot — what was on each port                                     */
/* ------------------------------------------------------------------ */
/* The controllers' registers and each device's state travel in their own modules; here is WHICH device it was, so that
 * a load can tell whether the thing on the port now is the one the saved guest talks to.  When it is not, the guest is
 * shown an unplug and then what is there now — the same as at a real port.  A real device (`device`) cannot be put back
 * into the state it had: always that. */
typedef struct __attribute__((packed)) {
    UINT8  kind, pad[3];
    UINT32 pool_id, pool_gen;            /* an image's write history (disk_pool.h) · 0 = not tracked */
    UINT64 sectors, ident;               /* the disk's size · its identity (image name · signature · GUID), hashed */
} port_rec_t;
static port_rec_t g_saved[PORTS];
static BOOLEAN    g_saved_valid;

static UINT64 fnv(UINT64 h, const void *p, UINTN n)
{
    for (UINTN i = 0; i < n; i++) h = (h ^ ((const UINT8 *)p)[i]) * 0x100000001B3ull;
    return h;
}

static void rec_of(int p, port_rec_t *r)
{
    memset(r, 0, sizeof *r);
    r->kind = g_now[p].kind;
    emu_disk_t *d = r->kind == SETUP_USB_STORAGE ? disk_usb_get(p) : NULL;
    if (!d) return;
    const host_disk_t *h = d->host;
    r->sectors = d->param.total_sectors;
    r->ident   = 0xCBF29CE484222325ull;
    if (h->is_guest_image) {
        const char *path = host_disk_blockdev_path(d->host), *b = path ? strrchr(path, '/') : NULL;
        if (path) r->ident = fnv(r->ident, b ? b + 1 : path, strlen(b ? b + 1 : path));
        UINT32 id, gen;
        disk_pool_slot_gen(DISK_POOL_USB(p), &id, &gen);
        r->pool_id = id; r->pool_gen = gen;
    } else if (h->is_gpt)
        r->ident = fnv(r->ident, h->gpt_disk_guid, 16);
    else {
        r->ident = fnv(r->ident, &h->mbr_disk_signature, 4);
        r->ident = fnv(r->ident, &h->mbr_volser, 4);
    }
}

static UINT32 snap_size(void) { return sizeof g_saved; }
static void snap_save(void *buf) { port_rec_t r[PORTS]; for (int p = 0; p < PORTS; p++) rec_of(p, &r[p]); memcpy(buf, r, sizeof r); }
static EFI_STATUS snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof g_saved) return EFI_COMPROMISED_DATA;
    memcpy(g_saved, buf, sizeof g_saved);
    g_saved_valid = TRUE;
    return EFI_SUCCESS;
}
static snapshot_device_ops_t snap_ops = {
    .name = "usb_ports", .magic = 0x54525055U /* 'UPRT' */, .version = 1,
    .size = snap_size, .save = snap_save, .load = snap_load,
};

void usb_ports_after_load(void)
{
    if (!g_started) return;
    for (int p = 0; p < PORTS; p++) {
        if (!g_hc[p].u && !g_hc[p].e) continue;
        BOOLEAN same = TRUE;                         /* a file from before this module: only the port's own bit says */
        if (g_saved_valid) {
            port_rec_t now;
            char why[200];
            rec_of(p, &now);
            same = now.kind != SETUP_USB_DEVICE && now.kind == g_saved[p].kind && now.sectors == g_saved[p].sectors && now.ident == g_saved[p].ident &&
                   !(now.kind == SETUP_USB_STORAGE &&
                     disk_pool_check(DISK_POOL_USB(p), g_saved[p].pool_id, g_saved[p].pool_gen, why, sizeof why));
        }
        BOOLEAN conn = hc_connected(p);
        if (g_now[p].kind && (!same || !conn)) unplug(p, " (not what the snapshot had there)");
        else if (!g_now[p].kind && conn) {
            hc_detach(p);
            serial_printf("[usb-port] %d: the %a the snapshot had there is not here\n", (INT64)(p + 1),
                          g_saved_valid ? kind_name(g_saved[p].kind) : "device");
            g_now[p].gap = GAP_TICKS;
        }
    }
    g_saved_valid = FALSE;
    usb_ports_kick();
}

void usb_ports_start(void)
{
    if (g_started) { usb_ports_kick(); return; }     /* disk_reload (Setup ▶ Discard Changes) */
    BOOLEAN any = FALSE;
    for (int p = 0; p < PORTS; p++) any |= g_hc[p].u || g_hc[p].e;
    if (!any || !setup_cfg_get()) { __atomic_store_n(&g_up, 1, __ATOMIC_RELEASE); return; }
    g_started = TRUE;
    g_boot = *setup_cfg_get();
    g_seen_gen = __atomic_load_n(&g_want_gen, __ATOMIC_ACQUIRE);
    usb_msc_start();
    usb_auto_start(g_auto);
    cfg_refresh();
    BOOLEAN has[PORTS];
    const char *want[PORTS];
    for (int p = 0; p < PORTS; p++) { has[p] = g_hc[p].u || g_hc[p].e; want[p] = dev_want(p); }
    usb_host_start(has, want, PORTS);
    g_quiet = TRUE;
    g_bios_hold = BIOS_HOLD_TICKS;
    settle();                                        /* what Setup names; the (auto) ports wait for the BIOS */
    const topology_t *t = topology_get();
    for (UINTN i = 0; t && i < TOPO_MAX_HDD; i++)
        if (t->hdd[i].present && TOPO_POS_IS_USB(t->hdd[i].ide) && want_kind(TOPO_POS_USB_INDEX(t->hdd[i].ide)) != SETUP_USB_STORAGE)
            serial_printf("[usb-port] ★hdd.%d is placed on USB port %d, but that port is not `storage` (or its controller "
                          "is off) — the disk is not seen\n", (INT64)i, (INT64)(TOPO_POS_USB_INDEX(t->hdd[i].ide) + 1));
    snapshot_register(&snap_ops);
    timer_register_bsp(tick, NULL, TICK_US);
    __atomic_store_n(&g_up, 2, __ATOMIC_RELEASE);
}
