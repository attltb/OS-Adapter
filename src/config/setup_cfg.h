#ifndef FS_SETUP_CFG_H
#define FS_SETUP_CFG_H

#include <efi.h>
#include "driver/hotkey.h"
#include "config/devcfg.h"

/*
 * Hypervisor / guest configuration policies that don't fit in
 * topology (= "what slots/devices exist") or boot_cfg (= "boot
 * priority").  Stored as a text INI file at /SETUP.INI on the
 * metadata FAT partition.
 *
 * Conceptual scope: behaviour knobs that the user toggles in the
 * Setup utility but which don't define hardware structure.  Examples:
 *   - USB auto-mount routing policy (master + per-class sub-toggles).
 *   - Network adapter enable.
 *   - Vintage POST screen options (cert-mark gating).
 *   - Display compositor policy (stretch mode, scale cap).
 *   - (future) Sound enable, hotkey bindings, etc.
 *
 * Authority model: same as boot_cfg / topology — disk image is
 * authoritative at runtime; experiment ini seeds it at build time
 * via make-machine-dir.sh and never re-reads after.
 */

/* postfx stretch policy — how guest_surface / hypervisor_surface gets
 * mapped onto the host fb.  Applied live (next frame) at Save&Continue.  */
typedef enum {
    STRETCH_MODE_INTEGER = 0,    /* nearest-neighbor integer scale + center  */
    STRETCH_MODE_STRETCH,        /* fill fb, ignore aspect                   */
    STRETCH_MODE_FIT,            /* preserve aspect, fractional scale        */
} stretch_mode_t;

/* Cap on integer scale factor — relevant only when stretch_mode = INTEGER.
 * Auto = max possible.  Useful on very large fb (4K) where 5x is too big. */
typedef enum {
    SCALE_CAP_AUTO = 0,
    SCALE_CAP_1X,
    SCALE_CAP_2X,
    SCALE_CAP_3X,
    SCALE_CAP_4X,
} scale_cap_t;

/* CRT effect strength (per knob — Scanline / RGB Mask).  Off = that
 * sub-effect bypassed.  Subjective levels mapped in postfx.c to dim
 * multipliers (Q.8): Light 224 / Medium 192 / Strong 160. */
typedef enum {
    CRT_STRENGTH_OFF = 0,
    CRT_STRENGTH_LIGHT,
    CRT_STRENGTH_MEDIUM,
    CRT_STRENGTH_STRONG,
} crt_strength_t;

/* One guest monitor: which host monitor it is, and how the guest's picture is
 * scaled and filtered on it (Main ▶ Host Displays ▶ Guest Monitor-N ▶ Settings). */
#define GUEST_MONITORS 2
#define SETUP_VHOST_USER_N     2   /* §v5 — vhost_user1 … */

typedef struct {
    /* Host monitor — a PREFERENCE (host/display_pref.h): "edid:<id>,conn:<connector>"
     * tried in order, then the first connected monitor; "" = (auto);
     * "none" = (none) — this guest monitor is on no host monitor.  By monitor
     * first so a machine folder that travels (boot USB) finds its monitor on
     * any connector, and lands on (auto) — never on nothing — on a computer
     * without it.  The Phase-1 splash rides the firmware framebuffer regardless. */
    char            host[96];
    stretch_mode_t  stretch_mode;
    scale_cap_t     scale_cap;
    /* Bilinear smoothing for fractional/non-integer scaling (Stretch /
     * Fit).  OFF = nearest-neighbor (sharp pixels).  Ignored when
     * stretch_mode = INTEGER (always pixel-doubled). */
    BOOLEAN         aa_enabled;
    /* CRT effect — master toggle + per-knob strength.  Master OFF
     * bypasses the per-pixel CRT math entirely.  Per-knob OFF leaves
     * that sub-effect inert while the other still applies. */
    BOOLEAN         crt_enabled;
    crt_strength_t  crt_scanline;
    crt_strength_t  crt_mask;
} guest_monitor_cfg_t;

/* The guest monitor video card `card` is cabled to: card 0 (`video`) to
 * video_monitor, card 1 (`video2`, §dual-head) to the other one — the one place
 * that mapping lives (a Video Card 2 Monitor row would change only this). */
#define CARD_MON_IDX(cfg, card) \
    ((((cfg).video_monitor < GUEST_MONITORS ? (cfg).video_monitor : 0u) ^ ((card) & 1u)) & 1u)
UINT32 guest_view_card(void);   /* render/guest_view.c — the card the host display shows */
/* §mon-model — guest monitor `mon`'s SETUP.INI value (monitor_edid · monitor2_edid) */
#define GUEST_MON_EDID(cfg, mon) \
    (((mon) == 1u && (cfg).monitor2_edid[0]) ? (cfg).monitor2_edid : (cfg).monitor_edid)
#define MON_IDX(cfg) CARD_MON_IDX(cfg, guest_view_card())
/* The guest monitor the runtime shows (the shown video card's — §dual-head: the
 * Switch Guest Monitor hotkey picks the card) — its settings drive the picture,
 * the hotkeys and the quick menus. */
#define SHOWN_MON(cfg) ((cfg).mon[MON_IDX(cfg)])

/* Debug-output sink routing — where bytes from serial_putc / debug ports
 * land on the host.  Applies after the per-port enable filter (LOG_SRC_E9
 * / LOG_SRC_402); hypervisor self output (LOG_SRC_HV) is unfiltered at
 * the port level but still subject to this sink choice. */
typedef enum {
    DEBUG_OUTPUT_BOTH = 0,       /* standard output + in-memory log (default) */
    DEBUG_OUTPUT_LOG,            /* in-memory log only (Host Log viewer) */
    DEBUG_OUTPUT_COM1,           /* standard output only.  The ini word stays "com1": it reaches a serial port only
                                  * where the kernel console is one (console=ttyS0 — test images; installs: ttynull) */
} debug_output_t;

/* §vidcap — Tools ▶ Video Capture (DESIGN-VIDEO-CAPTURE §3).  Index 0 = the default. */
enum { VCAP_FRAME_FIXED = 0, VCAP_FRAME_FOLLOW_NEW, VCAP_FRAME_FOLLOW_ONE };
enum { VCAP_CANVAS_1440 = 0, VCAP_CANVAS_960, VCAP_CANVAS_1920, VCAP_CANVAS_2880 };
enum { VCAP_ASPECT_43 = 0, VCAP_ASPECT_SQUARE };
enum { VCAP_SCALE_SHARP = 0, VCAP_SCALE_NEAREST, VCAP_SCALE_BILINEAR };
enum { VCAP_RATE_GUEST = 0, VCAP_RATE_60, VCAP_RATE_30 };
enum { VCAP_Q_HIGH = 0, VCAP_Q_STANDARD, VCAP_Q_LOSSLESS };
enum { VCAP_SRC_AUTO = 0, VCAP_SRC_MON1, VCAP_SRC_MON2 };
enum { VCAP_FMT_MKV = 0, VCAP_FMT_MP4 };
enum { VCAP_FX_OFF = 0, VCAP_FX_SAME };
typedef struct {
    UINT8   frame_size, canvas, aspect, scaling, frame_rate, quality, source, file_format, effects;
    BOOLEAN rec_indicator;          /* Show REC Indicator — default on */
} vcap_cfg_t;
/* The rows of Tools ▶ Video Capture (Setup) and Settings ▶ Video Capture (Manager): the
 * label · help · choices in display order with the field value each.  Index = the row id
 * (Setup's DV_VCAP_FIRST + i); `off` = the field in vcap_cfg_t. */
#define VCAP_HELP_FRAME \
    "Fixed Canvas: one size, every mode scaled into it.  Follow: the guest's own size - " \
    "New Files: a file per mode.  One File: resizes inside one file (editors may balk)."
#define VCAP_HELP_CANVAS \
    "The video's size with Fixed Canvas."
#define VCAP_HELP_ASPECT \
    "4:3 (CRT): every mode fills a 4:3 screen, like a period monitor.  Square Pixels: " \
    "guest pixels stay square."
#define VCAP_HELP_SCALING \
    "Sharp: whole-number enlargement, then smooth for the rest - even pixels.  Nearest: " \
    "hard, uneven pixels.  Bilinear: smooth all over."
#define VCAP_HELP_RATE \
    "Guest Refresh: a frame for each new picture the guest draws - smooth 70 Hz " \
    "scrolling.  60 / 30: a fixed rate, for video editors."
#define VCAP_HELP_QUALITY \
    "High: no visible loss.  Standard: smaller files.  Lossless: every pixel exact - " \
    "very large files."
#define VCAP_HELP_SOURCE \
    "Which guest monitor is recorded.  (auto): the one on this computer's screen."
#define VCAP_HELP_REC \
    "The red REC mark with the recording time, top left.  Never in the video."
#define VCAP_HELP_FORMAT \
    "MKV: plays even if the recording was cut off; lossless sound.  MP4: for video editors " \
    "(Premiere, iMovie); AAC sound."
#define VCAP_HELP_EFFECTS \
    "Off: the clean picture.  Same as Display: the CRT, scanline and RGB mask effects of " \
    "that monitor (Main > Host Displays) go into the video too."
#define VCAP_ROW_SOURCE 6
typedef struct { const char *title; const char *help; UINT8 off; UINT8 n; const char *lab[4]; UINT8 val[4]; } vcap_row_t;
extern const vcap_row_t vcap_rows[10];

/* (auto) — a MACHINE's field that takes the user's own value (OS Adapter Manager ▶ Settings ▶
 * Video Capture · config/pref_cfg.h · DESIGN-SETUP-LAYOUT §4.2).  Every field but `source`
 * (Source Monitor is about the machine's own cards; its VCAP_SRC_AUTO is a value, not this). */
#define VCAP_AUTO 0xFF
/* The code's own values — the user layer's factory defaults. */
void vcap_cfg_defaults(vcap_cfg_t *v);
/* [video_capture] lines — "key = value\n" each, "auto" for VCAP_AUTO.  with_source: the
 * source_monitor line too (a machine's — the user layer has no Source Monitor).  Returns the length. */
UINTN vcap_cfg_ini(const vcap_cfg_t *v, BOOLEAN with_source, char *out, UINTN cap);
/* One [video_capture] line into *v.  allow_auto: "auto" → VCAP_AUTO (a machine's file).
 * FALSE = not a known key / value (logged by the caller). */
BOOLEAN vcap_cfg_parse(const char *key, const char *val, vcap_cfg_t *v, BOOLEAN allow_auto);

/* Guest video adapter selection — which emulated SVGA card the guest
 * sees.  Cirrus GD5446 is the default; S3 ViRGE/DX is the alternative
 * required for Korean Windows 3.1 256-color, which is authentically
 * incompatible with the generic-SVGA / Cirrus 256-color path.  The card
 * is instantiated once in guest_machine_init, so a change takes effect
 * across a cold reset. */
typedef enum {
    VIDEO_CARD_CIRRUS_GD5446 = 0,
    VIDEO_CARD_S3_VIRGE_DX   = 1,
    VIDEO_CARD_S3_TRIO64     = 2,   /* fully emulated in-app: identity 5333:8811 /
                                     * CR2D-2E 88-11, the shared S3 device layer,
                                     * the legacy Enhanced Commands engine and its
                                     * 0xA0000 old-MMIO alias, and our own open
                                     * VBIOS (vgasrc/s3trio64.c).  The 86Box oracle
                                     * for it is gfxcard=s3_trio64_pci. */
    VIDEO_CARD_STD           = 3,   /* ★product default — the «basic card»: Bochs/QEMU std-VGA
                                     * (PCI 1234:1111, DISPI 0x1CE/0x1CF, SeaVGABIOS bochsvga).
                                     * The only card that advertises VBE 3.0 + LFB; the three
                                     * period cards answer VBE 1.2 like their ROMs
                                     * (docs/device/VBE-ROM-DIFF.md).  No 86Box counterpart. */
    VIDEO_CARD_VOODOO3       = 4,   /* 3dfx Voodoo3 2000 PCI (Banshee-class · 16 MB) — being built
                                     * (docs/device/DESIGN-P4-CLASS.md §4); until V1 lands it
                                     * falls back to Standard VGA in vga_device_pci_init. */
    VIDEO_CARD_BOCHS_DISPLAY = 5,   /* §v2 — QEMU bochs-display: DISPI framebuffer, no legacy VGA */
    VIDEO_CARD_VIRTIO_VGA    = 6,   /* §v2 — QEMU virtio-vga: std VGA + virtio-gpu 2D */
    VIDEO_CARD_VMWARE_SVGA   = 7,   /* §x3 — VMware SVGA II (2D): std VGA + the SVGA register file · FIFO (vmsvga.c) */
} video_card_t;

/* R4 System Configurations table — display-string values for the cells
 * in the post-SeaBIOS / pre-OS Award POST screen.  Each field is either
 * the literal string "auto" (resolved at table-paint time via
 * sysconfig_resolve to the live host-derived value) or a verbatim
 * vintage label the user wants to display (e.g. "PENTIUM-S" / "75").
 *
 * Auto-able fields default to "auto" (host passthrough).  Fields with
 * no host source (DRAM rows, ports — until UART/LPT emul exists)
 * default to "None".  See docs/platform/DESIGN-PRE-VM-SETUP.md R4. */
#define SYSCONFIG_VAL_LEN 24

typedef struct {
    char cpu_type       [SYSCONFIG_VAL_LEN];
    char cpu_clock_mhz  [SYSCONFIG_VAL_LEN];
    char cache_memory   [SYSCONFIG_VAL_LEN];
    char edo_dram_rows  [SYSCONFIG_VAL_LEN];
    char serial_ports   [SYSCONFIG_VAL_LEN];
    char parallel_ports [SYSCONFIG_VAL_LEN];
} sysconfig_cfg_t;

typedef struct {
    /* Guest RAM (MB).  Resolved at boot before pmm_alloc of guest memory;
     * change is applied across a UEFI cold reset (Save Changes and Reset).
     * Floor is 8 — below that SeaBIOS' 16MB ZoneHigh reservation falls
     * to the 256KB fallback, which is too tight for our option-ROM stack
     * (SeaVGABIOS + NVMe + AHCI + xHCI + custom).  Ceiling is the host's
     * available pmm pool (currently sized at build time).               */
    UINT32   ram_mb;

    /* USB auto-mount policy.  Master toggle plus two sub-toggles that
     * decide whether content-classified USB sticks (floppy / CD) get
     * routed to FDD/CD slots.  Master OFF hides all USB sticks from
     * the guest entirely (including the IDE-slot HDD passthrough
     * menu).  Sub OFF: that class falls through to the HDD path
     * (visible in the IDE menu for manual binding — an HDD slot never
     * auto-mounts, 2026-11-18). */
    BOOLEAN  usb_auto_mount;     /* master */
    BOOLEAN  usb_auto_floppy;    /* route looks_floppy USB -> FDD */
    UINT8    cd_model_old;       /* [storage] cd_model = cd | dvd | writer (cd_type_t · 0 = not there) — from before each drive had its
                                  * own type (TOPOLOGY.INI [cd.N] type): what a [cd.N] without one is.  Kept as read, never set. */
    BOOLEAN  usb_auto_cd;        /* route looks_cd     USB -> CD  */
    /* Where snapshots and captures (screenshots) go — an absolute host path, or
     * empty = the machine folder's own SNAPSHOT/ · SCREENSHOT/
     * (docs/platform/DESIGN-INSTALL-LAYOUT.md).  [storage] snapshot_dir / capture_dir. */
    char     snapshot_dir[256];
    char     capture_dir[256];

    /* Legacy port presence — the COM/LPT ports a period Super I/O provides.
     *   serial_enabled   : COM1 (0x3F8/IRQ4) + COM2 (0x2F8/IRQ3), 16550A.
     *   parallel_enabled : LPT1 (0x378/IRQ7), SPP + ECP.
     *
     * ★These describe the CHASSIS, not a connected device.  A port with
     * nothing plugged into it is a first-class state (it answers reads with
     * its floating/idle defaults), which is what lets the guest DETECT the
     * port at all — POST's "Serial Port(s)" line and Win95's *PNP0500 /
     * *PNP0401 nodes both come from probing an empty port.  Peripherals that
     * attach to these ports (mouse, modem, printer) are a separate layer and
     * do not exist yet — docs/device/DESIGN-SERIAL-LPT.md §1.
     *
     * ★Default ON since 2026-08-16, when the W83877F Super I/O landed
     * (DESIGN-SERIAL-LPT.md §5 M3).  It was OFF while the ports did not
     * exist, and that was a temporary lie about the target machine: a
     * late-90s PC always had them.  The oracle axis reads the same two keys
     * (tools/86run.sh), so the default flips on both sides together and the
     * two chassis stay comparable.  An ini that says `off` still gets a
     * portless machine — that is the negative control of §3.2⑤. */
    BOOLEAN  serial_enabled;
    BOOLEAN  parallel_enabled;
    /* §usb-ctl — Onboard USB ([ports] usb_controller): whether the board's BIOS
     * turns the chipset's UHCI function on (PIIX3 CR 6Ah bit 4).  A period
     * Award Setup has the same item («USB Controller»).  Only the SeaBIOS
     * product board reads it (fw_cfg opt/osa/usb); a period-ROM board's own
     * Setup decides there.  ★Default OFF — an ini without the key is a machine
     * made before the controller could be shown, and turning it on would have
     * its Windows find new hardware at the next boot (user 11-27).  New Machine
     * writes it ON (manager_create.c).  DESIGN-P4-CLASS §3 U0. */
    BOOLEAN  usb_controller;
    /* §7A E1 — a USB 2.0 PCI card (VIA VT6212: EHCI + two UHCI) in a free add-in slot ([ports]
     * usb2_card = on).  Its root ports are usb_port5 … usb_port8.  Default off. */
    BOOLEAN  usb2_card;
    /* §virtio — the paravirt devices (docs/device/DESIGN-PARAVIRT-DEVICES.md · [ports] virtio_rng = on) on a PCI board.
     * V0: the entropy device.  Default off — written only when fitted.  Needs `virtio` on. */
    BOOLEAN  virtio_rng;
    /* §virtio-opt (DESIGN-PARAVIRT-DEVICES §3 · user 12-02) — Machine ▶ Board & BIOS ▶ VirtIO ([ports] virtio = on): the
     * chipset-level switch every VirtIO device hangs on — virtio-blk disks (Storage Configuration), virtio-net (the
     * Network Adapter list), virtio-rng.  PCI boards only.  Default off — written only when on. */
    BOOLEAN  virtio;
    /* §stor-ctl (user 12-02) — Machine ▶ Storage Controllers.  The board's IDE channels ([ports] onboard_ide =
     * both | primary | off — SETUP_IDE_*; default both, written only otherwise) and how many drives each VirtIO
     * storage controller has ([ports] virtio_blk / virtio_scsi = 0–4; 0 = not fitted; default 4, written only
     * otherwise).  A drive at a position the controllers do not have waits there, unseen (the guest has no drive
     * there), and comes back when the position does. */
    UINT8    ide_channels;
    UINT8    virtio_blk_n;
    UINT8    virtio_scsi_n;
    /* §v4 IVSHMEM (DESIGN-PARAVIRT-DEVICES §1.4 · §7 V4) — QEMU's ivshmem-plain / -doorbell (1af4:1110) on a PCI
     * board: BAR2 = memory shared with the host.  [ports] ivshmem = on | off (Machine ▶ Board & BIOS — default off)
     * · ivshmem_mode = plain | doorbell (SETUP_IVSHMEM_* · Devices ▶ Host Connection — default plain) · ivshmem_size = MB, a power of two 1–1024 (plain; default 16 — a doorbell device takes the server's size)
     * · ivshmem_name = the /dev/shm object (plain; default osa-ivshmem) · ivshmem_server = the ivshmem server's
     * socket (doorbell; default /tmp/ivshmem_socket — QEMU contrib's) · ivshmem_vectors = 1–64 (doorbell; default 1).
     * Each written only when not the default. */
    BOOLEAN  ivshmem;
    UINT8    ivshmem_mode;
    UINT16   ivshmem_mb;
    UINT8    ivshmem_vectors;
    char     ivshmem_name[64];
    char     ivshmem_server[108];
    /* §v5 vhost-user (DESIGN-PARAVIRT-DEVICES §5 V5) — a virtio device whose queues an outside backend serves over a unix
     * socket.  [ports] vhost_user1 / vhost_user2 = blk | fs | scsi | rng | vsock | sound | input | gpio | i2c | <device id>
     * (empty = none) · vhost_userN_socket = the backend's socket · vhost_userN_tag = the virtio-fs mount tag (fs; default
     * osa).  Needs `virtio` on.  Ini only (no Setup row yet).  Each written only when set. */
    char     vhost_user[SETUP_VHOST_USER_N][12];
    char     vhost_user_socket[SETUP_VHOST_USER_N][108];
    char     vhost_user_tag[SETUP_VHOST_USER_N][36];
    /* §usb-hid — what is plugged into the board's USB root ports
     * ([ports] usb_port1 … usb_port4 = none | keyboard | mouse | storage | device).  A USB
     * keyboard or mouse takes that host device away from PS/2.  Read only with
     * usb_controller on.  Edited in Devices ▶ USB Configuration (§usb-cfg ·
     * DESIGN-P4-CLASS U7 — the user's two-layer design, 11-27).  How many the
     * board has = setup_usb_ports (PIIX3 2 · ICH2 4 — P3b); a port the machine
     * does not have is kept in the file but carries nothing. */
#define SETUP_USB_PORTS     8   /* 1-4 = the board's (ICH2: USB #1 ports 1-2 · USB #2 ports 3-4) · 5-8 = the USB 2.0 card's (§7A E1) */
#define SETUP_USB_NONE      0
#define SETUP_USB_KEYBOARD  1
#define SETUP_USB_MOUSE     2
#define SETUP_USB_STORAGE   3   /* §usb-msc — the disk is the topology HDD slot at usb_portN */
#define SETUP_USB_DEVICE    4   /* Host USB Device — usb_port_dev names one (§usb-pass · guest/usb/usb_host.c); "" = (auto):
                                 * what is plugged into this computer, keyboards and mice apart (§usb-auto · guest/usb/usb_auto.c) */
    UINT8    usb_port[SETUP_USB_PORTS];
    /* §in-sink — the host device on a keyboard / mouse port: "vvvv:pppp:<name>"
     * (host/input_enum.c), "" = (auto) = every keyboard / mouse not picked by name
     * for another port or for PS/2.  On a `device` port: "vvvv:pppp[:serial] <name>"
     * (host/usbdev.c).  [ports] usb_port1_device … usb_port4_device. */
    char     usb_port_dev[SETUP_USB_PORTS][96];
    /* Host USB ▶ Allow Printer Conversion — a USB printer of this computer may be
     * the guest printer's output (DESIGN-SERIAL-LPT §8.7).  [ports] usb_printer. */
    BOOLEAN  usb_printer;

    /* PS/2 mouse report rate — ini `mouse_rate` ([ports]).
     *   SETUP_MOUSE_RATE_AUTO  (0, "auto", default) : §mouse-auto — report at 200/s
     *        (what DOSBox's INT 15h path posts) unless the guest is shown to pay
     *        for it: when moving the mouse makes the guest busy-poll retrace
     *        (0x3DA) where resting does not, report at the guest's own 0xF3 rate
     *        instead, and go back to 200 once moving stops costing polls
     *        (i8042.c aux_auto_*).  Departs from the hardware, so the run knob
 *        MOUSE_AUTO=0 turns it off (= guest) without touching the ini.
     *   SETUP_MOUSE_RATE_GUEST (1, "guest") : the rate the guest set with 0xF3,
     *        as a real mouse does (i8042.c §sample-rate) — the fidelity setting.
     *   10·20·40·60·80·100·200 : that rate whatever the guest asked.
     * ★A feel knob.  Win3.1·95·98 all ask 40/s, which looks stepped next to
     * DOSBox; Win95 at 200 feels like DOSBox (사용자 11-08).  The cost case is a
     * driver that syncs each cursor move to retrace — the Win3.1 S3 driver in an
     * interlaced mode waits 1.5 fields per move, so 200/s starves it
     * (project_s3_hires_mouse_lag) — which is what auto watches for. */
#define SETUP_MOUSE_RATE_AUTO  0
#define SETUP_MOUSE_RATE_GUEST 1
    UINT16   mouse_rate;

    /* Devices ▶ PS/2 Configuration · Main ▶ Host USB (SETUP.INI [input]) —
     * host/input_enum.c.  Host device = "vvvv:pppp:<name>", "" = (auto). */
    /* ROM files the user pointed at (SETUP.INI [roms] <device> = <volume ref>) —
     * ROMs cannot ship with the app (2026-11-18 user), so a device that needs one
     * (MT-32 · SC-55 · AWE32/64 · a card's own VBIOS) gets a ▶ ROM File row whose
     * Picker result lands here.  Keyed by catalog device (devspec_dev_t). */
#define SETUP_ROMS 8
    struct { UINT8 dev; char ref[200]; } roms[SETUP_ROMS];
    char     sysrom_ref[200];
    /* Boot ▶ POST Screen (2026-11-18): style (0 = Award — the only one so far) and
     * its ▶ Settings — resolution (0 = 640x350 EGA, the real Award's; 1 = 720x400
     * VGA text) and the logo / certification-mark images: volume refs;
     * "" = (none), nothing drawn.  The logo's default POST_LOGO_AUTO = OS Adapter's own,
     * read from the install's boot/ASSETS (2026-12-20 user: no copy per machine); the
     * mark's is (none). */
#define POST_LOGO_AUTO "auto"
    UINT8    post_style;
    UINT8    post_res;
    /* §post-period (2026-11-24 user): on a machine whose system ROM is a period BIOS
     * (MACHINE_ROM_PERIOD_AWARD) that BIOS draws its own POST — ours before it is a
     * duplicate.  FALSE (default) = ours is not shown there; TRUE = shown too. */
    BOOLEAN  post_with_period_bios;
    char     post_logo[200];
    char     post_mark[200];      /* [roms] system_bios — the board's own BIOS (Award board) */
    BOOLEAN  usb_kbd_ps2;          /* USB keyboards may be the PS/2 keyboard */
    BOOLEAN  usb_mouse_ps2;        /* USB mice may be the PS/2 mouse */
    char     ps2_kbd_dev[96];
    char     ps2_mouse_dev[96];
    /* §mouse-dpi guest speed (driver/mouse_dev.c; env MOUSE_DPI_GUEST wins · live, 12-15):
     * 0 = (auto) = Host Pointer (§mouse-host — a desktop pointer's motion in guest pixels, 12-15; pointer_speed · mouse_accel below) ·
     * 1 = a quarter of the host mouse's cpi · 2 = the same · 3 = period (the resolution the guest
     * asks, E8 — Win98 ~200 cpi) · 4 = half (the auto of 11-09 .. 12-15). */
    UINT8    mouse_speed;
    /* §mouse-host — the Host Pointer mouse's two desktop knobs (GNOME's «Pointer Speed» and «Mouse Acceleration»), live (12-15):
     * pointer_speed = libinput's «speed» in quarters, -4 .. 4 = -1.0 .. +1.0, 0 = (auto).  Without acceleration it is
     * a flat factor 1 + speed (0.005 .. 2); with it, it shifts the adaptive curve.
     * mouse_accel   = 0 (auto) = off — one factor at every hand speed, the guest's own curve the only one (the user
     *                 found the doubled curve made every reach miss, 12-15) · 1 = on (libinput adaptive). */
    INT8     pointer_speed;
    UINT8    mouse_accel;

    /* Everything plugged into the machine's slots — video card, 3D add-on, the
     * four sound slots, MIDI out, NIC, what hangs on COM/LPT — and each
     * device's options.  ONE representation, declared in tools/devspec.py and
     * read through src/config/devcfg.h (docs/host/DESIGN-SETUP-LAYOUT.md §2).
     * /SETUP.INI section [devices]; ini keys `<slot> = <device>` and
     * `<slot>_<option> = <value>`. */
    dev_slots_t devs;

    /* PC speaker (PIT CH2 + port 0x61 bits 0/1).  Two backends:
     *   HOST_PIT     : forward CH2 + 0x61 writes to host hardware.
     *                  Audible only on machines with a real PC
     *                  speaker; silent on most modern laptops /
     *                  desktops / nested QEMU.
     *   AUDIO_MIXER  : synthesise a square wave at PIT_FREQ/reload
     *                  through the same audio path SB16/OPL3 use.
     *                  Works wherever audio works.  Default. */
    BOOLEAN  pcspk_enabled;
    /* §ct5880 — the board's own sound chip ([audio] onboard_audio) on a board that has one (the i845 board:
     * Creative CT5880 + STAC9708T · DESIGN-P4-CLASS §7B).  ★Default ON — the 2002 class's sound is the
     * on-board one (Q9 · user 11-30); a board without the chip ignores it.  Machine ▶ Integrated Peripherals. */
    BOOLEAN  onboard_audio;
    /* Its Mic In / Line In jacks → a host capture device (host_audio_in_config: "auto" · "none" · ALSA name),
     * like a Sound Blaster's (§audio-in).  Devices ▶ Audio Configuration.  The chip has the cables only
     * when no Blaster is fitted. */
    char     onboard_mic_in[64];
    char     onboard_line_in[64];
    UINT8    pcspk_backend;     /* 0 = Host PIT · 1 = Audio Mixer · 2 = (auto) — Devices ▶ Audio */
    BOOLEAN  pcspk_prefer_host; /* Host Audio: (auto) uses this computer's speaker when it has one */
    char     audio_out[64];     /* Host Audio: ALSA playback device ("" = (auto)) */
    char     audio_in[64];      /* Host Audio: ALSA capture device ("" = (auto) · "none") — the SB MIC jack (§audio-in, host/alsa.c) */

    /* WHICH MACHINE this run emulates — machine_id_t (guest/machine.h).
     * 0 = `90s`, the product machine (abstract late-90s PC, our SeaBIOS);
     * 1 = `p65up5`, the instrument machine (the period Award ROM 86Box's
     * p65up5 runs, on our devices — running ITS firmware on OUR devices splits
     * "is it the BIOS or the devices?" in a single run).
     *
     * ★One key, because these are not independent choices: the machine decides
     * the ROM, who owns the CMOS NVRAM layout, and which chipset gate arms
     * APM_CNT -> SMI#.  Picking them separately builds a machine that never
     * existed, which is exactly what happened before (docs/device/DESIGN-MACHINE.md).
     * The board-level facts that follow live in ONE table — guest/machine.c —
     * so nothing here needs to know them.
     *
     * `p65up5` is dev-only: its ROM comes from the gitignored 86Box rom set,
     * and a build without it degrades the WHOLE machine back to `90s` with a
     * log line (machine_get).
     *
     * ini spelling: `machine = 90s | p65up5`.  The older `bios = seabios|real`
     * is still accepted and means the same two machines. */
    UINT8    machine;

    /* Guest CPU identity — 0 = this machine's own (Pentium II Klamath, the
     * default), 1 = Pentium Pro mirroring the 86Box oracle.
     *
     * Exists because CPU is where the two axes diverge WITHOUT the ini saying
     * so: our CPUID comes from a fixed table, the oracle's from 86run.sh's
     * translation of `cpu = host` into `cpu_family = pentiumpro` plus a speed
     * and FPU hardcoded in its VM template.  Measured on the same ini: sig
     * 0x634 vs 0x612, CPUID.1 EDX 0x0183F1BD vs 0x0000F9FB (we advertise MMX,
     * that part does not).  A snapshot crossing that gap resumes a guest onto a
     * different CPU than it was running on.  (2026-11-01: the default table
     * now IS 86Box's CPU_PENTIUM2 — leaves 0-2, EDX 0x0080F9FF.)
     *
     * The clock is cpu_mhz below.  See setup_cfg.c for the value names. */
    UINT8    cpu_model;

    /* Core clock of that part, MHz — `cpu_mhz` in the ini, 0 = the part's top
     * bin (PII 300 / PPro 200).  It sets the guest TSC rate (scaled on both
     * engines, docs/cpu/DESIGN-GUEST-TSC.md), and through the bus it implies the
     * i440FX strap and EBL_CR_POWERON.  tools/86run.sh reads the same key, so the
     * oracle runs the same part at the same speed.  Validated against the speeds
     * each part shipped at by cpu_clock_select(). */
    UINT16   cpu_mhz;

    /* §mon-model — Guest Monitor-1's model (config/monitor_model.h): a model name,
     * `none` (no DDC) or an EDID file on the app partition.  Empty = the 17" CRT
     * (1997), the built-in monitor of every machine before the models.
     * monitor2_edid = Guest Monitor-2's · empty = the same as Monitor-1. */
    char     monitor_edid[200];     /* a file is a volume reference (Setup's Picker · `meta:/EDID.BIN`) — or, */
    char     monitor2_edid[200];    /* from an older ini, a bare path on the machine folder */

    /* §refresh — the refresh the board ships set up for (ini `monitor_refresh`,
     * [video]): 60 (default) | 70 | 75 | 0 (= `bios`).  An S3 Trio64 VBIOS
     * picks each mode's timing from CR41/CR52 at mode set, and with them at 0
     * — what the real ROM's POST leaves — 1024x768 and 1280x1024 come up
     * 87 Hz INTERLACED, a mode whose Windows 3.1 driver waits 1.5 fields of
     * retrace on every cursor move (project_win31_trio64_refresh_mouse).  On
     * real hardware the owner ran the card's refresh utility; this is that,
     * done at the factory: the device powers up with CR41/CR52 holding the
     * nearest non-interlaced index per resolution, and our VBIOS (which does
     * not clear them) selects from them.  The REAL ROM's POST clears them, so
     * a `video_bios = real` run — and the 86Box axis — keeps the ROM's own
     * default whatever this says. */
    UINT8    monitor_refresh;

    /* Render the overscan border (the visible scan outside the active
     * display, in attribute controller index 0x11).  Real hardware always
     * has one; showing it is a display choice, and every emulator makes it
     * opt-in -- 86Box's enable_overscan defaults to 0 too.  It must, because
     * the border enlarges the guest raster and the presenter picks its
     * integer scale from that: a 16-dot border can knock 640x400 off a clean
     * 2x on a 1280x800 panel.  Off = the image alone, exactly as before the
     * border existed. */
    BOOLEAN  overscan_enabled;


    /* Setup Timeout — minimum SECONDS the completed POST screen stays visible
     * before the guest boots, so the user can press DEL (if device init already
     * takes longer, no extra wait).  Edited by Setup > Boot > Setup Timeout.
     * Default 1; 0 = hand off immediately.  (Consolidated here from the legacy
     * boot_cfg.timeout, which the pivot doesn't load; the pivot loads setup_cfg.) */
    UINT8    post_dwell_sec;

    /* Guest monitors (DESIGN-SETUP-LAYOUT.md §3.5 · 2026-11-18 user): two named
     * monitors, Monitor-1 and Monitor-2.  Main ▶ Host Displays says which host
     * monitor each one is and how the picture is scaled and filtered on it;
     * the guest's devices are cabled to them by name (video_monitor).  SETUP.INI
     * [monitor1] / [monitor2].  The runtime shows one head — the monitor the
     * video card is cabled to (setup_cfg_shown_monitor); the other is kept. */
    guest_monitor_cfg_t mon[GUEST_MONITORS];
    UINT8           video_monitor;      /* 0 = Monitor-1 · 1 = Monitor-2 — Devices ▶ Display */

    /* Host Displays policies (Log on Spare Monitors · GPU Rendering ·
     * Pause Dimming) are not here: they belong to the computer, not to a machine —
     * config/host_cfg.h (DESIGN-SETUP-LAYOUT.md §4.1). */

    /* R4 System Configurations table — display-string knobs.        */
    sysconfig_cfg_t sysconfig;

    /* Debug ports + sink routing — all live-applied (Setup > Tools >
     * Diagnostics > Debug Output).  Port toggles silently drop bytes
     * from disabled guest ports.  debug_output picks where everything
     * that survives the port filter ends up. */
    BOOLEAN        dbgport_e9_enabled;
    BOOLEAN        dbgport_402_enabled;
    debug_output_t debug_output;

    /* Tools ▶ Input & Output Macro ▶ Run Macros — live (tools/macro.c · docs/host/DESIGN-MACRO.md).  [macro] enabled. */
    BOOLEAN        macro_enabled;

    /* 86Box Unit Tester device — lets a guest test binary ask the emulator
     * for its own screen (dimensions / pixels / CRC-32), so one binary can
     * be compared against the 86Box oracle by number rather than by eye.
     * See guest/debug/unittester.h.  Default OFF, and it must stay off by
     * default: the protocol includes a guest-reachable "exit the emulator"
     * command, which is fine for a test harness and not for a product. */
    BOOLEAN        unittester_enabled;

    /* Main ▶ Execution Engine (docs/host/DESIGN-SETUP-LAYOUT.md §3.6).  An
     * environment knob (CPU= · JIT_PACE=) still wins over these — the
     * experiments' control axes.
     *   exec_engine  0 Auto · 1 JIT · 2 HV · 3 Hybrid — live (§engine-live) · boot default (Hybrid 로 «켜기» 는 HYBRID 로 부팅한 판만 라이브)
     *   cpu_speed    0 Auto · 1 Real-time · 2 Max · 3 … 8 = 1/2 … 1/64 of the part's clock (§cpu-slow) — live
     *                (JIT_PACE 4 ↔ 5 · a fraction = 4 at that clock)
     *   ff_rate      2 / 4 / 8 — the Fast Forward rate the hotkey, the
     *                Setup row and the console `ff` switch on.  Fast
     *                Forward itself is never stored: every boot starts at
     *                normal speed. */
    UINT8          exec_engine;
    UINT8          cpu_speed;
    UINT8          ff_rate;
    /*   hv_apic      0 Auto (= On) · 1 On · 2 Off — boot item.  The Host CPU engine's local APIC in the host's hypervisor
     *                (§whpx-split · Windows only — Linux follows SPLIT_IRQCHIP).  Off for 32-bit Windows NT (XP): its
     *                TPR writes are slow there (DESIGN-WINDOWS-PORT 1② · 사용자 12-15).  WHPX_SPLIT= wins over it. */
    UINT8          hv_apic;

    /* User-configurable hypervisor hotkeys — the menu's too.  Default = (auto)
     * (hotkey_auto — the user's own, OS Adapter Manager ▶ Settings); a machine
     * picks a key (or (none)) only where it differs.  Read them through
     * setup_cfg_hotkey().  Edited via Setup > Tools > Hotkey Bindings. */
    hotkey_binding_t hotkeys[HOTKEY_ACTION_COUNT];

    /* Tools ▶ Video Capture (§vidcap · docs/host/DESIGN-VIDEO-CAPTURE.md §3) — every item live;
     * a recording takes them at its start.  [video_capture] in SETUP.INI.  Each field is an index
     * into its choice list (setup_cfg.c VCAP_* tables) or VCAP_AUTO (the default — the user's own);
     * read them through setup_cfg_vcap(). */
    vcap_cfg_t       vcap;
} setup_cfg_t;

/* Returns TRUE if `mb` is on the allowed Extended Memory ladder
 * (8 / 16 / 32 / 64 / 128 / 256 / 512 / 1024).  Used by /SETUP.INI
 * loader and by boot.c as a defensive clamp. */
BOOLEAN setup_cfg_ram_mb_is_valid(UINT32 mb);

/* Baseline — all policies enabled (= current default behaviour). */
void setup_cfg_set_defaults(setup_cfg_t *c);

/* Load /SETUP.INI into `c`.  Missing file returns EFI_SUCCESS with
 * defaults applied.  Malformed INI returns EFI_INVALID_PARAMETER and
 * `c` contents are unspecified. */
EFI_STATUS setup_cfg_load(setup_cfg_t *c);

/* Write `c` to /SETUP.INI as text.  Used by Setup Save & Exit. */
EFI_STATUS setup_cfg_save(const setup_cfg_t *c);

/* Write `c` to /SETUP.INI WITHOUT touching the live singleton — for recording
 * live items at once while reboot-only edits stay unsaved (DESIGN-SETUP-LAYOUT.md §5). */
EFI_STATUS setup_cfg_write_disk(const setup_cfg_t *c);

/* §4.2 — what a machine's (auto) hotkey / video-capture field means: the user's own
 * (pref_cfg).  An inherited chord that the machine itself gives to another action is
 * dropped ((none)) — the machine's own pick wins. */
hotkey_binding_t setup_cfg_hotkey(const setup_cfg_t *c, hotkey_action_t a);
/* What action a would get from (auto) in c, whatever c has for it now (Setup shows it). */
hotkey_binding_t setup_cfg_hotkey_inherited(const setup_cfg_t *c, hotkey_action_t a);
void             setup_cfg_vcap(const setup_cfg_t *c, vcap_cfg_t *out);

/* Copy the live-item fields (display policy · debug ports · hotkeys) from src to dst. */
void setup_cfg_copy_live(setup_cfg_t *dst, const setup_cfg_t *src);

/* Whole-struct sync: copy every field from `src` into the singleton.
 * Setup 의 모든 편집이 같은 RTC 컨벤션 (Aptio "time changes are not
 * subject to Discard") 따르도록 — live 는 즉시 적용되나 disk 영속화는
 * Save & Exit 의 setup_cfg_save 가 담당.  Discard 시 disk 미변경 →
 * 재부팅 후 옛 값 복귀.  Setup 종료/재오픈 사이클 사이엔 g_cfg 가
 * 그대로라 사용자가 만져둔 값이 유지됨. */
EFI_STATUS setup_cfg_set_live(const setup_cfg_t *src);

/* Singleton accessor — the config loaded by setup_cfg_init().
 * Returns NULL if setup_cfg_init was not called. */
const setup_cfg_t *setup_cfg_get(void);

/* Convenience: load into the singleton.  Call once at boot, after
 * meta_mount() and before disk_detect_all() / device init that
 * consults the policies. */
EFI_STATUS setup_cfg_init(void);

/* Factory snapshot — install-time copy at /SETUP.DEFAULTS.INI.
 * Lazy-loaded; NULL if missing or unparseable, in which case caller
 * falls back to setup_cfg_set_defaults(). */
const setup_cfg_t *setup_cfg_factory_get(void);

/* [roms] — the ROM file ref for catalog device `dev` ("" = none set), set/clear it,
 * and resolve it to a host path for a POSIX loader (FALSE = not set / not here). */
const char *setup_cfg_rom_ref(const setup_cfg_t *c, UINT8 dev);
void        setup_cfg_rom_set(setup_cfg_t *c, UINT8 dev, const char *ref);
BOOLEAN     setup_rom_host_path(UINT8 dev, char *out, UINTN cap);
BOOLEAN     setup_sysrom_host_path(char *out, UINTN cap);   /* [roms] system_bios */

/* CPU Speed with (auto) resolved for the machine (486 boards: Real-time · else Max). */
#define CPU_SPEED_REALTIME 1u
#define CPU_SPEED_MAX      2u
#define CPU_SPEED_LAST     8u                            /* 1/64 — 3 … 8 = 1/2 … 1/64 */
UINT8   setup_cfg_speed_auto(const setup_cfg_t *c);      /* what (auto) means on this machine */
UINT8   setup_cfg_speed(const setup_cfg_t *c);           /* cpu_speed with (auto) resolved: 1 … CPU_SPEED_LAST */
static inline UINT32 cpu_speed_shift(UINT8 v) { return v > CPU_SPEED_MAX && v <= CPU_SPEED_LAST ? (UINT32)v - CPU_SPEED_MAX : 0u; }
UINT8   setup_cfg_engine(const setup_cfg_t *c);          /* exec_engine with (auto) resolved: 1 JIT · 2 HV · 3 Hybrid */
UINT8   setup_cfg_hv_apic(void);                         /* this boot's hv_apic: 0 Auto · 1 On · 2 Off */

/* §in-sink — the guest keyboard (mouse = 0) / mouse (1) a host device feeds
 * (driver/input_sink.h), from Devices ▶ PS/2 · USB Configuration and Main ▶
 * Host USB: a device picked by name goes there, any other to the (auto) owner
 * (the first USB port of that role set to (auto), else PS/2 when its pick is
 * (auto)).  id = "vvvv:pppp:<name>" (host/input_enum.c). */
UINT8 setup_input_sink(const setup_cfg_t *c, const char *id, BOOLEAN is_usb, int mouse);
/* What a source with no device of its own (SDL window, test harness) feeds. */
UINT8 setup_input_default_sink(const setup_cfg_t *c, int mouse);
/* How many USB root ports the machine's board has (0 = no PCI USB · PIIX3 2 · ICH2 4 — P3b). */
int setup_usb_ports(const setup_cfg_t *c);
/* Does a USB root port carry a host keyboard (mouse = 0) / mouse (1)? */
BOOLEAN setup_usb_port_input(const setup_cfg_t *c, int port, int mouse);
/* Port p (0-based) exists and carries what Setup plugs in: a board port with Onboard USB on, or a
 * card port (4-7) with the USB 2.0 card fitted. */
BOOLEAN setup_usb_port_live(const setup_cfg_t *c, int p);
/* §virtio-opt — Machine ▶ Board & BIOS ▶ VirtIO is on and the board has PCI (the VirtIO devices are there). */
BOOLEAN setup_virtio_on(const setup_cfg_t *c);
/* §stor-ctl — channel 0 (primary) / 1 (secondary) of the board's IDE is on. */
BOOLEAN setup_ide_channel_on(const setup_cfg_t *c, int ch);
/* §stor-ctl — VirtIO Block disks / VirtIO SCSI targets the machine has (0 with VirtIO off). */
int setup_virtio_blk_count(const setup_cfg_t *c);
int setup_virtio_scsi_count(const setup_cfg_t *c);
/* §stor-ctl — a storage position (IDE · VirtIO; topology.h) is one the machine has.  USB ports: TRUE
 * (setup_usb_port_live decides those). */
BOOLEAN setup_storage_pos_live(const setup_cfg_t *c, int pos);

#define SETUP_IDE_OFF      0
#define SETUP_IDE_PRIMARY  1
#define SETUP_IDE_BOTH     2

#define SETUP_IVSHMEM_PLAIN    0   /* §v4 — ivshmem_mode */
#define SETUP_IVSHMEM_DOORBELL 1
#define SETUP_IVSHMEM_NAME_DEFAULT   "osa-ivshmem"
#define SETUP_IVSHMEM_SERVER_DEFAULT "/tmp/ivshmem_socket"
/* §v4 — an IVSHMEM device is fitted (a PCI board and [ports] ivshmem = on). */
BOOLEAN setup_ivshmem_on(const setup_cfg_t *c);

/* §mouse-host — pointer_speed (quarters) ↔ its SETUP.INI / Setup text ("-1.0" .. "+1.0"); parse: -99 = not one. */
const char *setup_pointer_speed_name(INT32 q);
INT32       setup_pointer_speed_parse(const char *v);

#endif /* FS_SETUP_CFG_H */
