/*
 * VIA VT6212 USB 2.0 PCI card (DESIGN-P4-CLASS §7A · E1) — the PCI side:
 * three functions of one add-in device, F0/F1 = UHCI companions, F2 = EHCI.
 *
 * Reference: VIA VT6212/VT6212L data sheet rev 1.06 (2005-12-07 ·
 * docs/ref/datasheets/VIA-VT6212-USB2-PCI-Datasheet-r1.06-2005-12) — register
 * summary pp. 8-10, descriptions pp. 11-16.
 *
 * ── 왜 VT6212 의 값인가 (Q10) ──────────────────────────────────────────────
 * 사용자 결정 (11-30) 은 «USB 2.0 = PCI 확장 카드».  추천 부품은 2002 년의 VT6202
 * 였지만 VT6202 데이터시트는 못 찾았다 — 같은 ID (3038 · 3104) 의 후속 VT6212 의
 * 데이터시트로 값을 댄다.  다른 점으로 알려진 것은 리비전 하나 (VT6202 EHCI = 51h ·
 * 2 차 출처 한 건) — USB2_CARD_REV 하나만 바꾸면 된다 (사용자 결정 전 · §0.2 Q10).
 *
 * ── 포트 ────────────────────────────────────────────────────────────────
 * 루트 포트 넷은 EHCI 와 두 UHCI 가 나눈다 (HCSPARAMS N_PCC 2 · N_CC 2): EHCI 포트
 * 1-2 ↔ UHCI #1 포트 1-2 · EHCI 3-4 ↔ UHCI #2 포트 1-2.  Setup 의 USB 포트 5-8 이
 * 카드 포트 1-4 다 (보드 포트 1-4 다음 — 보드가 몇 개든 번호는 같다).
 */

#include "guest/pci/usb2_card.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/pci_irq.h"
#include "guest/machine.h"
#include "guest/usb/uhci.h"
#include "guest/usb/ehci.h"
#include "guest/usb/usb_ports.h"
#include "config/setup_cfg.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/snapshot.h"

#define USB2_CARD_REV    0x60        /* VT6212 data sheet (both kinds of function) — Q10 */
#define USB2_FIRST_PORT  4           /* Setup's usb_port5 */

static pci_device_t *g_fn[3];
static uhci_t       *g_uhci[2];
static ehci_t       *g_ehci;

static snapshot_device_ops_t usb2_snap_ops[3];
static UINT8         g_slot = 0xFF;

UINT8 usb2_card_slot(void) { return g_slot; }

/* Common header (pp. 8-9): Status 0210h (capabilities list · medium DEVSEL), latency 16h,
 * PM capability at 80h (Rx49[0]=0: 7E0A_0001 — PMC 7E0Ah, no next), subsystem = own IDs. */
static void fn_header(pci_device_t *d, UINT16 did, UINT8 progif, UINT8 pin)
{
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x1106);
    pci_cfg_write16(c, PCI_DEVICE_ID, did);
    pci_cfg_write16(c, PCI_STATUS, 0x0210);
    c[PCI_REVISION_ID] = USB2_CARD_REV;
    c[PCI_CLASS_PROG] = progif;
    c[PCI_CLASS_DEVICE + 0] = 0x03;                  /* USB */
    c[PCI_CLASS_DEVICE + 1] = 0x0C;                  /* serial bus */
    c[PCI_LATENCY_TIMER] = 0x16;
    c[PCI_INTERRUPT_PIN] = pin;
    pci_cfg_write16(c, 0x2C, 0x1106);                /* subsystem vendor / ID */
    pci_cfg_write16(c, 0x2E, did);
    c[0x34] = 0x80;                                  /* capabilities pointer */
    c[0x80] = 0x01; c[0x81] = 0x00;                  /* PM capability, last */
    pci_cfg_write16(c, 0x82, 0x7E0A);
    pci_set_writable(d, 0x84, 0x03);                 /* PMCSR power state */
    pci_set_writable(d, PCI_LATENCY_TIMER, 0xFF);
    pci_set_writable(d, PCI_INTERRUPT_LINE, 0xFF);
    pci_set_writable(d, PCI_CACHE_LINE, 0xFF);
}

/* UHCI function (pp. 8, 11): I/O BAR at 20h (32 bytes), misc 40-4Bh, SBRN 60h = 10h,
 * legacy support C0h = 2000h (bit 13 = the IRQ's route, as on the PIIX — uhci gate). */
static BOOLEAN uhci_irq_routed(uhci_t *u) { return (u->pci->config[0xC1] & 0x20) != 0; }

static void uhci_fn(int i)
{
    pci_device_t *d = g_fn[i];
    UINT8 *c = d->config;
    fn_header(d, 0x3038, 0x00, (UINT8)(i == 0 ? PCI_INTA : PCI_INTB));
    c[0x40] = 0x40; c[0x41] = 0x10; c[0x42] = 0x03; c[0x49] = 0x0B;
    pci_set_writable(d, 0x40, 0xFF); pci_set_writable(d, 0x41, 0xFF); pci_set_writable(d, 0x42, 0xFF);
    pci_set_writable(d, 0x48, 0xFF); pci_set_writable(d, 0x49, 0xFF); pci_set_writable(d, 0x4B, 0xFF);
    c[0x60] = 0x10;
    c[0xC1] = 0x20;
    pci_set_writable(d, 0xC0, 0xBF);
    pci_set_writable(d, 0xC1, 0x20);
    pci_set_w1c(d, 0xC1, 0x8F);
    pci_set_writable(d, PCI_COMMAND, PCI_CMD_IO | PCI_CMD_BUS_MASTER);
    c[0x20] = 0x01;                                  /* I/O BAR, 32 bytes */
    pci_set_writable(d, 0x20, 0xE0);
    pci_set_writable(d, 0x21, 0xFF);
    UINT8 hi = machine_get()->ide_bmiba_decodes_16bit ? 0x00 : 0xFF;   /* §usb-ctl — as the board's UHCI */
    pci_set_writable(d, 0x22, hi);
    pci_set_writable(d, 0x23, hi);
}

static void cfg_write(pci_device_t *dev, UINT8 reg, UINT8 old_val, UINT8 new_val)
{
    (void)old_val; (void)new_val;
    if (dev == g_fn[2]) {
        if (reg == PCI_COMMAND || (reg >= PCI_BAR0 && reg < PCI_BAR0 + 4)) ehci_bar_changed(g_ehci);
        return;
    }
    for (int i = 0; i < 2; i++)
        if (dev == g_fn[i] && reg == 0xC1 && g_uhci[i]) uhci_irq_refresh(g_uhci[i]);
}

/* EHCI function (pp. 9-10, 14-16): 256-byte memory BAR at 10h, SBRN 60h = 20h, FLADJ 61h = 20h,
 * USB legacy support extended capability at 68h (EECP · HCCPARAMS) = 0000_0001 — capability 1,
 * no next, BIOS does not own it (no SMI handler here, so the OS's handoff is immediate). */
static void ehci_fn(void)
{
    pci_device_t *d = g_fn[2];
    UINT8 *c = d->config;
    fn_header(d, 0x3104, 0x20, PCI_INTC);
    c[0x48] = 0xA0; c[0x49] = 0x20; c[0x4B] = 0x09; c[0x51] = 0x5A;
    pci_cfg_write16(c, 0x5A, 0x4444);
    for (UINT8 r = 0x40; r <= 0x4B; r++) if (r != 0x4A && (r < 0x44 || r > 0x47)) pci_set_writable(d, r, 0xFF);
    pci_set_writable(d, 0x51, 0xFF); pci_set_writable(d, 0x5A, 0xFF); pci_set_writable(d, 0x5B, 0xFF);
    c[0x60] = 0x20;                                  /* SBRN: USB 2.0 */
    c[0x61] = 0x20;                                  /* FLADJ */
    pci_set_writable(d, 0x61, 0x3F);
    pci_set_writable(d, 0x62, 0xFF); pci_set_writable(d, 0x63, 0xFF);   /* port wake capability */
    c[0x68] = 0x01;                                  /* USBLEGSUP: capability ID 1 */
    pci_set_writable(d, 0x6A, 0x01);                 /* HC BIOS owned semaphore */
    pci_set_writable(d, 0x6B, 0x01);                 /* HC OS owned semaphore */
    pci_set_writable(d, 0x6C, 0xFF); pci_set_writable(d, 0x6D, 0xE0);  /* USBLEGCTLSTS enables */
    pci_set_w1c(d, 0x6F, 0xE0);
    pci_set_writable(d, PCI_COMMAND, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);
    c[0x10] = 0x00;                                  /* 32-bit memory BAR, 256 bytes */
    pci_set_writable(d, 0x11, 0xFF); pci_set_writable(d, 0x12, 0xFF); pci_set_writable(d, 0x13, 0xFF);
}

static void ehci_config_loaded(pci_device_t *dev) { (void)dev; if (g_ehci) ehci_bar_changed(g_ehci); }

void usb2_card_init(void)
{
    const setup_cfg_t *sc = setup_cfg_get();
    if (!sc || !sc->usb2_card || machine_get()->bus != MACHINE_BUS_PCI) return;
    UINT8 slot = machine_pci_free_slot();
    if (slot == 0xFF) { serial_print("[USB2] no free PCI slot — card not fitted\n"); return; }
    pci_device_t *parent = machine_pci_slot_parent();
    for (int f = 0; f < 3; f++) {
        g_fn[f] = pci_add_device_behind(parent, slot, (UINT8)f);
        if (!g_fn[f]) { serial_print("[USB2] PCI table full — card not fitted\n"); return; }
        g_fn[f]->write_cb = cfg_write;
    }
    g_slot = slot;
    uhci_fn(0);
    uhci_fn(1);
    ehci_fn();
    /* ★A multi-function device says so in function 0's header type (bit 7) — the data sheet's
     * summary prints 00h, but a scan stops at function 0 without it (every VT62xx card reads 80h). */
    g_fn[0]->config[PCI_HEADER_TYPE] = 0x80;
    g_fn[2]->on_config_loaded = ehci_config_loaded;   /* §pci-loaded — the MMIO window follows the loaded BAR */

    static const char *const un[2] = { "USB2-UHCI1", "USB2-UHCI2" };
    for (int i = 0; i < 2; i++) {
        g_uhci[i] = uhci_create(g_fn[i], 4, (UINT8)(i == 0 ? PCI_INTA : PCI_INTB), un[i]);
        if (g_uhci[i]) g_uhci[i]->irq_routed = uhci_irq_routed;
    }
    g_ehci = ehci_create(g_fn[2], PCI_INTC, "USB2-EHCI", 0x00002204u, 0x00006872u);
    if (!g_ehci) return;
    for (int n = 0; n < EHCI_PORTS; n++) ehci_set_companion(g_ehci, n, g_uhci[n / 2], n % 2);
    ehci_reset(g_ehci);                              /* ports → companions (CONFIGFLAG 0) */
    for (int n = 0; n < EHCI_PORTS; n++) usb_ports_add_ehci(USB2_FIRST_PORT + n, g_ehci, n);   /* usb_ports.c plugs in */
    for (int i = 0; i < 3; i++) snapshot_register(&usb2_snap_ops[i]);
    serial_printf("[USB2] VT6212 USB 2.0 card in slot %x (bus behind %a)\n", (UINT64)slot,
                  parent ? "the hub bridge" : "host");
}

/* ================================================================== */
/* Snapshot — one module per function                                  */
/* ================================================================== */
static UINT32 uhci_sz(void) { return uhci_snap_size(); }
static UINT32 ehci_sz(void) { return ehci_snap_size(); }
static void u1_save(void *b) { uhci_snap_save(g_uhci[0], b); }
static void u2_save(void *b) { uhci_snap_save(g_uhci[1], b); }
static void e_save(void *b)  { ehci_snap_save(g_ehci, b); }
static EFI_STATUS u1_load(const void *b, UINT32 n) { return uhci_snap_load(g_uhci[0], b, n); }
static EFI_STATUS u2_load(const void *b, UINT32 n) { return uhci_snap_load(g_uhci[1], b, n); }
static EFI_STATUS e_load(const void *b, UINT32 n)  { return ehci_snap_load(g_ehci, b, n); }

static snapshot_device_ops_t usb2_snap_ops[3] = {
    { .name = "usb2_uhci1", .magic = 0x31553255U /* 'U2U1' */, .version = 1, .size = uhci_sz,
      .fingerprint = NULL, .save = u1_save, .load = u1_load },
    { .name = "usb2_uhci2", .magic = 0x32553255U /* 'U2U2' */, .version = 1, .size = uhci_sz,
      .fingerprint = NULL, .save = u2_save, .load = u2_load },
    { .name = "usb2_ehci",  .magic = 0x45483255U /* 'U2HE' */, .version = 1, .size = ehci_sz,
      .fingerprint = NULL, .save = e_save, .load = e_load },
};
