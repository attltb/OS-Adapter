/*
 * Intel 82371SB (PIIX3) USB Host Controller — Device 0:1.2
 *
 * Reference: 86Box chipset/intel_piix.c (the function-2 config block) and
 * usb.c (the UHCI register file).  Datasheet: Intel 82371SB, §5 "USB Host
 * Controller"; UHCI Design Guide rev 1.1 for the register semantics.
 *
 * ── 왜 지금 이것이 들어오나 ───────────────────────────────────────────────
 * 측정으로 나왔다.  2026-08-21, install-kor-realbios-firstboot-virge 의 POST
 * 창을 양축으로 대조하니 오라클만 밟는 포트가 한 무리 있었다 —
 * 0xE400/E402/E404/E406/E408.  그 자리의 임자가 00:01.2 였고, 우리 쪽에서는
 * reg 00 이 0xFFFFFFFF, 즉 **그 함수가 없었다**.
 *
 * ★그것으로 끝이 아니라 연쇄가 있었다: USB 가 없으니 BIOS 의 I/O 할당이
 * 밀려서 우리 NE2000 은 0xE401 을, 오라클은 0xE001 을 받았다.  «장치 하나가
 * 없다» 는 그 장치에서 멈추지 않고 뒤따르는 자원 배치를 통째로 옮긴다.
 *
 * ── 스코프: PCI 함수 껍데기 — 컨트롤러는 guest/usb/uhci.c (DESIGN-P4-CLASS U1) ──
 * 전송(TD/QH 실행, 프레임 리스트 순회)은 여기 없다.  붙은 장치가 없으므로
 * 실행할 스케줄도 없고, 없는 것을 도는 척하는 코드는 COM/LPT 때와 같은 이유로
 * 짜지 않는다 — 포트가 정직하면 게스트의 열거는 성립한다.  백엔드가 생기면
 * 이 파일의 레지스터 파일 위에 얹으면 된다.
 */

#include "guest/pci/piix3_usb.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/pci_irq.h"   /* PCI_INTD */
#include "guest/machine.h"       /* machine_get — 16-bit BAR decode (§usb-ctl) */
#include "guest/usb/uhci.h"
#include "guest/usb/usb_ports.h"
#include "config/setup_cfg.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/snapshot.h"

static pci_device_t *usb_dev;
static uhci_t       *usb_hc;       /* the controller behind BAR4 — guest/usb/uhci.c */

/* P3 — the ICH2's two controllers (1F.2 · 1F.4): [0] = USB #1 (root ports 0-1) · [1] = USB #2 (ports 2-3). */
static pci_device_t *ich2_usb_dev[2];
static uhci_t       *ich2_usb_hc[2];

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t piix3_usb_snap_ops;
static snapshot_device_ops_t ich2_usb_snap_ops[2];

/* ================================================================== */
/* PCI function                                                        */
/* ================================================================== */

void piix3_usb_set_enabled(BOOLEAN on)
{
    if (!usb_dev) return;
    if (!!on == !!usb_dev->present) return;
    pci_set_present(usb_dev, on);
    debug_printf(DBG_CLS_PCI, "[PIIX3-USB] function %a (CR6A bit4)\n",
                 on ? "enabled" : "hidden");
}

/* §uhci-legsup — LEGSUP bit 13 (USBPIRQDEN) «prevents the USB controller
 * from generating an interrupt» (UHCI 1.1 §5.2.1): the PIIX's gate on the
 * controller's pin.  The ICH2's USB_LEGKEY (290687 §11.1.15) is the same
 * register at the same place — bit 13 USBPIRQEN, default 2000h. */
static BOOLEAN piix3_usb_irq_routed(uhci_t *u)
{
    return (u->pci->config[0xC1] & 0x20) != 0;
}

static uhci_t *usb_hc_of(pci_device_t *dev)
{
    if (dev == usb_dev) return usb_hc;
    for (int i = 0; i < 2; i++)
        if (dev == ich2_usb_dev[i]) return ich2_usb_hc[i];
    return NULL;
}

static void piix3_usb_config_write(pci_device_t *dev, UINT8 reg, UINT8 old_val, UINT8 new_val)
{
    (void)old_val; (void)new_val;
    uhci_t *hc = usb_hc_of(dev);
    if (reg == 0xC1 && hc) uhci_irq_refresh(hc);
}

/* The config bytes the PIIX3 USB function and the ICH2's two share: identity, Command, the legacy register
 * (LEGSUP / USB_LEGKEY — same layout), and the 32-byte I/O BAR at 20h. */
static void usb_fn_config(pci_device_t *d, UINT16 devid, UINT8 rev, UINT8 pin)
{
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x8086);
    pci_cfg_write16(c, PCI_DEVICE_ID, devid);
    pci_cfg_write16(c, PCI_STATUS,    0x0280);   /* fast back-to-back, medium DEVSEL */
    c[PCI_REVISION_ID] = rev;
    c[PCI_CLASS_PROG]  = 0x00;                   /* UHCI */
    c[PCI_CLASS_DEVICE + 0] = 0x03;              /* sub-class: USB */
    c[PCI_CLASS_DEVICE + 1] = 0x0C;              /* base class: serial bus */
    c[PCI_INTERRUPT_PIN]    = pin;
    c[0xC1] = 0x20;                              /* USB legacy support */

    /* Command: I/O space + bus master are the guest's to set. */
    pci_set_writable(d, PCI_COMMAND, PCI_CMD_IO | PCI_CMD_BUS_MASTER);
    pci_set_writable(d, PCI_LATENCY_TIMER, 0xFF);
    pci_set_writable(d, PCI_INTERRUPT_LINE, 0xFF);
    /* §uhci-legsup — LEGSUP (C0-C1h, default 2000h), UHCI 1.1 §5.2.1:
     *   15 A20PTS R/WC · 14 rsvd · 13 USBPIRQDEN R/W · 12 USBIRQS RO ·
     *   11:8 trap status (64h W/R, 60h W/R) R/WC · 7 SMIEPTE R/W · 6 PSS RO ·
     *   5 A20PTEN R/W · 4:0 SMI enables R/W.
     * It used to be a plain R/W pair: SeaBIOS's reset write of 8F00h
     * (USBLEGSUP_RWC, «clear the status bits») then SET the status bits and
     * cleared 13 — the USB IRQ's route to PIRQD.  The legacy (SMI) hardware
     * itself is not modelled — nothing sets the status bits — so this is the
     * register's shape only; 13 gates the IRQ (piix3_usb_irq_routed · U2). */
    pci_set_writable(d, 0xC0, 0xBF);
    pci_set_writable(d, 0xC1, 0x20);
    pci_set_w1c     (d, 0xC1, 0x8F);

    /* BAR4 (config 0x20) — 32 I/O bytes.  `[0x20] = 0x01` is the I/O-space
     * indicator the reference plants at reset; the sizing read-back the BIOS
     * does then returns 0xFFE1, which is where the 32 comes from. */
    c[0x20] = 0x01;
    /* ★사이징은 «쓰기 마스크» 로 표현된다.  BIOS 는 BAR 에 all-ones 를 쓰고
     * 되읽어 고정 비트에서 크기를 읽는데, 마스크를 안 세우면 되읽기가 0x01 로
     * 돌아와 «크기를 못 재는 BAR» 가 되고 BIOS 는 그 자원을 배정하지 않는다
     * (실측: 0xE400 대역 접근 0건).  32 바이트 → 하위 5 비트 고정 → 0x20 의
     * 쓰기 마스크는 0xE0 이고 되읽기는 0xFFE1 — 오라클과 같은 값이다.
     * 상위 16 비트는 읽기전용: PC 의 I/O 공간은 16 비트다. */
    pci_set_writable(d, 0x20, 0xE0);
    pci_set_writable(d, 0x21, 0xFF);
    /* §usb-ctl — the upper half is the same machine property as the IDE BMIBA
     * next door (machine.h ide_bmiba_decodes_16bit, piix3_ide.c): the period
     * part decodes 16 bits and reads 0 there (oracle 0x0000FFE1, what the
     * Award ROM sizes); SeaBIOS needs all-ones or it sizes this 32-byte BAR at
     * ~4 GB and panics «PCI: out of I/O address space» — which is what the
     * product board did the first time Onboard USB showed it (U0, 11-27). */
    {
        UINT8 hi = machine_get()->ide_bmiba_decodes_16bit ? 0x00 : 0xFF;
        pci_set_writable(d, 0x22, hi);
        pci_set_writable(d, 0x23, hi);
    }
    d->write_cb = piix3_usb_config_write;
}

/* The board's root ports `first` … first+n-1 of Setup are `hc`'s ports 0 … n-1; what is on them is usb_ports.c's.
 * Only with the board's USB on: a hidden controller has nobody reading it. */
static void usb_add_ports(uhci_t *hc, int first, int n)
{
    const setup_cfg_t *sc = setup_cfg_get();
    if (!hc || !sc || !sc->usb_controller) return;
    for (int k = 0; k < n; k++) usb_ports_add_uhci(first + k, hc, k);
}

void piix3_usb_init(void)
{
    usb_dev = pci_add_device(0, 1, 2);
    if (!usb_dev) return;

    usb_fn_config(usb_dev, 0x7020, 0x01, PCI_INTD);   /* 82371SB PIIX3 USB · INTD */
    usb_dev->config[0x6A] = 0x01;

    usb_hc = uhci_create(usb_dev, 4, PCI_INTD, "PIIX3-USB");
    if (usb_hc) usb_hc->irq_routed = piix3_usb_irq_routed;
    usb_add_ports(usb_hc, 0, 2);

    /* ★PIIX3 powers up with this function INVISIBLE.  The BIOS enables it by
     * writing function 0's CR 0x6A bit 4 (86Box intel_piix.c: `max_func = 1 +
     * !!(val & 0x10)`), and our own axis diff shows the guest watching for
     * exactly that transition — the oracle's 00:01.2 reg 00 reads 0xFFFFFFFF
     * first and 0x70208086 afterwards.  Registering it present would skip a
     * state the BIOS tests. */
    pci_set_present(usb_dev, FALSE);

    snapshot_register(&piix3_usb_snap_ops);
}

/* ================================================================== */
/* P3 — ICH2 USB #1 / #2 (82801BA · 00:1F.2 2442h · 00:1F.4 2444h)     */
/* ================================================================== */
/* 290687 §11.1: the PIIX3 function's register set (above) + SB_RELNUM 60h = 10h (RO) · USB_RES C4h (bits 1:0
 * R/W — resume enables, stored).  RID 05h = the stepping the other ICH2 functions report.
 *
 * ★Interrupt pin: table 11-1 prints 03h (INTC) for BOTH functions, and §11.1.13 says the 03h «in Function 2»
 * means PIRQD# — which 03h is not (03h = INTC), while the ICH2-M row gives F2 04h.  The routing tables decide
 * it: $PIR and ACPI _PRT route by (device, pin), never by function, so two functions of 1F sharing INTC could
 * not reach PIRQD and PIRQH as table 5-49 (USB #1 → PIRQD · USB #2 → PIRQH) and §11.1.13 say they do.
 * → F2 = INTD (04h) → PIRQD · F4 = INTC (03h) → PIRQH, the rows board_i845.inc already carries.
 *
 * Unlike the PIIX3 the functions are ON at reset; the BIOS turns them off with the LPC's FUNC_DIS (F2h bit 2
 * F2_Disable · bit 4 F4_Disable, §9.1.35) — ich2_usb_func_dis. */
void ich2_usb_init(void)
{
    static const struct { UINT8 func; UINT16 did; UINT8 pin; const char *name; } fn[2] = {
        { 2, 0x2442, PCI_INTD, "ICH2-USB1" },
        { 4, 0x2444, PCI_INTC, "ICH2-USB2" },
    };
    for (int i = 0; i < 2; i++) {
        pci_device_t *d = pci_add_device(0, 0x1F, fn[i].func);
        if (!d) return;
        ich2_usb_dev[i] = d;
        usb_fn_config(d, fn[i].did, 0x05, fn[i].pin);
        d->config[0x60] = 0x10;                       /* SB_RELNUM: USB 1.0 */
        pci_set_writable(d, 0xC4, 0x03);              /* USB_RES */
        ich2_usb_hc[i] = uhci_create(d, 4, fn[i].pin, fn[i].name);
        if (ich2_usb_hc[i]) ich2_usb_hc[i]->irq_routed = piix3_usb_irq_routed;
        snapshot_register(&ich2_usb_snap_ops[i]);
    }
    /* Setup's root ports 1-2 are USB #1's, 3-4 USB #2's (P3b). */
    usb_add_ports(ich2_usb_hc[0], 0, 2);
    usb_add_ports(ich2_usb_hc[1], 2, 2);
}

/* LPC FUNC_DIS (F2h) — bit 2 hides 1F.2, bit 4 hides 1F.4. */
void ich2_usb_func_dis(UINT8 func_dis_lo)
{
    for (int i = 0; i < 2; i++) {
        pci_device_t *d = ich2_usb_dev[i];
        if (!d) continue;
        BOOLEAN on = (func_dis_lo & (i ? 0x10 : 0x04)) == 0;
        if (!!on == !!d->present) continue;
        pci_set_present(d, on);
        debug_printf(DBG_CLS_PCI, "[ICH2-USB%d] function %a (FUNC_DIS)\n", (UINT64)(i + 1),
                     on ? "enabled" : "disabled");
    }
}

/* ================================================================== */
/* Snapshot — the UHCI register file                                   */
/* ================================================================== */
/*
 * 32 바이트, 그 이상도 이하도 아니다.
 *
 * BAR 베이스와 «I/O 를 디코드하나» 는 여기 없다 — 그것은 PCI config 이고 pci
 * 모듈이 이미 싣는다.  함수가 버스에 보이나(§func-present)도 마찬가지로 그쪽
 * 몫이다(pci_emu.c, 장치 엔트리의 flags 비트 0).  같은 사실을 두 모듈이 실으면
 * 둘이 어긋나는 날이 오고, 그때 어느 쪽이 옳은지 말해 줄 사람이 없다.
 *
 * ★이 모듈이 늦게 생겼다는 것 자체가 기록해 둘 값어치가 있다: 장치를 새로
 * 넣으면서 스냅샷 커버리지를 빼먹으면, 세이버와 로더가 **같은 구멍을 공유**하므로
 * 왕복 게이트가 조용히 통과한다.  증상은 훨씬 뒤에 «로드 후 USB 가 사라졌다» 로
 * 나온다.  새 장치의 체크리스트에 이 파일을 넣어라.
 */
static UINT32 piix3_usb_snap_size_fn(void) { return uhci_snap_size(); }

static void piix3_usb_snap_save(void *buf)
{
    uhci_snap_save(usb_hc, buf);
}

static EFI_STATUS piix3_usb_snap_load(const void *buf, UINT32 size)
{
    return uhci_snap_load(usb_hc, buf, size);
}

static snapshot_device_ops_t piix3_usb_snap_ops = {
    .name        = "piix3_usb",
    .magic       = 0x20425355U,    /* 'USB ' */
    .version     = 1,
    .size        = piix3_usb_snap_size_fn,
    .fingerprint = NULL,
    .save        = piix3_usb_snap_save,
    .load        = piix3_usb_snap_load,
};

/* P3 — one module per ICH2 controller (the same payload as the PIIX3's). */
static void ich2_usb1_snap_save(void *buf) { uhci_snap_save(ich2_usb_hc[0], buf); }
static void ich2_usb2_snap_save(void *buf) { uhci_snap_save(ich2_usb_hc[1], buf); }
static EFI_STATUS ich2_usb1_snap_load(const void *buf, UINT32 size) { return uhci_snap_load(ich2_usb_hc[0], buf, size); }
static EFI_STATUS ich2_usb2_snap_load(const void *buf, UINT32 size) { return uhci_snap_load(ich2_usb_hc[1], buf, size); }

static snapshot_device_ops_t ich2_usb_snap_ops[2] = {
    { .name = "ich2_usb1", .magic = 0x31425355U /* 'USB1' */, .version = 1, .size = piix3_usb_snap_size_fn,
      .fingerprint = NULL, .save = ich2_usb1_snap_save, .load = ich2_usb1_snap_load },
    { .name = "ich2_usb2", .magic = 0x32425355U /* 'USB2' */, .version = 1, .size = piix3_usb_snap_size_fn,
      .fingerprint = NULL, .save = ich2_usb2_snap_save, .load = ich2_usb2_snap_load },
};
