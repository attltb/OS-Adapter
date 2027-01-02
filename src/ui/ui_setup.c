/*
 * ui_setup.c — Layer 2: OS Adapter Setup Utility (AMI Aptio 미감).
 *
 * 화면 (80×25 cells = 720×400 px on hypervisor_surface):
 *   Row 0      : 파란 title bar (좌측 정렬)
 *   Row 1      : 파란 tab bar — 비선택=흰/파랑, 선택 탭=파랑/회색 (body 색)
 *   Rows 2..23 : 회색 body
 *     Col 0..47  : 항목 리스트 (label + value).  선택 행은 배경 그대로,
 *                  글자색만 흰색으로.
 *     Col 48     : 수직 분할선
 *     Col 49..79 : 우측 패널
 *       Row 2..12 : 현재 선택된 항목의 help text
 *       Row 13    : 수평 분할선
 *       Row 14..22: 조작 legend (key shortcuts)
 *   Row 24     : 파란 version bar (가운데)
 *
 * 첫 라운드: read-only text 항목만 (subtitle / text / gap).  키보드 ↑↓ 로
 * 선택 이동, ←→/Tab 으로 탭 이동, Esc 는 ui.c 가 가로채 ACTIVE 복귀.
 * numeric/oneof/checkbox 편집 UX 는 후속.
 */

#include "guest/ivshmem/ivshmem.h"   /* §bar32 — ivshmem_window_left */
#include "render/guest_view.h"
#include "render/compositor.h"
#include "ui/ui_setup.h"
#include "host/selfupdate.h"   /* §self-update */
#include <time.h>
#include "ui/pass_warn.h"       /* §pass-warn */
#include "ui/ui_screenshot.h"
#include <dirent.h>   /* /sys/class/net — Network Connection list */
#include <stdio.h>
#include <string.h>
#include "guest/sound/audio.h"   /* audio_output_switch */
#include "host/audio.h"   /* host_audio_devices — Host Audio lists */
#include "host/input_enum.h"   /* host_input_devices — PS/2 Configuration */
#include "tools/debug/config.h"   /* DEBUG_MODE — debug-only hotkey rows */

#include "ui/version.h"   /* OSA_VERSION */
#include "boot.h"           /* host_ram_cap_mb */
#include "ui/ui_draw.h"
#include "ui/ui_modal.h"
#include "ui/ui_overlay.h"
#include "ui/ui_picker.h"
#include "ui/media_place.h"
#include "ui/ui_toast.h"
#include "fs/volume.h"
#include "render/render_ctx.h"
#include "render/compositor.h"
#include "render/postfx.h"
#include "driver/kbd_dev.h"
#include "driver/hotkey.h"
#include "guest/cmos/cmos.h"
#include "guest/pci/pci_emu.h"
#include "guest/net/ne2k.h"    /* ne2k_get_mac — the MAC the guest really has */
#include "guest/disk/disk.h"
#include "fs/meta.h"
#include "guest/disk/disk_pool.h"
#include "ui/manager_create.h"   /* §new-disk — mgr_new_disk_start · mgr_vol_free_mb */
#include "guest/disk/topology.h"
#include "config/boot_cfg.h"
#include <stdlib.h>                     /* getenv — Running On (CPU= knob) */
#include <errno.h>                      /* §del-disk */
#include <unistd.h>                     /* unlink — §del-disk */
#include <sys/statvfs.h>                /* §file-tools — read-only volume */
#include "guest/cpu/x86/cpu_mode.h"     /* vcpu_cpu_decide — Execution Engine */
#include "tools/hyb_meter.h"            /* §hybrid — Engine = Hybrid */
#include "guest/usb/usb_host.h"
#include "guest/usb/usb_auto.h"
#include "guest/usb/usb_ports.h"
#include "host/usbdev.h"
#include "config/setup_cfg.h"
#include "config/host_cfg.h"     /* §host-cfg — the computer layer (DESIGN-SETUP-LAYOUT.md §4.1) */
#include "ui/ui_manager.h"        /* ui_manager_hotkey_capturing */
#include "config/pref_cfg.h"     /* §4.2 — the user layer (hotkeys · video capture · pause dim) */
#include "guest/vc.h"
#include "guest/machine.h"
#include "guest/bios/init.h"            /* §rom-ask — bios_period_rom_builtin */
#include "guest/vga/vga_card.h"         /* vga_card_rom_builtin */
#include "host/display_pref.h"
#include "guest/cpu/x86/cpu_clock.h"
#include "driver/acpi_pm.h"
#include "tools/host_disk.h"
#include "tools/serial.h"
#include "tools/macro.h"            /* Tools ▶ Input & Output Macro (DESIGN-MACRO) */
#include "tools/tsc.h"
#include "guest/port/prt_host.h"
#include "guest/port/com_pass.h"
#include "vm.h"
#include "config/monitor_model.h"
#include "host/host_edid.h"         /* §host-mon */

/* setup_item_t 의 후행 필드 (`dyn`) 가 0 (= DV_NONE = static value) 인 경우
 * 이 파일 안에서 5-필드 짧은 표기로 둔다.  C99 의 0-init 규칙으로 동작은
 * 정확하고, -Wmissing-field-initializers 만 잔소리니 파일 단위 억제. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

/* ================================================================== */
/* Layout constants                                                    */
/* ================================================================== */

#define SCREEN_COLS   80
#define SCREEN_ROWS   25

#define TITLE_ROW     0
#define TAB_ROW       1
#define BODY_ROW0     2
#define BODY_ROW_END  23   /* exclusive — rows 2..22 사용, row 23 은 여백 */
#define VERSION_ROW   24

#define BODY_DIV_COL      48          /* 수직 분할선 위치 */
#define LEFT_LABEL_COL    2           /* 좌측 항목 label 시작 */
#define LEFT_VALUE_COL    28          /* 좌측 항목 value 시작 */
#define RIGHT_PANEL_COL   (BODY_DIV_COL + 2)  /* 우측 패널 글자 시작 */
#define RIGHT_HELP_END    13          /* 우측 help/legend 분할선 row */

/* value column 가용 폭 (cells).  col 28..47 = 20 cells.
 * 비-bracketed TEXT 는 그대로 20.  bracketed (ONEOF + slot_brackets
 * TEXT) 는 '[' + value + ']' + 우측 1 cell 여백 = value 가 17 cells.
 * 여백을 두지 않으면 col 47 까지 ']' 가 들어가 col 48 의 본문/우측
 * 패널 분할선 (수직 │) 에 닿아 답답해 보인다. */
#define VALUE_W_TEXT      20
#define VALUE_W_ONEOF     17

/* ================================================================== */
/* Item / Form / Tab schema                                            */
/* ================================================================== */

typedef enum {
    SETUP_ITEM_SUBTITLE,   /* 섹션 헤더 (노란 글자, 선택 불가) */
    SETUP_ITEM_TEXT,       /* label + read-only value */
    SETUP_ITEM_GAP,        /* 빈 줄 (선택 불가) */
    SETUP_ITEM_SUBMENU,    /* 드릴다운 진입 항목 (Enter 로 sub-form 으로) */
    SETUP_ITEM_ONEOF,      /* 편집 가능 — Enter 로 popup, ↑↓/Enter/Esc */
} setup_item_type_t;

/* 동적 value 종류.  static value 만 있는 항목은 DV_NONE.  draw 시점에
 * 호스트/게스트 상태에서 읽어 표시.  ONEOF 항목의 경우 popup 도 같은
 * dyn 분기로 enumerate / set. */
typedef enum {
    DV_NONE = 0,

    /* PCI PIRQ — read-only 동적 (PIIX3 config 0x60..0x63) */
    DV_PIRQ_A,
    DV_PIRQ_B,
    DV_PIRQ_C,
    DV_PIRQ_D,

    /* IDE 슬롯 — pending_topology 기반 ONEOF.
     * Primary Master 는 주 디스크(hdd[0]) 고정이라 ONEOF 아님 (별도 dyn). */
    DV_IDE_PM,
    DV_IDE_PS,
    DV_IDE_SM,
    DV_IDE_SS,

    /* CD-ROM 슬롯의 Media: 행 — IDE 슬롯이 CD-ROM 일 때 conditional.
     * 현재 들어 있는 이동식 매체 (auto-mount USB 또는 설정된 이미지) 표시. */
    DV_CD_MEDIA_PM,
    DV_CD_MEDIA_PS,
    DV_CD_MEDIA_SM,
    DV_CD_MEDIA_SS,

    /* HDD 슬롯의 Source: 행 (DESIGN-SETUP-LAYOUT.md §3.1) — IDE 슬롯이 HDD 일 때만.
     * Enter → 1차 팝업 (Image File / New Disk Image / Passthrough Disk / (empty)) → Picker
     * (디스크 풀) · 2차 팝업 DV_HDD_NEW (새 이미지 크기) · DV_HDD_PASS (패스스루 디스크
     * 목록).  재부팅 항목. */
    DV_HDD_SRC_PM,
    DV_HDD_SRC_PS,
    DV_HDD_SRC_SM,
    DV_HDD_SRC_SS,
    DV_HDD_SRC_U1,  /* §usb-cfg — the same Source row for the disk on USB Port 1 … 4 */
    DV_HDD_SRC_U2,
    DV_HDD_SRC_U3,  /* P3b — ICH2 USB #2 */
    DV_HDD_SRC_U4,
    DV_HDD_SRC_U5,  /* §7A E4 — the USB 2.0 card's ports 1-4 (Setup ports 5-8) */
    DV_HDD_SRC_U6,
    DV_HDD_SRC_U7,
    DV_HDD_SRC_U8,
    DV_HDD_PASS,
    DV_HDD_NEW,     /* §new-disk — size of a new empty image in the disk pool (then its name) */

    /* Floppy 슬롯의 Media: 행 — A:/B: 에 들어 있는 매체.  bracketed 값
     * 자체가 click target (BIOS Setup 컨벤션) — Enter 시 ui_picker 호출. */
    DV_FDD_A_MEDIA,
    DV_FDD_B_MEDIA,

    /* Floppy 드라이브 form factor — pending_topology.fdd[i].type ONEOF.
     * 옵션: (none) / 5.25" / 3.5" HD / 3.5" ED.  변경은 reboot 후 적용. */
    DV_FDD_A_TYPE,
    DV_FDD_B_TYPE,

    /* Boot priority (pending_boot_cfg.priority[0..2]) */
    DV_BOOT_1ST,
    DV_BOOT_2ND,
    DV_BOOT_3RD,
    DV_BOOT_TIMEOUT,

    /* RTC live read — Main 탭의 System Date / System Time. */
    DV_SYS_DATE,
    DV_SYS_TIME,

    /* Guest RAM (setup_cfg_t.ram_mb) — Main 탭의 Extended Memory.
     * Popup 8/16/32/64/128/256/512 MB / 1 GB.  편집은 Save & Reset 후
     * 다음 부팅에서 boot_alloc_guest_memory 가 새 사이즈로 재할당. */
    DV_EXT_MEMORY,

    /* Machine tab (DESIGN-SETUP-LAYOUT.md §1) — the machine class and what its
     * socket/board takes (tools/devspec.py machines; clocks = cpu_clock.c parts).
     * DV_CHIPSET / DV_SYSROM are read-only board facts (machine.c g_machines[]). */
    DV_MACHINE,
    DV_CHIPSET,
    DV_SYSROM,
    DV_CPU_MODEL,
    DV_CPU_MHZ,
    DV_CPU_CORES,
    /* Integrated Peripherals — the board's Super I/O ports (setup_cfg serial_enabled /
     * parallel_enabled).  The ports, not what is plugged into them (Devices tab). */
    DV_ONB_SERIAL,
    DV_ONB_PARALLEL,
    DV_ONB_USB,          /* §usb-ctl — the chipset's USB controller (setup_cfg usb_controller) */
    DV_ONB_AUDIO,        /* §ct5880 — the board's own sound chip (setup_cfg onboard_audio) — Machine tab, i845 only */
    DV_OB_MIC, DV_OB_LINE,   /* Devices ▶ Audio — its jacks (onboard_mic_in / _line_in) · rows built only while it is on */
    DV_USB2_CARD,        /* §7A E4 — the USB 2.0 PCI card (setup_cfg usb2_card) — Machine tab, next to Onboard USB */
    DV_MACH_CLASS,       /* Machine Class — PC/AT (Pentium II) · PC/AT (Pentium) (not yet) */
    DV_SUPERIO,          /* Board & BIOS — read-only, from the board */
    DV_SYSROM_FILE,      /*               ▶ ROM File (Award board) — Picker, setup_cfg sysrom_ref */
    DV_POST_STYLE,       /* Boot ▶ POST Screen (reboot) */
    DV_POST_RES,
    DV_POST_LOGO,        /*   image refs — (auto) · (none) · a file · the Picker */
    DV_POST_MARK,
    DV_POST_PERIOD,      /*   §post-period — shown when the machine boots a period BIOS? */
    DV_SUM_BOARD,        /* summaries on the Machine tab's ▶ rows (read-only) */
    DV_SUM_CPU,
    DV_SUM_ONB,
    DV_PCI_PNP,          /* PCI / Power pages — facts of the pending board */
    DV_PM_APM,
    DV_PM_ACPI,
    DV_PM_SUSPEND,
    DV_PM_PWRBTN,
    /* Main ▶ Host Displays: which host monitor each guest monitor is (setup_cfg
     * mon[].host — a display_pref spec, "" = (auto), "none" = (none)), and on the
     * guest's Display page which guest monitor the video card is cabled to. */
    DV_MON_HOST1,        /* Host Displays — Guest Monitor-1's host monitor (reboot) */
    DV_MON_HOST2,        /*               Guest Monitor-2's (or (none)) */
    DV_VIDEO_MONITOR,    /* Devices ▶ Display — the video card's output → Monitor-1 / -2 (reboot) */
    DV_VIDEO2_MONITOR,   /*   §dual-head — Video Card 2's: always the other one (sets video_monitor) */
    DV_LOG_SPARE,        /* Host Displays policies (reboot) */
    DV_GPU_POSTFX,

    /* USB 자동 마운트 정책 (setup_cfg_t) — 모두 ONEOF 토글. */
    DV_USB_AUTO_MOUNT,
    DV_USB_AUTO_FLOPPY,
    DV_USB_AUTO_CD,

    /* Network adapter master enable (setup_cfg_t.nic_enabled). */

    /* Audio enables (setup_cfg_t.sb16_enabled / adlib_enabled /
     * mpu401_enabled). */

    /* Visibility-only — SB16 sub-rows (I/O Base, IRQ, DMA8, DMA16)
     * hidden when sb16_enabled is OFF.  Same pattern as DV_NIC_INFO_*. */

    /* PC speaker (setup_cfg_t.pcspk_enabled / pcspk_backend). */
    DV_PCSPK_ENABLED,
    DV_PCSPK_BACKEND,
    DV_PCSPK_PREFER,     /* Host Audio policy — (auto) path prefers the host speaker */
    DV_AUDIO_OUT,        /* Host Audio — ALSA playback device (reboot) */
    DV_HOST_VOLUME,      /*              §host-vol — this computer's, live; bare metal only */
    DV_AUDIO_IN,         /*              ALSA capture device (reboot, stored only) */
    DV_USB_KBD_PS2,      /* Host USB — USB keyboard / mouse may be PS/2 (reboot) */
    DV_USB_MOUSE_PS2,
    DV_USB_PRINTER,      /* Host USB — a USB printer may be the guest printer's output (live) */
    DV_PS2_KBD,          /* Devices ▶ PS/2 — host keyboard / mouse (reboot) */
    DV_PS2_MOUSE,
    DV_MOUSE_SPEED,      /*                  §mouse-dpi guest speed (live — 12-15) */
    DV_POINTER_SPEED,    /*                  §mouse-host speed (live — 12-15) */
    DV_MOUSE_ACCEL,      /*                  §mouse-host acceleration on/off (live — 12-15) */
    DV_MOUSE_RATE,       /*                  report rate (mouse_rate, reboot) */
    DV_USB_PORT1,        /* Devices ▶ USB Configuration (§usb-cfg) — what is on root port 1 … 4 (reboot) */
    DV_USB_PORT2,
    DV_USB_PORT3,        /*   P3b — ports 3-4 only on a board that has them (ICH2's USB #2) */
    DV_USB_PORT4,
    DV_USB_PORT5,        /* §7A E4 — the USB 2.0 card's ports 1-4 (Setup ports 5-8) — only with the card fitted */
    DV_USB_PORT6,
    DV_USB_PORT7,
    DV_USB_PORT8,
    DV_USB_CARD_TITLE,   /*   the card's sub-heading on the page (and the blank line above it) */
    DV_USB_ONB_TITLE,    /*   «Onboard USB» sub-heading — only when the card's section is there too */
    DV_USB_CFG_MENU,     /*   the page's own row on Devices — only while Onboard USB is on */
    /* ▶ ROM File of the device in slot si (DV_ROM_FIRST + si) — a Picker row;
     * the ref lands in setup_cfg [roms] under the device (reboot). */
    DV_ROM_FIRST,
    DV_ROM_LAST = DV_ROM_FIRST + DEVSPEC_SLOT_MAX - 1,
    /* Main ▶ Execution Engine (DESIGN-SETUP-LAYOUT.md §3.6) */
    DV_EXEC_ENGINE,      /* live — Auto / JIT / HV / Hybrid (Hybrid 켜기는 HYBRID 로 부팅한 판만 라이브) */
    DV_CPU_SPEED,        /* live — Real-time / Max */
    DV_FF,               /* live — Off / ×2 / ×4 / ×8 (on/off never stored, the rate is) */
    DV_HV_APIC,          /* boot — (auto (On)) / On / Off · Windows only (§whpx-split) */

    /* Visibility-only group — read-only NIC info sub-rows.  Resolver
     * doesn't override the static `value`; the dyn value exists solely
     * so item_is_visible can hide the row when nic_enabled is OFF.    */
    DV_NIC_INFO_MAC,

    /* PCI Device Inventory — one id per row, read straight out of the live
     * pci_devices[] table (pci_device_at).  Used as BOTH dyn_label (the
     * "BB:DD.F  name" column) and dyn (the interrupt column).  Rows past the
     * end of the table hide themselves, so the page shrinks and grows with
     * the machine instead of with this file. */
    DV_PCI_INV_0,
    DV_PCI_INV_1,
    DV_PCI_INV_2,
    DV_PCI_INV_3,
    DV_PCI_INV_4,
    DV_PCI_INV_5,
    DV_PCI_INV_6,
    DV_PCI_INV_7,

    /* Vintage POST screen / display compositor (setup_cfg_t).        */
    DV_STRETCH_MODE,
    DV_SCALE_CAP,
    DV_AA_ENABLED,
    DV_CRT_ENABLED,
    DV_CRT_SCANLINE,
    DV_CRT_MASK,
    DV_PAUSE_DIM,

    /* Visibility-only marker — row hidden when Setup runs in pre-VM
     * context (entered from boot-screen DEL).  No value backing. */
    DV_PRE_VM_HIDE,
    /* Hidden when Setup was opened from OS Adapter Manager's Settings… (setup_only):
     * a reset would re-exec into Setup again. */
    DV_SETUP_ONLY_HIDE,
    /* §setup-novm — Setup with no machine behind it (OSA_SETUP_NOVM · the remote
     * Manager): rows read out of the running machine are hidden, and one note
     * says where they are. */
    DV_MACHINE_ONLY,
    DV_NO_MACHINE_NOTE,

    /* Diagnostics > Debug Output — per-port enable + sink routing.
     * Same universal live-edit model as all other Setup fields:
     * pending_touched() syncs g_cfg immediately at edit time. */
    DV_DBGPORT_E9,
    DV_DBGPORT_402,
    DV_DEBUG_OUTPUT,

    /* Tools ▶ Video Capture (§vidcap · DESIGN-VIDEO-CAPTURE §3) — pending_setup_cfg.vcap, all live.
     * Rows · values · popups come from vcap_rows[] below; order = VCAP_ROW_*. */
    DV_VCAP_FIRST,
    DV_VCAP_LAST = DV_VCAP_FIRST + 9,

    /* Main ▶ Version Number — the version, and (§self-update) a blinking «new version» notice next to
     * it; Enter asks whether to update (never automatic — docs/platform/DESIGN-SELF-UPDATE.md §5). */
    DV_VERSION,

    /* (keep last) */
    DV__COUNT,

    /* ★Past the slot / option ranges (200 … 255) — the 8-bit range is full (§virtio-opt, 12-02): rows from here on
     * have ids ≥ 256, so whatever holds a row id is UINT16 (setup_item_t.dyn · popup_dyn · popup_chain · the Picker's
     * trigger). */
    DV_WIDE_FIRST = 256,
    DV_VIRTIO = DV_WIDE_FIRST, /* §virtio-opt — Machine ▶ Board & BIOS ▶ VirtIO (setup_cfg virtio) */
    DV_VIRTIO_BLK1,      /*   Devices ▶ Storage ▶ VirtIO Block ▶ Disk 1 … 4 — (none) / HDD at virtio_blkN */
    DV_VIRTIO_BLK2,
    DV_VIRTIO_BLK3,
    DV_VIRTIO_BLK4,
    DV_HDD_SRC_V1,       /*   the Source row of VirtIO Disk 1 … 4 (topology position virtio_blkN) */
    DV_HDD_SRC_V2,
    DV_HDD_SRC_V3,
    DV_HDD_SRC_V4,
    DV_CD_MEDIA_V1,      /*   §virtio-scsi — the Media row of SCSI Target 0 … 3 holding a CD (topology position virtio_scsiN) */
    DV_CD_MEDIA_V2,
    DV_CD_MEDIA_V3,
    DV_CD_MEDIA_V4,
    DV_VSCSI_T1,         /*   §stor-ctl — Devices ▶ Storage ▶ VirtIO SCSI ▶ Target 0 … 3 — (none) / HDD / CD-ROM at virtio_scsiN */
    DV_VSCSI_T2,
    DV_VSCSI_T3,
    DV_VSCSI_T4,
    DV_HDD_SRC_S1,       /*   the Source row of a hard disk on SCSI Target 0 … 3 */
    DV_HDD_SRC_S2,
    DV_HDD_SRC_S3,
    DV_HDD_SRC_S4,
    DV_STC_IDE,          /*   §stor-ctl — Machine ▶ Storage Controllers ▶ Onboard IDE (setup_cfg ide_channels) */
    DV_STC_VBLK,         /*     ▶ VirtIO Block (virtio_blk_n) */
    DV_STC_VSCSI,        /*     ▶ VirtIO SCSI (virtio_scsi_n) */
    DV_STOR_IDE,         /*   Devices ▶ Storage Configuration's ▶ rows (a summary of the drives behind each) */
    DV_STOR_VBLK,
    DV_STOR_VSCSI,
    DV_STOR_FDD,
    DV_IVSHMEM,          /*   §v4 — Machine ▶ Board & BIOS ▶ IVSHMEM (setup_cfg ivshmem) */
    DV_HOSTCONN_MENU,    /*   Devices ▶ Host Connection — the page's own row, while a host-connection device is fitted */
    DV_IVSH_MODE,        /*     ▶ Mode (ivshmem_mode) */
    DV_IVSH_SIZE,        /*     ▶ Size (ivshmem_mb · plain) */
    DV_IVSH_NAME,        /*     ▶ Shared Memory (ivshmem_name · plain) — typed */
    DV_IVSH_SERVER,      /*     ▶ Server Socket (ivshmem_server · doorbell) — typed */
    DV_IVSH_VECTORS,     /*     ▶ Vectors (ivshmem_vectors · doorbell) */
    DV_MON_MODEL,        /*   Devices ▶ Display — the model of the monitor Video Card is on (§mon-model) */
    DV_MON2_MODEL,       /*                     — the model of the monitor Video Card 2 is on */
    DV_MCHG,             /* §mach-change — a step list of «change the machine» (not a row) */
    DV_MACRO_ENABLE,     /* Tools ▶ Input & Output Macro ▶ Run Macros (setup_cfg macro_enabled · live) */
    DV_MACRO_ACT,        /*   its action rows (Stop) — shown while a machine runs (the engine is there) */
    /* Hotkey Bindings — pending_setup_cfg.hotkeys[].  inline capture
     * via editing_hk state.  Order must match HOTKEY_ACTION_* so the
     * dyn → action conversion is a simple subtract.  (In the wide range since Full Screen, 12-06: the 8-bit one
     * was full.) */
    DV_HOTKEY_FIRST,
    DV_HOTKEY_LAST = DV_HOTKEY_FIRST + HOTKEY_ACTION_COUNT - 1,
    DV_WIDE__END,
} setup_dynamic_value_t;

/* A machine slot (tools/devspec.py) — DV_SLOT_FIRST + slot index.  Rows of the
 * forms built from the catalog (build_slot_forms) carry these; value = the
 * device in the slot, popup = (none) + the devices of the slot's class. */
#define DV_SLOT_FIRST  200
_Static_assert(DV__COUNT <= DV_SLOT_FIRST, "setup DVs collide with the slot range");
_Static_assert(DV_SLOT_FIRST + DEVSPEC_SLOT_MAX <= 255, "slot DVs must fit a UINT8");
#define DV_IS_SLOT(d)  ((d) >= DV_SLOT_FIRST && (d) < DV_SLOT_FIRST + DEVSPEC_SLOT_MAX)

/* An option of the device in a slot — DV_OPT_FIRST + k, k into g_optdv[] (which
 * slot, which option position), allocated by build_slot_forms for the devices
 * the forms show.  Value = the choice, popup = the option's choices. */
#define DV_OPT_FIRST   (DV_SLOT_FIRST + DEVSPEC_SLOT_MAX + 1)
#define DV_OPT_MAX     (255 - DV_OPT_FIRST)
#define DV_IS_OPT(d)   ((d) >= DV_OPT_FIRST && (d) < DV_OPT_FIRST + g_noptdv)
static struct { UINT8 si, p; } g_optdv[DV_OPT_MAX];

/* The NIC's three free-text options get real choices (2026-11-18 user: the
 * connection modes we built — NAT, bridge, IPX tunnel — belong in Setup, not
 * only in the settings file).  Values are the same text the backends parse
 * (host/net_backend.h): backend nat | bridge | bridge:<if> · ipx_tunnel off |
 * server[:<port>] | <host>[:<port>] · mac auto | xx:xx:xx:xx:xx:xx. */
static BOOLEAN opt_is_nic_text(UINT8 opt)
{
    return opt == DEVOPT_NIC_BACKEND || opt == DEVOPT_NIC_IPX || opt == DEVOPT_NIC_MAC;
}
/* §audio-in — a Blaster's input jacks: a host capture device by ALSA name, or
 * "auto" (Mic In: Host Audio ▶ Microphone) / "none".  A list, like Output Device. */
static BOOLEAN opt_is_jack(UINT8 opt)
{
    return opt == DEVOPT_SB_MICIN || opt == DEVOPT_SB_LINEIN;
}
/* The jack rows' value · popup · apply — a Blaster's Mic In / Line In options and the on-board chip's
 * (§ct5880 · setup_cfg onboard_mic_in / onboard_line_in) share them.  Defined further down. */
static void jack_value(const char *t, char *out, UINT32 out_sz);
static void jack_popup(const char *t, BOOLEAN mic, const char *title);
static void jack_apply(char *t, UINTN cap, UINT8 cookie);
/* §8.6 — the printer's Printer row: a printer of this computer by id (prt_host.h),
 * picked from what is found when the list opens. */
static BOOLEAN opt_is_prt_host(UINT8 opt) { return opt == DEVOPT_PRT_HOST; }
/* §com-pass — COM ▶ Host Serial Port's Host Port row: a serial port of this computer by id (host/com_host.h),
 * picked from what is there when the list opens.  g_com_l = that list (the popup's cookies index it). */
static BOOLEAN opt_is_com_host(UINT8 opt) { return opt == DEVOPT_COM_HOST; }
static hcom_info_t g_com_l[22];          /* POPUP_MAX_OPTS - (none) - (not found) */
static int         g_com_n;
/* The printer in slot si prints to a PDF (Output = PDF File). */
static BOOLEAN prt_output_pdf_slot(const dev_slot_t *sl)
{
    const devspec_dev_t *dd = &devspec_devs[sl->dev];
    for (UINTN q = 0; q < dd->nopts; q++)
        if (dd->opts[q] == DEVOPT_PRT_OUTPUT) return devspec_opts[DEVOPT_PRT_OUTPUT].choices[sl->ch[q]].value == 0;
    return TRUE;
}
static void auto_audio_label(BOOLEAN capture, const host_audio_dev_t *ad, int na, char *out, UINT32 out_sz);
static char *opt_text_slot(UINTN si, UINTN p);   /* the k-th free-text option's buffer — below */
/* A typed value pending in the input modal (ui_setup_tick picks it up). */
static UINT16 g_input_dyn;                /* a typed value's row (DV_OPT_* · DV_IVSH_*) */
static UINT8  g_input_kind;               /* kind: 1 IPX server port · 2 IPX connect · 3 MAC · 4 IVSHMEM name · 5 IVSHMEM server */
static UINT32 g_noptdv;

/* dyn → hotkey_action_t (returns COUNT if dyn is not a hotkey row). */
static inline hotkey_action_t dv_to_hotkey_action(UINT16 dyn)
{
    if (dyn >= DV_HOTKEY_FIRST &&
        dyn <  DV_HOTKEY_FIRST + HOTKEY_ACTION_COUNT)
        return (hotkey_action_t)(dyn - DV_HOTKEY_FIRST);
    return HOTKEY_ACTION_COUNT;
}

typedef struct {
    setup_item_type_t type;
    const char *label;     /* SUBTITLE / TEXT / SUBMENU 에서 사용 */
    const char *value;     /* TEXT 에서만 사용 (dyn != DV_NONE 면 무시) */
    const char *help;      /* 선택 시 우측 help panel 에 표시 (NULL = 없음) */
    UINT8 submenu_id;      /* SUBMENU 일 때 진입 form id (FORM_*) */
    UINT16 dyn;            /* setup_dynamic_value_t (16 bits since §virtio-opt — the 8-bit range filled up) */
    /* TEXT 전용 — value 를 [...] 으로 감싸 ONEOF 와 동일한 시각으로
     * 렌더한다.  Storage Configuration 처럼 "슬롯 값" 의미인 항목에
     * 켠다 (Primary Master, Floppy A 등).  편집 가능/불가는 ONEOF 가
     * 입력 키에 반응 (popup 띄움) 하는 반면 TEXT_BRACKETED 는 안 한
     * 다는 동작 차이로 구분.  Main 탭처럼 순수 정보성 값은 false. */
    BOOLEAN slot_brackets;
    /* Dynamic LABEL (setup_dynamic_value_t), for rows whose left column is
     * itself a fact about the machine -- the PCI inventory prints the device
     * address there.  DV_NONE = use `label` verbatim.  Kept separate from
     * `dyn` (the value column) so a row can have both. */
    UINT16 dyn_label;
} setup_item_t;

/* "form" 은 한 화면 분량의 항목 모음.  탭의 root form 이 될 수도, 그 root
 * 에서 드릴다운으로 진입하는 sub-form 이 될 수도 있다. */
typedef struct {
    const char *title;     /* sub-form 일 때 body 상단에 표시 (root 면 NULL) */
    const setup_item_t *items;
    UINT32 item_count;
} setup_form_t;

/* Form id — forms[] 인덱스이자 SUBMENU 항목의 submenu_id 값. */
enum {
    FORM_MAIN,
    FORM_DEVICES,
    FORM_DEV_STORAGE,
    FORM_DEV_DISPLAY,
    FORM_DEV_AUDIO,
    FORM_MACHINE,
    FORM_DEV_SERIAL,
    FORM_DEV_PARALLEL,
    FORM_MAIN_USB,
    FORM_MAIN_DISPLAY,
    FORM_MAIN_AUDIO,
    FORM_MAIN_EXEC,
    FORM_SLOT_SETTINGS,     /* ▶ Settings of one slot's device — built per entry (build_settings_form) */
    FORM_MON_SETTINGS,      /* Host Displays ▶ Guest Monitor-N ▶ Settings (setup_edit_mon) */
    FORM_POST_SETTINGS,     /* Boot ▶ POST Screen ▶ Settings */
    FORM_DEV_NETWORK,
    FORM_DEV_PS2,
    FORM_DEV_USB,
    FORM_MACH_PCI,
    FORM_MACH_BOARD,
    FORM_MACH_CPU,
    FORM_MACH_ONB,
    FORM_MACH_POWER,
    FORM_MACH_STORCTL,      /* §stor-ctl — Machine ▶ Storage Controllers */
    FORM_DEV_IDE,           /* Devices ▶ Storage Configuration ▶ IDE Drives · VirtIO Block · VirtIO SCSI · Floppy */
    FORM_DEV_VBLK,
    FORM_DEV_VSCSI,
    FORM_DEV_FDD,
    FORM_DEV_HOSTCONN,      /* §v4 — Devices ▶ Host Connection (IVSHMEM · later virtio-vsock / console) */
    FORM_BOOT,
    FORM_TOOLS,
    FORM_TOOLS_DIAG,
    FORM_TOOLS_SNAP,
    FORM_TOOLS_SHOT,
    FORM_TOOLS_VIDEO,
    FORM_TOOLS_MACRO,       /* Tools ▶ Input & Output Macro (docs/host/DESIGN-MACRO.md) — rows: build_macro_form */
    FORM_TOOLS_HOTKEY,
    FORM_HK_FIRST,                                   /* one page per hotkey_cat_t (build_hotkey_forms) */
    FORM_HK_LAST = FORM_HK_FIRST + HOTKEY_CAT_COUNT - 1,
    FORM_SAVEEXIT,
    FORM_COUNT
};

/* -------- Main 탭 (단일 form, sub 없음) ----------------------------- */
/* Extended Memory popup choices (MB).  popup_build emits options in
 * this order with cookie = index; popup_commit maps cookie back here.
 * Mirrors setup_cfg.c::ram_mb_ladder; both must stay in sync.        */
/* (The Extended Memory choices are the pending machine's list — tools/devspec.py.) */

static const setup_item_t main_items[] = {
    { SETUP_ITEM_SUBTITLE, "Version Information", NULL, NULL, 0 },
    { SETUP_ITEM_TEXT, "Version Number", NULL,
      "OS Adapter version.  A newer one blinks next to it when found; "
      "Enter offers to update.", 0, DV_VERSION },
    { SETUP_ITEM_TEXT, "Build Date", __DATE__,
      "Date this OS Adapter image was compiled.", 0 },
    { SETUP_ITEM_TEXT, "Vendor", "OS Adapter Project", NULL, 0 },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "System Date & Time", NULL, NULL, 0 },
    { SETUP_ITEM_TEXT, "System Date", NULL,
      "Real-time clock date.",
      0, DV_SYS_DATE },
    { SETUP_ITEM_TEXT, "System Time", NULL,
      "Real-time clock time.",
      0, DV_SYS_TIME },

    /* The app's own behaviour for this machine, not the PC inside it
     * (DESIGN-SETUP-LAYOUT.md §1 — Execution Engine / Host Displays / … join here).
     * ★Two blank rows: the guest ↔ host boundary is wider than a group break (§2.1). */
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "OS Adapter Settings", NULL, NULL, 0 },
    { SETUP_ITEM_SUBMENU, "Execution Engine", NULL,
      "How the PC's CPU is run, how fast, and Fast Forward.",
      FORM_MAIN_EXEC },
    { SETUP_ITEM_SUBMENU, "Host Displays", NULL,
      "Which monitor shows the guest, and how its picture is scaled and "
      "filtered.",
      FORM_MAIN_DISPLAY },
    { SETUP_ITEM_SUBMENU, "Host Audio", NULL,
      "How the guest's sound reaches this computer.",
      FORM_MAIN_AUDIO },
    { SETUP_ITEM_SUBMENU, "Host USB", NULL,
      "This computer's USB devices: which of them the guest may see, and "
      "USB keyboards, mice and printers as the guest's.",
      FORM_MAIN_USB },
};

/* -------- Devices 탭 — root form (3 sub) ---------------------------- */
static const setup_item_t devices_root_items[] = {
    { SETUP_ITEM_SUBMENU, "Storage Configuration", NULL,
      "Hard disks, CD/DVD and floppy drives, and their media.",
      FORM_DEV_STORAGE },
    { SETUP_ITEM_SUBMENU, "Display Configuration", NULL,
      "The guest's video card and 3D add-on.",
      FORM_DEV_DISPLAY },
    { SETUP_ITEM_SUBMENU, "Audio Configuration", NULL,
      "Sound cards, MIDI and the PC speaker.",
      FORM_DEV_AUDIO },
    { SETUP_ITEM_SUBMENU, "Network Configuration", NULL,
      "Network adapter and how it connects.",
      FORM_DEV_NETWORK },
    { SETUP_ITEM_SUBMENU, "Serial Port Configuration", NULL,
      "What is attached to the COM ports.",
      FORM_DEV_SERIAL },
    { SETUP_ITEM_SUBMENU, "Parallel Port Configuration", NULL,
      "What is attached to the printer port.",
      FORM_DEV_PARALLEL },
    { SETUP_ITEM_SUBMENU, "PS/2 Configuration", NULL,
      "Which keyboard and mouse are the guest's, and mouse speed.",
      FORM_DEV_PS2 },
    { SETUP_ITEM_SUBMENU, "USB Configuration", NULL,
      "What is plugged into the USB ports: a keyboard, mouse, disk or other device.",
      FORM_DEV_USB, DV_USB_CFG_MENU },
    { SETUP_ITEM_SUBMENU, "Host Connection", NULL,
      "Shared memory between the guest and this computer's programs.",
      FORM_DEV_HOSTCONN, DV_HOSTCONN_MENU },
};

/* §v4 — Devices ▶ Host Connection.  The device itself is fitted on Machine ▶ Board & BIOS (Paravirtual Devices). */
static const setup_item_t dev_hostconn_items[] = {
    { SETUP_ITEM_SUBTITLE, "IVSHMEM (Shared Memory)", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Mode", NULL,
      "Plain: memory shared by name.  Doorbell: memory from an ivshmem "
      "server; peers can interrupt each other.  Applies after Save & Reset.",
      0, DV_IVSH_MODE },
    { SETUP_ITEM_ONEOF, "Size", NULL,
      "How much memory is shared.  Applies after Save & Reset.", 0, DV_IVSH_SIZE },
    { SETUP_ITEM_TEXT, "Shared Memory", NULL,
      "Name of the shared memory (one word).  Enter types a new name.  "
      "Applies after Save & Reset.", 0, DV_IVSH_NAME, TRUE },
    { SETUP_ITEM_TEXT, "Server Socket", NULL,
      "The ivshmem server's socket.  Enter types a new path.  "
      "Applies after Save & Reset.", 0, DV_IVSH_SERVER, TRUE },
    { SETUP_ITEM_ONEOF, "Vectors", NULL,
      "How many interrupt vectors the guest has.  Applies after Save & Reset.",
      0, DV_IVSH_VECTORS },
};

#define CD_MEDIA_HELP \
      "(auto): the disc in this computer's own CD/DVD drive.  (none): no " \
      "disc.  Or an image file.  Takes effect at once."
#define VIO_DISK_HELP \
      "A VirtIO hard disk, or none.  Applies after Save & Reset."
#define DRIVE_HELP \
      "None, a hard disk or a CD/DVD drive.  CD/DVD Writer: the guest can " \
      "write and erase the disc in this computer's own drive.  Applies " \
      "after Save & Reset."
#define VSCSI_HELP DRIVE_HELP
#define VIO_SRC_HELP \
      "A disk image from the Disk Pool, or a physical disk of this " \
      "computer.  Applies after Save & Reset."
/* §stor-ctl (user 12-02) — Storage Configuration is a page of ▶ rows, one per controller the machine has (Machine ▶
 * Storage Controllers), each its own page — the same place whatever the drive count (media: the Media menu · hotkey). */
static const setup_item_t dev_storage_items[] = {
    { SETUP_ITEM_SUBMENU, "IDE Drives", NULL,
      "Hard disks and CD/DVD drives on the IDE channels.  A number "
      "after + is unseen drives, waiting at positions now left out.",
      FORM_DEV_IDE, DV_STOR_IDE },
    { SETUP_ITEM_SUBMENU, "VirtIO Block", NULL,
      "VirtIO hard disks.",
      FORM_DEV_VBLK, DV_STOR_VBLK },
    { SETUP_ITEM_SUBMENU, "VirtIO SCSI", NULL,
      "Hard disks and CD/DVD drives on the VirtIO SCSI controller.",
      FORM_DEV_VSCSI, DV_STOR_VSCSI },
    { SETUP_ITEM_SUBMENU, "Floppy Drives", NULL,
      "Floppy drives A: and B: and the disks in them.",
      FORM_DEV_FDD, DV_STOR_FDD },
};

static const setup_item_t dev_ide_items[] = {
    { SETUP_ITEM_ONEOF, "Primary Master", NULL,
      DRIVE_HELP,
      0, DV_IDE_PM },
    { SETUP_ITEM_TEXT,  "  Source",         NULL,
      "A disk image from the Disk Pool, or a physical disk of this "
      "computer.  Applies after Save & Reset.",
      0, DV_HDD_SRC_PM, TRUE },
    { SETUP_ITEM_TEXT,  "  Media",          NULL,
      CD_MEDIA_HELP,
      0, DV_CD_MEDIA_PM, TRUE },
    { SETUP_ITEM_ONEOF, "Primary Slave", NULL,
      DRIVE_HELP,
      0, DV_IDE_PS },
    { SETUP_ITEM_TEXT,  "  Source",         NULL,
      "A disk image from the Disk Pool, or a physical disk of this "
      "computer.  Applies after Save & Reset.",
      0, DV_HDD_SRC_PS, TRUE },
    { SETUP_ITEM_TEXT,  "  Media",          NULL,
      CD_MEDIA_HELP,
      0, DV_CD_MEDIA_PS, TRUE },
    { SETUP_ITEM_ONEOF, "Secondary Master", NULL,
      DRIVE_HELP,
      0, DV_IDE_SM },
    { SETUP_ITEM_TEXT,  "  Source",         NULL,
      "A disk image from the Disk Pool, or a physical disk of this "
      "computer.  Applies after Save & Reset.",
      0, DV_HDD_SRC_SM, TRUE },
    { SETUP_ITEM_TEXT,  "  Media",          NULL,
      CD_MEDIA_HELP,
      0, DV_CD_MEDIA_SM, TRUE },
    { SETUP_ITEM_ONEOF, "Secondary Slave", NULL,
      DRIVE_HELP,
      0, DV_IDE_SS },
    { SETUP_ITEM_TEXT,  "  Source",         NULL,
      "A disk image from the Disk Pool, or a physical disk of this "
      "computer.  Applies after Save & Reset.",
      0, DV_HDD_SRC_SS, TRUE },
    { SETUP_ITEM_TEXT,  "  Media",          NULL,
      CD_MEDIA_HELP,
      0, DV_CD_MEDIA_SS, TRUE },
};

static const setup_item_t dev_vblk_items[] = {
    { SETUP_ITEM_ONEOF, "Disk 1", NULL, VIO_DISK_HELP, 0, DV_VIRTIO_BLK1 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, VIO_SRC_HELP,  0, DV_HDD_SRC_V1, TRUE },
    { SETUP_ITEM_ONEOF, "Disk 2", NULL, VIO_DISK_HELP, 0, DV_VIRTIO_BLK2 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, VIO_SRC_HELP,  0, DV_HDD_SRC_V2, TRUE },
    { SETUP_ITEM_ONEOF, "Disk 3", NULL, VIO_DISK_HELP, 0, DV_VIRTIO_BLK3 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, VIO_SRC_HELP,  0, DV_HDD_SRC_V3, TRUE },
    { SETUP_ITEM_ONEOF, "Disk 4", NULL, VIO_DISK_HELP, 0, DV_VIRTIO_BLK4 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, VIO_SRC_HELP,  0, DV_HDD_SRC_V4, TRUE },
};

static const setup_item_t dev_vscsi_items[] = {
    { SETUP_ITEM_ONEOF, "Target 0", NULL, VSCSI_HELP, 0, DV_VSCSI_T1 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, VIO_SRC_HELP,  0, DV_HDD_SRC_S1, TRUE },
    { SETUP_ITEM_TEXT,  "  Media",  NULL, CD_MEDIA_HELP, 0, DV_CD_MEDIA_V1, TRUE },
    { SETUP_ITEM_ONEOF, "Target 1", NULL, VSCSI_HELP, 0, DV_VSCSI_T2 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, VIO_SRC_HELP,  0, DV_HDD_SRC_S2, TRUE },
    { SETUP_ITEM_TEXT,  "  Media",  NULL, CD_MEDIA_HELP, 0, DV_CD_MEDIA_V2, TRUE },
    { SETUP_ITEM_ONEOF, "Target 2", NULL, VSCSI_HELP, 0, DV_VSCSI_T3 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, VIO_SRC_HELP,  0, DV_HDD_SRC_S3, TRUE },
    { SETUP_ITEM_TEXT,  "  Media",  NULL, CD_MEDIA_HELP, 0, DV_CD_MEDIA_V3, TRUE },
    { SETUP_ITEM_ONEOF, "Target 3", NULL, VSCSI_HELP, 0, DV_VSCSI_T4 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, VIO_SRC_HELP,  0, DV_HDD_SRC_S4, TRUE },
    { SETUP_ITEM_TEXT,  "  Media",  NULL, CD_MEDIA_HELP, 0, DV_CD_MEDIA_V4, TRUE },
};

static const setup_item_t dev_fdd_items[] = {
    { SETUP_ITEM_ONEOF, "Floppy A", NULL,
      "The drive type.  Applies after Save & Reset.",
      0, DV_FDD_A_TYPE },
    { SETUP_ITEM_TEXT,  "  Media",          NULL,
      "The disk in this drive.  Enter picks an image file.",
      0, DV_FDD_A_MEDIA, TRUE },
    { SETUP_ITEM_ONEOF, "Floppy B", NULL,
      "The drive type, or none.  Applies after Save & Reset.",
      0, DV_FDD_B_TYPE },
    { SETUP_ITEM_TEXT,  "  Media",          NULL,
      "The disk in this drive.  Enter picks an image file.",
      0, DV_FDD_B_MEDIA, TRUE },
};
#undef VIO_DISK_HELP
#undef VIO_SRC_HELP
#undef VSCSI_HELP

/* Main ▶ Host Displays — the host's side of the picture: which monitor, and how
 * the guest's frame is scaled and filtered onto it.  Not the guest's video card
 * (Devices ▶ Display Configuration) — DESIGN-SETUP-LAYOUT.md §3.4. */
/* Host Displays ▶ Guest Monitor-N ▶ Settings — that guest monitor's scaling and
 * effects (the rows edit EDMON = mon[setup_edit_mon]).  2026-11-18 user: these
 * are per monitor, opened like a sound card's ▶ Settings. */
static char mon_settings_title[40];
static const setup_item_t mon_settings_items[] = {
    { SETUP_ITEM_SUBTITLE, "Scaling", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Stretch Mode",      NULL,
      "Integer: whole-pixel scale, centered.  Fit: keep aspect.  "
      "Stretch: fill the display.",
      0, DV_STRETCH_MODE },
    { SETUP_ITEM_ONEOF, "  Scale Cap",       NULL,
      "Largest integer scale.  (auto) = as large as fits.",
      0, DV_SCALE_CAP },
    { SETUP_ITEM_ONEOF, "  Anti-Aliasing",   NULL,
      "Smooths fractional scaling.  Off = sharp pixel edges.",
      0, DV_AA_ENABLED },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "Effects", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "CRT Effect",    NULL,
      "Turns the scanline and RGB mask effects on or off.",
      0, DV_CRT_ENABLED },
    { SETUP_ITEM_ONEOF, "  Scanline",    NULL,
      "Darken every other row to imitate CRT scanlines.",
      0, DV_CRT_SCANLINE },
    { SETUP_ITEM_ONEOF, "  RGB Mask",    NULL,
      "Imitates a CRT's R/G/B sub-pixel mask.",
      0, DV_CRT_MASK },
};

/* Main ▶ Host Displays — two-level monitors (2026-11-18 user): here, which host
 * monitor is Guest Monitor-1 / -2 (+ each one's ▶ Settings); the guest's devices
 * are cabled to those names in Devices ▶ Display.  Then the policies.  Built by
 * build_slot_forms (a ▶ Settings row only for a monitor that is not (none)). */
static setup_item_t host_display_rows[16];

static UINT32 build_host_display_rows(void);

/* Main ▶ Host Audio — how the guest's sound reaches this computer.  The cards
 * themselves are Devices ▶ Audio Configuration (built from the catalog). */
static const setup_item_t host_audio_items[] = {
    { SETUP_ITEM_SUBTITLE, "Devices", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Output Device", NULL,
      "Where the guest's sound plays.  (auto) = the one set for this "
      "computer in Manager.  At once, while the guest runs.", 0, DV_AUDIO_OUT },
    { SETUP_ITEM_ONEOF, "Volume", NULL,
      "How loud this computer plays, for every machine.  At once.  Also the "
      "keyboard's volume keys and the Volume hotkeys.", 0, DV_HOST_VOLUME },
    { SETUP_ITEM_ONEOF, "Microphone", NULL,
      "The microphone a sound card's Mic In (auto) uses.  (auto) = the one "
      "set for this computer in Manager.  At once.", 0, DV_AUDIO_IN },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "Policies", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Prefer Host PC Speaker", NULL,
      "For a PC Speaker Path of (auto): Yes = this computer's own speaker "
      "if it has one, No = the audio output.  Applies after Save & Reset.",
      0, DV_PCSPK_PREFER },
};

/* Main ▶ Execution Engine (DESIGN-SETUP-LAYOUT.md §3.6).  Two different axes:
 * CPU Speed makes the PC's CPU faster (its clock follows the host), Fast Forward
 * makes the PC's TIME run faster (waits, loading pauses, timer-paced scenes). */
static const setup_item_t exec_items[] = {
    { SETUP_ITEM_ONEOF, "Engine",            NULL,
      "JIT: translates the guest's code.  Host CPU: runs it directly - "
      "fast, but slow on heavy device use.  Hybrid: switches between the two.",
      0, DV_EXEC_ENGINE },
    { SETUP_ITEM_ONEOF, "  CPU Speed",       NULL,
      "Real-time: the machine's own clock.  Max: as fast as this computer "
      "allows.  1/2 - 1/64: a slower CPU, for games that run too fast; "
      "timers and sound keep their speed.",
      0, DV_CPU_SPEED },
    { SETUP_ITEM_ONEOF, "  Hypervisor APIC", NULL,
      "On: this computer's hypervisor runs the PC's local APIC - faster disk "
      "and network on the Host CPU engine.  Off for Windows XP and other "
      "32-bit Windows NT: they are slower with it.  Applies after Save & Reset.",
      0, DV_HV_APIC },
    { SETUP_ITEM_ONEOF, "Fast Forward",      NULL,
      "Makes waits and loading pauses pass sooner.  Off at every boot; "
      "the hotkey turns it on at this rate.",
      0, DV_FF },
};

/* -------- Advanced 탭 — root form (5 sub) --------------------------- */
/* -------- Machine 탭 (DESIGN-SETUP-LAYOUT.md §1) --------------------
 * DESIGN-MACHINE D3: the machine class decides the board (① — shown read-only)
 * and offers what its socket/board takes (② — lists, even with one entry, so a
 * second choice later changes nothing on screen).  Everything here is a reboot
 * item. */
/* 2026-11-18 user: everything about the machine sits under its class — the board
 * and its BIOS, processor and memory, the board's ports, PCI, power.  Each ▶ row
 * carries a one-line summary (DV_SUM_*) so the page reads at a glance. */
static const setup_item_t machine_root_items[] = {
    { SETUP_ITEM_SUBTITLE, "Machine", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Machine Class", NULL,
      "The kind of computer: 486 (1992), Pentium II (1997) or Pentium 4 "
      "(2002).  Applies after Save & Reset.",
      0, DV_MACH_CLASS },
    { SETUP_ITEM_SUBMENU, "  Board & BIOS", NULL,
      "The motherboard and its system BIOS.",
      FORM_MACH_BOARD, DV_SUM_BOARD },
    { SETUP_ITEM_SUBMENU, "  Processor & Memory", NULL,
      "CPU type, clock and cores; memory size.",
      FORM_MACH_CPU, DV_SUM_CPU },
    { SETUP_ITEM_SUBMENU, "  Integrated Peripherals", NULL,
      "The board's own serial and printer ports.",
      FORM_MACH_ONB },
    { SETUP_ITEM_SUBMENU, "  Storage Controllers", NULL,
      "IDE channels and VirtIO storage controllers, and how many drives "
      "each has.", FORM_MACH_STORCTL },
    { SETUP_ITEM_SUBMENU, "  PCI Configuration", NULL,
      "PnP OS, PCI device inventory, IRQ routing.",
      FORM_MACH_PCI },
    { SETUP_ITEM_SUBMENU, "  Power Management", NULL,
      "APM / ACPI support, power button action.",
      FORM_MACH_POWER },
};

static const setup_item_t mach_board_items[] = {
    { SETUP_ITEM_ONEOF, "Board", NULL,
      /* measured 2026-12-27: P65UP5 stops at «Detecting HDD» from 65,536 cylinders (31.5 GB; 86Box too),
       * 486SV2G counts cylinders modulo 4096 (2 GB) */
      "Generic: built-in BIOS.  A period board asks for its own BIOS "
      "ROM file and takes only small disks: P65UP5 up to 31 GB (it "
      "stops at power-on with a larger one), 486SV2G under 2 GB.  "
      "Applies after Save & Reset.", 0, DV_MACHINE },
    { SETUP_ITEM_TEXT, "  Chipset", NULL,
      "Set by the board.",
      0, DV_CHIPSET },
    { SETUP_ITEM_TEXT, "  Super I/O", NULL,
      "Set by the board: the chip behind the serial, printer and floppy "
      "ports.", 0, DV_SUPERIO },
    { SETUP_ITEM_TEXT, "  System BIOS", NULL,
      "Set by the board.", 0, DV_SYSROM },
    { SETUP_ITEM_TEXT, "    ROM File", NULL,
      "The board's BIOS ROM file.  Enter picks another file.  Applies after "
      "Save & Reset.",
      0, DV_SYSROM_FILE, TRUE },
    /* §virtio-opt (DESIGN-PARAVIRT-DEVICES §3 · user 12-02) — the chipset-level switches the paravirtual devices
     * hang on; their details are on the Devices tab. */
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "Paravirtual Devices", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "VirtIO", NULL,
      "On: VirtIO disks and network adapters can be chosen.  "
      "Applies after Save & Reset.", 0, DV_VIRTIO },
    { SETUP_ITEM_ONEOF, "IVSHMEM", NULL,
      "On: memory shared with this computer's programs, set in Devices > "
      "Host Connection.  Applies after Save & Reset.", 0, DV_IVSHMEM },
};

/* §stor-ctl (user 12-02) — the controllers and their drive counts.  A drive at a position a controller no longer has
 * waits there, unseen, and comes back with the position. */
static const setup_item_t mach_storctl_items[] = {
    { SETUP_ITEM_ONEOF, "Onboard IDE", NULL,
      "Both channels (four drives), primary only (two) or none.  "
      "Applies after Save & Reset.",
      0, DV_STC_IDE },
    { SETUP_ITEM_ONEOF, "VirtIO Block", NULL,
      "How many VirtIO hard disks, or none.  Applies after Save & Reset.",
      0, DV_STC_VBLK },
    { SETUP_ITEM_ONEOF, "VirtIO SCSI", NULL,
      "How many drives on the VirtIO SCSI controller, or none.  "
      "Applies after Save & Reset.", 0, DV_STC_VSCSI },
};

static const setup_item_t mach_cpu_items[] = {
    { SETUP_ITEM_SUBTITLE, "Processor", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "CPU Type", NULL,
      "The processor in the socket.  Applies after Save & Reset.",
      0, DV_CPU_MODEL },
    { SETUP_ITEM_ONEOF, "CPU Clock", NULL,
      "Core clock.  Applies after Save & Reset.",
      0, DV_CPU_MHZ },
    { SETUP_ITEM_ONEOF, "CPU Cores", NULL,
      "Processor cores this machine class offers.",
      0, DV_CPU_CORES },
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "Memory", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Extended Memory", NULL,
      "RAM exposed to the guest.  Applies after Save & Reset.",
      0, DV_EXT_MEMORY },
};

static const setup_item_t mach_onb_items[] = {
    { SETUP_ITEM_ONEOF, "Onboard Serial", NULL,
      "The board's serial ports: COM1 at 3F8h (IRQ 4) and COM2 at 2F8h "
      "(IRQ 3), or none.  Applies after Save & Reset.",
      0, DV_ONB_SERIAL },
    { SETUP_ITEM_ONEOF, "Onboard Parallel", NULL,
      "The board's printer port: LPT1 at 378h (IRQ 7), or none.  "
      "Applies after Save & Reset.",
      0, DV_ONB_PARALLEL },
    { SETUP_ITEM_ONEOF, "Onboard USB", NULL,
      "The chipset's USB controller (two ports), or none.  "
      "Applies after Save & Reset.",
      0, DV_ONB_USB },
    { SETUP_ITEM_ONEOF, "USB 2.0 Card", NULL,
      "A USB 2.0 PCI card (four ports), or none.  "
      "Applies after Save & Reset.",
      0, DV_USB2_CARD },
    { SETUP_ITEM_ONEOF, "Onboard Audio", NULL,
      "The board's own sound chip, or none.  Applies after Save & Reset.",
      0, DV_ONB_AUDIO },
};

/* Serial / Parallel pages — built from the machine's slot list (tools/devspec.py,
 * classes `com` / `lpt`) by build_slot_forms(): one row per port, its value the
 * device plugged in; a device added to the catalog shows up here without touching this file
 * (DESIGN-SETUP-LAYOUT.md §3.2). */
#define SLOT_FORM_MAX  (DEVSPEC_SLOT_MAX + 2)
static setup_item_t serial_items[SLOT_FORM_MAX];
static setup_item_t display_items[SLOT_FORM_MAX * 3];
static setup_item_t parallel_items[SLOT_FORM_MAX];

/* USB 는 게스트 컨트롤러 노출이 없는 "legacy translation only" 환경.
 * host 에 꽂힌 USB 장치를 PS/2 (입력) 또는 IDE 슬롯 (저장) 으로 변환만 한다.
 * 따라서 메뉴는 변환 정책 토글 + 변환 안내. */
static const setup_item_t adv_usb_items[] = {
    { SETUP_ITEM_ONEOF, "USB Storage Auto-mount", NULL,
      "Put a USB floppy or CD drive into a free Floppy / CD-ROM slot by "
      "itself.  Applies after Save & Reset.",
      0, DV_USB_AUTO_MOUNT },
    { SETUP_ITEM_ONEOF, "  Allow Floppy Conversion", NULL,
      "Mount a USB drive that looks like a floppy into a Floppy slot.  "
      "Applies after Save & Reset.",
      0, DV_USB_AUTO_FLOPPY },
    { SETUP_ITEM_ONEOF, "  Allow CD-ROM Conversion", NULL,
      "Mount a USB drive holding a CD image into a CD-ROM slot.  "
      "Applies after Save & Reset.",
      0, DV_USB_AUTO_CD },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "Input", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "USB Keyboard as PS/2", NULL,
      "Yes: a USB keyboard may be the guest's PS/2 keyboard.  "
      "Applies after Save & Reset.",
      0, DV_USB_KBD_PS2 },
    { SETUP_ITEM_ONEOF, "USB Mouse as PS/2", NULL,
      "Yes: a USB mouse may be the guest's PS/2 mouse.  "
      "Applies after Save & Reset.", 0, DV_USB_MOUSE_PS2 },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "Printer", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Allow Printer Conversion", NULL,
      "Enabled: a USB printer of this computer can be the guest's printer.  "
      "Disabled: print jobs stay PDFs.  Takes effect at once.",
      0, DV_USB_PRINTER },
};

/* The page as shown: the way to USB Device Defaults (not in a desktop's window), then adv_usb_items. */
static setup_item_t host_usb_rows[4 + sizeof adv_usb_items / sizeof adv_usb_items[0]];

/* Devices ▶ PS/2 Configuration (2026-11-18 user) — the host side of the guest's
 * PS/2 keyboard and mouse, and how the mouse feels.  host/input_enum.c. */
static const setup_item_t dev_ps2_items[] = {
    { SETUP_ITEM_SUBTITLE, "Keyboard", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Host Keyboard", NULL,
      "The keyboard of this computer that is the guest's.  (auto) = every "
      "one no USB port has.  Applies after Save & Reset.", 0, DV_PS2_KBD },
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "Mouse", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Host Mouse", NULL,
      "The mouse of this computer that is the guest's.  (auto) = every "
      "one no USB port has.  Applies after Save & Reset.", 0, DV_PS2_MOUSE },
    { SETUP_ITEM_ONEOF, "  Mouse Speed", NULL,
      "How this computer's mouse moves the guest's.  Host Pointer = as a "
      "desktop pointer would, whatever the guest resolution (like QEMU).  "
      "DPI = the mouse's own counts at that share.  Period = what the "
      "guest asks (slow).  Applies at once.", 0, DV_MOUSE_SPEED },
    { SETUP_ITEM_ONEOF, "  Pointer Speed", NULL,
      "Host Pointer speed, as a desktop's slider: -1.0 (slowest) to "
      "+1.0 (twice).  Only for Mouse Speed = Host Pointer.  Applies at "
      "once.", 0, DV_POINTER_SPEED },
    { SETUP_ITEM_ONEOF, "  Mouse Acceleration", NULL,
      "On = the Host Pointer goes further the faster you move, as a "
      "desktop's (the guest adds its own on top).  Off = the same at any "
      "speed.  Only for Mouse Speed = Host Pointer.  Applies at once.", 0, DV_MOUSE_ACCEL },
    { SETUP_ITEM_ONEOF, "  Report Rate", NULL,
      "Mouse reports per second.  Guest: the rate the guest set.  "
      "Applies after Save & Reset.", 0, DV_MOUSE_RATE },
};

/* Devices ▶ USB Configuration (§usb-cfg · DESIGN-P4-CLASS §3 U7) — the guest's USB root ports, there only while Onboard
 * USB is on.  Two layers, as an IDE position (2026-12-27 user): the port = what the guest finds there, its Source = where
 * that comes from.  Keyboard · Mouse · Storage are our devices, Host USB Device is this computer's own. */
#define USB_PORT_HELP \
      "What the guest finds on this port.  Keyboard, Mouse, Storage: a USB " \
      "one of ours, fed by the Source.  Host USB Device: one that is " \
      "plugged into this computer.  Takes effect at once."
#define USB_SRC_HELP \
      "Where it comes from.  Host USB Device, (auto): the USB disks you plug " \
      "in, and what you give in Ctrl+Alt+Pause > Media & USB - never a " \
      "keyboard or a mouse."
static const setup_item_t dev_usb_items[] = {
    /* §7A E4 — with the USB 2.0 card fitted the page has two sections, each under its heading; a board
     * alone keeps the plain list it always had. */
    { SETUP_ITEM_SUBTITLE, "Onboard USB", NULL, NULL, 0, DV_USB_ONB_TITLE },
    { SETUP_ITEM_ONEOF, "USB Port 1", NULL, USB_PORT_HELP, 0, DV_USB_PORT1 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, USB_SRC_HELP, 0, DV_HDD_SRC_U1, TRUE },
    { SETUP_ITEM_ONEOF, "USB Port 2", NULL, USB_PORT_HELP, 0, DV_USB_PORT2 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, USB_SRC_HELP, 0, DV_HDD_SRC_U2, TRUE },
    /* P3b — the ICH2 board's second controller (USB #2 · 00:1F.4) */
    { SETUP_ITEM_ONEOF, "USB Port 3", NULL, USB_PORT_HELP, 0, DV_USB_PORT3 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, USB_SRC_HELP, 0, DV_HDD_SRC_U3, TRUE },
    { SETUP_ITEM_ONEOF, "USB Port 4", NULL, USB_PORT_HELP, 0, DV_USB_PORT4 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, USB_SRC_HELP, 0, DV_HDD_SRC_U4, TRUE },
    /* §7A E4 — the USB 2.0 card's four ports (only with the card fitted on Machine) */
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, DV_USB_ONB_TITLE },     /* between the two sections only */
    { SETUP_ITEM_SUBTITLE, "USB 2.0 Card", NULL, NULL, 0, DV_USB_CARD_TITLE },
    { SETUP_ITEM_ONEOF, "USB 2.0 Port 1", NULL, USB_PORT_HELP, 0, DV_USB_PORT5 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, USB_SRC_HELP, 0, DV_HDD_SRC_U5, TRUE },
    { SETUP_ITEM_ONEOF, "USB 2.0 Port 2", NULL, USB_PORT_HELP, 0, DV_USB_PORT6 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, USB_SRC_HELP, 0, DV_HDD_SRC_U6, TRUE },
    { SETUP_ITEM_ONEOF, "USB 2.0 Port 3", NULL, USB_PORT_HELP, 0, DV_USB_PORT7 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, USB_SRC_HELP, 0, DV_HDD_SRC_U7, TRUE },
    { SETUP_ITEM_ONEOF, "USB 2.0 Port 4", NULL, USB_PORT_HELP, 0, DV_USB_PORT8 },
    { SETUP_ITEM_TEXT,  "  Source", NULL, USB_SRC_HELP, 0, DV_HDD_SRC_U8, TRUE },
};
#undef USB_PORT_HELP
#undef USB_SRC_HELP

/* Audio / Network pages — built from the catalog by build_slot_forms. */
static setup_item_t audio_items[SLOT_FORM_MAX * 4];
static setup_item_t network_items[SLOT_FORM_MAX];
static setup_item_t settings_items[DEVSPEC_OPT_MAX + 2];
static char         settings_title[48];

static const setup_item_t adv_pci_items[] = {
    { SETUP_ITEM_TEXT, "PnP OS Installed", NULL,
      "Who assigns PCI resources.  On a period board, set it in the "
      "board's own BIOS Setup (Del at POST).", 0, DV_PCI_PNP },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, 0 },
    { SETUP_ITEM_SUBTITLE, "PCI Device Inventory", NULL, NULL, 0, 0 },
    /* ★These rows are READ OUT OF THE MACHINE, not typed here.  Both columns
     * come from the live pci_devices[] table: the address and chip on the
     * left, the interrupt line the firmware assigned on the right.  A list
     * maintained by hand next to the emulation is right only until someone
     * moves a device -- this page still showed the SVGA at 00:02.0 a day
     * after it moved to 00:09.0, and the NIC at 00:03.0 after that moved
     * too.  Rows past the end of the table hide themselves. */
#define PCI_INV_HELP \
      "PCI devices: address, chip, and the IRQ the BIOS assigned."
    { SETUP_ITEM_TEXT, NULL, NULL, PCI_INV_HELP, 0, DV_PCI_INV_0, 0, DV_PCI_INV_0 },
    { SETUP_ITEM_TEXT, NULL, NULL, PCI_INV_HELP, 0, DV_PCI_INV_1, 0, DV_PCI_INV_1 },
    { SETUP_ITEM_TEXT, NULL, NULL, PCI_INV_HELP, 0, DV_PCI_INV_2, 0, DV_PCI_INV_2 },
    { SETUP_ITEM_TEXT, NULL, NULL, PCI_INV_HELP, 0, DV_PCI_INV_3, 0, DV_PCI_INV_3 },
    { SETUP_ITEM_TEXT, NULL, NULL, PCI_INV_HELP, 0, DV_PCI_INV_4, 0, DV_PCI_INV_4 },
    { SETUP_ITEM_TEXT, NULL, NULL, PCI_INV_HELP, 0, DV_PCI_INV_5, 0, DV_PCI_INV_5 },
    { SETUP_ITEM_TEXT, NULL, NULL, PCI_INV_HELP, 0, DV_PCI_INV_6, 0, DV_PCI_INV_6 },
    { SETUP_ITEM_TEXT, NULL, NULL, PCI_INV_HELP, 0, DV_PCI_INV_7, 0, DV_PCI_INV_7 },
#undef PCI_INV_HELP
    { SETUP_ITEM_TEXT, "Shown while running", NULL,   /* (12-08 — 이름 칸 25 칸에 넘쳤다 · SETUP_WIDTH_CHECK) */
      "Start the machine and open Setup there to see the inventory and IRQ "
      "routing.",
      0, DV_NO_MACHINE_NOTE },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, DV_MACHINE_ONLY },
    { SETUP_ITEM_SUBTITLE, "IRQ Routing (PIIX3)", NULL, NULL, 0, DV_MACHINE_ONLY },
    { SETUP_ITEM_TEXT, "PIRQ A", NULL,
      "Set by the BIOS during POST.",
      0, DV_PIRQ_A },
    { SETUP_ITEM_TEXT, "PIRQ B", NULL,
      "Set by the BIOS during POST.", 0, DV_PIRQ_B },
    { SETUP_ITEM_TEXT, "PIRQ C", NULL,
      "Set by the BIOS during POST.", 0, DV_PIRQ_C },
    { SETUP_ITEM_TEXT, "PIRQ D", NULL,
      "Set by the BIOS during POST.", 0, DV_PIRQ_D },
};

/* Power Management — read from the board (2026-11-18: the old fixed rows said
 * «no INT 15h» although SeaBIOS is built with APM, and showed ACPI on the Award
 * board, which has no PIIX4 ACPI function). */
static const setup_item_t adv_power_items[] = {
    { SETUP_ITEM_TEXT, "APM Support",         NULL,
      "The board's APM support.  Set by the board.", 0, DV_PM_APM },
    { SETUP_ITEM_TEXT, "ACPI Support",        NULL,
      "The board's ACPI support.  Set by the board.", 0, DV_PM_ACPI },
    { SETUP_ITEM_TEXT, "ACPI Suspend Type",   NULL,
      "Suspend-to-RAM (S3) or Suspend-to-Disk (S4).  The OS picks.", 0, DV_PM_SUSPEND },
    { SETUP_ITEM_TEXT, "Power Button",        NULL,
      "With ACPI, a press asks the OS to shut down; held 4 s it cuts "
      "power.", 0, DV_PM_PWRBTN },
};

/* -------- Boot 탭 (단일 form) --------------------------------------- */
/* pending_boot_cfg 와 동기 — 편집은 popup ONEOF.  Save & Exit 시
 * /BOOT.INI 로 write. */
static const setup_item_t boot_items[] = {
    { SETUP_ITEM_SUBTITLE, "Boot Priority", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "1st Boot Device", NULL,
      "The first device to boot from.  Applies after Save & Reset.",
      0, DV_BOOT_1ST },
    { SETUP_ITEM_ONEOF, "2nd Boot Device", NULL,
      "Tried if the first fails.  Applies after Save & Reset.", 0, DV_BOOT_2ND },
    { SETUP_ITEM_ONEOF, "3rd Boot Device", NULL,
      "Tried if the first two fail.  Applies after Save & Reset.", 0, DV_BOOT_3RD },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "Boot Options", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "Setup Timeout",     NULL,
      "Minimum seconds the POST screen stays up so you can press Del for "
      "Setup.  Applies after Save & Reset.",
      0, DV_BOOT_TIMEOUT },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_SUBTITLE, "POST Screen", NULL, NULL, 0 },
    { SETUP_ITEM_ONEOF, "POST Screen Style", NULL,
      "The look of the power-on screen.  Applies after Save & Reset.",
      0, DV_POST_STYLE },
    { SETUP_ITEM_SUBMENU, "  Settings", NULL,
      "This style's resolution, logo and certification mark.",
      FORM_POST_SETTINGS },
};

/* Boot ▶ POST Screen ▶ Settings (Award style). */
static const setup_item_t post_settings_items[] = {
    { SETUP_ITEM_ONEOF, "Resolution", NULL,
      "640x350: as the period screen.  720x400: VGA text.  "
      "Applies after Save & Reset.", 0, DV_POST_RES },
    { SETUP_ITEM_ONEOF, "Logo", NULL,
      "The small logo left of the title.  (auto): OS Adapter's own.  BMP "
      "File...: yours (up to 40x32).  Applies after Save & Reset.",
      0, DV_POST_LOGO },
    { SETUP_ITEM_TEXT, "Cert Mark", NULL,
      "The mark in the top-right corner (BMP, up to 128x80).  Enter picks "
      "the file.  Applies after Save & Reset.",
      0, DV_POST_MARK, TRUE },
    { SETUP_ITEM_ONEOF, "With a Period BIOS", NULL,
      "A period BIOS draws its own POST screen.  Hide: skip this one.  "
      "Show: both appear.  Applies after Save & Reset.", 0, DV_POST_PERIOD },
};

/* -------- Tools 탭 root ---------------------------------------------- *
 * 하위 페이지만 (Diagnostics · Snapshots · Screenshots · Video Capture · Hotkey Bindings) + GAP +
 * About 단독 모달.  핫키는 Snapshots · Screenshots · Video Capture 를 한 분류의 세 소제목으로
 * 묶는다 (2026-11-22 사용자).                                              */
static const setup_item_t tools_items[] = {
    { SETUP_ITEM_SUBMENU, "Diagnostics", NULL,
      "Log, CPU state and memory viewers; debug ports.",
      FORM_TOOLS_DIAG },
    { SETUP_ITEM_SUBMENU, "Snapshots", NULL,
      "Save the PC's whole state and load it back later.", FORM_TOOLS_SNAP },
    { SETUP_ITEM_SUBMENU, "Screenshots", NULL,
      "The screenshot gallery and where screenshots are saved.", FORM_TOOLS_SHOT },
    { SETUP_ITEM_SUBMENU, "Video Capture", NULL,
      "Recording the PC's screen and sound to a video.  (auto) = the "
      "setting in Manager.",
      FORM_TOOLS_VIDEO },
    { SETUP_ITEM_SUBMENU, "Input & Output Macro", NULL,
      "Rules that watch the PC and act by themselves: type keys into the guest, play a sound, write the "
      "log, take a screenshot.", FORM_TOOLS_MACRO },
    { SETUP_ITEM_SUBMENU, "Hotkey Bindings", NULL,
      "This machine's hotkeys.  (auto) = the hotkey set in Manager.",
      FORM_TOOLS_HOTKEY },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, 0 },
    { SETUP_ITEM_TEXT, "About",               "",
      "Version, license, credits.", 0, 0 },
};

/* -------- Tools > Diagnostics 서브폼 -------------------------------- */
static const setup_item_t tools_diag_items[] = {
    { SETUP_ITEM_SUBTITLE, "Inspection", NULL, NULL, 0, 0 },
    { SETUP_ITEM_TEXT, "View Host Log",        "",
      "Shows what the guest writes to the debug ports.",
      0, 0 },
    { SETUP_ITEM_TEXT, "View Execution State", "",
      "Inspect and edit the guest CPU: disassembly, registers, stack.",
      0, 0 },
    { SETUP_ITEM_TEXT, "View Memory",          "",
      "Inspect and edit guest memory.",
      0, 0 },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, 0 },
    { SETUP_ITEM_SUBTITLE, "Debug Output", NULL, NULL, 0, 0 },
    { SETUP_ITEM_ONEOF, "Debug Port (0xE9)",  NULL,
      "Bytes the guest writes here go to the host log.",
      0, DV_DBGPORT_E9 },
    { SETUP_ITEM_ONEOF, "Debug Port (0x402)", NULL,
      "Bytes the guest writes here go to the host log.",
      0, DV_DBGPORT_402 },
    { SETUP_ITEM_ONEOF, "Output Target",      NULL,
      "Where debug output goes: the Host Log viewer.  When OS Adapter runs "
      "on another OS, also its standard output (for development).",
      0, DV_DEBUG_OUTPUT },
};

/* -------- Tools > Snapshots 서브폼 -------------------------------------------------------- *
 * Manage Snapshots (Layer 3 Snapshot Manager) + where the files go (§snap-name — a snapshot is
 * SNAPSHOT/<name>.SNP).  File Name · Folder are shown, not edited. */
static const setup_item_t tools_snap_items[] = {
    { SETUP_ITEM_TEXT, "Manage Snapshots", NULL,
      "Save the PC's whole state to a snapshot, load it back, rename or delete "
      "snapshots.", 0, 0 },
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, 0 },
    { SETUP_ITEM_TEXT, "File Name",   "<name>.SNP",
      "A snapshot's file is named after it - rename it in the Snapshot Manager.  "
      "Quick Save is QUICK.SNP.", 0, 0 },
    { SETUP_ITEM_TEXT, "Folder",      "SNAPSHOT/",
      "The SNAPSHOT folder in this machine's folder.", 0, 0 },
};

/* -------- Tools > Screenshots 서브폼 ---------------------------------------------------- */
static const setup_item_t tools_shot_items[] = {
    { SETUP_ITEM_TEXT, "Open Screenshot Gallery", NULL,
      "Browse, view and delete the screenshots taken on this machine.", 0, 0 },
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, 0 },
    { SETUP_ITEM_TEXT, "File Name",   "SHOT###.PNG",
      "New screenshots are numbered in turn.", 0, 0 },
    { SETUP_ITEM_TEXT, "Folder",      "SCREENSHOT/",
      "The SCREENSHOT folder in this machine's folder.", 0, 0 },
};

/* -------- Tools > Video Capture 서브폼 (§vidcap · DESIGN-VIDEO-CAPTURE §3) -------- *
 * Every row is live (dark magenta) — a recording takes them when it starts, so a change made
 * during one applies from the next. */
static const setup_item_t tools_video_items[] = {
    { SETUP_ITEM_SUBTITLE, "Picture", NULL, NULL, 0, 0 },
    { SETUP_ITEM_ONEOF, "Frame Size", NULL,
      VCAP_HELP_FRAME,
      0, DV_VCAP_FIRST + 0 },
    { SETUP_ITEM_ONEOF, "  Canvas Size", NULL,
      VCAP_HELP_CANVAS, 0, DV_VCAP_FIRST + 1 },
    { SETUP_ITEM_ONEOF, "Aspect", NULL,
      VCAP_HELP_ASPECT, 0, DV_VCAP_FIRST + 2 },
    { SETUP_ITEM_ONEOF, "Scaling", NULL,
      VCAP_HELP_SCALING, 0, DV_VCAP_FIRST + 3 },
    { SETUP_ITEM_ONEOF, "Display Effects", NULL,
      VCAP_HELP_EFFECTS, 0, DV_VCAP_FIRST + 9 },
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, 0 },
    { SETUP_ITEM_SUBTITLE, "Encoding", NULL, NULL, 0, 0 },
    { SETUP_ITEM_ONEOF, "Frame Rate", NULL,
      VCAP_HELP_RATE, 0, DV_VCAP_FIRST + 4 },
    { SETUP_ITEM_ONEOF, "Video Quality", NULL,
      VCAP_HELP_QUALITY, 0, DV_VCAP_FIRST + 5 },
    { SETUP_ITEM_ONEOF, "File Format", NULL,
      VCAP_HELP_FORMAT, 0, DV_VCAP_FIRST + 8 },
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, 0 },
    { SETUP_ITEM_SUBTITLE, "Recording", NULL, NULL, 0, 0 },
    { SETUP_ITEM_ONEOF, "Source Monitor", NULL,
      VCAP_HELP_SOURCE,
      0, DV_VCAP_FIRST + 6 },
    { SETUP_ITEM_ONEOF, "Show REC Indicator", NULL,
      VCAP_HELP_REC,
      0, DV_VCAP_FIRST + 7 },
    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0, 0 },
    { SETUP_ITEM_TEXT, "Open Video Folder...", NULL,
      "List and delete this machine's recordings.", 0, 0 },
};

/* -------- Tools > Input & Output Macro (docs/host/DESIGN-MACRO.md §11.1) --------------------------------------- *
 * Settings and the ways in only (§11.1 · 12-28 user): Run Macros (live) · Open Macro Editor · Stop · the folder.  The
 * rules, the log, reading the folder again and recording input are the macro app's (Rules · Log · F5 · Insert). */
static const setup_item_t macro_head_items[] = {
    { SETUP_ITEM_ONEOF, "Run Macros", NULL,
      "Enabled: each rule acts when what it watches for happens.  Disabled: none does.  The Stop / Resume "
      "Macros hotkey switches it too.", 0, DV_MACRO_ENABLE },
    { SETUP_ITEM_TEXT, "Open Macro Editor...", NULL,
      "Read and change this machine's macro scripts (MACRO/*.LUA).  Saving a script reads the macros again; the "
      "lines with errors turn red.  Its hotkey (Open Macro Editor) opens it from the guest.", 0, DV_MACRO_ACT },
    { SETUP_ITEM_TEXT, "Stop Running Actions", NULL,
      "End every action that is running now.  The rules stay as they are.", 0, DV_MACRO_ACT },
    { SETUP_ITEM_TEXT, "Folder", "MACRO/",
      "The MACRO folder in this machine's folder.  Each .LUA file in it (Lua 5.4) holds rule{...} entries; "
      "they are read when the PC starts, and again when the macro app saves a script.", 0, 0 },
};
#define MACRO_HEAD_N (sizeof macro_head_items / sizeof macro_head_items[0])
static setup_item_t macro_rows[MACRO_HEAD_N + 1];

static setup_cfg_t pending_setup_cfg;     /* tentative — defined with the other pending state below */
static UINT8 *vcap_field(UINT8 dyn)
{
    return (UINT8 *)&pending_setup_cfg.vcap + vcap_rows[dyn - DV_VCAP_FIRST].off;
}
/* The label of value v on row dyn. */
static const char *vcap_label_of(UINT8 dyn, UINT8 v)
{
    const vcap_row_t *r = &vcap_rows[dyn - DV_VCAP_FIRST];
    for (UINT8 i = 0; i < r->n; i++) if (r->val[i] == v) return r->lab[i];
    return r->lab[0];
}
/* The machine's value; (auto) as just "(auto)" — what it gives is in the right panel
 * (auto_now_text). */
static const char *vcap_value_label(UINT8 dyn)
{
    UINT8 cur = *vcap_field(dyn);
    return cur == VCAP_AUTO ? "(auto)" : vcap_label_of(dyn, cur);
}
/* What row dyn's (auto) gives here: the user's value (§4.2). */
static const char *vcap_auto_label(UINT8 dyn)
{
    vcap_cfg_t u;
    setup_cfg_vcap(&pending_setup_cfg, &u);
    return vcap_label_of(dyn, ((const UINT8 *)&u)[vcap_rows[dyn - DV_VCAP_FIRST].off]);
}

/* -------- Tools > Hotkey Bindings 서브폼 ---------------------------- *
 * The page lists only the category sub-pages (2026-11-18 user); Open Menu
 * (default Ctrl+Alt+Pause) is the first row of General, rebindable like the
 * rest.  DESIGN-SETUP-LAYOUT.md §3.7.                                       */
static const setup_item_t tools_hotkey_items[] = {
#define HK_CAT_ROW(c) { SETUP_ITEM_SUBMENU, NULL, NULL, NULL, FORM_HK_FIRST + (c), 0 }
    HK_CAT_ROW(0), HK_CAT_ROW(1), HK_CAT_ROW(2), HK_CAT_ROW(3), HK_CAT_ROW(4), HK_CAT_ROW(5), HK_CAT_ROW(6),
    HK_CAT_ROW(7),
#undef HK_CAT_ROW
};
_Static_assert(HOTKEY_CAT_COUNT == 8, "tools_hotkey_items lists one row per hotkey category");

/* Tools ▶ Hotkey Bindings ▶ <category> — one page per hotkey_cat_t, rows from
 * hotkey.c's hotkey_actions[] (DESIGN-SETUP-LAYOUT.md §3.7).  Built once. */
static setup_item_t hk_cat_items[HOTKEY_CAT_COUNT][HOTKEY_ACTION_COUNT + 16];   /* + 소제목 · 간격 */
static setup_item_t tools_hotkey_rows[sizeof tools_hotkey_items / sizeof tools_hotkey_items[0]];


/* -------- Save & Exit 탭 -------------------------------------------- */
/*
 * Aptio 1990s 스타일 라벨링.  Universal live-edit 모델 하에서:
 *   Save Changes and Reset — disk write + reset (reboot-only 편집 즉시 효력)
 *   Save Changes and Exit  — disk write + Setup 종료 (running only).  pre-VM 에선 숨김
 *   Exit Without Saving    — 재부팅 항목 미기록 + 종료.  라이브 항목은 이미 기록됨
 *   Load Setup Defaults    — 팩토리를 live 에 적용 (라이브 항목은 즉시 기록 · Media 는 유지)
 *   Discard Changes        — 재부팅 항목을 disk-saved 로 되돌림 (라이브 항목은 이미 disk 와 같다)
 * 라이브 항목 = DESIGN-SETUP-LAYOUT.md §5 (마젠타).
 */
static const setup_item_t saveexit_items[] = {
    { SETUP_ITEM_TEXT, "Save Changes and Reset", "",
      "Write changes to disk and reset.", 0, DV_SETUP_ONLY_HIDE },
    { SETUP_ITEM_TEXT, "Save Changes and Exit",    "",
      "Write changes to disk and exit Setup.  Some changes take effect "
      "on the next reboot.", 0,
      DV_PRE_VM_HIDE },
    { SETUP_ITEM_TEXT, "Exit Without Saving", "",
      "Exit Setup without saving.  Magenta items are already kept; "
      "other edits stay in effect this session and revert on the next "
      "reboot.", 0 },

    { SETUP_ITEM_GAP, NULL, NULL, NULL, 0 },
    { SETUP_ITEM_TEXT, "Load Setup Defaults", "",
      "Restore the default settings.  Media in the drives stays.", 0 },
    { SETUP_ITEM_TEXT, "Discard Changes",     "",
      "Undo every unsaved edit.  Magenta items are kept as they are.",
      0 },
};

/* -------- forms[] : id → form lookup -------------------------------- */
#define FORM_ITEMS(arr) (arr), (sizeof(arr) / sizeof((arr)[0]))

static setup_form_t forms[FORM_COUNT] = {
    [FORM_MAIN]         = { NULL,                       FORM_ITEMS(main_items)          },
    [FORM_DEVICES]      = { NULL,                       FORM_ITEMS(devices_root_items)  },
    [FORM_DEV_STORAGE]  = { "Storage Configuration",    FORM_ITEMS(dev_storage_items)   },
    [FORM_DEV_DISPLAY]  = { "Display Configuration",    display_items, 0 },      /* build_slot_forms */
    [FORM_MAIN_DISPLAY] = { "Host Displays",            host_display_rows, 0 },  /* build_slot_forms */
    [FORM_MON_SETTINGS] = { mon_settings_title,         FORM_ITEMS(mon_settings_items)  },
    [FORM_POST_SETTINGS] = { "Award POST Settings",     FORM_ITEMS(post_settings_items) },
    [FORM_DEV_AUDIO]    = { "Audio Configuration",      audio_items, 0 },        /* build_slot_forms */
    [FORM_MAIN_AUDIO]   = { "Host Audio",               FORM_ITEMS(host_audio_items)    },
    [FORM_MAIN_EXEC]    = { "Execution Engine",         FORM_ITEMS(exec_items)          },
    [FORM_SLOT_SETTINGS] = { settings_title,            settings_items, 0 },     /* build_settings_form */
    [FORM_MACHINE]     = { NULL,                       FORM_ITEMS(machine_root_items) },
    [FORM_DEV_SERIAL]   = { "Serial Port Configuration",   serial_items,   0 },     /* build_slot_forms */
    [FORM_DEV_PARALLEL] = { "Parallel Port Configuration", parallel_items, 0 },
    [FORM_MAIN_USB]      = { "Host USB",                 host_usb_rows, 0 },     /* build_host_usb_rows */
    [FORM_DEV_PS2]       = { "PS/2 Configuration",       FORM_ITEMS(dev_ps2_items)       },
    [FORM_DEV_USB]       = { "USB Configuration",        FORM_ITEMS(dev_usb_items)       },
    [FORM_DEV_NETWORK]  = { "Network Configuration",    network_items, 0 },      /* build_slot_forms */
    [FORM_MACH_PCI]      = { "PCI Configuration",        FORM_ITEMS(adv_pci_items)       },
    [FORM_MACH_BOARD]    = { "Board & BIOS",             FORM_ITEMS(mach_board_items)    },
    [FORM_MACH_CPU]      = { "Processor & Memory",       FORM_ITEMS(mach_cpu_items)      },
    [FORM_MACH_ONB]      = { "Integrated Peripherals",   FORM_ITEMS(mach_onb_items)      },
    [FORM_MACH_POWER]    = { "Power Management",         FORM_ITEMS(adv_power_items)     },
    [FORM_MACH_STORCTL]  = { "Storage Controllers",      FORM_ITEMS(mach_storctl_items)  },
    [FORM_DEV_IDE]       = { "IDE Drives",               FORM_ITEMS(dev_ide_items)       },
    [FORM_DEV_VBLK]      = { "VirtIO Block",             FORM_ITEMS(dev_vblk_items)      },
    [FORM_DEV_VSCSI]     = { "VirtIO SCSI",              FORM_ITEMS(dev_vscsi_items)     },
    [FORM_DEV_FDD]       = { "Floppy Drives",            FORM_ITEMS(dev_fdd_items)       },
    [FORM_DEV_HOSTCONN]  = { "Host Connection",          FORM_ITEMS(dev_hostconn_items)  },
    [FORM_BOOT]         = { NULL,                       FORM_ITEMS(boot_items)          },
    [FORM_TOOLS]        = { NULL,                       FORM_ITEMS(tools_items)         },
    [FORM_TOOLS_DIAG]   = { "Diagnostics",               FORM_ITEMS(tools_diag_items)    },
    [FORM_TOOLS_SNAP]   = { "Snapshots",                 FORM_ITEMS(tools_snap_items)    },
    [FORM_TOOLS_SHOT]   = { "Screenshots",               FORM_ITEMS(tools_shot_items)    },
    [FORM_TOOLS_VIDEO]  = { "Video Capture",             FORM_ITEMS(tools_video_items)   },
    [FORM_TOOLS_MACRO]  = { "Input & Output Macro",      macro_rows, 0 },                 /* build_macro_form */
    [FORM_TOOLS_HOTKEY] = { "Hotkey Bindings",           FORM_ITEMS(tools_hotkey_items)  },   /* rows: build_hotkey_forms */
    [FORM_SAVEEXIT]     = { NULL,                       FORM_ITEMS(saveexit_items)      },
};

/* -------- Tab roster (탭 → root form id) ---------------------------- */
typedef struct {
    const char *name;
    UINT8       root_form;
} setup_tab_t;

static const setup_tab_t tabs[] = {
    { "Main",        FORM_MAIN     },
    { "Machine",     FORM_MACHINE  },
    { "Devices",     FORM_DEVICES  },
    { "Boot",        FORM_BOOT     },
    { "Tools",       FORM_TOOLS    },
    { "Save & Exit", FORM_SAVEEXIT },
};
#define TAB_COUNT  (sizeof(tabs) / sizeof(tabs[0]))

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

/* Popup 한 옵션 — label 표시 + 어떤 값을 의미하는지 식별하는 cookie. */
#define POPUP_LABEL_MAX  96      /* bytes — a UTF-8 name (passthrough image basename) is up to 3 a cell */
#define POPUP_MAX_OPTS   24

typedef struct {
    char  label[POPUP_LABEL_MAX + 1];
    UINT8 cookie;        /* dyn 별 해석 — slot type / host disk idx / etc. */
    BOOLEAN disabled;    /* shown dark grey; choosing it explains why instead (popup_commit) */
} popup_option_t;

static struct {
    UINT8   current_tab;
    UINT8   current_form;                /* 그릴 form id (root 또는 sub) */
    UINT8   selected_item[FORM_COUNT];   /* form 별 마지막 선택 위치 */
    BOOLEAN dirty;

    /* Popup state — popup_active 면 ↑↓/Enter/Esc 가 popup 으로 라우팅. */
    BOOLEAN popup_active;
    char    popup_title[POPUP_LABEL_MAX + 1];
    popup_option_t popup_opts[POPUP_MAX_OPTS];
    /* A popup that opens once the current one commits (the HDD Source's second
     * level) — 0 = none — and the IDE position that chain is about. */
    UINT16         popup_chain;
    ide_position_t src_pos;
    /* ▶ Settings page: whose (slot index, -1 = none) and the page Esc returns to. */
    INT32          settings_si;
    UINT8          settings_parent;
    UINT32  popup_count;
    UINT32  popup_selected;     /* 선택 중인 option 인덱스 */
    UINT16  popup_dyn;          /* popup 이 어느 dyn 항목 편집 중인지 */

    /* Inline date/time editor — Aptio 식 행 진입 + 필드 단위 편집.
     * popup 을 띄우지 않고 행 자체에서 ←→/↑↓/Tab/Enter/0..9 처리.
     *
     * editing_dt = TRUE 면 popup 처럼 모든 키가 이쪽으로 라우팅되고,
     * draw 시 active row 의 value 셀이 buffer 값을 보여 freeze.        */
    BOOLEAN editing_dt;
    UINT8   edit_dt_dyn;        /* DV_SYS_DATE 또는 DV_SYS_TIME */
    UINT8   edit_dt_field;      /* 0..2 (year/mo/day 또는 hh/mm/ss) */
    UINT8   edit_dt_typed;      /* 진입 후 현재 필드에 입력된 자릿수.    *
                                 * 0 = 아직 안 침 (다음 ↑↓/숫자 입력에  *
                                 *     기존값에서 시작), 1+ = 슬라이딩    *
                                 *     누산 진행 중 (덮어쓰기). ←→/Tab/  *
                                 *     ↑↓ 시 다시 0 으로.                */
    UINT16  edit_dt_year;
    UINT8   edit_dt_month;
    UINT8   edit_dt_day;
    UINT8   edit_dt_hour;
    UINT8   edit_dt_minute;
    UINT8   edit_dt_second;

    /* Hotkey capture — Tools > Hotkey Bindings 행에서 Enter 진입.
     * Date/time 인라인 편집기와 같은 결: staging buffer 에 후보를 담아두
     * 고 Enter 로만 확정.  Esc = 취소.
     *   mods_live   : 현재 들고 있는 modifier bitmap (라이브 표시용)
     *   has_buffer  : 사용자가 modifier+key 후보를 적어도 한 번 입력했는지
     *   buf_mods/key: 가장 최근 validated 후보 (inverted 로 표시)
     * Enter 처리:
     *   - has_buffer 면 buf 확정 (충돌 시 swap), 종료
     *   - 빈 buffer + modifier=0 Enter → unbind, 종료
     *   - 빈 buffer + modifier 있는 Enter → buffer 에 (mods,Enter) staging
     *     (Ctrl+Enter 도 바인딩 가능)                                     */
    BOOLEAN     editing_hk;
    UINT16      edit_hk_dyn;        /* DV_HOTKEY_* 중 하나 */
    UINT8       edit_hk_mods_live;  /* 현재 눌린 modifier bitmap (HOTKEY_MOD_*) */
    BOOLEAN     edit_hk_has_buffer;
    UINT8       edit_hk_buf_mods;
    UINT16      edit_hk_buf_key;
    /* 현재 modifier-hold 세션 안에서 valid chord staging 이 한 번이라도
     * 일어났는지.  TRUE 면 buffer 가 mods 들고 있는 동안에도 inverted 로
     * 즉시 보여 사용자에게 "지금 누른 chord 가 들어갔다" 시각 피드백
     * 제공.  FALSE 면 modifier-only 라이브 프리뷰 (`Ctrl+_`) 가 buffer
     * 표시를 일시 가림.  mods_live 가 0 으로 떨어지면 (= 세션 종료)
     * 자동 클리어.                                                       */
    BOOLEAN     edit_hk_session_committed;

    /* RTC live tick — Main 폼이 보이고 편집 중이 아닐 때 1Hz 간격으로
     * dirty=TRUE 로 만들어 시계가 흐르는 것처럼 보이게 한다.             */
    UINT64  last_rtc_tick_tsc;

    /* Read-only view mode — bracketed TEXT 행에서 Enter 시 진입.  잘려서 *
     * 안 보이는 긴 값을 ←→ 로 스크롤하며 읽을 수 있게 함.  view_buf 는   *
     * 진입 시점의 값 snapshot — view 중엔 동적 값이 변해도 buffer freeze.*
     * 글자 단위 커서 없이 visible window 전체를 인버트 — ←→ 는 곧바로    *
     * scroll, 글자 단위 cursor 위치 추적 없음.                             */
    BOOLEAN viewing_text;
    char    view_buf[256];       /* resolved value snapshot (frozen, UTF-8) */
    UINT32  view_cp[256];        /* …as code points — scrolling is by character */
    UINT32  view_len;            /* code points in view_cp */
    UINT32  view_scroll;         /* leftmost visible code point */

    /* Setup 전체를 하나의 오버레이로 보고 trait 부착.  popup / sub-form
     * / inline editor / root 모든 sub-state 가 동일 정책 (right click =
     * Esc 등가) 을 공유 — handle_escape 가 sub-state 우선순위 처리. */
    ui_overlay_traits_t traits;
} setup = {
    .traits = { .right_click_dismisses = TRUE },
};

/* ================================================================== */
/* Pending working copies — Setup 진입 시 싱글턴에서 복사.  편집은 여기서만.
 * Save 액션 = 파일 write + commit; Discard = 다시 싱글턴에서 reload.       */
/* ================================================================== */

static topology_t  pending_topology;
static boot_cfg_t  pending_boot_cfg;
static setup_cfg_t pending_setup_cfg;

static char *opt_text_slot(UINTN si, UINTN p)
{
    dev_slot_t *sl = &pending_setup_cfg.devs.slot[si];
    UINTN k = 0;
    for (UINTN q = 0; q < p; q++) if (!devspec_opts[devspec_devs[sl->dev].opts[q]].choices) k++;
    return sl->text[k];
}

/* The guest monitor a Host Displays ▶ Guest Monitor-N ▶ Settings page edits
 * (DESIGN-SETUP-LAYOUT.md §3.5).  The value hotkeys and quick menus act on the
 * shown monitor instead (SHOWN_MON — the one the video card is cabled to). */
static UINT8 setup_edit_mon;
#define EDMON (pending_setup_cfg.mon[setup_edit_mon < GUEST_MONITORS ? setup_edit_mon : 0])

/* The picture on screen follows the shown monitor's scaling / effects. */
static void apply_shown_display(void)
{
    const guest_monitor_cfg_t *m = &SHOWN_MON(pending_setup_cfg);
    postfx_set_display_policy(m->stretch_mode, m->scale_cap, m->aa_enabled,
                              m->crt_enabled, m->crt_scanline, m->crt_mask);
}
static BOOLEAN     pending_dirty;       /* 변경이 누적되었는지 */

/* Live items are recorded the moment they change (DESIGN-SETUP-LAYOUT.md §5) —
 * Save is only for reboot items.  Read what is on disk, lay the live fields of the
 * working copy over it, and write it back if that changed anything; the reboot-only
 * edits in the working copy stay unsaved.  Static: topology_t is ~3 KB of paths. */
static BOOLEAN bytes_differ(const void *a, const void *b, UINTN n)
{
    const UINT8 *x = a, *y = b;
    for (UINTN i = 0; i < n; i++) if (x[i] != y[i]) return TRUE;
    return FALSE;
}

/* ---- Execution Engine (DESIGN-SETUP-LAYOUT.md §3.6) — the pacer's live requests
 * (jit_plan_run.inc); the vCPU applies them at its next pace point. */
extern int    jit_ff_set(UINT32 n);
extern UINT32 jit_ff_get(void);
extern void    jit_speed_set(UINT8 speed);
extern BOOLEAN jit_speed_available(void);
extern int    jit_ff_available(void);

/* §next-start (2027-01-02 user) — the CPU Speed row shows while the chosen engine is JIT; the running one may still be another
 * (a machine class picked for the next start).  Then the choice is stored for that start, never refused.  n/a = only a JIT run
 * without the pacer (JIT_PACE knob). */
extern BOOLEAN jit_speed_pacer(void);
static BOOLEAN no_machine(void);
static BOOLEAN speed_no_pacer(void)
{
    return !no_machine() && vcpu_cpu() == VCPU_CPU_JIT_ONLY && !jit_speed_pacer();
}

/* CPU Speed → the pacer ((auto) per machine: 486 boards Real-time, else Max). */
/* §hybrid — 엔진 바꾸기 한 벌: Setup ▶ Execution Engine · 성능 메뉴 · 핫키 (engine_jit · engine_hv · engine_hybrid) 가 같이 쓴다.
 *   cookie 0 (auto = JIT) · 1 JIT · 2 HV · 3 Hybrid.  라이브 (§engine-live — vCPU 가 다음 루프 머리에서) · 고른 값은 Setup 에 남는다.
 *   Hybrid 켜기는 계측 썽크 · 페이서가 부팅 때 정해지므로 Hybrid 로 부팅한 판만 라이브 — 아니면 다음 부팅부터.
 *   반환 = 토스트 · 대화상자 글.  *note = 사용자가 꼭 읽어야 하는 결과 (못 바꿈 · 다음 부팅부터). */
static void pending_touched(void);              /* 아래 */
static void pending_reload_from_singleton(void);
static void exec_apply_speed(void);
/* Execution Engine (auto) for this machine (DESIGN-HYBRID §4 — P4 = Hybrid · the other classes JIT) */
static const char *engine_auto_label(void)
{
    return setup_cfg_engine(&(setup_cfg_t){ .exec_engine = 0, .machine = pending_setup_cfg.machine }) == 3
         ? "(auto (Hybrid))" : "(auto (JIT))";
}
static const char *engine_apply(UINT8 cookie, BOOLEAN *note)
{
    static char msg[192];
    *note = FALSE;
    pending_reload_from_singleton();
    if (no_machine()) {                          /* §setup-novm — stored, for the next start */
        pending_setup_cfg.exec_engine = cookie;
        pending_touched();
        return cookie == 3 ? "Engine: Hybrid (Host CPU + JIT)"
             : cookie == 2 ? "Engine: Host CPU (Direct)"
             : cookie == 1 ? "Engine: JIT (Translated)" : "Engine: (auto)";
    }
    UINT8 eff = setup_cfg_engine(&(setup_cfg_t){ .exec_engine = cookie, .machine = pending_setup_cfg.machine });
    if (eff == 3) {                              /* Hybrid · or (auto) on a machine whose (auto) is Hybrid */
        pending_setup_cfg.exec_engine = cookie;
        pending_touched();
        if (vcpu_cpu_switch_block()) {
            snprintf(msg, sizeof msg, "The engine cannot be switched in this run: %s.  The choice is kept for the next start.", vcpu_cpu_switch_block());
            *note = TRUE;
            return msg;
        }
        hyb_hybrid_set(TRUE);                    /* 라이브 — vCPU 가 루프 머리에서 (§hyb-live) */
        return cookie ? "Engine: Hybrid (Host CPU + JIT)" : "Engine: (auto) - Hybrid (Host CPU + JIT)";
    }
    pending_setup_cfg.exec_engine = cookie;      /* §next-start — stored whether or not this run can switch */
    pending_touched();
    if (vcpu_cpu_request(eff == 2 ? VCPU_CPU_HV_ONLY : VCPU_CPU_JIT_ONLY) < 0) {
        if (eff != 2 && vcpu_cpu() == VCPU_CPU_JIT_ONLY)   /* JIT already: nothing to switch */
            return "Engine: JIT (Translated)";
        snprintf(msg, sizeof msg, "The engine cannot be switched in this run: %s.  The choice is kept for the next start.", vcpu_cpu_switch_block());
        *note = TRUE;
        return msg;
    }
    hyb_hybrid_set(FALSE);                       /* 고른 엔진에 머문다 */
    if (eff != 2) exec_apply_speed();            /* the pacer takes it when the JIT runs */
    return cookie == 2 ? "Engine: Host CPU (Direct)" : "Engine: JIT (Translated)";
}
static void exec_apply_speed(void)
{
    jit_speed_set(setup_cfg_speed(&pending_setup_cfg));
}

static void persist_live_items(void)
{
    static setup_cfg_t disk_cfg, was_cfg;
    static topology_t  disk_topo, was_topo;

    if (!EFI_ERROR(setup_cfg_load(&disk_cfg))) {
        was_cfg = disk_cfg;
        setup_cfg_copy_live(&disk_cfg, &pending_setup_cfg);
        if (bytes_differ(&was_cfg, &disk_cfg, sizeof(disk_cfg)) &&
            EFI_ERROR(setup_cfg_write_disk(&disk_cfg)))
            ui_toast_show("Could not record setting");
    }
    if (!EFI_ERROR(topology_load(&disk_topo))) {
        was_topo = disk_topo;
        topology_copy_media(&disk_topo, &pending_topology);
        topology_copy_usb(&disk_topo, &pending_topology);
        if (bytes_differ(&was_topo, &disk_topo, sizeof(disk_topo)) &&
            EFI_ERROR(topology_write_disk(&disk_topo)))
            ui_toast_show("Could not record media");
    }
}

/* Universal live-edit sync.  Every Setup edit handler ends by calling this
 * (replacing what used to be a bare `pending_dirty = TRUE`) so the three
 * runtime singletons mirror pending on the spot.  Live items are also written
 * to disk here (persist_live_items); reboot items reach disk only through
 * Save.  So Exit Without Saving / a guest reboot drops unsaved reboot items
 * but keeps the inserted disc, the stretch mode, the hotkeys … */
static void pending_touched(void)
{
    pending_dirty = TRUE;
    setup_cfg_set_live(&pending_setup_cfg);
    boot_cfg_set_live(&pending_boot_cfg);
    topology_set_live(&pending_topology);
    persist_live_items();
    usb_ports_kick();                    /* §usb-live — the ports follow once the guest runs again */
}

/* "Discard Changes" 의 실 동작 — 모든 RTC-모델 live 상태를 마지막 디스크
 * 영속본 (= 부팅 시 로드되는 값) 으로 되돌림.  pending_touched 의 역방향:
 * 그동안 사용자가 만져둔 g_cfg / boot_cfg / topology / vCMOS / image_disk
 * 가 모두 disk 가 말하는 값으로 회귀.  disk_reload 가 topology_init 까지
 * 안에서 부른다.  caller 는 이후 pending_reload_from_singleton 으로 작업본
 * 도 새 싱글턴에 맞춰 재동기. */
static void revert_all_to_disk(void)
{
    setup_cfg_init();        /* /SETUP.INI → g_cfg + postfx + compositor */
    boot_cfg_init();         /* /BOOT.INI  → boot_cfg singleton */
    disk_reload();           /* /TOPOLOGY.INI → topology singleton + emu_disks */
    (void)cmos_load_from_disk(); /* /CMOS.BIN → rtc_offset_secs + setup byte slice */
    usb_ports_kick();
}


/* Connected host monitors (connector + EDID identity), for Host Displays ▶
 * Guest Screen.  host/drm.c has the real one; a desktop-window build has none. */
__attribute__((weak)) int host_display_outputs(display_cand_t *out, int max)
{
    (void)out; (void)max;
    return 0;
}

/* ---- Machine tab helpers ------------------------------------------------ */
static UINT32 str_append(char *dst, UINT32 cap, const char *src);      /* defined below */
static BOOLEAN str_eq(const char *a, const char *b);                    /* defined below */
static UINT32 str_copy(char *dst, UINT32 cap, const char *src);        /* defined below */
static UINT32 str_append_u32(char *dst, UINT32 cap, UINT32 v);

const UINT8 cpu_speed_ladder[CPU_SPEED_LADDER_N] = { CPU_SPEED_MAX, CPU_SPEED_REALTIME, 3, 4, 5, 6, 7, 8 };
static void speed_name(UINT8 v, UINT32 mhz, char *out, UINT32 cap)
{
    const UINT32 sh = cpu_speed_shift(v);
    if (!sh) { str_copy(out, cap, v == CPU_SPEED_REALTIME ? "Real-time" : "Max"); return; }
    str_copy(out, cap, "1/");
    str_append_u32(out, cap, 1u << sh);
    str_append(out, cap, " (");
    str_append_u32(out, cap, cpu_clock_slowed(mhz, sh));
    str_append(out, cap, " MHz)");
}
/* the performance menu's: the CPU that runs */
void ui_setup_cpu_speed_name(UINT8 v, char *out, UINT32 cap) { speed_name(v, cpu_clock()->mhz, out, cap); }
/* Setup's: the CPU chosen here (it may be for the next start) */
static UINT32 pend_cpu_mhz(void)
{
    return pending_setup_cfg.cpu_mhz ? pending_setup_cfg.cpu_mhz : cpu_clock_default_mhz(pending_setup_cfg.cpu_model);
}
static void cpu_speed_auto_name(char *out, UINT32 cap)
{
    str_copy(out, cap, setup_cfg_speed_auto(&pending_setup_cfg) == CPU_SPEED_REALTIME ? "(auto (Real-time))" : "(auto (Max))");
}

/* The machine the working copy describes (catalog view: slots · CPUs · RAM). */
static const devspec_machine_t *pend_machine(void)
{
    const devspec_machine_t *m = devcfg_machine_by_name(machine_id_name(pending_setup_cfg.machine));
    return m ? m : &devspec_machines[0];
}

static void fmt_mb(char *out, UINT32 out_sz, UINT32 mb)
{
    if (mb >= 1024 && (mb % 1024) == 0) { str_append_u32(out, out_sz, mb / 1024U); str_append(out, out_sz, " GB"); }
    else                                 { str_append_u32(out, out_sz, mb);         str_append(out, out_sz, " MB"); }
}

/* A machine change keeps what still fits: the slot devices by slot name
 * (devcfg_rebind), the CPU if the new board takes it, the RAM size if offered —
 * else the board's first CPU / nearest smaller size. */
static void build_slot_forms(void);
static void setup_width_check(void);
static void open_media_picker(UINT16 dyn);
static BOOLEAN g_media_oneshot;   /* Setup was opened by a Media hotkey — leave when the Picker closes */
static BOOLEAN g_media_overlay;   /* §picker-overlay — that visit draws no Setup: the Picker alone, over the guest */

/* §ct5880 — the pending machine's board carries a sound chip (the i845 board: CT5880). */
static BOOLEAN pend_onboard_audio_chip(void)
{
    const machine_def_t *md = machine_def(pending_setup_cfg.machine);
    return md && md->chipset == MACHINE_CHIPSET_I845_ICH2;
}

static void pend_set_machine(UINT8 id)
{
    pending_setup_cfg.machine = id;
    devcfg_rebind(&pending_setup_cfg.devs, machine_id_name(id));
    const devspec_machine_t *m = pend_machine();
    BOOLEAN cpu_ok = FALSE;
    for (UINTN i = 0; i < m->ncpus; i++) if (m->cpus[i] == pending_setup_cfg.cpu_model) cpu_ok = TRUE;
    if (!cpu_ok) { pending_setup_cfg.cpu_model = m->cpus[0]; pending_setup_cfg.cpu_mhz = 0; }
    UINT32 best = m->ram_mb[0];
    for (UINTN i = 0; i < m->nram; i++) if (m->ram_mb[i] <= pending_setup_cfg.ram_mb) best = m->ram_mb[i];
    pending_setup_cfg.ram_mb = best;
    build_slot_forms();
}

/* ---- forms built from the slot catalog ----------------------------------- */
static char slot_help[DEVSPEC_SLOT_MAX][260];

/* ---- ISA resource overlap between sound cards (DESIGN-SETUP-LAYOUT.md §3.3) ----
 * What each card in a sound slot claims — I/O ranges, IRQ, DMA — read from its
 * options (the same values devcfg's views hand sb16.c / gus.c), each tagged with
 * the option position that set it so the clash lands on that row. */
typedef struct { UINT8 kind; UINT32 lo, hi; INT8 p; } isa_res_t;   /* kind 0 = I/O, 1 = IRQ, 2 = DMA */

static UINTN slot_isa_resources(UINTN si, isa_res_t *r, UINTN max)
{
    const dev_slots_t *d = &pending_setup_cfg.devs;
    UINT8 dev = d->slot[si].dev;
    if (devspec_devs[dev].cls != DEVCLS_SOUND) return 0;
    UINTN n = 0;
#define RES(K, LO, HI, OPT) do { if (n < max) { r[n].kind = (K); r[n].lo = (LO); r[n].hi = (HI); \
                                 r[n].p = (INT8)devcfg_opt_pos(dev, (OPT)); n++; } } while (0)
    if (dev == DEV_ADLIB) {
        if (n < max) { r[n].kind = 0; r[n].lo = 0x388; r[n].hi = 0x38B; r[n].p = -1; n++; }
    } else if (devspec_devs[dev].group == DEVGRP_SB) {
        UINT32 b = devcfg_opt(d, (INT32)si, DEVOPT_SB_BASE);
        RES(0, b, b + 0xF, DEVOPT_SB_BASE);
        UINT32 irq = devcfg_opt(d, (INT32)si, DEVOPT_SB_IRQ);
        RES(1, irq ? irq : (dev == DEV_SBPROV2 ? 7 : 5), irq ? irq : (dev == DEV_SBPROV2 ? 7 : 5), DEVOPT_SB_IRQ);
        UINT32 dma = devcfg_opt(d, (INT32)si, DEVOPT_SB_DMA);
        RES(2, dma, dma, DEVOPT_SB_DMA);
        if (devcfg_opt_pos(dev, DEVOPT_SB_DMA16) >= 0) {
            UINT32 d16 = devcfg_opt(d, (INT32)si, DEVOPT_SB_DMA16);
            if (d16 != 4) RES(2, d16, d16, DEVOPT_SB_DMA16);
        }
        if (devcfg_opt_pos(dev, DEVOPT_SB_BASE401) >= 0) {
            UINT32 m = devcfg_opt(d, (INT32)si, DEVOPT_SB_BASE401);
            if (m) RES(0, m, m + 1, DEVOPT_SB_BASE401);
        }
        if (devcfg_opt_pos(dev, DEVOPT_AWE_EMU) >= 0) {
            UINT32 e = devcfg_opt(d, (INT32)si, DEVOPT_AWE_EMU);
            for (UINT32 k = 0; k < 3; k++) RES(0, e + k * 0x400, e + k * 0x400 + 3, DEVOPT_AWE_EMU);
        }
        if (devcfg_opt(d, (INT32)si, DEVOPT_SB_ADLIB) && devcfg_opt(d, (INT32)si, DEVOPT_SB_OPL))
            RES(0, 0x388, 0x38B, DEVOPT_SB_ADLIB);
    } else if (devspec_devs[dev].group == DEVGRP_GUS) {
        UINT32 b = devcfg_opt(d, (INT32)si, DEVOPT_GUS_BASE);
        RES(0, b, b + 0xF, DEVOPT_GUS_BASE);
        RES(0, b + 0x100, b + 0x10F, DEVOPT_GUS_BASE);       /* its second window */
        UINT32 irq = devcfg_opt(d, (INT32)si, DEVOPT_GUS_IRQ);
        RES(1, irq, irq, DEVOPT_GUS_IRQ);
        UINT32 dma = devcfg_opt(d, (INT32)si, DEVOPT_GUS_DMA);
        RES(2, dma, dma, DEVOPT_GUS_DMA);
    }
#undef RES
    return n;
}

/* Does option position p of the card in slot si collide with another card?  why
 * (may be NULL) gets e.g. «IRQ 7 is also Sound Card 2's». */
static BOOLEAN slot_opt_conflict(UINTN si, UINTN p, char *why, UINT32 why_cap)
{
    isa_res_t a[16], b[16];
    UINTN na = slot_isa_resources(si, a, 16);
    const devspec_machine_t *m = pend_machine();
    for (UINTN i = 0; i < na; i++) {
        if (a[i].p != (INT8)p) continue;
        for (UINTN sj = 0; sj < m->nslots; sj++) {
            if (sj == si) continue;
            UINTN nb = slot_isa_resources(sj, b, 16);
            for (UINTN k = 0; k < nb; k++) {
                if (b[k].kind != a[i].kind || b[k].hi < a[i].lo || b[k].lo > a[i].hi) continue;
                if (why) {
                    why[0] = 0;
                    str_append(why, why_cap, a[i].kind == 1 ? "IRQ " : a[i].kind == 2 ? "DMA " : "Ports ");
                    if (a[i].kind == 0) {
                        static const char hx[] = "0123456789ABCDEF";
                        char h[6] = { hx[(b[k].lo >> 8) & 15], hx[(b[k].lo >> 4) & 15], hx[b[k].lo & 15], 'h', 0 };
                        str_append(why, why_cap, h);
                    } else {
                        str_append_u32(why, why_cap, a[i].lo);
                    }
                    str_append(why, why_cap, a[i].kind == 0 ? " are also " : " is also ");
                    str_append(why, why_cap, m->slots[sj].label);
                    str_append(why, why_cap, "'s - one of the two will not answer.");
                }
                return TRUE;
            }
        }
    }
    return FALSE;
}

#define SLOT_INLINE_OPTS 3

/* Any of the slot's options collides with another card's. */
static BOOLEAN slot_any_conflict(UINTN si)
{
    const devspec_dev_t *dd = &devspec_devs[pending_setup_cfg.devs.slot[si].dev];
    for (UINTN p = 0; p < dd->nopts; p++)
        if (slot_opt_conflict(si, p, NULL, 0)) return TRUE;
    return FALSE;
}
static UINT32 add_opt_rows(setup_item_t *items, UINT32 n, UINT32 cap, UINTN si, BOOLEAN indent);

static char opt_label[DV_OPT_MAX][32];
static char opt_help[DV_OPT_MAX][260];

/* Append the rows for every slot of class `cls` to items[n..): the slot row, then
 * one indented row per option of the device in it. */
#define DV_IS_ROM(d) ((d) >= DV_ROM_FIRST && (d) <= DV_ROM_LAST)

/* Does the device in slot si need a ROM file the user points at?  The MT-32 /
 * SC-55 sets and the AWE's sample ROM always; a video card only when its Video
 * BIOS is the card's own (2026-11-18: ROMs cannot ship with the app). */
static BOOLEAN dev_has_video_bios(UINT8 d)      /* a card with the «Video BIOS» option */
{
    return devspec_devs[d].cls == DEVCLS_VIDEO && devcfg_opt_pos(d, DEVOPT_VIDEO_BIOS) >= 0;
}
static BOOLEAN dev_has_sound_rom(UINT8 d)
{
    return d == DEV_MT32 || d == DEV_MT32_NEW || d == DEV_CM32L || d == DEV_CM32LN ||
           (d >= DEV_SC55_100 && d <= DEV_SC55MK2) || d == DEV_SBAWE32 || d == DEV_SBAWE64;
}
static BOOLEAN cfg_slot_needs_rom(const setup_cfg_t *c, UINTN si)
{
    const UINT8 d = c->devs.slot[si].dev;
    return dev_has_sound_rom(d) || (dev_has_video_bios(d) && devcfg_opt(&c->devs, (INT32)si, DEVOPT_VIDEO_BIOS) != 0);
}
static BOOLEAN slot_needs_rom(UINTN si) { return cfg_slot_needs_rom(&pending_setup_cfg, si); }
static BOOLEAN cfg_needs_sysrom(const setup_cfg_t *c)
{
    const machine_def_t *md = machine_def(c->machine);
    return md && md->system_rom == MACHINE_ROM_PERIOD_AWARD;
}
/* §rom-ask — a ROM this build carries (the dev box's; a build that ships has none). */
static BOOLEAN rom_builtin(UINT16 dyn)
{
    if (dyn == DV_SYSROM_FILE) return bios_period_rom_builtin((UINT8)pending_setup_cfg.machine);
    return vga_card_rom_builtin(pending_setup_cfg.devs.slot[dyn - DV_ROM_FIRST].dev);
}

static const char k_rom_help[] =
    "The ROM file this device needs.  Enter picks another file.  "
    "Applies after Save & Reset.";

/* nth < 0: every slot of the class; else only the nth one (§dual-head — the
 * two video cards each get their own Monitor row after them). */
static UINT32 add_slot_rows_nth(setup_item_t *items, UINT32 n, UINT32 cap, UINT8 cls, INT32 nth,
                                const char *what)
{
    const devspec_machine_t *m = pend_machine();
    INT32 k = -1;
    for (UINTN si = 0; si < m->nslots && n < cap; si++) {
        if (m->slots[si].cls != cls) continue;
        k++;
        if (nth >= 0 && k != nth) continue;
        slot_help[si][0] = 0;
        str_append(slot_help[si], sizeof slot_help[si], m->slots[si].help);
        str_append(slot_help[si], sizeof slot_help[si], what);
        if (slot_any_conflict(si))
            str_append(slot_help[si], sizeof slot_help[si],
                       "  ** Its ports / IRQ / DMA collide with another card's.");
        items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, m->slots[si].label, NULL, slot_help[si],
                                     0, (UINT8)(DV_SLOT_FIRST + si) };
        const devspec_dev_t *dd = &devspec_devs[pending_setup_cfg.devs.slot[si].dev];
        /* A few options stay on the page as indented rows; more than that go to
         * a ▶ Settings page of their own (DESIGN-SETUP-LAYOUT.md §2) so the page
         * keeps showing what is in every slot at a glance. */
        if (dd->nopts > SLOT_INLINE_OPTS) {
            if (n < cap)
                items[n++] = (setup_item_t){ SETUP_ITEM_SUBMENU, "  Settings", NULL,
                    "This card's I/O ports, IRQ, DMA and other options.",
                    FORM_SLOT_SETTINGS, (UINT8)(DV_SLOT_FIRST + si) };
        } else {
            n = add_opt_rows(items, n, cap, si, TRUE);
        }
        /* ROM-capable devices get the row always; visibility follows slot_needs_rom
         * (a video card's only shows with Video BIOS = Card ROM). */
        UINT8 dv = pending_setup_cfg.devs.slot[si].dev;
        if (n < cap && (dev_has_sound_rom(dv) || dev_has_video_bios(dv)))
            items[n++] = (setup_item_t){ SETUP_ITEM_TEXT, "  ROM File", NULL, k_rom_help,
                                         0, (UINT8)(DV_ROM_FIRST + si), TRUE };
    }
    return n;
}
static UINT32 add_slot_rows(setup_item_t *items, UINT32 n, UINT32 cap, UINT8 cls, const char *what)
{
    return add_slot_rows_nth(items, n, cap, cls, -1, what);
}

/* One row per option of the device in slot si (ONEOF, or read-only TEXT for a
 * free-text option), each with a DV_OPT_FIRST + k id. */
static UINT32 add_opt_rows(setup_item_t *items, UINT32 n, UINT32 cap, UINTN si, BOOLEAN indent)
{
    {
        const devspec_dev_t *dd = &devspec_devs[pending_setup_cfg.devs.slot[si].dev];
        for (UINTN p = 0; p < dd->nopts && n < cap && g_noptdv < DV_OPT_MAX; p++) {
            const devspec_opt_t *o = &devspec_opts[dd->opts[p]];
            UINT32 k = g_noptdv++;
            g_optdv[k].si = (UINT8)si; g_optdv[k].p = (UINT8)p;
            opt_label[k][0] = 0;
            if (indent) str_append(opt_label[k], sizeof opt_label[k], "  ");
            str_append(opt_label[k], sizeof opt_label[k], o->label);
            opt_help[k][0] = 0;
            str_append(opt_help[k], sizeof opt_help[k], o->label);
            str_append(opt_help[k], sizeof opt_help[k], " of the ");
            str_append(opt_help[k], sizeof opt_help[k], dd->label);
            str_append(opt_help[k], sizeof opt_help[k], ".  Applies after Save & Reset.");
            char why[96];
            if (slot_opt_conflict(si, p, why, sizeof why)) {
                str_append(opt_help[k], sizeof opt_help[k], "  ** ");
                str_append(opt_help[k], sizeof opt_help[k], why);
            }
            BOOLEAN pick = o->choices || opt_is_nic_text(dd->opts[p]) || opt_is_jack(dd->opts[p]) ||
                           opt_is_prt_host(dd->opts[p]) || opt_is_com_host(dd->opts[p]);
            if (pending_setup_cfg.devs.slot[si].dev == DEV_DOT_MATRIX) {
                /* A cable device: every row is live (machine_port_devices_sync). */
                const char *h = NULL;
                switch (dd->opts[p]) {
                case DEVOPT_PRT_OUTPUT:
                    h = "Where printed pages go: a PDF file per job, or a printer of this "
                        "computer.  Applies from the next job.";
                    break;
                case DEVOPT_PRT_HOST:
                    if (prt_output_pdf_slot(&pending_setup_cfg.devs.slot[si])) {
                        /* Output = PDF File: this row shows the folder instead (read-only). */
                        opt_label[k][0] = 0;
                        str_append(opt_label[k], sizeof opt_label[k], "  Output Folder");
                        str_copy(opt_help[k], sizeof opt_help[k],
                            "The PRINTOUT folder in this machine's folder.  One PDF per job.");
                        items[n++] = (setup_item_t){ SETUP_ITEM_TEXT, opt_label[k], NULL, opt_help[k], 0,
                                                     (UINT8)(DV_OPT_FIRST + k), FALSE };
                        continue;
                    }
                    opt_label[k][0] = 0;
                    str_append(opt_label[k], sizeof opt_label[k], "  Printer");
#ifdef _WIN32
                    /* §win-prt: the list is the Windows spooler's (host/win/prt_host_win.c) — no CUPS · mDNS */
                    h = "A printer of this computer.  If it cannot be reached, the job is kept "
                        "as a PDF.";
#else
                    h = "A printer of this computer or the local network.  If it cannot be "
                        "reached, the job is kept as a PDF.";
#endif
                    break;
                case DEVOPT_PRT_PAPER:
                    h = "The page size.  Changing it ends a job in progress.";
                    break;
                case DEVOPT_PRT_QUALITY:
                    h = "Print quality at power-on: Draft or Letter Quality.";
                    break;
                case DEVOPT_PRT_AUTOLF:
                    h = "Turn on if a program's lines all print on top of each other.";
                    break;
                }
                if (h) str_copy(opt_help[k], sizeof opt_help[k], h);
            }
            if (opt_is_com_host(dd->opts[p]))
                str_copy(opt_help[k], sizeof opt_help[k],
                    "The serial port of this computer the guest's is connected to.  "
                    "(auto): a USB serial adapter, when one is plugged in - not in a "
                    "window on another OS.  The guest alone uses it.  Takes effect at once.");
            if (dd->opts[p] == DEVOPT_NIC_BACKEND) {
                opt_label[k][0] = 0;
                if (indent) str_append(opt_label[k], sizeof opt_label[k], "  ");
                str_append(opt_label[k], sizeof opt_label[k], "Connection");
                str_copy(opt_help[k], sizeof opt_help[k],
                    "NAT: share this computer's connection.  Bridge: join the real "
                    "LAN.  Applies after Save & Reset.");
            } else if (dd->opts[p] == DEVOPT_VIDEO_BIOS) {
                /* «Open» = the ROM that may ship: SeaVGABIOS (LGPL) + our card code
                 * (Trio64 · ViRGE); «Card ROM» = the maker's, a file the user has. */
                str_copy(opt_help[k], sizeof opt_help[k],
                    "Open: built in.  Card ROM: the maker's own, from a ROM file you choose.  "
                    "Applies after Save & Reset.");
            } else if (dd->opts[p] == DEVOPT_NIC_IPX) {
                str_copy(opt_help[k], sizeof opt_help[k],
                    "IPX over UDP for DOS network games: be the Server, or Connect to "
                    "one.  Not with Bridge.  Applies after Save & Reset.");
            } else if (dd->opts[p] == DEVOPT_SB_MICIN) {
                str_copy(opt_help[k], sizeof opt_help[k],
                    "The sound input on the card's mic jack.  (auto) = Host Audio > "
                    "Microphone.  Applies after Save & Reset.");
            } else if (dd->opts[p] == DEVOPT_SB_LINEIN) {
                str_copy(opt_help[k], sizeof opt_help[k],
                    "The sound input on the card's line-in jack, or (none).  "
                    "Applies after Save & Reset.");
            } else if (dd->opts[p] == DEVOPT_NIC_MAC) {
                str_copy(opt_help[k], sizeof opt_help[k],
                    "The card's hardware address.  (auto): unique per installation.  "
                    "Applies after Save & Reset.");
            }
            items[n++] = (setup_item_t){ pick ? SETUP_ITEM_ONEOF : SETUP_ITEM_TEXT,
                                         opt_label[k], NULL, opt_help[k], 0,
                                         (UINT8)(DV_OPT_FIRST + k), !pick };
        }
    }
    return n;
}

static UINT32 build_slot_form(setup_item_t *items, const char *subtitle, UINT8 cls, const char *what)
{
    UINT32 n = 0;
    items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, subtitle, NULL, NULL, 0 };
    return add_slot_rows(items, n, SLOT_FORM_MAX, cls, what);
}

static void hk_add_row(setup_item_t *it, UINT32 a, const char *label)
{
    *it = (setup_item_t){ 0 };
    it->type          = SETUP_ITEM_TEXT;
    it->label         = label ? label : hotkey_actions[a].label;
    it->help          = hotkey_actions[a].help;
    it->dyn           = (UINT16)(DV_HOTKEY_FIRST + a);
    it->slot_brackets = TRUE;
}

/* Tools ▶ Hotkey Bindings pages from hotkey_actions[] — fixed for the build, so once. */
static void build_hotkey_forms(void)
{
    static BOOLEAN done;
    if (done) return;
    done = TRUE;
    UINTN nroot = sizeof tools_hotkey_items / sizeof tools_hotkey_items[0];
    for (UINTN i = 0; i < nroot; i++) {
        tools_hotkey_rows[i] = tools_hotkey_items[i];
        if (tools_hotkey_rows[i].type == SETUP_ITEM_SUBMENU) {
            UINT8 c = (UINT8)(tools_hotkey_rows[i].submenu_id - FORM_HK_FIRST);
            tools_hotkey_rows[i].label = hotkey_cat_labels[c];
            tools_hotkey_rows[i].help  = hotkey_cat_help[c];
        }
    }
    forms[FORM_TOOLS_HOTKEY].items = tools_hotkey_rows;
    for (UINT8 c = 0; c < HOTKEY_CAT_COUNT; c++) {
        UINT32 n = 0, placed = 0;
        for (UINTN r = 0; r < hotkey_row_count; r++) {   /* 섹션이 있는 묶음 */
            const hotkey_row_t *h = &hotkey_rows[r];
            if (hotkey_actions[h->a].cat != c || !hotkey_available(h->a) || hotkey_app_wide(h->a)) continue;
            if (h->sec) {
                if (n) hk_cat_items[c][n++] = (setup_item_t){ SETUP_ITEM_GAP, NULL, NULL, NULL, 0 };
                hk_cat_items[c][n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, h->sec, NULL, NULL, 0 };
            }
            hk_add_row(&hk_cat_items[c][n++], (UINT32)h->a, h->label);
            placed++;
        }
        for (UINT32 a = 0; a < HOTKEY_ACTION_COUNT; a++) {
            if (hotkey_actions[a].cat != c || !hotkey_available((hotkey_action_t)a) || hotkey_app_wide((int)a)) continue;
#if DEBUG_MODE < 1
            if (a == HOTKEY_ACTION_POWER_OFF) continue;   /* debug builds only */
#endif
            {   BOOLEAN in_tab = FALSE;
                for (UINTN r = 0; r < hotkey_row_count; r++) if ((UINT32)hotkey_rows[r].a == a) in_tab = TRUE;
                if (in_tab) continue; }
            if (placed) serial_printf("setup: hotkey %a 가 섹션 표에 없다 — 끝에 붙인다\n", hotkey_actions[a].ini);
            hk_add_row(&hk_cat_items[c][n++], a, NULL);
        }
        forms[FORM_HK_FIRST + c].title      = hotkey_cat_labels[c];
        forms[FORM_HK_FIRST + c].items      = hk_cat_items[c];
        forms[FORM_HK_FIRST + c].item_count = n;
    }
}

/* §host-cfg — what a machine's (auto) means on this computer: «(auto (<its pick>))»
 * when the computer layer names one that is here, else plain «(auto)» (+ dflt). */
static void auto_mon_label(UINT8 m, const display_cand_t *cand, int nc, const char *dflt,
                           char *out, UINT32 out_sz)
{
    const char *hs = host_cfg_get()->mon_host[m];
    if (hs[0] && !str_eq(hs, "none") && display_pref_pick(hs, cand, nc) >= 0) {
        char lab[48];
        display_pref_label(hs, cand, nc, lab, sizeof lab);
        str_copy(out, out_sz, "(auto (");
        str_append(out, out_sz, lab);
        str_append(out, out_sz, "))");
        return;
    }
    str_copy(out, out_sz, dflt);
}

static void auto_audio_label(BOOLEAN capture, const host_audio_dev_t *ad, int na, char *out, UINT32 out_sz)
{
    const char *h = capture ? host_cfg_get()->audio_in : host_cfg_get()->audio_out;
    str_copy(out, out_sz, "(auto)");
    if (!h[0]) return;
    if (str_eq(h, "none")) { str_copy(out, out_sz, "(auto ((none)))"); return; }
    for (int k = 0; k < na; k++)
        if (str_eq(ad[k].id, h)) {
            /* the device part of "<card>: <device>" — the value column is narrow */
            const char *lab = ad[k].label, *c;
            while ((c = strstr(lab, ": ")) != NULL) lab = c + 2;
            str_copy(out, out_sz, "(auto (");
            str_append(out, out_sz, lab);
            str_append(out, out_sz, "))");
            return;
        }
}

static UINT32 build_host_display_rows(void)
{
    UINT32 n = 0;
    host_display_rows[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "Guest Monitors", NULL, NULL, 0 };
    for (UINT8 m = 0; m < GUEST_MONITORS; m++) {
        UINT8 dv = m ? DV_MON_HOST2 : DV_MON_HOST1;
        host_display_rows[n++] = (setup_item_t){ SETUP_ITEM_ONEOF,
            m ? "Guest Monitor-2" : "Guest Monitor-1", NULL,
            m ? "The monitor of this computer that is Guest Monitor-2, or (none).  "
                "(auto), or a monitor that is not here = the first one Monitor-1 does not use.  Applies after Save & Reset."
              : "The monitor of this computer that is Guest Monitor-1.  (auto) = the "
                "one set in Manager, else the first.  Applies after Save & Reset.",
            0, dv };
        /* Always — also at (none): the Switch Guest Monitor hotkey (one screen) and a desktop window's second window
         * use this monitor's Settings (SHOWN_MON · DESIGN-DUAL-HEAD §4 · 사용자 12-07). */
        host_display_rows[n++] = (setup_item_t){ SETUP_ITEM_SUBMENU, "  Settings", NULL,
                "How the picture is scaled and filtered on this monitor.",
                FORM_MON_SETTINGS, dv };
    }
    host_display_rows[n++] = (setup_item_t){ SETUP_ITEM_GAP, NULL, NULL, NULL, 0 };
    host_display_rows[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "Policies", NULL, NULL, 0 };
    /* §host-cfg — this computer's, not the machine's (DESIGN-SETUP-LAYOUT.md §4.1):
     * shown here, set in OS Adapter Manager ▶ Settings ▶ This Computer Only. */
    host_display_rows[n++] = (setup_item_t){ SETUP_ITEM_TEXT, "Log on Spare Monitors", NULL,
        "Show the Host Log on monitors no guest monitor uses; No turns them "
        "off.  Set in Manager.", 0, DV_LOG_SPARE };
    host_display_rows[n++] = (setup_item_t){ SETUP_ITEM_TEXT, "GPU Rendering", NULL,
        "Scale and filter the picture on the graphics chip.  Set in Manager.",
        0, DV_GPU_POSTFX };
    host_display_rows[n++] = (setup_item_t){ SETUP_ITEM_TEXT, "Pause Dimming", NULL,
        "Darken the guest while a menu is open.  Set in Manager.",
        0, DV_PAUSE_DIM };
    return n;
}

static BOOLEAN boxed(void);

static void build_host_usb_rows(void)
{
    UINT32 n = 0;
    if (!boxed()) {                                     /* a desktop's disks are the desktop's */
        host_usb_rows[n++] = (setup_item_t){ SETUP_ITEM_TEXT, "USB Device Defaults", NULL,       /* §usb-list — ui_usbdisks.c */
            "Every USB device this machine has met: whether the guest gets it "
            "when it is plugged in.", 0, 0 };
        host_usb_rows[n++] = (setup_item_t){ SETUP_ITEM_GAP, NULL, NULL, NULL, 0 };
        host_usb_rows[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "Storage", NULL, NULL, 0 };
    }
    memcpy(&host_usb_rows[n], adv_usb_items, sizeof adv_usb_items);
    forms[FORM_MAIN_USB].item_count = n + sizeof adv_usb_items / sizeof adv_usb_items[0];
}

static BOOLEAN item_is_selectable(const setup_item_t *it);
static UINT8   first_selectable_item(const setup_form_t *f);
/* Tools ▶ Input & Output Macro — the rows as they are (the Run Macros value and the action rows' visibility are live). */
static void build_macro_form(void)
{
    UINT32 n = 0;
    for (UINT32 i = 0; i < MACRO_HEAD_N; i++) macro_rows[n++] = macro_head_items[i];
    forms[FORM_TOOLS_MACRO].item_count = n;
    if (setup.selected_item[FORM_TOOLS_MACRO] >= n || !item_is_selectable(&macro_rows[setup.selected_item[FORM_TOOLS_MACRO]]))
        setup.selected_item[FORM_TOOLS_MACRO] = first_selectable_item(&forms[FORM_TOOLS_MACRO]);
}

void ui_setup_macro_refresh(void)
{
    if (setup.current_form == FORM_TOOLS_MACRO) build_macro_form();
    setup.dirty = TRUE;
}

/* (Re)build the catalog-driven forms for the pending machine — on Setup entry,
 * after a machine or slot-device change, after Load Defaults / Discard. */
static void build_slot_forms(void)
{
    build_hotkey_forms();
    g_noptdv = 0;
    forms[FORM_DEV_SERIAL].item_count = build_slot_form(serial_items, "Serial Ports", DEVCLS_COM,
        "  What is plugged into it.  Takes effect at once.");
    forms[FORM_DEV_PARALLEL].item_count = build_slot_form(parallel_items, "Parallel Ports", DEVCLS_LPT,
        "  What is plugged into it.  Takes effect at once.");

    /* Display: the guest's devices only (DESIGN-SETUP-LAYOUT.md §3.4). */
    UINT32 cap = sizeof display_items / sizeof display_items[0], n = 0;
    display_items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "Graphics", NULL, NULL, 0 };
    n = add_slot_rows_nth(display_items, n, cap - 10, DEVCLS_VIDEO, 0,
        "The 2D video card.  Applies after Save & Reset.");
    /* Its output's cable — to a guest monitor by name; which host monitor that
     * is, is Main > Host Displays (2026-11-18 user). */
    display_items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, "  Monitor", NULL,
        "The guest monitor this card is connected to.  Applies after Save & "
        "Reset.", 0, DV_VIDEO_MONITOR };
    display_items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, "  Monitor Model", NULL,
        "The monitor the OS sees, and so its first screen size.  Host Monitor: "
        "this computer's.  Applies after Save & Reset.", 0, DV_MON_MODEL };
    /* §dual-head — the second card (Video #2, docs/device/DESIGN-DUAL-HEAD.md).
     * Its Monitor row is the same setting seen from the other card: two cards
     * never share a guest monitor, so picking one here moves Video Card's to the
     * other (CARD_MON_IDX, 2026-11-21 user). */
    n = add_slot_rows_nth(display_items, n, cap - 8, DEVCLS_VIDEO, 1,
        "  Applies after Save & Reset.");
    display_items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, "  Monitor", NULL,
        "The guest monitor Video Card is not on.  Applies after Save & Reset.",
        0, DV_VIDEO2_MONITOR };
    display_items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, "  Monitor Model", NULL,
        "The monitor the OS sees.  Host Monitor: this computer's.  "
        "Applies after Save & Reset.", 0, DV_MON2_MODEL };
    display_items[n++] = (setup_item_t){ SETUP_ITEM_GAP, NULL, NULL, NULL, 0 };
    display_items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "3D Accelerator", NULL, NULL, 0 };
    n = add_slot_rows(display_items, n, cap - 3, DEVCLS_ADDON3D,
        "A 3dfx card beside the video card.  Applies after Save & Reset.");
    forms[FORM_DEV_DISPLAY].item_count = n;

    forms[FORM_MAIN_DISPLAY].item_count = build_host_display_rows();
    build_host_usb_rows();

    /* Audio: the four sound slots, MIDI out, the board speaker (§3.3). */
    cap = sizeof audio_items / sizeof audio_items[0]; n = 0;
    /* §ct5880 — the board's own chip first, while Machine ▶ Integrated Peripherals has it on (DV_ONB_AUDIO's
     * apply rebuilds this page — no DV numbers to spare for a hidden title and gap). */
    if (pend_onboard_audio_chip() && pending_setup_cfg.onboard_audio) {
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "Onboard Audio (Creative CT5880)", NULL, NULL, 0 };
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, "  Mic In", NULL,
        "The sound input on the board's mic jack.  (auto) = Host Audio > "
        "Microphone.  Applies after Save & Reset.", 0, DV_OB_MIC };
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, "  Line In", NULL,
        "The sound input on the board's line-in jack, or (none).  "
        "Applies after Save & Reset.", 0, DV_OB_LINE };
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_GAP, NULL, NULL, NULL, 0 };
    }
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "Sound Cards", NULL, NULL, 0 };
    n = add_slot_rows(audio_items, n, cap - 8, DEVCLS_SOUND,
        "An ISA sound card.  Up to one Sound Blaster (or AdLib) and one "
        "UltraSound.  Applies after Save & Reset.");
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_GAP, NULL, NULL, NULL, 0 };
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "MIDI", NULL, NULL, 0 };
    n = add_slot_rows(audio_items, n, cap - 4, DEVCLS_MIDI_OUT,
        "The synthesiser on the MIDI port.  Applies after Save & Reset.");
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_GAP, NULL, NULL, NULL, 0 };
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "Board", NULL, NULL, 0 };
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, "PC Speaker", NULL,
        "The board's speaker.  Applies after Save & Reset.", 0, DV_PCSPK_ENABLED };
    audio_items[n++] = (setup_item_t){ SETUP_ITEM_ONEOF, "  Path", NULL,
        "Audio Mixer: with the sound cards.  Host PIT: this computer's own "
        "speaker.  Applies after Save & Reset.", 0, DV_PCSPK_BACKEND };
    forms[FORM_DEV_AUDIO].item_count = n;

    /* Network: the NIC slot and its host connection, plus the address the card
     * really has (it may be derived per installation when set to auto). */
    cap = sizeof network_items / sizeof network_items[0]; n = 0;
    network_items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, "Network Adapter", NULL, NULL, 0 };
    n = add_slot_rows(network_items, n, cap - 1, DEVCLS_NIC,
        "The network card.  Applies after Save & Reset.");
    network_items[n++] = (setup_item_t){ SETUP_ITEM_TEXT, "  Current MAC", NULL,
        "The hardware address the card answers with right now.", 0, DV_NIC_INFO_MAC };
    forms[FORM_DEV_NETWORK].item_count = n;

    /* ▶ Settings of one slot — the device's options, unindented, under its name. */
    forms[FORM_SLOT_SETTINGS].item_count = 0;
    if (setup.settings_si >= 0 && (UINTN)setup.settings_si < pend_machine()->nslots) {
        UINTN si = (UINTN)setup.settings_si;
        const devspec_dev_t *dd = &devspec_devs[pending_setup_cfg.devs.slot[si].dev];
        settings_title[0] = 0;
        str_append(settings_title, sizeof settings_title, pend_machine()->slots[si].label);
        str_append(settings_title, sizeof settings_title, " Settings");
        n = 0;
        settings_items[n++] = (setup_item_t){ SETUP_ITEM_SUBTITLE, dd->label, NULL, NULL, 0 };
        n = add_opt_rows(settings_items, n, sizeof settings_items / sizeof settings_items[0], si, FALSE);
        forms[FORM_SLOT_SETTINGS].item_count = dd->nopts > SLOT_INLINE_OPTS ? n : 0;
    }
}

/* A port slot whose board port is switched off (Machine ▶ Integrated Peripherals). */
static BOOLEAN slot_port_off(UINTN si)
{
    const devspec_machine_t *m = pend_machine();
    if (si >= m->nslots) return FALSE;
    return (m->slots[si].cls == DEVCLS_COM && !pending_setup_cfg.serial_enabled) ||
           (m->slots[si].cls == DEVCLS_LPT && !pending_setup_cfg.parallel_enabled);
}

/* Pre-VM context — Setup 이 부팅 화면 DEL 진입 경로로 들어왔는지.
 * Save & Reboot 항목 가시성 + Save & Exit 동작 분기에 사용. */
static BOOLEAN     setup_pre_vm;

/* §manager-settings — Setup opened by OS Adapter Manager's Settings… (OSA_SETUP_ONLY):
 * the machine is not going to run, so «Save and Exit» is the way out (back to the
 * Manager — vmm_main) and «Save and Reset» would only re-open Setup. */
static BOOLEAN setup_only(void)
{
    static int v = -1;
    if (v < 0) v = getenv("OSA_SETUP_ONLY") ? 1 : 0;
    return v != 0;
}

/* §setup-novm — no machine behind this Setup (vmm_main setup_novm_main): no device
 * models, no vCPU, no pacer.  Edits are stored; nothing is applied to a guest. */
static BOOLEAN no_machine(void)
{
    static int v = -1;
    if (v < 0) v = setup_only() && getenv("OSA_SETUP_NOVM") ? 1 : 0;
    return v != 0;
}

/* ================================================================== */
/* Helpers                                                             */
/* ================================================================== */

static UINT32 strlen_ascii(const char *s)
{
    UINT32 n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

/* 항목이 현재 가시 상태인지.  CD-ROM Image 행은 같은 IDE 위치의 슬롯이
 * CD-ROM 이 아닐 때 숨긴다 (drilldown UX 핵심: "CD 일 때만 Image 노출"). */
/* Forward decls — pending_slot_at / SLOT_KIND_CD 가 한참 아래 정의되어
 * 있는데 item_is_visible / item_is_selectable 은 여기서 필요.  최소
 * 시그니처만 미리 노출. */
typedef enum {
    _SLOT_KIND_NONE = 0,
    _SLOT_KIND_HDD  = 1,
    _SLOT_KIND_CD   = 2,
} slot_kind_t;
#define SLOT_KIND_NONE _SLOT_KIND_NONE
#define SLOT_KIND_HDD  _SLOT_KIND_HDD
#define SLOT_KIND_CD   _SLOT_KIND_CD

static slot_kind_t pending_slot_at(ide_position_t pos, UINTN *idx_out);

/* The IDE position a per-position storage row is about (slot · Source · Media). */
static ide_position_t dv_ide_pos(UINT16 dyn)
{
    switch (dyn) {
    case DV_IDE_PM: case DV_HDD_SRC_PM: case DV_CD_MEDIA_PM: return IDE_PRIMARY_MASTER;
    case DV_IDE_PS: case DV_HDD_SRC_PS: case DV_CD_MEDIA_PS: return IDE_PRIMARY_SLAVE;
    case DV_IDE_SM: case DV_HDD_SRC_SM: case DV_CD_MEDIA_SM: return IDE_SECONDARY_MASTER;
    case DV_USB_PORT1: case DV_HDD_SRC_U1:                   return TOPO_POS_USB_PORT1;
    case DV_USB_PORT2: case DV_HDD_SRC_U2:                   return TOPO_POS_USB_PORT2;
    case DV_USB_PORT3: case DV_HDD_SRC_U3:                   return TOPO_POS_USB_PORT3;
    case DV_USB_PORT4: case DV_HDD_SRC_U4:                   return TOPO_POS_USB_PORT4;
    case DV_USB_PORT5: case DV_HDD_SRC_U5:                   return TOPO_POS_USB_PORT5;
    case DV_USB_PORT6: case DV_HDD_SRC_U6:                   return TOPO_POS_USB_PORT6;
    case DV_USB_PORT7: case DV_HDD_SRC_U7:                   return TOPO_POS_USB_PORT7;
    case DV_USB_PORT8: case DV_HDD_SRC_U8:                   return TOPO_POS_USB_PORT8;
    case DV_VIRTIO_BLK1: case DV_HDD_SRC_V1:                 return TOPO_POS_VIRTIO_BLK1;   /* §virtio-opt */
    case DV_VIRTIO_BLK2: case DV_HDD_SRC_V2:                 return TOPO_POS_VIRTIO_BLK2;
    case DV_VIRTIO_BLK3: case DV_HDD_SRC_V3:                 return TOPO_POS_VIRTIO_BLK3;
    case DV_VIRTIO_BLK4: case DV_HDD_SRC_V4:                 return TOPO_POS_VIRTIO_BLK4;
    case DV_VSCSI_T1: case DV_HDD_SRC_S1: case DV_CD_MEDIA_V1: return TOPO_POS_VSCSI1;        /* §virtio-scsi */
    case DV_VSCSI_T2: case DV_HDD_SRC_S2: case DV_CD_MEDIA_V2: return TOPO_POS_VSCSI2;
    case DV_VSCSI_T3: case DV_HDD_SRC_S3: case DV_CD_MEDIA_V3: return TOPO_POS_VSCSI3;
    case DV_VSCSI_T4: case DV_HDD_SRC_S4: case DV_CD_MEDIA_V4: return TOPO_POS_VSCSI4;
    default:                                                  return IDE_SECONDARY_SLAVE;
    }
}
/* A hard disk's Source row (IDE positions and USB ports alike). */
static BOOLEAN dv_is_hdd_src(UINT16 d)
{
    return d == DV_HDD_SRC_PM || d == DV_HDD_SRC_PS || d == DV_HDD_SRC_SM || d == DV_HDD_SRC_SS
        || (d >= DV_HDD_SRC_U1 && d <= DV_HDD_SRC_U8) || (d >= DV_HDD_SRC_V1 && d <= DV_HDD_SRC_V4)
        || (d >= DV_HDD_SRC_S1 && d <= DV_HDD_SRC_S4);
}
/* A CD drive's Media row (IDE positions and VirtIO drives). */
static BOOLEAN dv_is_cd_media(UINT16 d)
{
    return d == DV_CD_MEDIA_PM || d == DV_CD_MEDIA_PS || d == DV_CD_MEDIA_SM || d == DV_CD_MEDIA_SS
        || (d >= DV_CD_MEDIA_V1 && d <= DV_CD_MEDIA_V4);
}
static UINT16 dv_hdd_src_of(ide_position_t pos)
{
    return pos == IDE_PRIMARY_MASTER ? DV_HDD_SRC_PM : pos == IDE_PRIMARY_SLAVE ? DV_HDD_SRC_PS
         : pos == IDE_SECONDARY_MASTER ? DV_HDD_SRC_SM : pos == IDE_SECONDARY_SLAVE ? DV_HDD_SRC_SS
         : TOPO_POS_IS_VIRTIO(pos) ? (UINT16)(DV_HDD_SRC_V1 + TOPO_POS_VIRTIO_INDEX(pos))
         : TOPO_POS_IS_VSCSI(pos)  ? (UINT16)(DV_HDD_SRC_S1 + TOPO_POS_VSCSI_INDEX(pos))
         : (UINT8)(DV_HDD_SRC_U1 + TOPO_POS_USB_INDEX(pos));
}
static const char *ide_pos_label(ide_position_t p)
{
    return p == IDE_PRIMARY_MASTER ? "Primary Master" : p == IDE_PRIMARY_SLAVE ? "Primary Slave"
         : p == IDE_SECONDARY_MASTER ? "Secondary Master" : p == IDE_SECONDARY_SLAVE ? "Secondary Slave"
         : p == TOPO_POS_USB_PORT1 ? "USB Port 1" : p == TOPO_POS_USB_PORT2 ? "USB Port 2"
         : p == TOPO_POS_USB_PORT3 ? "USB Port 3" : p == TOPO_POS_USB_PORT4 ? "USB Port 4"
         : p == TOPO_POS_USB_PORT5 ? "USB 2.0 Port 1" : p == TOPO_POS_USB_PORT6 ? "USB 2.0 Port 2"
         : p == TOPO_POS_USB_PORT7 ? "USB 2.0 Port 3" : p == TOPO_POS_USB_PORT8 ? "USB 2.0 Port 4"
         : p == TOPO_POS_VIRTIO_BLK1 ? "VirtIO Disk 1" : p == TOPO_POS_VIRTIO_BLK2 ? "VirtIO Disk 2"
         : p == TOPO_POS_VIRTIO_BLK3 ? "VirtIO Disk 3" : p == TOPO_POS_VIRTIO_BLK4 ? "VirtIO Disk 4"
         : p == TOPO_POS_VSCSI1 ? "SCSI Target 0" : p == TOPO_POS_VSCSI2 ? "SCSI Target 1"
         : p == TOPO_POS_VSCSI3 ? "SCSI Target 2" : "SCSI Target 3";
}

/* Defined below with the other PCI Device Inventory helpers; item_is_visible
 * needs it to hide rows the machine does not have. */
static const struct pci_device *pci_inv_entry(UINTN idx);

/* Live item — its edit takes effect at once and is recorded at once
 * (DESIGN-SETUP-LAYOUT.md §5).  Painted dark magenta.  ★Same set as
 * setup_cfg_copy_live (display · debug · hotkeys · USB ports) + topology_copy_media · topology_copy_usb
 * (Media rows) + the RTC (date/time, saved in edit_dt_commit). */
static BOOLEAN item_is_live(const setup_item_t *it)
{
    /* Devices ▶ Serial / Parallel — what hangs on the port is a cable (11-18). */
    if (DV_IS_SLOT(it->dyn)) {
        UINT8 cls = pend_machine()->slots[it->dyn - DV_SLOT_FIRST].cls;
        if (cls == DEVCLS_COM || cls == DEVCLS_LPT) return TRUE;
    }
    if (DV_IS_OPT(it->dyn)) {     /* …and the options of the device on it (the printer's Settings) */
        UINT8 cls = pend_machine()->slots[g_optdv[it->dyn - DV_OPT_FIRST].si].cls;
        if (cls == DEVCLS_COM || cls == DEVCLS_LPT) return TRUE;
    }
    switch (it->dyn) {
    case DV_USB_PRINTER:
    /* §usb-live — what is plugged into the guest's USB ports */
    case DV_USB_PORT1: case DV_USB_PORT2: case DV_USB_PORT3: case DV_USB_PORT4:
    case DV_USB_PORT5: case DV_USB_PORT6: case DV_USB_PORT7: case DV_USB_PORT8:
    case DV_HDD_SRC_U1: case DV_HDD_SRC_U2: case DV_HDD_SRC_U3: case DV_HDD_SRC_U4:
    case DV_HDD_SRC_U5: case DV_HDD_SRC_U6: case DV_HDD_SRC_U7: case DV_HDD_SRC_U8:
    case DV_CD_MEDIA_PM: case DV_CD_MEDIA_PS: case DV_CD_MEDIA_SM: case DV_CD_MEDIA_SS:
    case DV_CD_MEDIA_V1: case DV_CD_MEDIA_V2: case DV_CD_MEDIA_V3: case DV_CD_MEDIA_V4:
    case DV_FDD_A_MEDIA: case DV_FDD_B_MEDIA:
    case DV_SYS_DATE:    case DV_SYS_TIME:
    case DV_STRETCH_MODE: case DV_SCALE_CAP: case DV_AA_ENABLED:
    case DV_CRT_ENABLED:  case DV_CRT_SCANLINE: case DV_CRT_MASK:
    case DV_DBGPORT_E9:  case DV_DBGPORT_402: case DV_DEBUG_OUTPUT:
    case DV_CPU_SPEED:   case DV_FF:   case DV_EXEC_ENGINE:
    case DV_HOST_VOLUME:
    case DV_AUDIO_OUT:   case DV_AUDIO_IN:   /* §out-live — the host's end of the sound, nothing the guest sees */
    case DV_MOUSE_SPEED:                 /* §mouse-dpi — host-side scale, nothing the guest sees (12-15) */
    case DV_POINTER_SPEED:               /* §mouse-host — the same */
    case DV_MOUSE_ACCEL:
    case DV_MACRO_ENABLE:                /* Tools ▶ Input & Output Macro — the engine takes it at once */
        return TRUE;
    default:
        if (it->dyn >= DV_VCAP_FIRST && it->dyn <= DV_VCAP_LAST) return TRUE;   /* §vidcap */
        return dv_to_hotkey_action(it->dyn) < HOTKEY_ACTION_COUNT;
    }
}

/* Unselected foreground of an editable row's VALUE: blue, or dark magenta when
 * live.  The label stays blue — only the field that changes is marked (11-18). */
#define ROW_FG(it)  (item_is_live(it) ? CGA_MAGENTA : CGA_BLUE)

static BOOLEAN stor_ctl_on(UINT16 dyn);
static UINT32  stor_unseen(UINT16 dyn);

static BOOLEAN item_is_visible(const setup_item_t *it)
{
    UINTN dummy = 0;
    /* §vidcap — Canvas Size only means something with Fixed Canvas; Source Monitor only with a
     * second card (DESIGN-VIDEO-CAPTURE §3) */
    if (it->dyn == DV_VCAP_FIRST + 1) {                     /* the frame size in force (§4.2) */
        vcap_cfg_t u;
        setup_cfg_vcap(&pending_setup_cfg, &u);
        return u.frame_size == VCAP_FRAME_FIXED;
    }
    if (it->dyn == DV_VCAP_FIRST + 6) return devcfg_video2_present(&pending_setup_cfg.devs);
    switch (it->dyn) {
    case DV_ONB_AUDIO:
        return pend_onboard_audio_chip();
    case DV_CD_MEDIA_PM:
        return setup_storage_pos_live(&pending_setup_cfg, IDE_PRIMARY_MASTER)
            && pending_slot_at(IDE_PRIMARY_MASTER,   &dummy) == SLOT_KIND_CD;
    case DV_HDD_SRC_U1: case DV_HDD_SRC_U2: case DV_HDD_SRC_U3: case DV_HDD_SRC_U4:
    case DV_HDD_SRC_U5: case DV_HDD_SRC_U6: case DV_HDD_SRC_U7: case DV_HDD_SRC_U8:
        /* §7A E4 — a port's rows follow the Machine tab: the board's while Onboard USB is on, the card's
         * while the card is fitted (setup_usb_port_live). */
        if (!setup_usb_port_live(&pending_setup_cfg, TOPO_POS_USB_INDEX(dv_ide_pos(it->dyn)))) return FALSE;
        if (pending_setup_cfg.usb_port[TOPO_POS_USB_INDEX(dv_ide_pos(it->dyn))] != SETUP_USB_STORAGE)
            return pending_setup_cfg.usb_port[TOPO_POS_USB_INDEX(dv_ide_pos(it->dyn))] != SETUP_USB_NONE;
        /* fall through */
    /* §stor-ctl — a position's rows follow Machine ▶ Storage Controllers (and VirtIO): the positions the machine has */
    case DV_HDD_SRC_V1: case DV_HDD_SRC_V2: case DV_HDD_SRC_V3: case DV_HDD_SRC_V4:
    case DV_HDD_SRC_S1: case DV_HDD_SRC_S2: case DV_HDD_SRC_S3: case DV_HDD_SRC_S4:
    case DV_HDD_SRC_PM: case DV_HDD_SRC_PS: case DV_HDD_SRC_SM: case DV_HDD_SRC_SS:
        return setup_storage_pos_live(&pending_setup_cfg, dv_ide_pos(it->dyn))
            && pending_slot_at(dv_ide_pos(it->dyn),  &dummy) == SLOT_KIND_HDD;
    case DV_CD_MEDIA_V1: case DV_CD_MEDIA_V2: case DV_CD_MEDIA_V3: case DV_CD_MEDIA_V4:
    case DV_CD_MEDIA_PS: case DV_CD_MEDIA_SM: case DV_CD_MEDIA_SS:
        return setup_storage_pos_live(&pending_setup_cfg, dv_ide_pos(it->dyn))
            && pending_slot_at(dv_ide_pos(it->dyn), &dummy) == SLOT_KIND_CD;
    case DV_VIRTIO_BLK1: case DV_VIRTIO_BLK2: case DV_VIRTIO_BLK3: case DV_VIRTIO_BLK4:
    case DV_VSCSI_T1: case DV_VSCSI_T2: case DV_VSCSI_T3: case DV_VSCSI_T4:
    case DV_IDE_PM: case DV_IDE_PS: case DV_IDE_SM: case DV_IDE_SS:
        return setup_storage_pos_live(&pending_setup_cfg, dv_ide_pos(it->dyn));
    case DV_STC_VBLK: case DV_STC_VSCSI:
        return setup_virtio_on(&pending_setup_cfg);
    /* §v4 — the page follows Machine ▶ Board & BIOS ▶ IVSHMEM · its rows follow the Mode */
    case DV_HOSTCONN_MENU:
        return setup_ivshmem_on(&pending_setup_cfg);
    case DV_IVSH_SIZE: case DV_IVSH_NAME:
        return pending_setup_cfg.ivshmem_mode == SETUP_IVSHMEM_PLAIN;
    case DV_IVSH_SERVER: case DV_IVSH_VECTORS:
        return pending_setup_cfg.ivshmem_mode == SETUP_IVSHMEM_DOORBELL;
    /* §stor-hidden — a controller that is off still shows its row while drives wait at its positions */
    case DV_STOR_IDE: case DV_STOR_VBLK: case DV_STOR_VSCSI:
        return stor_ctl_on(it->dyn) || stor_unseen(it->dyn) > 0;
    case DV_USB_PORT1: case DV_USB_PORT2: case DV_USB_PORT3: case DV_USB_PORT4:
    case DV_USB_PORT5: case DV_USB_PORT6: case DV_USB_PORT7: case DV_USB_PORT8:
        return setup_usb_port_live(&pending_setup_cfg, TOPO_POS_USB_INDEX(dv_ide_pos(it->dyn)));
    case DV_USB_CARD_TITLE: return setup_usb_port_live(&pending_setup_cfg, 4);
    case DV_USB_ONB_TITLE:  return setup_usb_port_live(&pending_setup_cfg, 0) && setup_usb_port_live(&pending_setup_cfg, 4);
    /* §usb-cfg · §7A E4 — the page exists while the machine has USB ports: Onboard USB on or the
     * USB 2.0 card fitted (a PCI board either way) — the Devices page follows the Machine tab. */
    case DV_USB_CFG_MENU: {
        for (int p = 0; p < SETUP_USB_PORTS; p++)
            if (setup_usb_port_live(&pending_setup_cfg, p)) return TRUE;
        return FALSE;
    }
    /* Floppy media row only when the drive is present.  type==NONE → row hidden. */
    case DV_FDD_A_MEDIA:
        return pending_topology.fdd[0].type != FDD_TYPE_NONE;
    case DV_FDD_B_MEDIA:
        return pending_topology.fdd[1].type != FDD_TYPE_NONE;
    /* USB sub-toggle 두 개는 master 가 Enabled 일 때만 의미가 있음. *
     * Disabled 면 라우팅 자체가 일어나지 않으니 두 행 통째로 숨김.   */
    case DV_USB_AUTO_FLOPPY:
    case DV_USB_AUTO_CD:
        return pending_setup_cfg.usb_auto_mount;
    /* The card's live MAC only when there is a card. */
    case DV_NIC_INFO_MAC:
        return devcfg_nic_present(&pending_setup_cfg.devs) && !no_machine();
    /* PCI inventory — the page is as long as the machine is, no longer. */
    case DV_PCI_INV_0: case DV_PCI_INV_1: case DV_PCI_INV_2: case DV_PCI_INV_3:
    case DV_PCI_INV_4: case DV_PCI_INV_5: case DV_PCI_INV_6: case DV_PCI_INV_7:
        return pci_inv_entry((UINTN)(it->dyn - DV_PCI_INV_0)) != NULL;
    case DV_SYSROM_FILE: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        return md && md->system_rom == MACHINE_ROM_PERIOD_AWARD;
    }
    /* ▶ ROM File — only while the device needs one (slot_needs_rom). */
    case DV_ROM_FIRST ... DV_ROM_LAST:
        return slot_needs_rom((UINTN)(it->dyn - DV_ROM_FIRST));
    /* PC speaker backend row hidden when speaker is off. */
    case DV_PCSPK_BACKEND:
        return pending_setup_cfg.pcspk_enabled;
    /* Scale Cap 은 Integer 모드에서만 의미 있음 (postfx 의 cap_max_factor
     * 가 INTEGER 분기에서만 호출).  Stretch/Fit 일 땐 행 자체 숨김. */
    case DV_SCALE_CAP:
        return EDMON.stretch_mode == STRETCH_MODE_INTEGER;
    /* CPU Speed 는 JIT 엔진의 하위 옵션 (DESIGN-HYBRID D1) — Engine 이 JIT · (auto (JIT)) 일 때만 들여 쓴 행으로
     * ((auto) 는 머신마다 — P4 = Hybrid · DESIGN-HYBRID §4). */
    case DV_CPU_SPEED:
        return setup_cfg_engine(&pending_setup_cfg) == 1;
    case DV_HOST_VOLUME:
        return host_vol_ours();
    /* Hypervisor APIC — the Host CPU engine's (HV · Hybrid) on a machine with a local APIC · the Windows box runner only
     * (§whpx-split · Linux follows SPLIT_IRQCHIP) */
    case DV_HV_APIC: {
#ifdef _WIN32
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        return md && md->has_lapic && setup_cfg_engine(&pending_setup_cfg) != 1;
#else
        return FALSE;
#endif
    }
    /* AA 토글은 fractional scale 일 때만 의미 (Integer 는 항상 nearest). */
    case DV_AA_ENABLED:
        return EDMON.stretch_mode != STRETCH_MODE_INTEGER;
    /* CRT 강도 sub-knob 두 개는 master toggle 이 On 일 때만 노출. */
    case DV_CRT_SCANLINE:
    case DV_CRT_MASK:
        return EDMON.crt_enabled;
    /* Pre-VM 컨텍스트에서 숨길 항목 (Save & Reboot 등 — 부팅 화면 DEL
     * 경로로 들어온 사용자에겐 의미 없음, 디자인 line 276). */
    case DV_PRE_VM_HIDE:
        return !setup_pre_vm || setup_only();
    case DV_SETUP_ONLY_HIDE:
        return !setup_only();
    case DV_MACRO_ACT:
        return macro_engine_up();
    case DV_MACHINE_ONLY:
    case DV_PIRQ_A: case DV_PIRQ_B: case DV_PIRQ_C: case DV_PIRQ_D:
    case DV_FF:                                     /* a running guest's rate, nothing stored */
        return !no_machine();
    case DV_NO_MACHINE_NOTE:
        return no_machine();
    default:
        return TRUE;
    }
}

static BOOLEAN item_is_selectable(const setup_item_t *it)
{
    if (!item_is_visible(it)) return FALSE;
    return it->type == SETUP_ITEM_TEXT
        || it->type == SETUP_ITEM_SUBMENU
        || it->type == SETUP_ITEM_ONEOF;
}

static const setup_form_t *current_form(void)
{
    return &forms[setup.current_form];
}

static BOOLEAN at_root_form(void)
{
    return setup.current_form == tabs[setup.current_tab].root_form;
}

static UINT8 first_selectable_item(const setup_form_t *f)
{
    for (UINT32 i = 0; i < f->item_count; i++)
        if (item_is_selectable(&f->items[i])) return (UINT8)i;
    return 0;
}

static UINT8 navigate_item(const setup_form_t *f, UINT8 from, INT8 dir)
{
    UINT8 i = from;
    for (UINT32 n = 0; n < f->item_count; n++) {
        INT32 next = (INT32)i + dir;
        if (next < 0) next = (INT32)f->item_count - 1;
        if (next >= (INT32)f->item_count) next = 0;
        i = (UINT8)next;
        if (item_is_selectable(&f->items[i])) return i;
    }
    return from;
}

/* ================================================================== */
/* Drawing — bars                                                      */
/* ================================================================== */

static void fill_row(surface_t *s, UINT32 row, UINT32 bg)
{
    ui_fill_rect(s, 0, row * UI_CELL_H,
                 SCREEN_COLS * UI_CELL_W, UI_CELL_H, bg);
}

static void draw_title_bar(surface_t *s)
{
    fill_row(s, TITLE_ROW, CGA_BLUE);
    const char *title = "OS Adapter Setup Utility \x2D Copyright (C) 2026";
    UINT32 len = strlen_ascii(title);
    UINT32 cx = (SCREEN_COLS - len) / 2;
    ui_draw_string(s, cx, TITLE_ROW, title, CGA_WHITE, CGA_BLUE);
}

static void draw_tab_bar(surface_t *s)
{
    /* 탭 바 배경 = BLUE.  선택 탭은 회색으로 반전 (= body 색과 일치).
     * sub-form 안에선 ←→ 가 비활성이라 다른 탭은 글자만 숨겨 "지금
     * 이동 가능하다" 는 환상을 차단한다 (탭 너비/배경은 그대로 유지 —
     * Esc 로 root 복귀 시 자연스레 다시 채워짐). */
    fill_row(s, TAB_ROW, CGA_BLUE);

    BOOLEAN sub = !at_root_form();
    UINT32 col = 1;
    for (UINT32 i = 0; i < TAB_COUNT; i++) {
        BOOLEAN active = (i == setup.current_tab);
        UINT32 fg = active ? CGA_BLUE       : CGA_WHITE;
        UINT32 bg = active ? CGA_LIGHT_GRAY : CGA_BLUE;

        UINT32 label_len = strlen_ascii(tabs[i].name);
        UINT32 tab_w = label_len + 2;  /* " Label " */

        ui_fill_rect(s, col * UI_CELL_W, TAB_ROW * UI_CELL_H,
                     tab_w * UI_CELL_W, UI_CELL_H, bg);
        if (active || !sub) {
            ui_draw_string(s, col + 1, TAB_ROW, tabs[i].name, fg, bg);
        }
        col += tab_w + 1;
    }
}

static void draw_version_bar(surface_t *s)
{
    fill_row(s, VERSION_ROW, CGA_BLUE);
    const char *ver = "OS Adapter " OSA_VERSION "  \x2D Experimental build";
    UINT32 len = strlen_ascii(ver);
    UINT32 cx = (SCREEN_COLS - len) / 2;
    ui_draw_string(s, cx, VERSION_ROW, ver, CGA_WHITE, CGA_BLUE);
}

/* ================================================================== */
/* Pending working copy lifecycle                                      */
/* ================================================================== */

static void mem_copy(void *dst, const void *src, UINTN n)
{
    UINT8 *d = dst; const UINT8 *s = src;
    for (UINTN i = 0; i < n; i++) d[i] = s[i];
}

static void mem_zero(void *p, UINTN n)
{
    UINT8 *d = p; for (UINTN i = 0; i < n; i++) d[i] = 0;
}

/* 싱글턴에서 작업본으로 복사 — Setup 진입 시 + Discard Changes 액션 시. */
/* §hdd-needs-disk — an HDD slot that names no disk is shown and saved as no device. */
static void hdd_drop_diskless(topology_t *t)
{
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++)
        if (t->hdd[i].present && t->hdd[i].id_type == HDD_IDENTITY_NONE)
            t->hdd[i].present = FALSE;
}

static void pending_reload_from_singleton(void)
{
    const topology_t  *t = topology_get();
    const boot_cfg_t  *b = boot_cfg_get();
    const setup_cfg_t *s = setup_cfg_get();
    if (t) mem_copy(&pending_topology, t, sizeof(pending_topology));
    else   mem_zero(&pending_topology, sizeof(pending_topology));
    /* §hdd-needs-disk (2026-11-18 user) — a hard disk slot without a disk is not a thing
     * (a CD drive without a disc is): an HDD slot that names no disk (the default
     * topology's Primary Master, an old TOPOLOGY.INI, «No hard disk» from the Manager)
     * is shown — and saved — as no device at all. */
    hdd_drop_diskless(&pending_topology);

    if (b) mem_copy(&pending_boot_cfg, b, sizeof(pending_boot_cfg));
    else   mem_zero(&pending_boot_cfg, sizeof(pending_boot_cfg));

    if (s) mem_copy(&pending_setup_cfg, s, sizeof(pending_setup_cfg));
    else   setup_cfg_set_defaults(&pending_setup_cfg);

    /* pending_touched 가 매 edit 마다 g_cfg 를 동기화하므로 여기 pending
     * 도 g_cfg 와 같은 값.  postfx 호출은 사실상 no-op (live 가 이미
     * 일치) — 다만 외부 경로로 live 가 어긋난 케이스 (snapshot restore
     * 등) 회복용으로 defensive 하게 그대로 둠. */
    apply_shown_display();
    compositor_set_pause_dim(pref_cfg_get()->pause_dim);

    build_slot_forms();
    pending_dirty = FALSE;
    setup_width_check();
}

/* Load Setup Defaults — install 시점 스냅샷 (/X.DEFAULTS.INI 들) 으로 되돌림.
 * Factory 파일이 없는 legacy/dev 인스턴스에서는 hardcoded baseline 으로
 * 폴백.
 *
 * vCMOS date/time 처리: 우리 환경에선 게스트 RTC 가 호스트 wall 이 아닌
 * 90s 타겟 시간 (/CMOS.DEFAULTS.INI 의 absolute date/time) 으로 설정될 수
 * 있다.  Load Defaults 가 그 타겟으로 되돌리는 게 자연스러움 — 단, 저장
 * 형식은 install-time offset 이 아닌 absolute time 이어야 함 (호스트 wall
 * 은 install 이후 흘렀으므로 install 시점 offset 은 stale).
 * cmos_set_datetime 이 absolute time → 새 offset 을 LIVE 호스트 wall 기준
 * 으로 재계산하므로 그대로 호출하면 됨.  편집-즉시-반영이라 pending 경유
 * 안 함 (Aptio 의 "time changes are not subject to Discard" 와 일치 — Load
 * Defaults 는 Discard 가 아닌 명시적 factory revert 라 RTC 도 함께 되돌림).
 * factory 파일 없으면 vCMOS 는 그대로 둠 (사용자가 일부러 맞춘 시간을
 * 임의로 손대지 않음). */
static void pending_load_defaults(void)
{
    const topology_t  *t = topology_factory_get();
    const boot_cfg_t  *b = boot_cfg_factory_get();
    const setup_cfg_t *s = setup_cfg_factory_get();

    if (t) mem_copy(&pending_topology, t, sizeof(pending_topology));
    else   topology_set_defaults(&pending_topology);
    hdd_drop_diskless(&pending_topology);       /* an older TOPOLOGY.DEFAULTS.INI may still have one */

    if (b) mem_copy(&pending_boot_cfg, b, sizeof(pending_boot_cfg));
    else   boot_cfg_set_defaults(&pending_boot_cfg);

    if (s) mem_copy(&pending_setup_cfg, s, sizeof(pending_setup_cfg));
    else   setup_cfg_set_defaults(&pending_setup_cfg);

    /* Load Defaults 도 라이브 반영 — Discard 가 아닌 명시적 factory revert
     * 라 RTC 와 마찬가지로 즉시 화면에 반영. */
    apply_shown_display();
    compositor_set_pause_dim(pref_cfg_get()->pause_dim);
    if (jit_speed_available()) exec_apply_speed();
    if (!no_machine()) {
        const setup_cfg_t *was = setup_cfg_get();
        const BOOLEAN out = was && !str_eq(was->audio_out, pending_setup_cfg.audio_out);
        const BOOLEAN in  = was && !str_eq(was->audio_in,  pending_setup_cfg.audio_in);
        if (out || in) setup_cfg_set_live(&pending_setup_cfg);
        if (out) (void)audio_output_switch();
        if (in)  host_audio_in_rescan();
    }

    UINT16 fy; UINT8 fmo, fd, fh, fm, fs;
    if (cmos_factory_get_datetime(&fy, &fmo, &fd, &fh, &fm, &fs)) {
        cmos_set_datetime(fy, fmo, fd, fh, fm, fs);
        (void)cmos_save_to_disk();      /* date/time is a live item */
    }

    build_slot_forms();

    /* Media is not a setting — defaults do not mean «eject the discs».  Keep
     * what is in the drives (and on disk) where the default drive is the same. */
    {
        const topology_t *live = topology_get();
        if (live) topology_copy_media(&pending_topology, live);
        /* §usb-live — nor «pull out the USB disks» */
        if (live) {
            topology_copy_usb(&pending_topology, live);
            for (UINTN i = 0; i < TOPO_MAX_HDD; i++)
                if (pending_topology.hdd[i].present && TOPO_POS_IS_USB(pending_topology.hdd[i].ide))
                    pending_setup_cfg.usb_port[TOPO_POS_USB_INDEX(pending_topology.hdd[i].ide)] = SETUP_USB_STORAGE;
        }
    }

    pending_touched();
}

/* ================================================================== */
/* String / numeric formatting helpers                                  */
/* ================================================================== */

static UINT32 str_copy(char *dst, UINT32 cap, const char *src)
{
    UINT32 n = 0;
    if (!dst || !src || cap == 0) return 0;
    while (src[n] && n + 1 < cap) { dst[n] = src[n]; n++; }
    dst[n] = 0;
    return n;
}

static UINT32 str_append(char *dst, UINT32 cap, const char *src)
{
    UINT32 n = 0; if (!dst || cap == 0) return 0;
    while (dst[n] && n + 1 < cap) n++;
    while (src && *src && n + 1 < cap) dst[n++] = *src++;
    dst[n] = 0;
    return n;
}

static UINT32 str_append_u32(char *dst, UINT32 cap, UINT32 v)
{
    char buf[12]; UINT32 i = 0;
    if (v == 0) { buf[i++] = '0'; }
    else {
        char rev[12]; UINT32 k = 0;
        while (v && k < sizeof(rev)) { rev[k++] = (char)('0' + (v % 10)); v /= 10; }
        while (k--) buf[i++] = rev[k];
    }
    buf[i] = 0;
    return str_append(dst, cap, buf);
}

/* src 를 max_cells 까지만 dst 에 복사 (NUL 종결).  cap 은 dst 버퍼 크기.
 * value column 폭에 맞춰 좌측 list 를 잘라 우측 분할선 / 패널 침범 차단. */
static void truncate_to_cells(char *dst, UINT32 cap,
                              const char *src, UINT32 max_cells)
{
    if (!dst || cap == 0) return;
    UINTN n = src ? ui_utf8_fit(src, max_cells, NULL) : 0;   /* UTF-8 — never splits a character */
    while (n > 0 && n + 1 > cap) {
        n--;
        while (n > 0 && ((UINT8)src[n] & 0xC0) == 0x80) n--;
    }
    for (UINTN i = 0; i < n; i++) dst[i] = src[i];
    dst[n] = 0;
}
/* §src-label — src cut in the MIDDLE to max_cells: its head, «~», its tail (about half
 * each) — so «SCRATCH:» in front and «C.IMG» / «(missing)» at the end both stay. */
void elide_middle_to_cells(char *dst, UINT32 cap, const char *src, UINT32 max_cells)
{
    if (!dst || cap == 0) return;
    if (!src || ui_strwidth_cells(src) <= max_cells || max_cells < 5) {
        truncate_to_cells(dst, cap, src, max_cells);
        return;
    }
    UINT32 tail_cells = (max_cells - 1) / 2, head_cells = max_cells - 1 - tail_cells;
    UINTN h = ui_utf8_fit(src, head_cells, NULL);
    /* the tail: walk back whole characters while they fit */
    size_t n = strlen(src), t = n;
    UINT32 used = 0;
    while (t > h) {
        size_t q = t - 1;
        while (q > 0 && ((UINT8)src[q] & 0xC0) == 0x80) q--;
        UINT32 cp;
        ui_next_cp((const unsigned char *)src + q, &cp);
        UINT32 w = ui_cp_cells(cp);
        if (used + w > tail_cells) break;
        used += w;
        t = q;
    }
    /* «~» — one ASCII cell, the DOS short-name mark (PREHIS~2).  ★Not «…»: the VGA font
     * has no such glyph and it came out as a lone dot. */
    if (h + 1 + (n - t) + 1 > cap) { truncate_to_cells(dst, cap, src, max_cells); return; }
    memcpy(dst, src, h);
    dst[h] = '~';
    memcpy(dst + h + 1, src + t, n - t);
    dst[h + 1 + (n - t)] = 0;
}

/* A value cut to a column: up to 4 UTF-8 bytes per cell. */
#define VALUE_TBUF (4 * VALUE_W_TEXT + 1)

static UINT32 str_append_u2(char *dst, UINT32 cap, UINT8 v)
{
    char buf[3];
    buf[0] = (char)('0' + ((v / 10) % 10));
    buf[1] = (char)('0' + (v % 10));
    buf[2] = 0;
    return str_append(dst, cap, buf);
}

static UINT32 str_append_hex2(char *dst, UINT32 cap, UINT8 v)
{
    char buf[3];
    static const char H[] = "0123456789ABCDEF";
    buf[0] = H[(v >> 4) & 0xF];
    buf[1] = H[v & 0xF];
    buf[2] = 0;
    return str_append(dst, cap, buf);
}

/* ================================================================== */
/* IDE slot lookup / mutation on pending_topology                      */
/* ================================================================== */

/* 주어진 ide position 에 무엇이 있는지 찾는다.  hdd[0] = 주 디스크.
 * slot_kind_t 는 위 forward decl 에서 정의됨. */
static slot_kind_t pending_slot_at(ide_position_t pos, UINTN *idx_out)
{
    /* HDD slots */
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++) {
        if (pending_topology.hdd[i].present &&
            pending_topology.hdd[i].ide == pos) {
            if (idx_out) *idx_out = i;
            return SLOT_KIND_HDD;
        }
    }
    /* CD slots */
    for (UINTN i = 0; i < TOPO_MAX_CD; i++) {
        if (pending_topology.cd[i].present &&
            pending_topology.cd[i].ide == pos) {
            if (idx_out) *idx_out = i;
            return SLOT_KIND_CD;
        }
    }
    return SLOT_KIND_NONE;
}

/* IDE position 의 슬롯을 비운다.  주 디스크 (hdd[0]) 도 이제 Setup 에서 바뀐다
 * (DESIGN-SETUP-LAYOUT.md §3.1) — 기본 슬롯을 비우면 topology_save 가
 * `present = no` 로 남긴다. */
static void pending_clear_slot(ide_position_t pos)
{
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++) {
        if (pending_topology.hdd[i].present &&
            pending_topology.hdd[i].ide == pos) {
            mem_zero(&pending_topology.hdd[i], sizeof(pending_topology.hdd[i]));
        }
    }
    for (UINTN i = 0; i < TOPO_MAX_CD; i++) {
        if (pending_topology.cd[i].present &&
            pending_topology.cd[i].ide == pos) {
            mem_zero(&pending_topology.cd[i], sizeof(pending_topology.cd[i]));
        }
    }
}

static INTN pending_find_empty_hdd_slot(void)
{
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++)
        if (!pending_topology.hdd[i].present) return (INTN)i;
    return -1;
}

static INTN pending_find_empty_cd_slot(void)
{
    for (UINTN i = 0; i < TOPO_MAX_CD; i++)
        if (!pending_topology.cd[i].present) return (INTN)i;
    return -1;
}

/* ================================================================== */
/* Popup cookies                                                       */
/* ================================================================== */

/* IDE slot kind (DV_IDE_*) */
#define COOKIE_NONE       0xF0
#define COOKIE_CD         0xF1
#define COOKIE_HDD        0xF2
#define COOKIE_DVD        0xF3
#define COOKIE_WRITER     0xF4
static cd_type_t cookie_cd_type(UINT8 c) { return c == COOKIE_CD ? CD_TYPE_CD : c == COOKIE_DVD ? CD_TYPE_DVD : c == COOKIE_WRITER ? CD_TYPE_WRITER : CD_TYPE_UNSET; }
/* HDD Source, first level (DV_HDD_SRC_*) */
#define COOKIE_SRC_EMPTY  0
#define COOKIE_SRC_IMAGE  1
#define COOKIE_SRC_PASS   2
#define COOKIE_SRC_NEW    3
/* CD Media (DV_CD_MEDIA_*) */
#define COOKIE_CDM_AUTO   0
#define COOKIE_CDM_NONE   1
#define COOKIE_CDM_IMAGE  2
/* New Disk Image (DV_HDD_NEW): index into the machine class's disk_sizes[] (§disk-sizes ·
 * devspec CLASSES — the same list New Machine offers) · NEW_DISK_OTHER = «Other size...» (typed) */
#define NEW_DISK_OTHER 0xFE
static const devspec_mclass_t *new_disk_class(void) { return &devspec_mclasses[devcfg_class_of_machine(pend_machine())]; }
static BOOLEAN        g_new_disk_size_asking;  /* the «Other size...» modal is up */
static void           new_disk_ask_name(void);
/* §new-disk name step — the size is chosen, the name is being typed (new_disk_tick). */
static UINT32         g_new_disk_mb;
static ide_position_t g_new_disk_pos;
static char           g_new_disk_size[32];
static BOOLEAN        g_new_disk_asking;
/* §save-picker — the folder the new image goes in (DESIGN-INSTALL-LAYOUT.md 단계 5): its
 * volume ref as the Picker gave it ("pool:/…/" · "mbr:…/1:/…/" — ends in '/') and its host
 * path.  Empty = the pool's top. */
static char           g_new_disk_dir_ref[TOPO_PATH_MAX];
static char           g_new_disk_dir_host[TOPO_PATH_MAX + 512];
static const char *new_disk_dir(void) { return g_new_disk_dir_host[0] ? g_new_disk_dir_host : disk_pool_dir(); }

/* Passthrough disk (DV_HDD_PASS): 0x80 | host disk index */
static UINT8 cookie_for_mbr(UINT8 hd_idx)
{
    return (UINT8)(0x80 | (hd_idx & 0x0F));                       /* 0x80..0x8F */
}

static BOOLEAN cookie_is_mbr     (UINT8 c) { return (c & 0xF0) == 0x80; }

static void cookie_decode_mbr(UINT8 c, UINT8 *hd_idx)
{
    if (hd_idx) *hd_idx = (UINT8)(c & 0x0F);
}

/* ================================================================== */
/* Disk label generation                                               */
/* ================================================================== */

static void label_for_host_disk(host_disk_t *hd, char *out, UINT32 out_sz)
{
    out[0] = 0;
    if (!hd) { str_copy(out, out_sz, "(unknown)"); return; }

    /* A disk backed by a FILE (dev harness, KVM_HOST_DISKS=<image>) has no drive
     * model — its "model" is the directory — so name it by the file. */
    const char *bp = host_disk_blockdev_path(hd);
    BOOLEAN dev = bp && ((bp[0] == '/' && bp[1] == 'd' && bp[2] == 'e' && bp[3] == 'v' && bp[4] == '/') ||
                         (bp[0] == '\\' && bp[1] == '\\' && bp[2] == '.' && bp[3] == '\\'));   /* §win-pick: \\.\PhysicalDriveN */
    if (bp && !dev) {
        const char *b = bp;
        for (const char *q = bp; *q; q++) if (*q == '/' && q[1]) b = q + 1;
        str_copy(out, out_sz, b);
        return;
    }

    /* model 은 trailing space 가 있을 수 있으니 trim. */
    UINT32 mlen = 0;
    while (mlen < sizeof(hd->model) && hd->model[mlen]) mlen++;
    while (mlen > 0 && hd->model[mlen - 1] == ' ') mlen--;
    UINT32 n = 0;
    for (UINT32 i = 0; i < mlen && n + 1 < out_sz; i++) out[n++] = hd->model[i];
    out[n] = 0;

    if (n == 0) str_copy(out, out_sz, "(no model)");
}


/* The host disk an HDD slot's passthrough identity names, or -1 (not here). */
static INTN hdd_slot_host_disk(const hdd_slot_t *h)
{
    UINTN hd_count = host_disk_count();
    for (UINTN hd_i = 0; hd_i < hd_count && hd_i < 16; hd_i++) {
        host_disk_t *hd = host_disk_get(hd_i);
        if (!hd || !hd->present) continue;
        if (disk_slot_names(hd, h)) return (INTN)hd_i;
    }
    return -1;
}

/* ================================================================== */
/* IDE slot kind — popup                                               */
/* ================================================================== */

/* (none) / HDD / CD-ROM / DVD-ROM / CD/DVD Writer — what is wired to the position.  WHICH disk a hard
 * disk is lives one row down (Source), so the host's disks are not mixed into
 * this list (DESIGN-SETUP-LAYOUT.md §3.1). */
static void enumerate_ide_options(ide_position_t pos, popup_option_t *opts, UINT32 *count_out)
{
    /* §stor-ctl — an IDE position or a SCSI target takes a hard disk or a CD/DVD drive; a VirtIO Block position a
     * hard disk only (virtio-blk is a disk). */
    UINT32 n = 0;
    str_copy(opts[n].label, POPUP_LABEL_MAX, "(none)");  opts[n++].cookie = COOKIE_NONE;
    str_copy(opts[n].label, POPUP_LABEL_MAX, "HDD");     opts[n++].cookie = COOKIE_HDD;
    static const UINT8 cds[3] = { COOKIE_CD, COOKIE_DVD, COOKIE_WRITER };
    for (int k = 0; k < 3 && !TOPO_POS_IS_VIRTIO(pos); k++) {
        str_copy(opts[n].label, POPUP_LABEL_MAX, cd_type_label(cookie_cd_type(cds[k])));
        opts[n++].cookie = cds[k];
    }
    *count_out = n;
}

/* §virtio-opt — Machine ▶ Board & BIOS ▶ VirtIO switched.  §stor-ctl (user 12-02): the drives stay where they are — a
 * drive on a VirtIO position waits there, unseen, while VirtIO is off, as a disk on a switched-off USB port does.  A NIC
 * set to VirtIO goes back to the slot's default card. */
static void virtio_switch(BOOLEAN on)
{
    const machine_def_t *md = machine_def(pending_setup_cfg.machine);
    if (md && md->bus != MACHINE_BUS_PCI) return;
    if (pending_setup_cfg.virtio == on) return;
    pending_setup_cfg.virtio = on;
    if (!on) {
        dev_slots_t *d = &pending_setup_cfg.devs;
        const devspec_machine_t *m = pend_machine();
        for (UINTN si = 0; si < m->nslots; si++)
            if (d->slot[si].dev == DEV_VIRTIO_NET || d->slot[si].dev == DEV_VIRTIO_VGA) devcfg_set_dev(d, si, m->slots[si].def_dev);
    }
    pending_touched();
    build_slot_forms();                 /* Devices ▶ Network — its card's option rows */
}

static UINT32 ide_current_option_index(ide_position_t pos,
                                       const popup_option_t *opts,
                                       UINT32 count)
{
    UINTN si = 0;
    slot_kind_t kind = pending_slot_at(pos, &si);
    cd_type_t ct = kind == SLOT_KIND_CD ? pending_topology.cd[si].type : CD_TYPE_UNSET;
    UINT8 want = ct == CD_TYPE_WRITER ? COOKIE_WRITER : ct == CD_TYPE_DVD ? COOKIE_DVD : kind == SLOT_KIND_CD ? COOKIE_CD : kind == SLOT_KIND_HDD ? COOKIE_HDD : COOKIE_NONE;
    for (UINT32 i = 0; i < count; i++)
        if (opts[i].cookie == want) return i;
    return 0;
}

/* §hdd-needs-disk — choosing HDD for a position opens its Source at once; if that
 * ends with no disk (Esc · Picker cancelled · passthrough refused), the position goes
 * back to what it was.  The working topology before the change is kept for that. */
static topology_t     g_kind_undo_topo;
static BOOLEAN        g_kind_undo;
static ide_position_t g_kind_undo_pos;

static void ide_apply_cookie(ide_position_t pos, UINT8 cookie)
{
    UINTN at = 0;
    slot_kind_t kind = pending_slot_at(pos, &at);
    const cd_type_t cd_type = cookie_cd_type(cookie);
    if (cd_type != CD_TYPE_UNSET && kind == SLOT_KIND_CD) {      /* another CD drive in its place — its disc stays */
        if (pending_topology.cd[at].type != cd_type) { pending_topology.cd[at].type = cd_type; pending_touched(); }
        return;
    }
    if ((cookie == COOKIE_HDD && kind == SLOT_KIND_HDD) ||
        (cookie == COOKIE_NONE && kind == SLOT_KIND_NONE))
        return;                                   /* same kind — keep its disk / media */

    if (cookie == COOKIE_HDD) {
        mem_copy(&g_kind_undo_topo, &pending_topology, sizeof(pending_topology));
        g_kind_undo = TRUE;
        g_kind_undo_pos = pos;
    }
    pending_clear_slot(pos);
    if (cd_type != CD_TYPE_UNSET) {
        INTN ci = pending_find_empty_cd_slot();
        if (ci >= 0) {
            cd_slot_t *c = &pending_topology.cd[ci];
            mem_zero(c, sizeof(*c));
            c->present = TRUE;
            c->ide     = pos;
            c->type    = cd_type;
            /* image 는 비워둠 — 사용자가 Media 로 채울 자리 */
        }
    } else if (cookie == COOKIE_HDD) {
        INTN si = pending_find_empty_hdd_slot();
        if (si >= 0) {
            hdd_slot_t *h = &pending_topology.hdd[si];
            mem_zero(h, sizeof(*h));
            h->present = TRUE;
            h->ide     = pos;
            h->id_type = HDD_IDENTITY_NONE;       /* until the Source chosen next (below) */
            setup.src_pos = pos;
            setup.popup_chain = dv_hdd_src_of(pos);
        }
    }
    pending_touched();
}

/* Called every Setup tick: the HDD-kind change above is settled once nothing of its
 * Source flow is open any more.  A disk named → keep; none → undo. */
static UINT8 g_kind_undo_usb;            /* §usb-cfg — the port's kind and Source before Storage was chosen */
static char  g_kind_undo_dev[96];

static void hdd_kind_settle(void)
{
    if (!g_kind_undo || setup.popup_active || setup.popup_chain || ui_picker_is_active() || ui_modal_is_visible())
        return;
    g_kind_undo = FALSE;
    UINTN si = 0;
    if (pending_slot_at(g_kind_undo_pos, &si) == SLOT_KIND_HDD &&
        pending_topology.hdd[si].id_type == HDD_IDENTITY_NONE) {
        mem_copy(&pending_topology, &g_kind_undo_topo, sizeof(pending_topology));
        if (TOPO_POS_IS_USB(g_kind_undo_pos)) {
            const int p = TOPO_POS_USB_INDEX(g_kind_undo_pos);
            pending_setup_cfg.usb_port[p] = g_kind_undo_usb;
            str_copy(pending_setup_cfg.usb_port_dev[p], sizeof pending_setup_cfg.usb_port_dev[p], g_kind_undo_dev);
        }
        pending_touched();
        setup.dirty = TRUE;
    }
}

/* ================================================================== */
/* USB ports (§usb-cfg) — Devices ▶ USB Configuration                  */
/* ================================================================== */

/* What the guest finds on the port (setup_cfg usb_port[]), and its Source: a host keyboard / mouse or a host device — an
 * id in usb_port_dev, "" = (auto) — or, for Storage, a disk: the topology HDD slot at the port's position (§usb-msc), with
 * the Source popup of an IDE position.  One host device goes to one guest device (§in-sink): a name picked for a USB port
 * is not offered to PS/2 or another port, and only one place is a role's (auto) owner. */

/* Popup cookies — the port's: SETUP_USB_*; the Source's: the row in g_usbs_in / g_usbs_dev, or */
#define USBS_AUTO 0xFF
#define USBS_KEEP 0xFE          /* the picked one, not here now — keep it */
static host_input_dev_t g_usbs_in[16];
static usbdev_info_t g_usbs_dev[24];
#ifdef _WIN32
#define USB_ALLOW_BUSY "Installing the UsbDk driver..."
#define USB_ALLOW_NOT  "The UsbDk driver was not installed: %s."
#else
#define USB_ALLOW_BUSY "Asking for the administrator password..."
#define USB_ALLOW_NOT  "It was not allowed: %s."
#endif
static struct { UINT8 st; UINT32 port; usbdev_info_t d; } g_usb_allow;    /* §usb-allow — 0 idle · 1 the question is up · 2 the password is asked · 3 allowed, not back yet */
static void modal_wrapped(const char *title, const char *text);
static void modal_wrapped_confirm(const char *title, const char *text);
static void modal_wrapped_3way(const char *title, const char *text, const char *b0, const char *b1, const char *b2);

/* The port (0 … 3) whose keyboard (mouse) pick is this host device, or -1.  Only
 * the ports the board has (a pick left in the file on a port the machine lacks
 * holds nothing). */
static int usb_port_named(const char *id, int mouse)
{
    for (int p = 0; p < SETUP_USB_PORTS; p++)
        if (setup_usb_port_live(&pending_setup_cfg, p)
            && pending_setup_cfg.usb_port[p] == (mouse ? SETUP_USB_MOUSE : SETUP_USB_KEYBOARD)
            && pending_setup_cfg.usb_port_dev[p][0] && str_eq(pending_setup_cfg.usb_port_dev[p], id))
            return p;
    return -1;
}

/* "vvvv:pppp:<name>" → the device's label now, or its name + « (not here)». */
static void host_dev_label(const char *id, char *out, UINT32 out_sz)
{
    if (host_input_label(id, out, (int)out_sz)) return;
    const char *nm = (id[0] && id[1] && id[2] && id[3] && id[4] == ':' && id[9] == ':') ? id + 10 : id;
    str_copy(out, out_sz, nm);
    str_append(out, out_sz, " (not here)");
}

/* The port whose (auto) is every keyboard (mouse) of this computer — but `me` — or -1. */
static int usb_auto_owner(int mouse, int me)
{
    for (int q = 0; q < SETUP_USB_PORTS; q++)
        if (q != me && setup_usb_port_input(&pending_setup_cfg, q, mouse) && !pending_setup_cfg.usb_port_dev[q][0]) return q;
    return -1;
}

static const char *usb_kind_name(UINT8 kind)
{
    return kind == SETUP_USB_KEYBOARD ? "Keyboard" : kind == SETUP_USB_MOUSE ? "Mouse" : kind == SETUP_USB_STORAGE ? "Storage"
         : kind == SETUP_USB_DEVICE ? "Host USB Device" : "(none)";
}

static void format_usb_port(UINT32 port, char *out, UINT32 out_sz) { str_copy(out, out_sz, usb_kind_name(pending_setup_cfg.usb_port[port])); }

static const char *usb_port_name(int p) { return ide_pos_label((ide_position_t)(TOPO_POS_USB_PORT1 + p)); }

/* The port of a Source row that is not a disk's, or -1. */
static int usb_src_port(UINT16 dyn)
{
    if (dyn < DV_HDD_SRC_U1 || dyn > DV_HDD_SRC_U8) return -1;
    const int p = TOPO_POS_USB_INDEX(dv_ide_pos(dyn));
    return pending_setup_cfg.usb_port[p] == SETUP_USB_STORAGE ? -1 : p;
}

static void format_usb_source(UINT32 port, char *out, UINT32 out_sz)
{
    const char *id = pending_setup_cfg.usb_port_dev[port];
    if (!id[0]) { str_copy(out, out_sz, "(auto)"); return; }
    if (pending_setup_cfg.usb_port[port] != SETUP_USB_DEVICE) { host_dev_label(id, out, out_sz); return; }
    static usbdev_info_t v[32];
    BOOLEAN here = FALSE;
    for (int k = 0, n = usbdev_list(v, 32); k < n; k++) here |= usbdev_same(v[k].id, id);
    str_copy(out, out_sz, here ? "" : "Not here: ");
    str_append(out, out_sz, usbdev_name(id));
}

static void usb_port_popup(UINT32 me)
{
    static const UINT8 kinds[] = { SETUP_USB_NONE, SETUP_USB_KEYBOARD, SETUP_USB_MOUSE, SETUP_USB_STORAGE, SETUP_USB_DEVICE };
    str_copy(setup.popup_title, POPUP_LABEL_MAX, usb_port_name((int)me));
    setup.popup_selected = 0;
    for (UINT32 n = 0; n < sizeof kinds; n++) {
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, usb_kind_name(kinds[n]));
        setup.popup_opts[n].cookie = kinds[n];
        if (kinds[n] == pending_setup_cfg.usb_port[me]) setup.popup_selected = n;
    }
    setup.popup_count = sizeof kinds;
}

/* The keyboards (mice) a port may name: not PS/2's pick, not another port's. */
static int usb_inputs_free(int me, int ms, host_input_dev_t *out, int max)
{
    static host_input_dev_t v[16];
    const char *ps2 = ms ? pending_setup_cfg.ps2_mouse_dev : pending_setup_cfg.ps2_kbd_dev;
    int n = 0;
    for (int k = 0, nv = host_input_devices(ms, v, 16); k < nv && n < max; k++) {
        const int on = usb_port_named(v[k].id, ms);
        if ((ps2[0] && str_eq(ps2, v[k].id)) || (on >= 0 && on != me)) continue;
        out[n++] = v[k];
    }
    return n;
}

static void usb_src_popup(UINT32 me)
{
    const UINT8 kind = pending_setup_cfg.usb_port[me];
    const char *cur = pending_setup_cfg.usb_port_dev[me];
    const int ms = kind == SETUP_USB_MOUSE;
    UINT32 n = 0;
    BOOLEAN found = !cur[0];
    str_copy(setup.popup_title, POPUP_LABEL_MAX, usb_kind_name(kind));
    setup.popup_selected = 0;
#define ADD(lbl, ck) do { if (n < POPUP_MAX_OPTS) { str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, (lbl)); \
                              setup.popup_opts[n].cookie = (UINT8)(ck); n++; } } while (0)
    if (kind == SETUP_USB_DEVICE || usb_auto_owner(ms, (int)me) < 0) ADD("(auto)", USBS_AUTO);
    if (kind != SETUP_USB_DEVICE) {
        const int ni = usb_inputs_free((int)me, ms, g_usbs_in, 16);
        for (int k = 0; k < ni; k++) {
            if (str_eq(cur, g_usbs_in[k].id)) { setup.popup_selected = n; found = TRUE; }
            ADD(g_usbs_in[k].label, k);
        }
    } else {
        /* §usb-pass — every USB device of this computer but its keyboards and mice (a pick from before that rule stays);
         * one that must stay here is shown grey, with the reason. */
        static usbdev_info_t all[32];
        const int na = usbdev_list(all, 32);
        int nd = 0;
        for (int k = 0; k < na && nd < 24 && n < POPUP_MAX_OPTS; k++) {
            const BOOLEAN mine = cur[0] && usbdev_same(all[k].id, cur);
            if (all[k].input && !mine) continue;
            BOOLEAN other = FALSE;
            for (int q = 0; q < SETUP_USB_PORTS; q++)
                other |= q != (int)me && setup_usb_port_live(&pending_setup_cfg, q) && pending_setup_cfg.usb_port[q] == SETUP_USB_DEVICE
                         && usbdev_same(pending_setup_cfg.usb_port_dev[q], all[k].id);
            if (other && !mine) continue;
            if (mine && found) continue;                                  /* a second one just like it */
            g_usbs_dev[nd] = all[k];
            if (mine) { setup.popup_selected = n; found = TRUE; }
            else setup.popup_opts[n].disabled = !all[k].noperm && usbdev_refuse(&all[k], me >= 4) != NULL;
            ADD(all[k].name, nd);
            nd++;
        }
    }
    if (!found) {                                                         /* picked, not here now */
        char lbl[POPUP_LABEL_MAX + 1];
        format_usb_source(me, lbl, sizeof lbl);
        setup.popup_selected = n;
        ADD(lbl, USBS_KEEP);
    }
#undef ADD
    setup.popup_count = n;
}

/* A port's (auto) keyboard / mouse takes them all away from PS/2: said when it happens. */
static void usb_say_moved(UINT32 port, int ms)
{
    const char *ps2 = ms ? pending_setup_cfg.ps2_mouse_dev : pending_setup_cfg.ps2_kbd_dev;
    char m[96];
    if (ps2[0] || pending_setup_cfg.usb_port_dev[port][0]) return;
    snprintf(m, sizeof m, "%s now go to %s, not to PS/2", ms ? "Mice" : "Keyboards", usb_port_name((int)port));
    ui_toast_show(m);
}

static void usb_port_set(UINT32 port, UINT8 kind, const char *id)
{
    const UINT8 was = pending_setup_cfg.usb_port[port];
    pending_setup_cfg.usb_port[port] = kind;
    str_copy(pending_setup_cfg.usb_port_dev[port], sizeof pending_setup_cfg.usb_port_dev[port], id);
    if (was == SETUP_USB_STORAGE) pending_clear_slot((ide_position_t)(TOPO_POS_USB_PORT1 + port));   /* the disk that was on it leaves */
    pending_touched();
}

/* Storage goes through the same HDD path as an IDE position — its Source opens at once, and ends with no disk → the port
 * goes back to what it was (hdd_kind_settle).  The others start at (auto); a second keyboard / mouse port at the first
 * device nobody named, for (auto) has one owner. */
static void usb_port_apply(UINT32 port, UINT8 kind)
{
    const UINT8 was = pending_setup_cfg.usb_port[port];
    if (!setup_usb_port_live(&pending_setup_cfg, (int)port) || kind == was) return;
    if (kind == SETUP_USB_STORAGE) {
        g_kind_undo_usb = was;
        str_copy(g_kind_undo_dev, sizeof g_kind_undo_dev, pending_setup_cfg.usb_port_dev[port]);
        pending_setup_cfg.usb_port[port] = SETUP_USB_STORAGE;
        pending_setup_cfg.usb_port_dev[port][0] = 0;
        ide_apply_cookie((ide_position_t)(TOPO_POS_USB_PORT1 + port), COOKIE_HDD);      /* the slot + its Source (undo armed there) */
        return;
    }
    const char *id = "";
    if (kind == SETUP_USB_KEYBOARD || kind == SETUP_USB_MOUSE) {
        const int ms = kind == SETUP_USB_MOUSE, owner = usb_auto_owner(ms, (int)port);
        static host_input_dev_t one;
        if (owner >= 0) {
            if (!usb_inputs_free((int)port, ms, &one, 1)) {
                char m[160];
                snprintf(m, sizeof m, "%s is set to %s, (auto): it already has every %s of this computer.", usb_port_name(owner),
                         usb_kind_name(kind), ms ? "mouse" : "keyboard");
                modal_wrapped("USB Configuration", m);
                return;
            }
            id = one.id;
        }
        usb_port_set(port, kind, id);
        usb_say_moved(port, ms);
        return;
    }
    usb_port_set(port, kind, id);
}

static void usb_src_apply(UINT32 port, UINT8 cookie)
{
    if (!setup_usb_port_live(&pending_setup_cfg, (int)port) || cookie == USBS_KEEP) return;
    const UINT8 kind = pending_setup_cfg.usb_port[port];
    usbdev_info_t can = { 0 };
    if (kind == SETUP_USB_DEVICE && cookie < 0x20) { can = g_usbs_dev[cookie]; can.noperm = FALSE; }
    const char *no = can.id[0] ? usbdev_refuse(&can, port >= 4) : NULL;
    if (no) {
        char m[160];
        snprintf(m, sizeof m, g_usbs_dev[cookie].deny ? "%s stays with this computer: %s." : "%s cannot go on this port: %s.",
                 g_usbs_dev[cookie].name, no);
        modal_wrapped("USB Device", m);
        return;
    }
    if (can.id[0] && g_usbs_dev[cookie].noperm) {     /* §usb-allow — a desktop Linux: ask first (usb_allow_tick) */
        if (g_usb_allow.st == 2) { ui_toast_show(USB_ALLOW_BUSY); return; }
        g_usb_allow.st = 1; g_usb_allow.port = port; g_usb_allow.d = can;
        char m[300];
#ifdef _WIN32
        snprintf(m, sizeof m, "Windows hands over a USB device only through a driver, UsbDk.  Install it now (once)?  All USB devices, "
                 "keyboard and mouse too, stop for a few seconds then.  Not Now sets the port only.");
        modal_wrapped_3way("USB Device", m, "Install", "Not Now", "Cancel");
        return;
#endif
        snprintf(m, sizeof m, "This Linux does not let you use %s yet.  Allow it?  The administrator password is asked once "
                 "for this device.  Not Now sets the port only: the device then works when the computer starts into OS Adapter.", can.name);
        modal_wrapped_3way("USB Device", m, "Allow", "Not Now", "Cancel");
        return;
    }
    usb_port_set(port, kind, cookie == USBS_AUTO ? "" : kind == SETUP_USB_DEVICE ? g_usbs_dev[cookie].id : g_usbs_in[cookie].id);
    if (kind != SETUP_USB_DEVICE) usb_say_moved(port, kind == SETUP_USB_MOUSE);
}

/* «USB Keyboard (Mouse) as PS/2» went to No, and that leaves the guest without one: offer a USB port (2026-12-27 user). */
static struct { BOOLEAN up; int port, ms; } g_role_ask;
static void usb_role_ask(int ms)
{
    static host_input_dev_t v[16];
    int port = -1, any = 0;
    for (int k = 0, n = host_input_devices(ms, v, 16); k < n; k++) { if (!v[k].is_usb) return; any++; }     /* that one stays on PS/2 */
    if (!any) return;
    for (int p = 0; p < SETUP_USB_PORTS; p++) {
        if (!setup_usb_port_live(&pending_setup_cfg, p)) continue;
        if (setup_usb_port_input(&pending_setup_cfg, p, ms)) return;
        const UINT8 k = pending_setup_cfg.usb_port[p];
        if (port < 0 && (k == SETUP_USB_NONE || (k == SETUP_USB_DEVICE && !pending_setup_cfg.usb_port_dev[p][0]))) port = p;
    }
    const char *what = ms ? "mouse" : "keyboard";
    char m[300];
    if (port < 0) {
        snprintf(m, sizeof m, "The guest is then left without a %s: this computer has only USB ones, and no USB port of the guest is free for it.", what);
        modal_wrapped("USB Input", m);
        return;
    }
    snprintf(m, sizeof m, "The guest is then left without a %s: this computer has only USB ones.  Set %s to %s, (auto)?", what,
             usb_port_name(port), ms ? "Mouse" : "Keyboard");
    g_role_ask.up = TRUE; g_role_ask.port = port; g_role_ask.ms = ms;
    modal_wrapped_confirm("USB Input", m);
}
static void usb_role_tick(void)
{
    if (!g_role_ask.up || ui_modal_is_visible()) return;
    g_role_ask.up = FALSE;
    setup.dirty = TRUE;
    if (!ui_modal_was_cancelled() && setup_usb_port_live(&pending_setup_cfg, g_role_ask.port))
        usb_port_set((UINT32)g_role_ask.port, g_role_ask.ms ? SETUP_USB_MOUSE : SETUP_USB_KEYBOARD, "");
}

/* §usb-allow — the question's answer, then the password's.  The port is set on Allow (once allowed) and on Not Now. */
static void usb_allow_set(void)
{
    const UINT32 p = g_usb_allow.port;
    const ide_position_t pos = (ide_position_t)(TOPO_POS_USB_PORT1 + p);
    if (!setup_usb_port_live(&pending_setup_cfg, (int)p)) return;
    const UINT8 was = pending_setup_cfg.usb_port[p];
    pending_setup_cfg.usb_port[p] = SETUP_USB_DEVICE;
    str_copy(pending_setup_cfg.usb_port_dev[p], sizeof pending_setup_cfg.usb_port_dev[p], g_usb_allow.d.id);
    if (was == SETUP_USB_STORAGE) pending_clear_slot(pos);
    pending_touched();
}
static void usb_allow_tick(void)
{
    char why[120], m[240];
    if (g_usb_allow.st == 1 && !ui_modal_is_visible()) {
        g_usb_allow.st = 0;
        setup.dirty = TRUE;
        if (ui_modal_was_cancelled() || ui_modal_button_idx() == 2) return;
        if (ui_modal_button_idx() == 1) { usb_allow_set(); return; }
        if (usbdev_allow_start(&g_usb_allow.d, why, sizeof why)) { g_usb_allow.st = 2; ui_toast_show(USB_ALLOW_BUSY); return; }
        snprintf(m, sizeof m, USB_ALLOW_NOT, why);
        modal_wrapped("USB Device", m);
    } else if (g_usb_allow.st == 2 && !ui_modal_is_visible()) {
        const int r = usbdev_allow_poll(why, sizeof why);
        if (!r) return;
        g_usb_allow.st = 0;
        setup.dirty = TRUE;
        if (r > 0) {
            usb_allow_set();
            usb_host_look();                             /* a port that waited for it (Not Now, or picked on another computer) */
            g_usb_allow.st = 3;
            snprintf(m, sizeof m, "%s is allowed", g_usb_allow.d.name);
            ui_toast_show(m);
        } else {
            snprintf(m, sizeof m, USB_ALLOW_NOT, why);
            modal_wrapped("USB Device", m);
        }
    } else if (g_usb_allow.st == 3) {                    /* UsbDk's install restarts every USB device: the row said «Not here» until a key */
        static usbdev_info_t v[32];
        static time_t t0, t;
        const time_t now = time(NULL);
        if (now == t) return;                            /* once a second, for 15 */
        if (now - t > 1 || now < t) t0 = now;
        t = now;
        setup.dirty = TRUE;
        for (int k = 0, n = usbdev_list(v, 32); k < n; k++) if (usbdev_same(v[k].id, g_usb_allow.d.id)) g_usb_allow.st = 0;
        if (now - t0 > 15) g_usb_allow.st = 0;
    }
}

/* IDE slot value — the kind, and which CD drive. */
static void format_ide_slot(ide_position_t pos, char *out, UINT32 out_sz)
{
    UINTN si = 0;
    slot_kind_t kind = pending_slot_at(pos, &si);
    str_copy(out, out_sz, kind == SLOT_KIND_CD ? cd_type_label(pending_topology.cd[si].type) : kind == SLOT_KIND_HDD ? "HDD" : "(none)");
}

/* ================================================================== */
/* HDD Source                                                          */
/* ================================================================== */

/* Which disk the hard disk at `pos` is.  An image: its file name (in the
 * disk pool, or a file on another volume).  Passthrough: the drive's model, or «(not connected)»
 * when this computer does not have it (DESIGN-SETUP-LAYOUT.md §3.1).  No
 * source yet: what USB auto-mount bound there, else «(empty)». */
static void format_hdd_source(ide_position_t pos, char *out, UINT32 out_sz)
{
    UINTN si = 0;
    if (pending_slot_at(pos, &si) != SLOT_KIND_HDD) { out[0] = 0; return; }
    const hdd_slot_t *h = &pending_topology.hdd[si];
    char tmp[POPUP_LABEL_MAX + 1];
    if (h->id_type == HDD_IDENTITY_IMAGE) {
        /* §src-label — a pool image by its name; a file on another volume (mbr:… / gpt:…)
         * as «<volume label>:<name>» — the label (or USB / Disk when it has none) FIRST,
         * where a cut row still shows it (the row is cut in the middle — draw_items). */
        if (!disk_image_is_ref(h->image)) {
            str_copy(out, out_sz, h->image);
            /* §del-disk — a name whose file is gone (deleted in the Picker while the saved
             * settings still had it) says so; the boot leaves that slot empty. */
            char p[TOPO_PATH_MAX + 512];
            if (h->image[0] && h->image[0] != '/'
                && disk_image_host_path(h->image, p, sizeof p, FALSE) && access(p, F_OK))
                str_append(out, out_sz, " (missing)");
        } else {
            const char *s = strrchr(h->image, '/');
            char ref[TOPO_PATH_MAX];
            const char *vpath = NULL;
            UINTN vi = 0;
            fs_volume_info_t info;
            str_copy(ref, sizeof ref, h->image);
            if (!EFI_ERROR(fs_volume_resolve_ref(ref, &vi, &vpath)) && !EFI_ERROR(fs_volume_get_info(vi, &info))) {
                char lab[FS_LABEL_MAX + 1];
                str_copy(lab, sizeof lab, info.label);
                for (int i = (int)strlen(lab) - 1; i >= 0 && lab[i] == ' '; i--) lab[i] = 0;
                if (!lab[0]) {
                    host_disk_t *hd = host_disk_get(info.host_disk_idx);
                    str_copy(lab, sizeof lab, hd && hd->is_usb ? "USB" : "Disk");
                }
                str_copy(out, out_sz, lab);
                str_append(out, out_sz, ":");
                str_append(out, out_sz, s ? s + 1 : h->image);
            } else {                                   /* that volume is not here */
                str_copy(out, out_sz, s ? s + 1 : h->image);
                str_append(out, out_sz, " (missing)");
            }
        }
    } else if (h->id_type == HDD_IDENTITY_MBR || h->id_type == HDD_IDENTITY_GPT_DISK) {
        INTN hd_i = hdd_slot_host_disk(h);
        if (hd_i >= 0) { label_for_host_disk(host_disk_get((UINTN)hd_i), tmp, sizeof tmp); str_copy(out, out_sz, tmp); }
        else           str_copy(out, out_sz, "(not connected)");   /* a passthrough drive not plugged in here (11-23 user) */
    } else {
        /* An HDD slot never auto-mounts (2026-11-18 user — disk.c automount_one_usb),
         * so empty is empty.  This used to name «what is attached at this IDE position
         * now», for the USB disk an empty slot used to take — which also named the
         * image a slot was just emptied of (C.IMG stayed on the Source row after
         * Source ▶ (empty) on Primary Master: the edit had taken, the row lied). */
        str_copy(out, out_sz, "(empty)");
    }
}

/* An info modal whose text is wrapped at word boundaries (ui_modal_info is one line). */
static void modal_wrapped(const char *title, const char *text)
{
    static char buf[6][50];
    const char *lines[6];
    UINT32 n = 0;
    while (*text && n < 6) {
        while (*text == ' ') text++;
        UINT32 len = 0, cut = 0;
        while (text[len] && len < 46) { if (text[len] == ' ') cut = len; len++; }
        if (text[len] && cut) len = cut;
        for (UINT32 i = 0; i < len; i++) buf[n][i] = text[i];
        buf[n][len] = 0;
        lines[n] = buf[n];
        n++;
        text += len;
    }
    ui_modal_info_lines(title, lines, n, UI_MODAL_LINES_LEFT);
}

/* The same, as a Yes/No question (ui_modal_was_cancelled = No) — §self-update. */
static void modal_wrapped_confirm(const char *title, const char *text)
{
    static char buf[8][50];
    const char *lines[8];
    UINT32 n = 0;
    while (*text && n < 8) {
        while (*text == ' ') text++;
        UINT32 len = 0, cut = 0;
        while (text[len] && len < 46) { if (text[len] == ' ') cut = len; len++; }
        if (text[len] && cut) len = cut;
        for (UINT32 i = 0; i < len; i++) buf[n][i] = text[i];
        buf[n][len] = 0;
        lines[n] = buf[n];
        n++;
        text += len;
    }
    ui_modal_confirm_lines(title, lines, n);
}

/* The same, with three buttons (ui_modal_button_idx). */
static void modal_wrapped_3way(const char *title, const char *text, const char *b0, const char *b1, const char *b2)
{
    static char buf[8][50];
    const char *lines[8];
    UINT32 n = 0;
    while (*text && n < 8) {
        while (*text == ' ') text++;
        UINT32 len = 0, cut = 0;
        while (text[len] && len < 46) { if (text[len] == ' ') cut = len; len++; }
        if (text[len] && cut) len = cut;
        for (UINT32 i = 0; i < len; i++) buf[n][i] = text[i];
        buf[n][len] = 0;
        lines[n] = buf[n];
        n++;
        text += len;
    }
    ui_modal_3way_lines(title, lines, n, b0, b1, b2);
}

/* Is the host using this disk, so it must not go to the guest raw?
 * (DESIGN-GUEST-DISK.md — never host and guest on one disk at once.)
 *   · already the guest's in another slot (auto-mounted CD / floppy / disk)
 *   · mounted / held by dm-LVM / swap — host_disk_host_in_use (this covers the
 *     Picker's and the media's own mounts while they are open)
 *   · a floppy / CD image of this machine is read from it — now or at next boot
 *     (the working copy's media refs), even if not mounted at this moment
 * The user frees it first (eject the medium, unmount it); it is not taken away
 * from the host behind their back. */
static BOOLEAN passthrough_block_reason(UINT8 hd_idx, ide_position_t for_pos, char *why, UINT32 why_cap)
{
    host_disk_t *hd = host_disk_get(hd_idx);
    if (!hd) return FALSE;
    char w[160];
    /* Already the guest's in another slot (a USB stick auto-mounted as a CD /
     * floppy / disk, or passed through at another position) — one disk, one slot.
     * The slot being edited may keep the disk it already has. */
    UINT8 bk = 0, bide = 0xFF;
    if (disk_host_guest_bound(hd, &bk, &bide) && !(bk == 'H' && bide == (UINT8)for_pos)
        && !(bk == 'H' && TOPO_POS_IS_USB(bide))) {        /* §usb-live — a USB port lets it go at once */
        if (why) {
            str_copy(why, why_cap, "The guest already has this disk as ");
            str_append(why, why_cap, bk == 'C' ? "the CD-ROM at " : bk == 'F' ? "a floppy drive" : "the hard disk at ");
            if (bide != 0xFF) str_append(why, why_cap, ide_pos_label((ide_position_t)bide));
            str_append(why, why_cap, ".");
        }
        return TRUE;
    }
    if (host_disk_host_in_use(hd, w, sizeof w)) {
        if (why) { str_copy(why, why_cap, "The host is using this disk: "); str_append(why, why_cap, w); }
        return TRUE;
    }
    if (!hd->is_gpt && !hd->mbr_disk_signature && !hd->mbr_volser) {
        if (why) str_copy(why, why_cap, "This disk has no signature to know it by.  Partition or format it first.");
        return TRUE;
    }
    const topology_t *live = topology_get();
    const topology_t *tops[2] = { &pending_topology, live };
    for (UINTN t = 0; t < 2; t++) {
        if (!tops[t]) continue;
        const char *refs[TOPO_MAX_FDD + TOPO_MAX_CD]; UINTN nr = 0;
        for (UINTN i = 0; i < TOPO_MAX_FDD; i++) refs[nr++] = tops[t]->fdd[i].image;
        for (UINTN i = 0; i < TOPO_MAX_CD; i++)  refs[nr++] = tops[t]->cd[i].present ? tops[t]->cd[i].image : "";
        for (UINTN r = 0; r < nr; r++) {
            if (!refs[r][0]) continue;
            char buf[TOPO_PATH_MAX]; UINTN real; const char *p; fs_volume_info_t info;
            str_copy(buf, sizeof buf, refs[r]);
            if (!EFI_ERROR(fs_volume_resolve_ref(buf, &real, &p)) &&
                !EFI_ERROR(fs_volume_get_info(real, &info)) && info.host_disk_idx == hd_idx) {
                if (why) str_copy(why, why_cap, r < TOPO_MAX_FDD
                    ? "A floppy image in this machine is read from this disk.  Eject it first."
                    : "A CD image in this machine is read from this disk.  Eject it first.");
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* The passthrough candidates — this computer's disks other than our own boot
 * disk and the guest image files, minus USB sticks the auto-mount policy routes
 * to a floppy / CD slot instead. */
static void enumerate_passthrough(popup_option_t *opts, UINT32 *count_out)
{
    UINT32 n = 0;
    char tmp[POPUP_LABEL_MAX + 1];
    UINTN hd_count = host_disk_count();
    for (UINTN hd_i = 0; hd_i < hd_count && hd_i < 16 && n < POPUP_MAX_OPTS; hd_i++) {
        host_disk_t *hd = host_disk_get(hd_i);
        if (!hd || !hd->present) continue;
        if (hd->is_host_disk) continue;     /* our boot disk hidden */
        if (hd->is_guest_image) continue;   /* a guest image is not a host disk */
        if (hd->type == HOST_DISK_USB) {
            if (!pending_setup_cfg.usb_auto_mount) continue;
            if (hd->looks_floppy && pending_setup_cfg.usb_auto_floppy &&
                disk_any_fdd_accepts_media(&pending_topology,
                                           hd->floppy_cmos_type))   continue;
            if (hd->looks_cd     && pending_setup_cfg.usb_auto_cd)  continue;
        }
        /* «<name> <size>» with the name cut so the size and the [in use] mark
         * always fit — two disks of one model must still be told apart. */
        label_for_host_disk(hd, tmp, sizeof(tmp));
        opts[n].cookie = cookie_for_mbr((UINT8)hd_i);
        opts[n].disabled = passthrough_block_reason((UINT8)hd_i, setup.src_pos, NULL, 0);
        truncate_to_cells(opts[n].label, POPUP_LABEL_MAX, tmp, opts[n].disabled ? 20 : 29);   /* cells — the name may be UTF-8 */
        str_append(opts[n].label, POPUP_LABEL_MAX, " ");
        fmt_mb(opts[n].label, POPUP_LABEL_MAX, (UINT32)((hd->total_sectors * 512) >> 20));
        if (opts[n].disabled) str_append(opts[n].label, POPUP_LABEL_MAX, " [in use]");
        n++;
    }
    *count_out = n;
}



static BOOLEAN str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* Any other HDD slot holding the same disk loses it — one disk, one slot. */
static void hdd_release_identity_elsewhere(ide_position_t keep, const hdd_slot_t *like)
{
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++) {
        hdd_slot_t *o = &pending_topology.hdd[i];
        if (!o->present || o->ide == keep || o->id_type != like->id_type) continue;
        BOOLEAN same = FALSE;
        if (like->id_type == HDD_IDENTITY_IMAGE)
            same = str_eq(o->image, like->image);
        else if (like->id_type == HDD_IDENTITY_MBR)
            same = o->mbr_disk_signature == like->mbr_disk_signature;
        else if (like->id_type == HDD_IDENTITY_GPT_DISK) {
            same = TRUE;
            for (UINT32 k = 0; k < 16; k++) if (o->gpt_disk_guid[k] != like->gpt_disk_guid[k]) same = FALSE;
        }
        if (same) {
            o->id_type = HDD_IDENTITY_NONE;
            o->image[0] = 0;
            ui_toast_show("Removed from the other slot");
        }
    }
}

/* The HDD slot at pos, or NULL. */
static hdd_slot_t *hdd_at(ide_position_t pos)
{
    UINTN si = 0;
    return pending_slot_at(pos, &si) == SLOT_KIND_HDD ? &pending_topology.hdd[si] : NULL;
}

static void picker_file_tools(void);   /* §file-tools, below */

static void pass_warn_ask(ide_position_t pos, UINT8 idx, const char *why);   /* §pass-warn */
static void hdd_set_passthrough(ide_position_t pos, UINT8 hd_idx)
{
    hdd_slot_t *h = hdd_at(pos);
    host_disk_t *hd = host_disk_get(hd_idx);
    if (!h || !hd) return;
    if (pos == g_kind_undo_pos) g_kind_undo = FALSE;
    h->image[0] = 0;
    if (hd->is_gpt) {
        h->id_type = HDD_IDENTITY_GPT_DISK;
        for (UINT32 k = 0; k < 16; k++) h->gpt_disk_guid[k] = hd->gpt_disk_guid[k];
    } else {
        h->id_type = HDD_IDENTITY_MBR;
        h->mbr_disk_signature = hd->mbr_disk_signature;
        h->mbr_volser = hd->mbr_disk_signature ? 0 : hd->mbr_volser;   /* no signature: the volume serial is the name */
    }
    hdd_release_identity_elsewhere(pos, h);
    pending_touched();
}

static void hdd_set_image(ide_position_t pos, const char *rel)
{
    hdd_slot_t *h = hdd_at(pos);
    if (!h) return;
    if (pos == g_kind_undo_pos) g_kind_undo = FALSE;
    h->id_type = HDD_IDENTITY_IMAGE;
    str_copy(h->image, sizeof h->image, rel);
    hdd_release_identity_elsewhere(pos, h);
    pending_touched();
}

static void hdd_set_empty(ide_position_t pos)
{
    hdd_slot_t *h = hdd_at(pos);
    if (!h) return;
    h->id_type = HDD_IDENTITY_NONE;
    h->image[0] = 0;
    pending_touched();
}

/* ================================================================== */
/* Boot priority byte → label                                          */
/* ================================================================== */

/* BIOS drive ID (= bios_id_for() in disk.c) → 사람이 읽는 라벨.        *
 *   0xFF        : (disabled)                                            *
 *   0x00..0x01  : Floppy A: / B:                                        *
 *   0x80..0x87  : HDD topo_idx — pending_topology.hdd[idx].ide 로 위치  *
 *   0xE0..0xE3  : CD  topo_idx — pending_topology.cd [idx].ide 로 위치  *
 * 그 외 값은 hex 로 폴백 (legacy 잘못된 ide-pos cookie 도 식별 가능).   */
/* A drive position, short (the boot priority list): IDE by name, USB / VirtIO by number. */
static const char *boot_pos_name(ide_position_t p, const char *const ide_names[4])
{
    static char b[16];
    if (p <= IDE_SECONDARY_SLAVE) return ide_names[p];
    str_copy(b, sizeof b, TOPO_POS_IS_USB(p) ? "USB " : TOPO_POS_IS_VSCSI(p) ? "SCSI " : "VirtIO ");
    char d[2] = { (char)(TOPO_POS_IS_USB(p) ? '1' + TOPO_POS_USB_INDEX(p) : TOPO_POS_IS_VIRTIO(p) ? '1' + TOPO_POS_VIRTIO_INDEX(p)
                         : TOPO_POS_IS_VSCSI(p) ? '0' + TOPO_POS_VSCSI_INDEX(p) : '?'), 0 };
    str_append(b, sizeof b, d);
    return b;
}
/* §stor-ctl — a Storage Configuration ▶ row's controller: its first topology position, whether the machine has it, and
 * how many drives wait at its positions the machine does not have (§stor-hidden — they are kept, unseen). */
static int stor_first_pos(UINT16 dyn)
{
    return dyn == DV_STOR_IDE ? IDE_PRIMARY_MASTER : dyn == DV_STOR_VBLK ? TOPO_POS_VIRTIO_BLK1 : TOPO_POS_VSCSI1;
}
static BOOLEAN stor_ctl_on(UINT16 dyn)
{
    return dyn == DV_STOR_IDE   ? pending_setup_cfg.ide_channels != SETUP_IDE_OFF
         : dyn == DV_STOR_VBLK  ? setup_virtio_blk_count(&pending_setup_cfg) > 0
         : dyn == DV_STOR_VSCSI ? setup_virtio_scsi_count(&pending_setup_cfg) > 0 : TRUE;
}
static UINT32 stor_unseen(UINT16 dyn)
{
    if (dyn == DV_STOR_FDD) return 0;
    UINT32 n = 0;
    int first = stor_first_pos(dyn);
    for (int p = first; p < first + 4; p++)
        if (!setup_storage_pos_live(&pending_setup_cfg, p) && pending_slot_at((ide_position_t)p, NULL) != SLOT_KIND_NONE) n++;
    return n;
}

/* §stor-ctl — what is behind a Storage Configuration ▶ row: «1 HDD, 1 CD-ROM» over the positions the machine has.
 * The value column holds VALUE_W_SUMMARY cells («3 HDD, 1 CD/DVD Writer» ran over the divider, 12-30): a line that does not fit
 * names the optical drives together («3 HDD, 1 CD/DVD») and drops the word «unseen» — brief = 0 · 1 · 2. */
#define VALUE_W_SUMMARY (BODY_DIV_COL - LEFT_VALUE_COL - 1)
static void format_storage_summary_brief(UINT16 dyn, char *out, UINT32 out_sz, int brief)
{
    UINT32 hdd = 0, cd[CD_TYPE_WRITER + 1] = { 0 };
    if (dyn == DV_STOR_FDD) {
        for (int f = 0; f < 2; f++) if (pending_topology.fdd[f].type != FDD_TYPE_NONE) hdd++;
        str_copy(out, out_sz, hdd == 0 ? "(none)" : hdd == 1 ? "1 drive" : "2 drives");
        return;
    }
    int first = stor_first_pos(dyn);
    for (int p = first; p < first + 4; p++) {
        if (!setup_storage_pos_live(&pending_setup_cfg, p)) continue;
        UINTN si = 0;
        slot_kind_t k = pending_slot_at((ide_position_t)p, &si);
        if (k == SLOT_KIND_HDD) hdd++; else if (k == SLOT_KIND_CD) cd[pending_topology.cd[si].type]++;
    }
    out[0] = 0;
    char d[2] = { 0, 0 };
    UINT32 unseen = stor_unseen(dyn);
    if (!stor_ctl_on(dyn)) str_copy(out, out_sz, "Off");      /* shown only for the drives waiting there */
    else {
        if (hdd) { d[0] = (char)('0' + hdd); str_append(out, out_sz, d); str_append(out, out_sz, " HDD"); }
        if (brief >= 1) {
            UINT32 all = 0;
            for (int ct = CD_TYPE_CD; ct <= CD_TYPE_WRITER; ct++) all += cd[ct];
            if (all) {
                if (out[0]) str_append(out, out_sz, ", ");
                d[0] = (char)('0' + all);
                str_append(out, out_sz, d); str_append(out, out_sz, " CD/DVD");
            }
        } else for (int ct = CD_TYPE_CD; ct <= CD_TYPE_WRITER; ct++) {
            if (!cd[ct]) continue;
            if (out[0]) str_append(out, out_sz, ", ");
            d[0] = (char)('0' + cd[ct]);
            str_append(out, out_sz, d); str_append(out, out_sz, " "); str_append(out, out_sz, cd_type_label((cd_type_t)ct));
        }
        if (!out[0]) str_copy(out, out_sz, "(none)");
    }
    if (unseen) {                         /* §stor-hidden (user 12-02) — drives at positions the controllers leave out */
        d[0] = (char)('0' + unseen);
        str_append(out, out_sz, brief >= 2 ? " +" : " + ");
        str_append(out, out_sz, d);
        if (brief < 2) str_append(out, out_sz, " unseen");
    }
}
static void format_storage_summary(UINT16 dyn, char *out, UINT32 out_sz)
{
    for (int brief = 0; brief <= 2; brief++) {
        format_storage_summary_brief(dyn, out, out_sz, brief);
        UINT32 n = 0; while (out[n]) n++;                /* ASCII only */
        if (n <= VALUE_W_SUMMARY) return;
    }
}

static void format_boot_priority_byte(UINT8 b, char *out, UINT32 out_sz)
{
    if (b == 0xFF) { str_copy(out, out_sz, "(disabled)"); return; }

    if (b < 0x80) {
        /* Floppy — INT 13h drive number. */
        out[0] = 0;
        str_append(out, out_sz, "Floppy ");
        out[7] = (char)('A' + (b & 0x7F));
        out[8] = ':'; out[9] = 0;
        return;
    }

    static const char *pos_name[] = {
        "Pri Master", "Pri Slave", "Sec Master", "Sec Slave"
    };

    if (b >= 0xE0 && b <= 0xE3) {
        UINT8 idx = (UINT8)(b - 0xE0);
        if (!pending_topology.cd[idx].present) {
            str_copy(out, out_sz, "0x"); str_append_hex2(out, out_sz, b);
            return;
        }
        out[0] = 0;
        str_append(out, out_sz, "CD: ");
        str_append(out, out_sz, boot_pos_name(pending_topology.cd[idx].ide, pos_name));
        return;
    }

    if (b >= 0x80 && b <= 0x87) {
        UINT8 idx = (UINT8)(b - 0x80);
        if (!pending_topology.hdd[idx].present) {
            str_copy(out, out_sz, "0x"); str_append_hex2(out, out_sz, b);
            return;
        }
        out[0] = 0;
        str_append(out, out_sz, "HDD: ");
        str_append(out, out_sz, boot_pos_name(pending_topology.hdd[idx].ide, pos_name));
        return;
    }

    str_copy(out, out_sz, "0x"); str_append_hex2(out, out_sz, b);
}

/* ================================================================== */
/* Dynamic value resolution                                            */
/* ================================================================== */

/* PIIX3 PIRQ 라우트 레지스터 (config 0x60..0x63) 한 바이트 → 텍스트.
 * 비트 7 = 1 이면 라우트 disabled, 그 외엔 하위 4 비트가 IRQ 번호.
 * out 버퍼 크기 ≥ 16. */
/* ================================================================== */
/* PCI Device Inventory — read out of the live table                   */
/* ================================================================== */

/* Chip name for a (vendor, device) pair.  NULL = we do not know it, and the
 * caller prints the raw ID rather than inventing a label: a wrong name is
 * worse than a number the reader can look up. */
static const char *pci_chip_name(UINT16 vid, UINT16 did)
{
    if (vid == 0x8086 && did == 0x1237) return "Intel 440FX Host";
    if (vid == 0x8086 && did == 0x7000) return "PIIX3 ISA Bridge";
    if (vid == 0x8086 && did == 0x7010) return "PIIX3 IDE";
    if (vid == 0x8086 && did == 0x7113) return "PIIX4 ACPI";
    /* ★Names stay short: the label column truncates past ~17 characters after
     * the "BB:DD.F  " prefix, and a silently clipped name ("Cirrus GD5446 SVG")
     * reads as a different part. */
    if (vid == 0x1013 && did == 0x00B8) return "Cirrus GD5446";
    if (vid == 0x5333 && did == 0x8811) return "S3 Trio64";
    if (vid == 0x5333 && did == 0x8A01) return "S3 ViRGE/DX";
    if (vid == 0x1234 && did == 0x1111) return "Standard VGA (VBE 3.0)";
    if (vid == 0x10EC && did == 0x8029) return "NE2000 (RTL8029)";
    return NULL;
}

/* The Nth inventory entry, or NULL when the row is past the end of the table
 * or the device has been hidden (vendor 0xFFFF -- how ne2k_apply_setup_cfg
 * takes the NIC away from the guest).  A row the guest cannot see must not
 * appear here either. */
static const pci_device_t *pci_inv_entry(UINTN idx)
{
    const pci_device_t *d = pci_device_at(idx);
    if (!d) return NULL;
    if (d->config[0] == 0xFF && d->config[1] == 0xFF) return NULL;
    return d;
}

/* Left column: "BB:DD.F  <chip>". */
static void format_pci_inv_label(UINTN idx, char *out, UINT32 out_sz)
{
    const pci_device_t *d = pci_inv_entry(idx);
    if (out_sz) out[0] = 0;
    if (!d) return;

    UINT16 vid = (UINT16)(d->config[0] | (d->config[1] << 8));
    UINT16 did = (UINT16)(d->config[2] | (d->config[3] << 8));

    str_copy(out, out_sz, "");
    str_append_hex2(out, out_sz, pci_dev_bus(d));   /* §pci-bridge — the bus the guest assigned */
    str_append(out, out_sz, ":");
    str_append_hex2(out, out_sz, d->dev);
    str_append(out, out_sz, ".");
    str_append_u32(out, out_sz, d->func);
    str_append(out, out_sz, "  ");

    const char *name = pci_chip_name(vid, did);
    if (name) {
        str_append(out, out_sz, name);
    } else {
        str_append_hex2(out, out_sz, (UINT8)(vid >> 8));
        str_append_hex2(out, out_sz, (UINT8)vid);
        str_append(out, out_sz, ":");
        str_append_hex2(out, out_sz, (UINT8)(did >> 8));
        str_append_hex2(out, out_sz, (UINT8)did);
    }
}

/* Right column: the interrupt the machine actually gives this device.
 *   no INTx pin      -> "(none)"      (the SVGA, the host bridge)
 *   pin, line unset  -> "unassigned"  (POST has not run yet)
 *   pin + line       -> "IRQ NN"      (config 0x3C, what the guest is told)
 * ★Deliberately the LINE and not our own routing math: the number the guest
 * programs its driver with is the one worth showing, and when the two
 * disagree that is a defect the user should be able to see. */
static void format_pci_inv_irq(UINTN idx, char *out, UINT32 out_sz)
{
    const pci_device_t *d = pci_inv_entry(idx);
    if (out_sz) out[0] = 0;
    if (!d) return;

    if (d->config[PCI_INTERRUPT_PIN] == PCI_PIN_NONE) {
        str_copy(out, out_sz, "(none)");
        return;
    }
    UINT8 line = d->config[PCI_INTERRUPT_LINE];
    if (line == 0 || line > 15) {
        str_copy(out, out_sz, "unassigned");
        return;
    }
    str_copy(out, out_sz, "IRQ ");
    str_append_u32(out, out_sz, line);
}

static void format_pirq(UINT8 pirq_index, char *out, UINT32 out_sz)
{
    pci_device_t *piix3 = pci_find_device(0, 1, 0);
    if (!piix3 || pirq_index > 3) {
        const char *na = "n/a";
        UINT32 i = 0;
        while (na[i] && i + 1 < out_sz) { out[i] = na[i]; i++; }
        out[i] = 0;
        return;
    }
    UINT8 raw = piix3->config[0x60 + pirq_index];
    if (raw & 0x80) {
        const char *d = "Disabled";
        UINT32 i = 0;
        while (d[i] && i + 1 < out_sz) { out[i] = d[i]; i++; }
        out[i] = 0;
        return;
    }
    UINT8 irq = raw & 0x0F;
    /* "IRQ NN" — irq <= 15. */
    UINT32 i = 0;
    const char *p = "IRQ ";
    while (p[i] && i + 1 < out_sz) { out[i] = p[i]; i++; }
    if (irq >= 10 && i + 1 < out_sz) {
        out[i++] = '0' + (irq / 10);
        if (i + 1 < out_sz) out[i++] = '0' + (irq % 10);
    } else if (i + 1 < out_sz) {
        out[i++] = '0' + irq;
    }
    out[i] = 0;
}

/* A CD / floppy medium the saved settings name but the boot cannot open — its volume is
 * not on this computer, or (machine folder · disk pool, cheap to look at) the file is
 * gone.  The boot leaves that drive empty (disk.c «unresolved»), so the row says
 * «(missing)» like a hard disk's Source (format_hdd_source).  A file on another volume
 * is checked by its volume only, as there (opening it on every draw would mount it). */
static BOOLEAN media_ref_missing(const char *image)
{
    char ref[TOPO_PATH_MAX];
    const char *vpath = NULL;
    UINTN vi = 0;
    if (!strncmp(image, "meta:", 5) || !strncmp(image, "pool:", 5)) {   /* folders: the file itself */
        char p[TOPO_PATH_MAX + 512];
        return !EFI_ERROR(fs_ref_host_path(image, p, sizeof p)) && access(p, F_OK) != 0;
    }
    str_copy(ref, sizeof ref, image);
    return EFI_ERROR(fs_volume_resolve_ref(ref, &vi, &vpath));
}

/* The basename of a medium's ref text, «(missing)» after it when the boot cannot open it. */
static void media_ref_label(const char *image, char *out, UINT32 out_sz)
{
    const char *base = image;
    for (const char *p = image; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    str_copy(out, out_sz, base);
    if (media_ref_missing(image)) str_append(out, out_sz, " (missing)");
}

/* The CD drive at `pos` in the settings, or -1. */
static INT32 cd_slot_index(ide_position_t pos)
{
    UINTN i = 0;
    return pending_slot_at(pos, &i) == SLOT_KIND_CD ? (INT32)i : -1;
}

/* A CD drive's Media: an image by its name · (none) · (auto), with what is in the drive by itself now in front — the
 * disc of this computer's drive, a USB stick with a CD on it (disk_cd_auto_name). */
static void format_cd_media(ide_position_t pos, char *out, UINT32 out_sz)
{
    if (out_sz > 0) out[0] = 0;
    const INT32 i = cd_slot_index(pos);
    if (i < 0) return;
    const cd_slot_t *c = &pending_topology.cd[i];
    if (c->image[0]) { media_ref_label(c->image, out, out_sz); return; }
    if (c->none)     { str_copy(out, out_sz, "(none)"); return; }
    char now[64];
    if (disk_cd_live_at((UINT8)i, (UINT8)pos) && disk_cd_auto_name((UINT8)i, now, sizeof now)) {
        str_copy(out, out_sz, now);
        str_append(out, out_sz, " ");
    }
    str_append(out, out_sz, "(auto)");
}

/* Media ▶ (auto) or (none): the image that is in comes out; (none) turns out the real drive's disc too.  With (auto) that
 * disc goes in by itself once the guest runs again (disk.c optical_poll). */
static void cd_media_set(INT32 i, BOOLEAN none)
{
    cd_slot_t *c = &pending_topology.cd[i];
    const BOOLEAN out = c->image[0] || (none && !c->none);
    c->image[0] = c->last[0] = 0;
    c->none = none;
    pending_touched();                          /* first: from here nothing goes in by itself */
    if (out && disk_cd_live_at((UINT8)i, (UINT8)c->ide)) disk_media_eject_cd_live((UINT8)i);
}

/* FDD slot 의 Media: 행 채움:
 *   pending FDD 슬롯 image 가 set → image basename
 *   image 비어 있음 → disk_describe_pending_fdd_media (live emu_disk 기반,
 *     auto-mount USB 또는 "(no media)" 으로 마무리) */
static void format_fdd_media(UINT8 slot, char *out, UINT32 out_sz)
{
    if (out_sz > 0) out[0] = 0;
    if (slot >= TOPO_MAX_FDD) {
        str_copy(out, out_sz, "(no media)");
        return;
    }
    const fdd_slot_t *f = &pending_topology.fdd[slot];
    if (f->image[0]) {
        /* ref text 마지막 '/' 또는 '\\' 이후 = 파일명 (확장자 포함) · 부팅이 못 여는 것이면 «(missing)». */
        media_ref_label(f->image, out, out_sz);
        return;
    }
    disk_describe_pending_fdd_media(slot, f->type, out, out_sz);
}

/* dyn 종류에 따라 out 버퍼에 텍스트 채움.  dyn=DV_NONE 이면 호출 안 함. */
/* Left-column resolver.  Only the inventory uses it today; anything else keeps
 * its literal label. */
static void resolve_dynamic_label(UINT16 dyn, char *out, UINT32 out_sz)
{
    if (out_sz > 0) out[0] = 0;
    switch (dyn) {
    case DV_PCI_INV_0: case DV_PCI_INV_1: case DV_PCI_INV_2: case DV_PCI_INV_3:
    case DV_PCI_INV_4: case DV_PCI_INV_5: case DV_PCI_INV_6: case DV_PCI_INV_7:
        format_pci_inv_label((UINTN)(dyn - DV_PCI_INV_0), out, out_sz);
        break;
    default:
        break;
    }
}

/* A hotkey value cell: the chord, (none), or §4.2's (auto) — just "(auto)": what it
 * gives here is in the right panel (auto_now_text · 11-22 user: the cell is too narrow
 * for "(auto (Ctrl+Alt+Pause))"). */
static void hk_value_text(hotkey_action_t a, const hotkey_binding_t *b, char *out, UINT32 out_sz)
{
    (void)a;
    if (!hotkey_is_auto(b)) { hotkey_format_display(b, out, out_sz); return; }
    str_copy(out, out_sz, "(auto)");
}

/* §box-baremetal — Setup in the box runner (OSA_REMOTE: the machine runs in a window on a desktop OS).  The machine
 * folder is the bare-metal boot's too, so its bare-metal-only settings stay editable here — the box runner just does
 * not use them (2026-11-26 user), and says so after the value. */
static BOOLEAN boxed(void) { const char *r = getenv("OSA_REMOTE"); return r && atoi(r) > 0; }
static void resolve_dynamic_value_raw(UINT16 dyn, char *out, UINT32 out_sz);
static void resolve_dynamic_value(UINT16 dyn, char *out, UINT32 out_sz)
{
    resolve_dynamic_value_raw(dyn, out, out_sz);
}

/* 값 칸 (VALUE_W_ONEOF = 17 칸) 에만 쓰는 짧은 이름 (사용자 12-08) — 드롭다운 목록은 긴 이름 그대로 (팝업은 이름에 맞춰
 * 56 칸까지 넓어진다).  장치 · 보드 · CPU 는 devspec 의 short 가 이미 그 몫이라 여기 없다. */
static void value_column_short(UINT16 dyn, char *v, UINT32 sz)
{
    static const struct { const char *full, *col; } tab[] = {
        { "Hybrid (Host CPU + JIT)", "Hybrid (HV + JIT)" },   /* Engine (이름은 사용자 11-22 — 목록엔 그대로) */
        { "720x400 (VGA text)",      "720x400 (text)" },      /* POST Resolution */
        { "MKV (H.264 + FLAC)",      "MKV (H.264+FLAC)" },    /* Video Capture File Format */
        { "(auto (Host Pointer))",   "(auto (Host))" },       /* Mouse Speed */
    };
    for (UINTN k = 0; k < sizeof tab / sizeof tab[0]; k++)
        if (str_eq(v, tab[k].full)) { str_copy(v, sz, tab[k].col); return; }
    /* 호스트 오디오 장치 — 운영체제가 주는 이름이라 표가 없다: 넘치면 끝의 «(…)» 를 뗀다
     * («스피커(High Definition Audio Device)» → «스피커» · «(auto (…))» 면 그 안쪽).  «(not here)» 는 남긴다. */
    /* 넘치는 동안 되풀이 — «Digital Audio (HDMI)(2- High Definition Audio Device)» 는 두 번 떼야 «Digital Audio» */
    while ((dyn == DV_AUDIO_OUT || dyn == DV_AUDIO_IN) && ui_strwidth_cells(v) > VALUE_W_ONEOF) {
        UINTN n = strlen(v);
        if (n >= 11 && !strcmp(v + n - 11, " (not here)")) return;
        BOOLEAN wrap = !strncmp(v, "(auto (", 7) && n > 9 && !strcmp(v + n - 2, "))");
        char *b = wrap ? v + 7 : v, *e = wrap ? v + n - 2 : v + n;   /* [b, e) = 장치 이름 */
        if (e - b < 2 || e[-1] != ')') return;
        char *o = NULL;                                       /* the «(» that closes at e[-1] — by depth: «스피커(Realtek(R) Audio)» */
        int depth = 0;
        for (char *q = e - 1; q > b; q--) {
            if (*q == ')') depth++;
            else if (*q == '(' && --depth == 0) { o = q; break; }
        }
        if (!o) return;
        while (o > b && o[-1] == ' ') o--;
        if (o == b) return;                                   /* 이름 전체가 괄호 — 뗄 것이 없다 */
        if (wrap) { memmove(o, "))", 3); }
        else *o = 0;
    }
}

/* A row whose value this run cannot use: kept and editable (the machine folder is the bare-metal boot's too) — said
 * at the top of the right panel (2026-12-08 user: not after the value, where it was cut and looked bad).
 * A6 (12-06 · DESIGN-WINDOWS-PORT 14): what the Windows box runner lacks although Linux has it (IVSHMEM doorbell).
 * §box-baremetal (11-26): what no box runner uses — a window on a desktop, not the computer. */
static const char *host_limit_note(UINT16 dyn)
{
#ifdef _WIN32
    switch (dyn) {
    case DV_IVSH_SERVER: case DV_IVSH_VECTORS:
        return "Linux only.";
    case DV_IVSH_MODE:
        if (pending_setup_cfg.ivshmem_mode != SETUP_IVSHMEM_PLAIN) return "Linux only.";
        break;
    default: break;
    }
#endif
    if (!boxed()) return NULL;
    switch (dyn) {
    case DV_MON_HOST1: case DV_MON_HOST2:                 /* a window, not a monitor of its own */
    case DV_USB_AUTO_MOUNT: case DV_USB_AUTO_FLOPPY: case DV_USB_AUTO_CD:   /* no disk of this computer is listed */
    case DV_USB_KBD_PS2: case DV_USB_MOUSE_PS2: case DV_USB_PRINTER:
    case DV_PS2_KBD: case DV_PS2_MOUSE:                   /* the window's keys and mouse (SDL), not evdev devices */
    case DV_PCSPK_PREFER:
        return "Bare metal only.";
    case DV_PCSPK_BACKEND:                                /* Host PIT → the mixer (guest/sound/pcspk.c) */
        return pending_setup_cfg.pcspk_backend == 0 ? "Bare metal only." : NULL;
    default: break;
    }
    if (DV_IS_OPT(dyn)) {                                 /* NIC Bridge → NAT here */
        UINTN si = g_optdv[dyn - DV_OPT_FIRST].si, p = g_optdv[dyn - DV_OPT_FIRST].p;
        const dev_slot_t *sl = &pending_setup_cfg.devs.slot[si];
        if (devspec_devs[sl->dev].opts[p] == DEVOPT_NIC_BACKEND && !strncmp(opt_text_slot(si, p), "bridge", 6))
            return "Bare metal only (NAT here).";
    }
    return NULL;
}

static void jack_value(const char *t, char *out, UINT32 out_sz)
{
    static host_audio_dev_t ad[16];
    int na = host_audio_devices(1, ad, 16);
    if (!t[0] || str_eq(t, "none")) { str_copy(out, out_sz, "(none)"); return; }
    if (str_eq(t, "auto")) {          /* follows Host Audio ▶ Microphone */
        const char *m = pending_setup_cfg.audio_in;
        if (!m[0]) { auto_audio_label(TRUE, ad, na, out, out_sz); return; }
        if (str_eq(m, "none")) { str_copy(out, out_sz, "(auto ((none)))"); return; }
        const char *lab = m;
        for (int q = 0; q < na; q++) if (str_eq(ad[q].id, m)) lab = ad[q].label;
        const char *c;
        while ((c = strstr(lab, ": ")) != NULL) lab = c + 2;
        str_copy(out, out_sz, "(auto (");
        str_append(out, out_sz, lab);
        str_append(out, out_sz, "))");
        return;
    }
    for (int q = 0; q < na; q++)
        if (str_eq(ad[q].id, t)) {    /* the device part of "<card>: <device>" — the column is narrow */
            const char *lab = ad[q].label, *c;
            while ((c = strstr(lab, ": ")) != NULL) lab = c + 2;
            str_copy(out, out_sz, lab);
            return;
        }
    str_copy(out, out_sz, t);
    str_append(out, out_sz, " (not here)");
}

static void jack_popup(const char *t, BOOLEAN mic, const char *title)
{
    /* [(auto)] (none) + this computer's inputs; cookie = list index, 0xFF (auto),
     * 0xFD (none), 0xFE keep a stored one that is not here — as Output Device. */
    static host_audio_dev_t ad[16];
    int na = host_audio_devices(1, ad, 16);
    UINT32 n = 0;
    str_copy(setup.popup_title, POPUP_LABEL_MAX, title);
    setup.popup_selected = 0;
    if (mic) {
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(auto)");
        setup.popup_opts[n++].cookie = 0xFF;
    }
    if (!t[0] || str_eq(t, "none")) setup.popup_selected = n;
    str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(none)");
    setup.popup_opts[n++].cookie = 0xFD;
    BOOLEAN found = !t[0] || str_eq(t, "none") || str_eq(t, "auto");
    for (int q = 0; q < na && n < POPUP_MAX_OPTS; q++) {
        if (str_eq(ad[q].id, t)) { setup.popup_selected = n; found = TRUE; }
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, ad[q].label);
        setup.popup_opts[n++].cookie = (UINT8)q;
    }
    if (!found && n < POPUP_MAX_OPTS) {
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, t);
        str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " (not here)");
        setup.popup_selected = n;
        setup.popup_opts[n++].cookie = 0xFE;
    }
    setup.popup_count = n;
    setup.popup_active = TRUE;
}

static void jack_apply(char *t, UINTN cap, UINT8 cookie)
{
    if (cookie == 0xFE) return;
    if (cookie == 0xFF)      str_copy(t, cap, "auto");
    else if (cookie == 0xFD) str_copy(t, cap, "none");
    else {
        static host_audio_dev_t ad[16];
        int na = host_audio_devices(1, ad, 16);
        if (cookie < na) str_copy(t, cap, ad[cookie].id);
    }
    pending_touched();
}

/* §mouse-host — Mouse Speed values (setup_cfg.h) in the order the popup lists them */
static const UINT8 k_mouse_speed_order[5] = { 0, 2, 4, 1, 3 };
static const char *mouse_speed_name(UINT8 v)
{
    static const char *const nm[] = { "(auto (Host Pointer))", "1/4 DPI", "Same DPI", "Period", "1/2 DPI" };
    return nm[v < 5 ? v : 0];
}
/* The row is drawn every frame; the ports are looked up at most once a second. */
static void com_host_value(const char *id, char *out, UINTN cap)
{
    static char last[HCOM_ID_LEN], lab[HCOM_LABEL_LEN];
    static UINT64 t0;
    UINT64 t = host_uptime_ms();
    if (strcmp(last, id) || t - t0 > 1000) {
        str_copy(last, sizeof last, id);
        com_pass_label(id, lab, sizeof lab);
        char *sfx = strstr(lab, " (tty");       /* the value column is narrow: the name only */
        if (sfx) *sfx = 0;
        t0 = t;
    }
    str_copy(out, cap, lab);
}
static void resolve_dynamic_value_raw(UINT16 dyn, char *out, UINT32 out_sz)
{
    if (dyn == DV_MACRO_ENABLE) {
        str_copy(out, out_sz, (macro_engine_up() ? macro_enabled() : pending_setup_cfg.macro_enabled) ? "Enabled" : "Disabled");
        return;
    }
    if (dyn >= DV_VCAP_FIRST && dyn <= DV_VCAP_LAST) {             /* §vidcap */
        str_copy(out, out_sz, vcap_value_label(dyn));
        return;
    }
    if (dyn >= DV_HOTKEY_FIRST && dyn <= DV_HOTKEY_LAST) {
        hk_value_text((hotkey_action_t)(dyn - DV_HOTKEY_FIRST), &pending_setup_cfg.hotkeys[dyn - DV_HOTKEY_FIRST], out, out_sz);
        return;
    }
    if (DV_IS_SLOT(dyn)) {
        UINTN si = (UINTN)(dyn - DV_SLOT_FIRST);
        out[0] = 0;
        if (si >= pend_machine()->nslots) return;
        if (slot_port_off(si)) { str_copy(out, out_sz, "(port off)"); return; }
        str_copy(out, out_sz, devspec_devs[pending_setup_cfg.devs.slot[si].dev].short_label);
        return;
    }
    if (DV_IS_OPT(dyn)) {
        UINTN si = g_optdv[dyn - DV_OPT_FIRST].si, p = g_optdv[dyn - DV_OPT_FIRST].p;
        const dev_slot_t *sl = &pending_setup_cfg.devs.slot[si];
        const devspec_opt_t *o = &devspec_opts[devspec_devs[sl->dev].opts[p]];
        if (o->choices) { str_copy(out, out_sz, o->choices[sl->ch[p]].label); return; }
        UINT8 oid = devspec_devs[sl->dev].opts[p];
        if (opt_is_prt_host(oid)) {
            const char *t = opt_text_slot(si, p);
            if (prt_output_pdf_slot(&pending_setup_cfg.devs.slot[si])) { str_copy(out, out_sz, "/PRINTOUT/"); return; }
            if (!t[0]) { str_copy(out, out_sz, "(none)"); return; }
            char lab[PRT_HOST_LABEL_LEN];
            prt_host_label(t, lab, sizeof lab);
            /* The column holds VALUE_W_ONEOF cells: the name only — where it is
             * («(CUPS)» / «(network)») is in the list and the help — and a long
             * name cut with «...». */
            char *sfx = strstr(lab, " (CUPS)");
            if (!sfx) sfx = strstr(lab, " (network)");
            if (sfx) *sfx = 0;
            if (strlen(lab) > VALUE_W_ONEOF) strcpy(lab + VALUE_W_ONEOF - 3, "...");
            str_copy(out, out_sz, lab);
            return;
        }
        if (opt_is_com_host(oid)) {
            const char *t = opt_text_slot(si, p);
            if (!t[0]) { str_copy(out, out_sz, "(none)"); return; }
            if (str_eq(t, COM_PASS_AUTO)) { str_copy(out, out_sz, "(auto)"); return; }
            char lab[HCOM_LABEL_LEN];
            com_host_value(t, lab, sizeof lab);
            if (strlen(lab) > VALUE_W_ONEOF) strcpy(lab + VALUE_W_ONEOF - 3, "...");
            str_copy(out, out_sz, lab);
            return;
        }
        if (opt_is_jack(oid)) { jack_value(opt_text_slot(si, p), out, out_sz); return; }
        if (opt_is_nic_text(oid)) {
            const char *t = opt_text_slot(si, p);
            if (oid == DEVOPT_NIC_BACKEND) {
                if (!strncmp(t, "bridge:", 7) && t[7]) { str_copy(out, out_sz, "Bridge: "); str_append(out, out_sz, t + 7); }
                else str_copy(out, out_sz, !strcmp(t, "bridge") ? "Bridge (auto)" : "NAT");
            } else if (oid == DEVOPT_NIC_IPX) {
                const char *bk = devcfg_nic_backend(&pending_setup_cfg.devs);
                if (!strncmp(bk, "bridge", 6))      str_copy(out, out_sz, "(off - Bridge)");
                else if (!t[0] || !strcmp(t, "off")) str_copy(out, out_sz, "Off");
                else if (!strncmp(t, "server", 6))   { str_copy(out, out_sz, "Server"); if (t[6] == ':') { str_append(out, out_sz, " "); str_append(out, out_sz, t + 7); } }
                else                                 { str_copy(out, out_sz, "-> "); str_append(out, out_sz, t); }
            } else {
                str_copy(out, out_sz, (!t[0] || !strcmp(t, "auto")) ? "(auto)" : t);
            }
            return;
        }
        UINTN k = 0;                                  /* k-th free-text option */
        for (UINTN q = 0; q < p; q++) if (!devspec_opts[devspec_devs[sl->dev].opts[q]].choices) k++;
        str_copy(out, out_sz, sl->text[k]);
        return;
    }

    if (out_sz > 0) out[0] = 0;
    switch (dyn) {
    case DV_PIRQ_A: format_pirq(0, out, out_sz); break;
    case DV_PIRQ_B: format_pirq(1, out, out_sz); break;
    case DV_PIRQ_C: format_pirq(2, out, out_sz); break;
    case DV_PIRQ_D: format_pirq(3, out, out_sz); break;

    case DV_PCI_INV_0: case DV_PCI_INV_1: case DV_PCI_INV_2: case DV_PCI_INV_3:
    case DV_PCI_INV_4: case DV_PCI_INV_5: case DV_PCI_INV_6: case DV_PCI_INV_7:
        format_pci_inv_irq((UINTN)(dyn - DV_PCI_INV_0), out, out_sz);
        break;

    /* The address the guest actually has, not the fallback literal: ne2k_init
     * takes it from the host NIC whenever one is reachable. */
    case DV_NIC_INFO_MAC: {
        UINT8 mac[6];
        ne2k_get_mac(mac);
        out[0] = 0;
        for (int i = 0; i < 6; i++) {
            if (i) str_append(out, out_sz, ":");
            str_append_hex2(out, out_sz, mac[i]);
        }
        break;
    }

    /* IDE slots — pending_topology 기반 */
    case DV_IDE_PM: format_ide_slot(IDE_PRIMARY_MASTER, out, out_sz); break;
    case DV_HDD_SRC_PM: case DV_HDD_SRC_PS: case DV_HDD_SRC_SM: case DV_HDD_SRC_SS:
    case DV_HDD_SRC_U1: case DV_HDD_SRC_U2: case DV_HDD_SRC_U3: case DV_HDD_SRC_U4:
    case DV_HDD_SRC_U5: case DV_HDD_SRC_U6: case DV_HDD_SRC_U7: case DV_HDD_SRC_U8:
    case DV_HDD_SRC_V1: case DV_HDD_SRC_V2: case DV_HDD_SRC_V3: case DV_HDD_SRC_V4:
        if (usb_src_port(dyn) >= 0) { format_usb_source((UINT32)usb_src_port(dyn), out, out_sz); break; }
        format_hdd_source(dv_ide_pos(dyn), out, out_sz); break;
    case DV_VIRTIO_BLK1: case DV_VIRTIO_BLK2: case DV_VIRTIO_BLK3: case DV_VIRTIO_BLK4:
    case DV_VSCSI_T1: case DV_VSCSI_T2: case DV_VSCSI_T3: case DV_VSCSI_T4:
        format_ide_slot(dv_ide_pos(dyn), out, out_sz); break;
    case DV_HDD_SRC_S1: case DV_HDD_SRC_S2: case DV_HDD_SRC_S3: case DV_HDD_SRC_S4:
        format_hdd_source(dv_ide_pos(dyn), out, out_sz); break;
    case DV_STC_IDE:
        str_copy(out, out_sz, pending_setup_cfg.ide_channels == SETUP_IDE_BOTH ? "Both Channels"
                            : pending_setup_cfg.ide_channels == SETUP_IDE_PRIMARY ? "Primary Only" : "Disabled");
        break;
    case DV_STC_VBLK: case DV_STC_VSCSI: {
        UINT8 k = dyn == DV_STC_VBLK ? pending_setup_cfg.virtio_blk_n : pending_setup_cfg.virtio_scsi_n;
        if (!k) { str_copy(out, out_sz, "Disabled"); break; }
        char d[2] = { (char)('0' + k), 0 };
        str_copy(out, out_sz, d);
        str_append(out, out_sz, dyn == DV_STC_VBLK ? (k == 1 ? " Disk" : " Disks") : (k == 1 ? " Target" : " Targets"));
        break;
    }
    case DV_STOR_IDE: case DV_STOR_VBLK: case DV_STOR_VSCSI: case DV_STOR_FDD:
        format_storage_summary(dyn, out, out_sz);
        break;
    case DV_VIRTIO: case DV_IVSHMEM: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        BOOLEAN on = dyn == DV_VIRTIO ? pending_setup_cfg.virtio : pending_setup_cfg.ivshmem;
        str_copy(out, out_sz, md && md->bus != MACHINE_BUS_PCI ? "None (no PCI)" : on ? "Enabled" : "Disabled");
        break;
    }
    case DV_IVSH_MODE:
        str_copy(out, out_sz, pending_setup_cfg.ivshmem_mode == SETUP_IVSHMEM_DOORBELL ? "Doorbell" : "Plain");
        break;
    case DV_IVSH_SIZE: case DV_IVSH_VECTORS: {
        UINT32 v = dyn == DV_IVSH_SIZE ? pending_setup_cfg.ivshmem_mb : pending_setup_cfg.ivshmem_vectors;
        char d[12]; int k = 0; char t[12];
        do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        int j = 0; while (k) d[j++] = t[--k]; d[j] = 0;
        str_copy(out, out_sz, d);
        if (dyn == DV_IVSH_SIZE) str_append(out, out_sz, " MB");
        break;
    }
    case DV_IVSH_NAME:   str_copy(out, out_sz, pending_setup_cfg.ivshmem_name);   break;
    case DV_IVSH_SERVER: {                /* a path: its end (the socket's name) is what tells them apart */
        const char *v = pending_setup_cfg.ivshmem_server;
        UINTN n = strlen(v);
        if (n > VALUE_W_ONEOF) { str_copy(out, out_sz, "..."); str_append(out, out_sz, v + n - (VALUE_W_ONEOF - 3)); }
        else str_copy(out, out_sz, v);
        break;
    }
    case DV_USB_PORT1: case DV_USB_PORT2: case DV_USB_PORT3: case DV_USB_PORT4:
    case DV_USB_PORT5: case DV_USB_PORT6: case DV_USB_PORT7: case DV_USB_PORT8:
        format_usb_port((UINT32)TOPO_POS_USB_INDEX(dv_ide_pos(dyn)), out, out_sz);
        break;
    case DV_CD_MEDIA_PM: format_cd_media(IDE_PRIMARY_MASTER, out, out_sz); break;
    case DV_IDE_PS: format_ide_slot(IDE_PRIMARY_SLAVE,    out, out_sz); break;
    case DV_IDE_SM: format_ide_slot(IDE_SECONDARY_MASTER, out, out_sz); break;
    case DV_IDE_SS: format_ide_slot(IDE_SECONDARY_SLAVE,  out, out_sz); break;

    /* CD-ROM media — pending 기준 (live 와 다른 경우 stale HDD 노출 방지). */
    case DV_CD_MEDIA_PS: format_cd_media(IDE_PRIMARY_SLAVE,    out, out_sz); break;
    case DV_CD_MEDIA_SM: format_cd_media(IDE_SECONDARY_MASTER, out, out_sz); break;
    case DV_CD_MEDIA_SS: format_cd_media(IDE_SECONDARY_SLAVE,  out, out_sz); break;
    case DV_CD_MEDIA_V1: case DV_CD_MEDIA_V2: case DV_CD_MEDIA_V3: case DV_CD_MEDIA_V4:
        format_cd_media(dv_ide_pos(dyn), out, out_sz); break;

    case DV_FDD_A_MEDIA: format_fdd_media(0, out, out_sz); break;
    case DV_VERSION: {                                   /* §self-update */
        char n[48] = "";
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        BOOLEAN blink_on = (ts.tv_nsec / 500000000L) == 0;    /* 1 Hz: half a second on */
        switch (su_state()) {
        case SU_AVAILABLE: case SU_FAILED:
            if (blink_on) snprintf(n, sizeof n, "  [New: %s]", su_version());
            break;
        case SU_RUNNING: snprintf(n, sizeof n, "  [%u/%u MB]", su_progress_mb(), su_size_mb()); break;
        case SU_READY:   snprintf(n, sizeof n, "  [Ready: %s]", su_version()); break;
        default:         snprintf(n, sizeof n, " (experimental)"); break;
        }
        str_append(out, out_sz, OSA_VERSION);
        str_append(out, out_sz, n);
        break;
    }
    case DV_FDD_B_MEDIA: format_fdd_media(1, out, out_sz); break;

    /* FDD form factor — group CMOS types {360K,1.2M} → 5.25" and
     * {720K,1.44M} → 3.5" HD.  Legacy enum values (360K, 720K) round
     * up to the user-visible group; selection writes back the canonical
     * type (1.2M / 1.44M / 2.88M). */
    case DV_FDD_A_TYPE:
    case DV_FDD_B_TYPE: {
        UINTN i = (dyn == DV_FDD_A_TYPE) ? 0 : 1;
        switch (pending_topology.fdd[i].type) {
        case FDD_TYPE_360K:
        case FDD_TYPE_1_2M:  str_copy(out, out_sz, "5.25\"");   break;
        case FDD_TYPE_720K:
        case FDD_TYPE_1_44M: str_copy(out, out_sz, "3.5\" HD"); break;
        case FDD_TYPE_2_88M: str_copy(out, out_sz, "3.5\" ED"); break;
        case FDD_TYPE_NONE:
        default:             str_copy(out, out_sz, "(none)");   break;
        }
        break;
    }

    /* Boot priority */
    case DV_BOOT_1ST: case DV_BOOT_2ND: case DV_BOOT_3RD: {
        UINT32 idx = (UINT32)(dyn - DV_BOOT_1ST);
        UINT8 b = (idx < pending_boot_cfg.priority_count)
                  ? pending_boot_cfg.priority[idx]
                  : (UINT8)0xFF;
        format_boot_priority_byte(b, out, out_sz);
        break;
    }
    case DV_BOOT_TIMEOUT:
        str_append_u32(out, out_sz, pending_setup_cfg.post_dwell_sec);
        str_append(out, out_sz, (pending_setup_cfg.post_dwell_sec == 1)
                                ? " second" : " seconds");
        break;

    /* Live RTC read — Main 탭은 bare (대괄호 없음).  날짜는
     * YYYY/MM/DD, 시간은 HH:MM:SS 24-hour.  시간 표시는 분 단위만
     * 정확하면 충분하지만 초까지 노출하면 화면이 살아있다는 시각
     * 신호가 되어 사용자가 "값 갱신 안 됨" 으로 오인하지 않는다. */
    case DV_SYS_DATE: {
        UINT16 yr; UINT8 mo, dy;
        cmos_get_datetime(&yr, &mo, &dy, NULL, NULL, NULL);
        str_append_u32(out, out_sz, yr);
        str_append(out, out_sz, "/");
        str_append_u2(out, out_sz, mo);
        str_append(out, out_sz, "/");
        str_append_u2(out, out_sz, dy);
        break;
    }
    case DV_SYS_TIME: {
        UINT8 hh, mm, ss;
        cmos_get_datetime(NULL, NULL, NULL, &hh, &mm, &ss);
        str_append_u2(out, out_sz, hh);
        str_append(out, out_sz, ":");
        str_append_u2(out, out_sz, mm);
        str_append(out, out_sz, ":");
        str_append_u2(out, out_sz, ss);
        break;
    }

    case DV_EXT_MEMORY:
        fmt_mb(out, out_sz, pending_setup_cfg.ram_mb);
        break;

    case DV_MACHINE:
        str_copy(out, out_sz, pend_machine()->short_label);
        break;
    case DV_MACH_CLASS:
        str_copy(out, out_sz, devspec_mclasses[devcfg_class_of_machine(pend_machine())].label);
        break;
    case DV_SUPERIO: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        str_copy(out, out_sz, md && md->has_w83877_superio ? "Winbond W83877F" : "(legacy ports)");
        break;
    }
    case DV_SYSROM_FILE: {
        const char *ref = pending_setup_cfg.sysrom_ref;
        if (!ref[0]) { str_copy(out, out_sz, rom_builtin(DV_SYSROM_FILE) ? "(built in)" : "(missing)"); break; }
        const char *b = ref;
        for (const char *q = ref; *q; q++) if ((*q == '/' || *q == ':') && q[1]) b = q + 1;
        str_copy(out, out_sz, b);
        break;
    }
    case DV_POST_STYLE: str_copy(out, out_sz, "Award"); break;
    case DV_POST_RES:   str_copy(out, out_sz, pending_setup_cfg.post_res ? "720x400 (VGA text)" : "640x350 (EGA)"); break;
    case DV_POST_PERIOD: str_copy(out, out_sz, pending_setup_cfg.post_with_period_bios ? "Show" : "Hide"); break;
    case DV_POST_LOGO:
    case DV_POST_MARK: {
        const char *ref = dyn == DV_POST_LOGO ? pending_setup_cfg.post_logo : pending_setup_cfg.post_mark;
        if (!ref[0]) { str_copy(out, out_sz, "(none)"); break; }
        if (dyn == DV_POST_LOGO && str_eq(ref, POST_LOGO_AUTO)) { str_copy(out, out_sz, "(auto)"); break; }
        const char *b = ref;
        for (const char *q = ref; *q; q++) if ((*q == '/' || *q == ':') && q[1]) b = q + 1;
        str_copy(out, out_sz, b);
        break;
    }
    case DV_SUM_BOARD: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        str_copy(out, out_sz, md && md->chipset == MACHINE_CHIPSET_SIS471    ? "SiS 471"
                            : md && md->chipset == MACHINE_CHIPSET_I845_ICH2 ? "i845" : "i440FX");
        str_append(out, out_sz, md && md->system_rom == MACHINE_ROM_PERIOD_AWARD ? " - Award" : " - SeaBIOS");
        break;
    }
    case DV_SUM_CPU: {
        char t[24];
        out[0] = 0;
        resolve_dynamic_value(DV_CPU_MHZ, t, sizeof t);
        str_append(out, out_sz, t);
        str_append(out, out_sz, " - ");
        t[0] = 0;                                   /* fmt_mb appends */
        fmt_mb(t, sizeof t, pending_setup_cfg.ram_mb);
        str_append(out, out_sz, t);
        break;
    }
    case DV_PCI_PNP: case DV_PM_APM: case DV_PM_ACPI: case DV_PM_SUSPEND: case DV_PM_PWRBTN: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        BOOLEAN award = md && md->system_rom == MACHINE_ROM_PERIOD_AWARD;
        BOOLEAN acpi  = md && md->has_piix4_acpi;
        const char *v =
            dyn == DV_PCI_PNP    ? (md && md->bus != MACHINE_BUS_PCI ? "No PCI (ISA + VLB)"
                                    : award ? "(Award Setup)" : "No (SeaBIOS)")
          : dyn == DV_PM_APM     ? (award ? "(Award BIOS)" : "APM 1.2 (SeaBIOS)")
          : dyn == DV_PM_ACPI    ? (acpi ? "S3 / S4 / S5" : "None")
          : dyn == DV_PM_SUSPEND ? (acpi ? "S3 (STR)" : "-")
          :                        (acpi ? "ACPI / 4 s override" : "Power off");
        str_copy(out, out_sz, v);
        break;
    }
    case DV_SUM_ONB:
        str_copy(out, out_sz, pending_setup_cfg.serial_enabled ? "COM1-2" : "no COM");
        str_append(out, out_sz, pending_setup_cfg.parallel_enabled ? " - LPT1" : " - no LPT");
        if (pending_setup_cfg.usb_controller) {
            const machine_def_t *md = machine_def(pending_setup_cfg.machine);
            if (!md || md->bus == MACHINE_BUS_PCI) str_append(out, out_sz, " - USB");
        }
        if (setup_usb_port_live(&pending_setup_cfg, 4)) str_append(out, out_sz, " - USB 2.0 card");
        break;
    case DV_MON_HOST1:
    case DV_MON_HOST2: {
        /* The stored preference, named by the monitor it finds here. */
        UINT8 m = dyn == DV_MON_HOST2 ? 1 : 0;
        const char *spec = pending_setup_cfg.mon[m].host;
        static display_cand_t cand[8];
        int nc = host_display_outputs(cand, 8);
        /* ★Except when GUEST_DISPLAY overrides it — the DRM backend (display_want) takes
         * that env over SETUP.INI for the shown monitor.  Showing the stored (auto) then
         * named a choice that was not the one made (2026-11-18 user). */
        const char *env = getenv("GUEST_DISPLAY");
        if (env && env[0] && nc > 0 && m == MON_IDX(pending_setup_cfg)) {
            char lab[48];
            display_pref_label(env, cand, nc, lab, sizeof lab);
            str_append(lab, sizeof lab, " (env)");
            str_copy(out, out_sz, lab);
            break;
        }
        if (str_eq(spec, "none")) { str_copy(out, out_sz, "(none)"); break; }
        if (!spec[0]) { auto_mon_label(m, cand, nc, "(auto)", out, out_sz); break; }   /* §host-cfg */
        char lab[48];
        display_pref_label(spec, cand, nc, lab, sizeof lab);
        if (spec[0] && display_pref_pick(spec, cand, nc) < 0
            && str_eq(lab, "(auto)") == FALSE && nc > 0)
            str_append(lab, sizeof lab, " (not here)");
        str_copy(out, out_sz, lab);
        break;
    }
    case DV_VIDEO_MONITOR:
        str_copy(out, out_sz, pending_setup_cfg.video_monitor == 1 ? "Monitor-2" : "Monitor-1");
        break;
    case DV_VIDEO2_MONITOR:
        if (!devcfg_video2_present(&pending_setup_cfg.devs)) { str_copy(out, out_sz, "(no card)"); break; }
        str_copy(out, out_sz, CARD_MON_IDX(pending_setup_cfg, 1) ? "Monitor-2" : "Monitor-1");
        break;
    case DV_MON_MODEL:
    case DV_MON2_MODEL: {
        if (dyn == DV_MON2_MODEL && !devcfg_video2_present(&pending_setup_cfg.devs)) { str_copy(out, out_sz, "(no card)"); break; }
        const char *v = GUEST_MON_EDID(pending_setup_cfg, CARD_MON_IDX(pending_setup_cfg, dyn == DV_MON2_MODEL ? 1u : 0u));
        INT32 mi = monitor_model_find(v);
        if (mi >= 0) str_copy(out, out_sz, monitor_model_at((UINT32)mi)->label);
        else if (mi == MONITOR_FIND_HOST) str_copy(out, out_sz, "Host Monitor");
        else {
            const char *b = v;
            for (const char *q = v; *q; q++) if ((*q == '/' || *q == ':') && q[1]) b = q + 1;
            str_copy(out, out_sz, "File: "); str_append(out, out_sz, b);
        }
        break;
    }
    case DV_LOG_SPARE:                                   /* §host-cfg — the computer's */
        str_copy(out, out_sz, host_cfg_get()->log_spare_monitors ? "Yes" : "No");
        break;
    case DV_GPU_POSTFX:
        str_copy(out, out_sz, host_cfg_get()->gpu_postfx ? "Yes" : "No");
        break;
    case DV_ONB_SERIAL:
        str_copy(out, out_sz, pending_setup_cfg.serial_enabled ? "3F8h, 2F8h" : "Disabled");
        break;
    case DV_ONB_PARALLEL:
        str_copy(out, out_sz, pending_setup_cfg.parallel_enabled ? "378h" : "Disabled");
        break;
    case DV_ONB_USB: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        str_copy(out, out_sz, md && md->bus != MACHINE_BUS_PCI ? "None (no PCI)"
                            : pending_setup_cfg.usb_controller ? "Enabled" : "Disabled");
        break;
    }
    case DV_ONB_AUDIO:
        str_copy(out, out_sz, pending_setup_cfg.onboard_audio ? "Creative CT5880" : "Disabled");
        break;
    case DV_OB_MIC:  jack_value(pending_setup_cfg.onboard_mic_in,  out, out_sz); break;
    case DV_OB_LINE: jack_value(pending_setup_cfg.onboard_line_in, out, out_sz); break;
    case DV_USB2_CARD: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        str_copy(out, out_sz, md && md->bus != MACHINE_BUS_PCI ? "None (no PCI)"
                            : pending_setup_cfg.usb2_card ? "VIA VT6212 (PCI)" : "None");
        break;
    }
    case DV_CHIPSET: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        str_copy(out, out_sz, md && md->chipset == MACHINE_CHIPSET_SIS471    ? "SiS 85C471 (VLB)"
                            : md && md->chipset == MACHINE_CHIPSET_I845_ICH2 ? "Intel 845/ICH2"
                            : md && md->has_piix4_acpi ? "i440FX/PIIX3/PIIX4" : "i440FX/PIIX3");
        break;
    }
    case DV_SYSROM: {
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        str_copy(out, out_sz, md && md->system_rom == MACHINE_ROM_PERIOD_AWARD ? "Award (ROM file)" : "SeaBIOS (built-in)");
        break;
    }
    case DV_CPU_MODEL:
        str_copy(out, out_sz, pending_setup_cfg.cpu_model < DEVSPEC_CPU_COUNT
                              ? devspec_cpus[pending_setup_cfg.cpu_model].short_label : "?");
        break;
    case DV_CPU_MHZ: {
        UINT32 mhz = pending_setup_cfg.cpu_mhz ? pending_setup_cfg.cpu_mhz
                                               : cpu_clock_default_mhz(pending_setup_cfg.cpu_model);
        str_append_u32(out, out_sz, mhz);
        str_append(out, out_sz, " MHz");
        break;
    }
    case DV_CPU_CORES:
        str_append_u32(out, out_sz, pend_machine()->cores[0]);   /* the board's only choice today */
        break;

    /* USB auto-mount policy — pending_setup_cfg. */
    case DV_USB_AUTO_MOUNT:
        str_copy(out, out_sz,
                 pending_setup_cfg.usb_auto_mount  ? "Enabled" : "Disabled");
        break;
    case DV_USB_AUTO_FLOPPY:
        str_copy(out, out_sz,
                 pending_setup_cfg.usb_auto_floppy ? "Enabled" : "Disabled");
        break;
    case DV_USB_AUTO_CD:
        str_copy(out, out_sz,
                 pending_setup_cfg.usb_auto_cd     ? "Enabled" : "Disabled");
        break;
    case DV_PCSPK_ENABLED:
        str_copy(out, out_sz,
                 pending_setup_cfg.pcspk_enabled   ? "Enabled" : "Disabled");
        break;
    case DV_PCSPK_BACKEND:
        str_copy(out, out_sz,
                 pending_setup_cfg.pcspk_backend == 0 ? "Host PIT"
                 : pending_setup_cfg.pcspk_backend == 1 ? "Audio Mixer" : "(auto)");
        break;
    case DV_PCSPK_PREFER:
        str_copy(out, out_sz, pending_setup_cfg.pcspk_prefer_host ? "Yes" : "No");
        break;
    case DV_ROM_FIRST ... DV_ROM_LAST: {
        const char *ref = setup_cfg_rom_ref(&pending_setup_cfg,
                              pending_setup_cfg.devs.slot[dyn - DV_ROM_FIRST].dev);
        if (!ref[0]) {   /* sound: looked for in the machine's MIDI/ROMS */
            str_copy(out, out_sz, rom_builtin(dyn) ? "(built in)"
                                : dev_has_sound_rom(pending_setup_cfg.devs.slot[dyn - DV_ROM_FIRST].dev) ? "(auto)" : "(missing)");
            break;
        }
        const char *b = ref;
        for (const char *q = ref; *q; q++) if ((*q == '/' || *q == ':') && q[1]) b = q + 1;
        str_copy(out, out_sz, b);
        break;
    }
    case DV_USB_KBD_PS2:   str_copy(out, out_sz, pending_setup_cfg.usb_kbd_ps2   ? "Yes" : "No"); break;
    case DV_USB_MOUSE_PS2: str_copy(out, out_sz, pending_setup_cfg.usb_mouse_ps2 ? "Yes" : "No"); break;
    case DV_USB_PRINTER:   str_copy(out, out_sz, pending_setup_cfg.usb_printer   ? "Enabled" : "Disabled"); break;
    case DV_PS2_KBD:
    case DV_PS2_MOUSE: {
        const char *id = dyn == DV_PS2_MOUSE ? pending_setup_cfg.ps2_mouse_dev : pending_setup_cfg.ps2_kbd_dev;
        const int usb = usb_auto_owner(dyn == DV_PS2_MOUSE, -1);          /* a USB port has them all: none is left for PS/2 */
        if (id[0]) host_dev_label(id, out, out_sz);
        else if (usb < 0) str_copy(out, out_sz, "(auto)");
        else { str_copy(out, out_sz, "("); str_append(out, out_sz, usb_port_name(usb)); str_append(out, out_sz, ")"); }
        break;
    }
    case DV_MOUSE_SPEED:
        str_copy(out, out_sz, mouse_speed_name(pending_setup_cfg.mouse_speed));
        break;
    case DV_POINTER_SPEED:
        str_copy(out, out_sz, pending_setup_cfg.pointer_speed ? setup_pointer_speed_name(pending_setup_cfg.pointer_speed)
                                                              : "(auto (0))");
        break;
    case DV_MOUSE_ACCEL:
        str_copy(out, out_sz, pending_setup_cfg.mouse_accel ? "On" : "(auto (Off))");
        break;
    case DV_MOUSE_RATE: {
        UINT16 r = pending_setup_cfg.mouse_rate;
        if (r == SETUP_MOUSE_RATE_AUTO)       str_copy(out, out_sz, "(auto)");
        else if (r == SETUP_MOUSE_RATE_GUEST) str_copy(out, out_sz, "Guest");
        else { out[0] = 0; str_append_u32(out, out_sz, r); str_append(out, out_sz, "/s"); }
        break;
    }
    case DV_AUDIO_OUT:
    case DV_AUDIO_IN: {
        const char *id = dyn == DV_AUDIO_IN ? pending_setup_cfg.audio_in : pending_setup_cfg.audio_out;
        if (str_eq(id, "none"))   { str_copy(out, out_sz, "(none)"); break; }
        static host_audio_dev_t ad[16];
        int na = host_audio_devices(dyn == DV_AUDIO_IN, ad, 16);
        if (!id[0]) { auto_audio_label(dyn == DV_AUDIO_IN, ad, na, out, out_sz); break; }   /* §host-cfg */
        str_copy(out, out_sz, id);
        for (int k = 0; k < na; k++) if (str_eq(ad[k].id, id)) { str_copy(out, out_sz, ad[k].label); break; }
        if (!str_eq(out, id)) break;
        str_append(out, out_sz, " (not here)");
        break;
    }

    case DV_EXEC_ENGINE:
        str_copy(out, out_sz, pending_setup_cfg.exec_engine == 1 ? "JIT (Translated)"
                            : pending_setup_cfg.exec_engine == 2 ? "Host CPU (Direct)"
                            : pending_setup_cfg.exec_engine == 3 ? "Hybrid (Host CPU + JIT)" : engine_auto_label());
        break;
    case DV_HV_APIC:
        str_copy(out, out_sz, pending_setup_cfg.hv_apic == 1 ? "On" : pending_setup_cfg.hv_apic == 2 ? "Off" : "(auto (On))");
        break;
    case DV_HOST_VOLUME: host_vol_text(out, out_sz); break;
    case DV_CPU_SPEED: {
        if (speed_no_pacer()) { str_copy(out, out_sz, "n/a"); break; }
        if (pending_setup_cfg.cpu_speed) speed_name(pending_setup_cfg.cpu_speed, pend_cpu_mhz(), out, (UINT32)out_sz);
        else                             cpu_speed_auto_name(out, (UINT32)out_sz);
        break;
    }
    case DV_FF: {
        UINT32 n = jit_ff_get();
        if (!jit_ff_available()) { str_copy(out, out_sz, "n/a"); break; }
        str_copy(out, out_sz, n > 1 ? (n == 2 ? "x2" : n == 4 ? "x4" : "x8") : "Off");
        break;
    }

    case DV_STRETCH_MODE:
        switch (EDMON.stretch_mode) {
        case STRETCH_MODE_STRETCH: str_copy(out, out_sz, "Stretch"); break;
        case STRETCH_MODE_FIT:     str_copy(out, out_sz, "Fit");     break;
        case STRETCH_MODE_INTEGER:
        default:                   str_copy(out, out_sz, "Integer"); break;
        }
        break;

    case DV_SCALE_CAP:
        switch (EDMON.scale_cap) {
        case SCALE_CAP_1X: str_copy(out, out_sz, "1x");   break;
        case SCALE_CAP_2X: str_copy(out, out_sz, "2x");   break;
        case SCALE_CAP_3X: str_copy(out, out_sz, "3x");   break;
        case SCALE_CAP_4X: str_copy(out, out_sz, "4x");   break;
        case SCALE_CAP_AUTO:
        default:           str_copy(out, out_sz, "(auto)"); break;
        }
        break;

    case DV_AA_ENABLED:
        str_copy(out, out_sz, EDMON.aa_enabled ? "On" : "Off");
        break;

    case DV_CRT_ENABLED:
        str_copy(out, out_sz, EDMON.crt_enabled ? "On" : "Off");
        break;

    case DV_DBGPORT_E9:
        str_copy(out, out_sz,
                 pending_setup_cfg.dbgport_e9_enabled  ? "Enabled" : "Disabled");
        break;
    case DV_DBGPORT_402:
        str_copy(out, out_sz,
                 pending_setup_cfg.dbgport_402_enabled ? "Enabled" : "Disabled");
        break;
    case DV_DEBUG_OUTPUT:
        switch (serial_hw_tx_nowhere() ? DEBUG_OUTPUT_LOG : pending_setup_cfg.debug_output) {
        case DEBUG_OUTPUT_LOG:  str_copy(out, out_sz, "Host Log");        break;
        case DEBUG_OUTPUT_COM1: str_copy(out, out_sz, "Stdout");       break;
        case DEBUG_OUTPUT_BOTH:
        default:                str_copy(out, out_sz, "Host Log + Stdout"); break;
        }
        break;


    case DV_CRT_SCANLINE:
    case DV_CRT_MASK:
    case DV_PAUSE_DIM: {
        crt_strength_t s;
        if      (dyn == DV_CRT_SCANLINE) s = EDMON.crt_scanline;
        else if (dyn == DV_CRT_MASK)     s = EDMON.crt_mask;
        else                             s = pref_cfg_get()->pause_dim;   /* §4.2 the user's */
        switch (s) {
        case CRT_STRENGTH_LIGHT:  str_copy(out, out_sz, "Light");  break;
        case CRT_STRENGTH_MEDIUM: str_copy(out, out_sz, "Medium"); break;
        case CRT_STRENGTH_STRONG: str_copy(out, out_sz, "Strong"); break;
        case CRT_STRENGTH_OFF:
        default:                  str_copy(out, out_sz, "Off");    break;
        }
        break;
    }

    default: break;
    }
}

/* ================================================================== */
/* OneOf popup widget                                                  */
/* ================================================================== */

/* dyn 별로 popup 의 옵션·title·current selection 을 채운다. */
static void popup_build_for_dyn(UINT16 dyn)
{
    for (UINT32 i = 0; i < POPUP_MAX_OPTS; i++) setup.popup_opts[i].disabled = FALSE;

    if (dyn == DV_MACRO_ENABLE) {
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Run Macros");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Disabled");
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Enabled");
        const BOOLEAN cur = macro_engine_up() ? macro_enabled() : pending_setup_cfg.macro_enabled;
        setup.popup_opts[0].cookie = 0;
        setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = cur ? 1 : 0;
        setup.popup_dyn = dyn;
        setup.popup_active = TRUE;
        return;
    }

    if (DV_IS_OPT(dyn)) {
        UINTN si = g_optdv[dyn - DV_OPT_FIRST].si, p = g_optdv[dyn - DV_OPT_FIRST].p;
        const dev_slot_t *sl = &pending_setup_cfg.devs.slot[si];
        const devspec_opt_t *o = &devspec_opts[devspec_devs[sl->dev].opts[p]];
        setup.popup_dyn = dyn;
        setup.popup_count = 0;
        setup.popup_selected = sl->ch[p];
        UINT8 oid = devspec_devs[sl->dev].opts[p];
        if (opt_is_prt_host(oid)) {
            if (prt_output_pdf_slot(&pending_setup_cfg.devs.slot[si])) return;                 /* the read-only Output Folder row */
            /* What answers now (CUPS queues + an mDNS round, ~1 s); cookie = list index,
             * 0xFE keeps a stored one that is not found (switched off, another LAN). */
            const char *t = opt_text_slot(si, p);
            static prt_host_t ph[16];
            int np = prt_host_list(ph, 16);
            UINT32 n = 0;
            str_copy(setup.popup_title, POPUP_LABEL_MAX, "Host Printer");
            setup.popup_selected = 0;
            BOOLEAN found = FALSE;
            for (int q = 0; q < np && n < POPUP_MAX_OPTS; q++) {
                if (str_eq(ph[q].id, t)) { setup.popup_selected = n; found = TRUE; }
                str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, ph[q].label);
                setup.popup_opts[n++].cookie = (UINT8)q;
            }
            if (t[0] && !found && n < POPUP_MAX_OPTS) {
                char lab[PRT_HOST_LABEL_LEN];
                prt_host_label(t, lab, sizeof lab);
                str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, lab);
                str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " (not found)");
                setup.popup_selected = n;
                setup.popup_opts[n++].cookie = 0xFE;
            }
            if (!n) {
#ifdef _WIN32
                modal_wrapped("Host Printer", "No printer found - Windows has no printer installed.  Add "
                              "one in Windows (Settings > Printers & scanners), then try again.");
#else
                modal_wrapped("Host Printer", "No printer found - no CUPS queue on this computer and no "
                              "network printer answered (IPP Everywhere).  Check that the printer is on "
                              "and on the same network, then try again.");
#endif
                return;
            }
            setup.popup_count = n;
            setup.popup_active = TRUE;
            return;
        }
        if (opt_is_com_host(oid)) {
            const char *t = opt_text_slot(si, p);
            UINT32 n = 0;
            g_com_n = hcom_list(g_com_l, (int)(sizeof g_com_l / sizeof g_com_l[0]));
            const BOOLEAN is_auto = str_eq(t, COM_PASS_AUTO);
            int cur = t[0] && !is_auto ? com_pass_find(t, g_com_l, g_com_n) : -1;
            str_copy(setup.popup_title, POPUP_LABEL_MAX, "Host Port");
            setup.popup_selected = 0;
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(none)");
            setup.popup_opts[n++].cookie = 0xFF;
            if (is_auto) setup.popup_selected = n;
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(auto)");
            setup.popup_opts[n++].cookie = 0xFD;
            for (int q = 0; q < g_com_n && n < POPUP_MAX_OPTS; q++) {
                if (q == cur) setup.popup_selected = n;
                str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, g_com_l[q].label);
                if (g_com_l[q].denied) str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " - no permission");
                setup.popup_opts[n++].cookie = (UINT8)q;
            }
            if (t[0] && !is_auto && cur < 0 && n < POPUP_MAX_OPTS) {
                char lab[HCOM_LABEL_LEN];
                com_pass_label(t, lab, sizeof lab);
                str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, lab);
                str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " (not found)");
                setup.popup_selected = n;
                setup.popup_opts[n++].cookie = 0xFE;
            }
            setup.popup_count = n;
            setup.popup_active = TRUE;
            return;
        }
        if (opt_is_jack(oid)) { jack_popup(opt_text_slot(si, p), oid == DEVOPT_SB_MICIN, o->label); return; }
        if (opt_is_nic_text(oid)) {
            const char *t = opt_text_slot(si, p);
            UINT32 n = 0;
            setup.popup_selected = 0;
            #define PADD(lbl, ck) do { str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, lbl); setup.popup_opts[n++].cookie = (ck); } while (0)
            if (oid == DEVOPT_NIC_BACKEND) {
                str_copy(setup.popup_title, POPUP_LABEL_MAX, "Connection");
                PADD("NAT", 0);
                if (!strcmp(t, "bridge")) setup.popup_selected = n;
                PADD("Bridge (auto)", 1);
                /* this computer's network interfaces, by name */
                static char ifn[8][24];
                DIR *dp = opendir("/sys/class/net");
                struct dirent *e;
                UINT32 ni = 0;
                while (dp && (e = readdir(dp)) && ni < 8 && n < POPUP_MAX_OPTS) {
                    if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo")) continue;
                    snprintf(ifn[ni], sizeof ifn[ni], "%s", e->d_name);
                    char lbl[40];
                    snprintf(lbl, sizeof lbl, "Bridge: %s", e->d_name);
                    if (!strncmp(t, "bridge:", 7) && !strcmp(t + 7, e->d_name)) setup.popup_selected = n;
                    PADD(lbl, (UINT8)(10 + ni));
                    ni++;
                }
                if (dp) closedir(dp);
            } else if (oid == DEVOPT_NIC_IPX) {
                if (!strncmp(devcfg_nic_backend(&pending_setup_cfg.devs), "bridge", 6)) {
                    modal_wrapped("IPX Tunnel", "Off while the Connection is Bridge - the bridge already "
                                  "carries IPX onto the real LAN, and running both can loop.");
                    return;
                }
                str_copy(setup.popup_title, POPUP_LABEL_MAX, "IPX Tunnel");
                PADD("Off", 0);
                if (!strcmp(t, "server")) setup.popup_selected = n;
                PADD("Server (port 213)", 1);
                if (!strncmp(t, "server:", 7)) setup.popup_selected = n;
                PADD("Server on port...", 2);
                if (t[0] && strcmp(t, "off") && strncmp(t, "server", 6)) setup.popup_selected = n;
                PADD("Connect to...", 3);
            } else {
                str_copy(setup.popup_title, POPUP_LABEL_MAX, "MAC Address");
                PADD("(auto)", 0);
                if (t[0] && strcmp(t, "auto")) setup.popup_selected = n;
                PADD("Enter...", 1);
            }
            #undef PADD
            setup.popup_count = n;
            setup.popup_active = TRUE;
            return;
        }
        if (!o->choices) return;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, o->label);
        for (UINT32 c = 0; c < o->nchoices && c < POPUP_MAX_OPTS; c++) {
            str_copy(setup.popup_opts[c].label, POPUP_LABEL_MAX, o->choices[c].label);
            setup.popup_opts[c].cookie = (UINT8)c;
        }
        setup.popup_count = o->nchoices < POPUP_MAX_OPTS ? o->nchoices : POPUP_MAX_OPTS;
        setup.popup_active = TRUE;
        return;
    }

    if (dyn == DV_MON_HOST1 || dyn == DV_MON_HOST2) {
        /* (auto) + this computer's connected monitors, by name and connector (+ (none)
         * for Monitor-2).  The stored choice is a preference (host/display_pref.h),
         * so it still finds the monitor on another connector or falls back to
         * (auto) elsewhere. */
        const char *spec = pending_setup_cfg.mon[dyn == DV_MON_HOST2 ? 1 : 0].host;
        static display_cand_t cand[8];
        int nc = host_display_outputs(cand, 8);
        int cur = str_eq(spec, "none") ? -2 : display_pref_pick(spec, cand, nc);
        setup.popup_dyn = dyn;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, dyn == DV_MON_HOST2 ? "Guest Monitor-2" : "Guest Monitor-1");
        UINT32 n = 0;
        setup.popup_selected = 0;
        if (dyn == DV_MON_HOST2) {
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(none)");
            setup.popup_opts[n].cookie = 0xFD;
            if (cur == -2) setup.popup_selected = n;
            n++;
        }
        auto_mon_label(dyn == DV_MON_HOST2 ? 1 : 0, cand, nc,
                       dyn == DV_MON_HOST2 ? "(auto (next connected))" : "(auto (first connected))",
                       setup.popup_opts[n].label, POPUP_LABEL_MAX);      /* §host-cfg */
        setup.popup_opts[n].cookie = 0xFF;
        if (cur == -1 && !spec[0]) setup.popup_selected = n;
        n++;
        for (int i = 0; i < nc && n < POPUP_MAX_OPTS; i++, n++) {
            setup.popup_opts[n].label[0] = 0;
            if (cand[i].name[0]) {
                str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, cand[i].name);
                str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " (");
                str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, cand[i].conn);
                str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, ")");
            } else {
                str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, cand[i].conn);
            }
            setup.popup_opts[n].cookie = (UINT8)i;
            if (i == cur) setup.popup_selected = n;
        }
        /* A stored monitor this computer does not have — keep it listed, say so. */
        if (spec[0] && cur == -1 && n < POPUP_MAX_OPTS) {
            char lab[48];
            display_pref_label(spec, cand, nc, lab, sizeof lab);
            if (!str_eq(lab, "(auto)")) {
                str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, lab);
                str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " (not here)");
                setup.popup_opts[n].cookie = 0xFE;
                setup.popup_selected = n++;
            }
        }
        setup.popup_count = n;
        setup.popup_active = TRUE;
        return;
    }

    if (DV_IS_SLOT(dyn)) {
        /* (none) + every catalog device that plugs into this slot's class. */
        UINTN si = (UINTN)(dyn - DV_SLOT_FIRST);
        const devspec_machine_t *m = pend_machine();
        setup.popup_count = 0;
        setup.popup_selected = 0;
        setup.popup_dyn = dyn;
        if (si >= m->nslots) return;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, m->slots[si].label);
        UINT32 n = 0;
        for (UINT8 d = 0; d < DEV_COUNT && n < POPUP_MAX_OPTS; d++) {
            if (!DEVSPEC_SLOT_TAKES(m, si, d)) continue;   /* another class · another bus · not in the slot's list */
            /* a card still being built is not offered — unless the ini already names it */
            if (devspec_devs[d].hidden && pending_setup_cfg.devs.slot[si].dev != d) continue;
            /* §virtio-opt — a VirtIO device only while Machine ▶ Board & BIOS ▶ VirtIO is on */
            if ((d == DEV_VIRTIO_NET || d == DEV_VIRTIO_VGA) && !setup_virtio_on(&pending_setup_cfg) &&
                pending_setup_cfg.devs.slot[si].dev != d) continue;
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, devspec_devs[d].label);
            setup.popup_opts[n].cookie = d;
            if (pending_setup_cfg.devs.slot[si].dev == d) setup.popup_selected = n;
            n++;
        }
        setup.popup_count = n;
        setup.popup_active = TRUE;
        return;
    }
    setup.popup_count = 0;
    setup.popup_selected = 0;
    setup.popup_dyn = dyn;
    setup.popup_title[0] = 0;

    if (dyn >= DV_VCAP_FIRST && dyn <= DV_VCAP_LAST) {             /* §vidcap */
        const vcap_row_t *r = &vcap_rows[dyn - DV_VCAP_FIRST];
        UINT8 cur = *vcap_field(dyn);
        str_copy(setup.popup_title, POPUP_LABEL_MAX, r->title);
        UINT32 n = 0;
        if (dyn != DV_VCAP_FIRST + VCAP_ROW_SOURCE) {   /* (auto) = the user's own (§4.2); not Source Monitor */
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(auto)");
            setup.popup_opts[n].cookie = VCAP_AUTO;
            if (cur == VCAP_AUTO) setup.popup_selected = n;
            n++;
        }
        for (UINT8 i = 0; i < r->n; i++, n++) {
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, r->lab[i]);
            setup.popup_opts[n].cookie = r->val[i];
            if (r->val[i] == cur) setup.popup_selected = n;
        }
        setup.popup_count = n;
        setup.popup_active = TRUE;
        return;
    }

    switch (dyn) {
    case DV_IDE_PM:
    case DV_IDE_PS:
    case DV_IDE_SM:
    case DV_IDE_SS:
    case DV_VIRTIO_BLK1: case DV_VIRTIO_BLK2: case DV_VIRTIO_BLK3: case DV_VIRTIO_BLK4:
    case DV_VSCSI_T1: case DV_VSCSI_T2: case DV_VSCSI_T3: case DV_VSCSI_T4:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, ide_pos_label(dv_ide_pos(dyn)));
        enumerate_ide_options(dv_ide_pos(dyn), setup.popup_opts, &setup.popup_count);
        setup.popup_selected = ide_current_option_index(dv_ide_pos(dyn),
                                   setup.popup_opts, setup.popup_count);
        break;

    case DV_STC_IDE: {
        static const char *const lab[3] = { "Both Channels", "Primary Only", "Disabled" };
        static const UINT8 val[3] = { SETUP_IDE_BOTH, SETUP_IDE_PRIMARY, SETUP_IDE_OFF };
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Onboard IDE");
        setup.popup_selected = 0;
        for (UINT32 i = 0; i < 3; i++) {
            str_copy(setup.popup_opts[i].label, POPUP_LABEL_MAX, lab[i]);
            setup.popup_opts[i].cookie = val[i];
            if (val[i] == pending_setup_cfg.ide_channels) setup.popup_selected = i;
        }
        setup.popup_count = 3;
        break;
    }
    case DV_STC_VBLK: case DV_STC_VSCSI: {
        UINT8 cur = dyn == DV_STC_VBLK ? pending_setup_cfg.virtio_blk_n : pending_setup_cfg.virtio_scsi_n;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, dyn == DV_STC_VBLK ? "VirtIO Block" : "VirtIO SCSI");
        setup.popup_selected = 0;
        for (UINT32 i = 0; i <= 4; i++) {
            char d[2] = { (char)('0' + i), 0 };
            if (!i) str_copy(setup.popup_opts[i].label, POPUP_LABEL_MAX, "Disabled");
            else {
                str_copy(setup.popup_opts[i].label, POPUP_LABEL_MAX, d);
                str_append(setup.popup_opts[i].label, POPUP_LABEL_MAX,
                           dyn == DV_STC_VBLK ? (i == 1 ? " Disk" : " Disks") : (i == 1 ? " Target" : " Targets"));
            }
            setup.popup_opts[i].cookie = (UINT8)i;
            if (i == cur) setup.popup_selected = i;
        }
        setup.popup_count = 5;
        break;
    }
    case DV_IVSH_MODE:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "IVSHMEM Mode");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Plain");
        setup.popup_opts[0].cookie = SETUP_IVSHMEM_PLAIN;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Doorbell");
        setup.popup_opts[1].cookie = SETUP_IVSHMEM_DOORBELL;
        setup.popup_count = 2;
        setup.popup_selected = pending_setup_cfg.ivshmem_mode == SETUP_IVSHMEM_DOORBELL ? 1 : 0;
        break;
    case DV_IVSH_SIZE: case DV_IVSH_VECTORS: {
        /* powers of two: 1 … 1024 MB · 1 … 64 vectors (setup_cfg's ranges); cookie = the exponent */
        BOOLEAN sz = dyn == DV_IVSH_SIZE;
        UINT32 cur = sz ? pending_setup_cfg.ivshmem_mb : pending_setup_cfg.ivshmem_vectors, n = 0;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, sz ? "Shared Memory Size" : "Interrupt Vectors");
        setup.popup_selected = 0;
        for (UINT32 e = 0; e <= (sz ? 10u : 6u); e++) {
            UINT32 v = 1u << e;
            char d[12]; int k = 0; char t[12];
            do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
            int j = 0; while (k) d[j++] = t[--k]; d[j] = 0;
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, d);
            if (sz) str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " MB");
            setup.popup_opts[n].cookie = (UINT8)e;
            /* §bar32 — a size the board's 32-bit PCI window cannot hold is shown grey (the boot would leave the
             * device off: ivshmem_fit_window).  Measured on the machine as it runs now. */
            if (sz) setup.popup_opts[n].disabled = ((UINT64)1 << (e + 20)) > ivshmem_window_left();
            if ((1u << e) == cur) setup.popup_selected = n;
            n++;
        }
        setup.popup_count = n;
        break;
    }
    case DV_VIRTIO: case DV_IVSHMEM: {
        /* §virtio-opt — PCI devices: a board without PCI has none. */
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        BOOLEAN pci = !md || md->bus == MACHINE_BUS_PCI;
        BOOLEAN on = dyn == DV_VIRTIO ? pending_setup_cfg.virtio : pending_setup_cfg.ivshmem;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, dyn == DV_VIRTIO ? "VirtIO" : "IVSHMEM");
        UINT32 n = 0;
        if (pci) {
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "Enabled");
            setup.popup_opts[n++].cookie = 1;
        }
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, pci ? "Disabled" : "None (no PCI)");
        setup.popup_opts[n++].cookie = 0;
        setup.popup_count = n;
        setup.popup_selected = pci && on ? 0 : n - 1;
        break;
    }

    case DV_USB_PORT1: case DV_USB_PORT2: case DV_USB_PORT3: case DV_USB_PORT4:
    case DV_USB_PORT5: case DV_USB_PORT6: case DV_USB_PORT7: case DV_USB_PORT8:
        usb_port_popup((UINT32)TOPO_POS_USB_INDEX(dv_ide_pos(dyn)));
        break;

    case DV_HDD_SRC_PM: case DV_HDD_SRC_PS: case DV_HDD_SRC_SM: case DV_HDD_SRC_SS:
    case DV_HDD_SRC_U1: case DV_HDD_SRC_U2: case DV_HDD_SRC_U3: case DV_HDD_SRC_U4:
    case DV_HDD_SRC_U5: case DV_HDD_SRC_U6: case DV_HDD_SRC_U7: case DV_HDD_SRC_U8:
    case DV_HDD_SRC_V1: case DV_HDD_SRC_V2: case DV_HDD_SRC_V3: case DV_HDD_SRC_V4:
    case DV_HDD_SRC_S1: case DV_HDD_SRC_S2: case DV_HDD_SRC_S3: case DV_HDD_SRC_S4: {
        if (usb_src_port(dyn) >= 0) { usb_src_popup((UINT32)usb_src_port(dyn)); break; }
        /* First level: what kind of disk.  The second level is the Picker
         * (image) or DV_HDD_PASS (passthrough), opened from popup_commit. */
        const hdd_slot_t *h = hdd_at(dv_ide_pos(dyn));
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Hard Disk Source");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Disk Image File...");
        setup.popup_opts[0].cookie = COOKIE_SRC_IMAGE;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "New Disk Image...");
        setup.popup_opts[1].cookie = COOKIE_SRC_NEW;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "Passthrough Disk...");
        setup.popup_opts[2].cookie = COOKIE_SRC_PASS;
        /* No «(empty)» — a hard disk slot has a disk; no disk = the position set to
         * (none) (§hdd-needs-disk). */
        setup.popup_count = 3;
        setup.popup_selected = !h || h->id_type == HDD_IDENTITY_IMAGE || h->id_type == HDD_IDENTITY_NONE ? 0 : 2;
        break;
    }

    case DV_CD_MEDIA_PM: case DV_CD_MEDIA_PS: case DV_CD_MEDIA_SM: case DV_CD_MEDIA_SS:
    case DV_CD_MEDIA_V1: case DV_CD_MEDIA_V2: case DV_CD_MEDIA_V3: case DV_CD_MEDIA_V4: {
        const INT32 i = cd_slot_index(dv_ide_pos(dyn));
        if (i < 0) break;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "CD Media");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(auto)");
        setup.popup_opts[0].cookie = COOKIE_CDM_AUTO;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "(none)");
        setup.popup_opts[1].cookie = COOKIE_CDM_NONE;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "Image File...");
        setup.popup_opts[2].cookie = COOKIE_CDM_IMAGE;
        setup.popup_count = 3;
        setup.popup_selected = pending_topology.cd[i].image[0] ? 2 : pending_topology.cd[i].none ? 1 : 0;
        break;
    }

    case DV_HDD_NEW: {
        /* §new-disk — the sizes the volume can take (manager_create.c: the same cap as
         * the Manager's New Machine).  Title says what is free and whether the file
         * takes it all at once (NTFS / exFAT cannot keep a sparse file). */
        const char *dir = new_disk_dir();
        BOOLEAN sparse = TRUE;
        UINT64 free_mb = dir ? mgr_vol_free_mb(dir, &sparse) : 0;
        UINT64 room = free_mb > MGR_VOL_RESERVE_MB ? free_mb - MGR_VOL_RESERVE_MB : 0;
        char fb[24];
        if (free_mb >= 1024) snprintf(fb, sizeof fb, "%.1f GB", (double)free_mb / 1024.0);
        else                 snprintf(fb, sizeof fb, "%u MB", (unsigned)free_mb);
        snprintf(setup.popup_title, POPUP_LABEL_MAX, "New Disk Image (%s free)", fb);
        const devspec_mclass_t *k = new_disk_class();
        for (UINT32 i = 0; i < k->ndisk_sizes; i++) {
            popup_option_t *o = &setup.popup_opts[setup.popup_count++];
            UINT32 mb = k->disk_sizes[i];
            mgr_size_text(mb, o->label, POPUP_LABEL_MAX);
            o->cookie = (UINT8)i;
            o->disabled = mb > room;
            if (o->disabled) str_append(o->label, POPUP_LABEL_MAX, " [no space]");
            /* Preselect the class's own size (a top drive of its year), else the largest that fits below it. */
            if (!o->disabled && mb <= k->disk_mb) setup.popup_selected = i;
        }
        {
            popup_option_t *o = &setup.popup_opts[setup.popup_count++];
            str_copy(o->label, POPUP_LABEL_MAX, "Other size...");
            o->cookie = NEW_DISK_OTHER;
            o->disabled = FALSE;
        }
        (void)sparse;
        break;
    }

    case DV_HDD_PASS: {
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Passthrough Disk");
        enumerate_passthrough(setup.popup_opts, &setup.popup_count);
        if (setup.popup_count == 0) {
            str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(no disk to pass through)");
            setup.popup_opts[0].cookie = COOKIE_NONE;
            setup.popup_count = 1;
        }
        const hdd_slot_t *h = hdd_at(setup.src_pos);
        INTN cur = h ? hdd_slot_host_disk(h) : -1;
        for (UINT32 i = 0; i < setup.popup_count; i++)
            if (cur >= 0 && setup.popup_opts[i].cookie == cookie_for_mbr((UINT8)cur))
                setup.popup_selected = i;
        break;
    }
        break;

    case DV_BOOT_1ST: case DV_BOOT_2ND: case DV_BOOT_3RD:
        if      (dyn == DV_BOOT_1ST) str_copy(setup.popup_title, POPUP_LABEL_MAX, "1st Boot Device");
        else if (dyn == DV_BOOT_2ND) str_copy(setup.popup_title, POPUP_LABEL_MAX, "2nd Boot Device");
        else                          str_copy(setup.popup_title, POPUP_LABEL_MAX, "3rd Boot Device");
        {
            UINT32 n = 0;
            /* (Disabled) — 0xFF */
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(disabled)");
            setup.popup_opts[n].cookie = 0xFF;
            n++;
            /* Floppy A (= 0x00) / B (= 0x01) — only when present */
            if (n < POPUP_MAX_OPTS &&
                pending_topology.fdd[0].type != FDD_TYPE_NONE) {
                str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "Floppy A:");
                setup.popup_opts[n].cookie = 0x00;
                n++;
            }
            if (n < POPUP_MAX_OPTS &&
                pending_topology.fdd[1].type != FDD_TYPE_NONE) {
                str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "Floppy B:");
                setup.popup_opts[n].cookie = 0x01;
                n++;
            }
            /* IDE positions — pending_topology 에 슬롯 있는 것만.  쿠키는
             * SeaBIOS bootorder 가 기대하는 BIOS drive ID (HDD: 0x80 +
             * topo_idx, CD: 0xE0 + topo_idx) — ide position 이 아니라
             * 토포 인덱스 기반.  과거에는 0x80+ide 로 저장해 CD 부팅이
             * 안 됐다 (fw_cfg 가 0x82 disk 를 못 찾음). */
            for (UINT8 ide = 0; ide < 4 && n < POPUP_MAX_OPTS; ide++) {
                UINTN si = 0;
                slot_kind_t k = pending_slot_at((ide_position_t)ide, &si);
                if (k == SLOT_KIND_NONE) continue;
                UINT8 bid = (k == SLOT_KIND_CD)
                            ? (UINT8)(0xE0 + (si & 0xFF))
                            : (UINT8)(0x80 + (si & 0xFF));
                format_boot_priority_byte(bid,
                                          setup.popup_opts[n].label,
                                          POPUP_LABEL_MAX);
                setup.popup_opts[n].cookie = bid;
                n++;
            }
            setup.popup_count = n;

            UINT32 idx = (UINT32)(dyn - DV_BOOT_1ST);
            UINT8 cur = (idx < pending_boot_cfg.priority_count)
                        ? pending_boot_cfg.priority[idx]
                        : (UINT8)0xFF;
            for (UINT32 i = 0; i < setup.popup_count; i++)
                if (setup.popup_opts[i].cookie == cur) { setup.popup_selected = i; break; }
        }
        break;

    case DV_VIDEO_MONITOR:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Monitor");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Monitor-1"); setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Monitor-2"); setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = pending_setup_cfg.video_monitor == 1 ? 1 : 0;
        break;
    case DV_VIDEO2_MONITOR:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Monitor");
        if (!devcfg_video2_present(&pending_setup_cfg.devs)) {
            str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(no card)"); setup.popup_opts[0].cookie = 0xFF;
            setup.popup_count = 1; setup.popup_selected = 0;
            break;
        }
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Monitor-1"); setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Monitor-2"); setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = CARD_MON_IDX(pending_setup_cfg, 1) ? 1 : 0;
        break;
    case DV_MON_MODEL:
    case DV_MON2_MODEL: {                            /* §mon-model */
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Monitor Model");
        if (dyn == DV_MON2_MODEL && !devcfg_video2_present(&pending_setup_cfg.devs)) {
            str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(no card)"); setup.popup_opts[0].cookie = 0xFF;
            setup.popup_count = 1; setup.popup_selected = 0;
            break;
        }
        const char *v = GUEST_MON_EDID(pending_setup_cfg, CARD_MON_IDX(pending_setup_cfg, dyn == DV_MON2_MODEL ? 1u : 0u));
        INT32 cur = monitor_model_find(v);
        UINT32 k = 0;
        for (UINT32 i = 1; i < monitor_model_count(); i++, k++) {      /* the models, then «no DDC» */
            const monitor_model_info_t *mm = monitor_model_at(i);
            char y[8];
            str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, mm->label);
            snprintf(y, sizeof y, " (%u)", (unsigned)mm->year);
            str_append(setup.popup_opts[k].label, POPUP_LABEL_MAX, y);
            setup.popup_opts[k].cookie = (UINT8)i;
        }
        str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, monitor_model_at(0)->label);
        setup.popup_opts[k++].cookie = 0;
        {                                                              /* §host-mon — the host monitor it is on */
            static UINT8 he[256];
            char hn[32];
            UINT32 gm = CARD_MON_IDX(pending_setup_cfg, dyn == DV_MON2_MODEL ? 1u : 0u);
            str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, "Host Monitor (");
            str_append(setup.popup_opts[k].label, POPUP_LABEL_MAX,
                       host_monitor_edid(gm, he, NULL, hn, sizeof hn) ? hn : "none here");
            str_append(setup.popup_opts[k].label, POPUP_LABEL_MAX, ")");
            setup.popup_opts[k++].cookie = 0xFC;
        }
        if (cur == MONITOR_FIND_FILE) {                                /* an EDID file — kept as it is */
            const char *b = v;
            for (const char *q = v; *q; q++) if ((*q == '/' || *q == ':') && q[1]) b = q + 1;
            str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, "File: ");
            str_append(setup.popup_opts[k].label, POPUP_LABEL_MAX, b);
            setup.popup_opts[k++].cookie = 0xFE;
        }
        str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, "EDID File...");   /* the Picker */
        setup.popup_opts[k++].cookie = 0xFD;
        setup.popup_count = k;
        setup.popup_selected = 0;
        for (UINT32 i = 0; i < k; i++)
            if (setup.popup_opts[i].cookie == (cur == MONITOR_FIND_FILE ? 0xFE : cur == MONITOR_FIND_HOST ? 0xFC : (UINT8)cur))
                setup.popup_selected = i;
        break;
    }

    case DV_USB_AUTO_MOUNT:
    case DV_USB_AUTO_FLOPPY:
    case DV_USB_AUTO_CD:
    case DV_PCSPK_ENABLED:
    case DV_DBGPORT_E9:
    case DV_DBGPORT_402: {
        const char *title;
        BOOLEAN cur;
        if      (dyn == DV_USB_AUTO_MOUNT)  { title = "USB Storage Auto-mount";  cur = pending_setup_cfg.usb_auto_mount;  }
        else if (dyn == DV_USB_AUTO_FLOPPY) { title = "Allow Floppy Conversion"; cur = pending_setup_cfg.usb_auto_floppy; }
        else if (dyn == DV_USB_AUTO_CD)     { title = "Allow CD-ROM Conversion"; cur = pending_setup_cfg.usb_auto_cd;     }
        else if (dyn == DV_PCSPK_ENABLED)   { title = "PC Speaker";              cur = pending_setup_cfg.pcspk_enabled;   }
        else if (dyn == DV_DBGPORT_E9)      { title = "Debug Port (0xE9)";       cur = pending_setup_cfg.dbgport_e9_enabled;  }
        else                                 { title = "Debug Port (0x402)";      cur = pending_setup_cfg.dbgport_402_enabled; }
        str_copy(setup.popup_title, POPUP_LABEL_MAX, title);
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Disabled");
        setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Enabled");
        setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = cur ? 1 : 0;
        break;
    }

    case DV_DEBUG_OUTPUT:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Output Target");
        if (serial_hw_tx_nowhere()) {   /* no «Stdout» where nobody sees it */
            str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Host Log");
            setup.popup_opts[0].cookie = pending_setup_cfg.debug_output == DEBUG_OUTPUT_LOG ? DEBUG_OUTPUT_LOG : DEBUG_OUTPUT_BOTH;
            setup.popup_count = 1;
            setup.popup_selected = 0;
            break;
        }
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Host Log + Stdout");
        setup.popup_opts[0].cookie = DEBUG_OUTPUT_BOTH;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Host Log");
        setup.popup_opts[1].cookie = DEBUG_OUTPUT_LOG;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "Stdout");
        setup.popup_opts[2].cookie = DEBUG_OUTPUT_COM1;
        setup.popup_count = 3;
        switch (pending_setup_cfg.debug_output) {
        case DEBUG_OUTPUT_LOG:  setup.popup_selected = 1; break;
        case DEBUG_OUTPUT_COM1: setup.popup_selected = 2; break;
        case DEBUG_OUTPUT_BOTH:
        default:                setup.popup_selected = 0; break;
        }
        break;

    case DV_EXEC_ENGINE:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Engine");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, engine_auto_label()); setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "JIT (Translated)");        setup.popup_opts[1].cookie = 1;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "Host CPU (Direct)");         setup.popup_opts[2].cookie = 2;
        str_copy(setup.popup_opts[3].label, POPUP_LABEL_MAX, "Hybrid (Host CPU + JIT)");     setup.popup_opts[3].cookie = 3;
        setup.popup_count = 4;
        setup.popup_selected = pending_setup_cfg.exec_engine;
        break;
    case DV_HV_APIC:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Hypervisor APIC");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(auto (On))"); setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "On");          setup.popup_opts[1].cookie = 1;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "Off");         setup.popup_opts[2].cookie = 2;
        setup.popup_count = 3;
        setup.popup_selected = pending_setup_cfg.hv_apic;
        break;
    case DV_HOST_VOLUME: {                                /* cookie = percent · 0xFF = muted */
        BOOLEAN m;
        const UINT8 cur = host_vol_get(&m);
        UINT32 n = 0;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Volume");
        for (int v = 100; v >= 0; v -= HOST_VOL_STEP) {   /* tens, and the one in use between them */
            if (v % 10 && v != cur) continue;
            snprintf(setup.popup_opts[n].label, POPUP_LABEL_MAX, "%d %%", v);
            setup.popup_opts[n].cookie = (UINT8)v;
            if (!m && v == cur) setup.popup_selected = n;
            n++;
        }
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "Muted");
        setup.popup_opts[n].cookie = 0xFF;
        if (m) setup.popup_selected = n;
        setup.popup_count = n + 1;
        break;
    }
    case DV_CPU_SPEED:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "CPU Speed");
        cpu_speed_auto_name(setup.popup_opts[0].label, POPUP_LABEL_MAX); setup.popup_opts[0].cookie = 0;
        setup.popup_selected = 0;
        for (UINT32 k = 0; k < CPU_SPEED_LADDER_N; k++) {
            speed_name(cpu_speed_ladder[k], pend_cpu_mhz(), setup.popup_opts[k + 1].label, POPUP_LABEL_MAX);
            setup.popup_opts[k + 1].cookie = cpu_speed_ladder[k];
            if (cpu_speed_ladder[k] == pending_setup_cfg.cpu_speed) setup.popup_selected = k + 1;
        }
        setup.popup_count = CPU_SPEED_LADDER_N + 1;
        break;
    case DV_FF:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Fast Forward");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Off"); setup.popup_opts[0].cookie = 1;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "x2");  setup.popup_opts[1].cookie = 2;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "x4");  setup.popup_opts[2].cookie = 4;
        str_copy(setup.popup_opts[3].label, POPUP_LABEL_MAX, "x8");  setup.popup_opts[3].cookie = 8;
        setup.popup_count = 4;
        { UINT32 n = jit_ff_get();
          setup.popup_selected = n == 2 ? 1 : n == 4 ? 2 : n == 8 ? 3 : 0; }
        break;

    case DV_PCSPK_BACKEND:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "PC Speaker Path");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(auto)");      setup.popup_opts[0].cookie = 2;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Audio Mixer"); setup.popup_opts[1].cookie = 1;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "Host PIT");    setup.popup_opts[2].cookie = 0;
        setup.popup_count = 3;
        setup.popup_selected = pending_setup_cfg.pcspk_backend == 2 ? 0 : pending_setup_cfg.pcspk_backend == 1 ? 1 : 2;
        break;
    case DV_USB_KBD_PS2:
    case DV_USB_MOUSE_PS2: {
        BOOLEAN cur = dyn == DV_USB_KBD_PS2 ? pending_setup_cfg.usb_kbd_ps2 : pending_setup_cfg.usb_mouse_ps2;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, dyn == DV_USB_KBD_PS2 ? "USB Keyboard as PS/2" : "USB Mouse as PS/2");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "No");  setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Yes"); setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = cur ? 1 : 0;
        break;
    }
    case DV_USB_PRINTER:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Allow Printer Conversion");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Disabled"); setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Enabled");  setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = pending_setup_cfg.usb_printer ? 1 : 0;
        break;
    case DV_PS2_KBD:
    case DV_PS2_MOUSE: {
        /* (auto) + this computer's keyboards / mice — USB ones only when Host USB
         * allows them.  cookie = index, 0xFF (auto), 0xFE keep one not here. */
        static host_input_dev_t idv[16];
        BOOLEAN ms = dyn == DV_PS2_MOUSE;
        const char *id = ms ? pending_setup_cfg.ps2_mouse_dev : pending_setup_cfg.ps2_kbd_dev;
        BOOLEAN usb_ok = ms ? pending_setup_cfg.usb_mouse_ps2 : pending_setup_cfg.usb_kbd_ps2;
        int ni = host_input_devices(ms, idv, 16);
        str_copy(setup.popup_title, POPUP_LABEL_MAX, ms ? "Host Mouse" : "Host Keyboard");
        UINT32 n = 0;
        setup.popup_selected = 0;
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(auto)"); setup.popup_opts[n++].cookie = 0xFF;
        BOOLEAN found = !id[0];
        for (int k = 0; k < ni && n < POPUP_MAX_OPTS; k++) {
            if (idv[k].is_usb && !usb_ok) continue;
            if (usb_port_named(idv[k].id, ms) >= 0) continue;   /* §in-sink — already a USB port's */
            if (str_eq(idv[k].id, id)) { setup.popup_selected = n; found = TRUE; }
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, idv[k].label);
            setup.popup_opts[n++].cookie = (UINT8)k;
        }
        if (!found && n < POPUP_MAX_OPTS) {
            resolve_dynamic_value(dyn, setup.popup_opts[n].label, POPUP_LABEL_MAX);
            setup.popup_selected = n;
            setup.popup_opts[n++].cookie = 0xFE;
        }
        setup.popup_count = n;
        break;
    }
    case DV_MOUSE_SPEED: {
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Mouse Speed");
        setup.popup_selected = 0;
        for (UINT32 k = 0; k < 5; k++) {
            UINT8 v = k_mouse_speed_order[k];
            str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, mouse_speed_name(v));
            setup.popup_opts[k].cookie = v;
            if (v == pending_setup_cfg.mouse_speed) setup.popup_selected = k;
        }
        setup.popup_count = 5;
        break;
    }
    case DV_POINTER_SPEED: {
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Pointer Speed");
        for (INT32 q = -4; q <= 4; q++) {
            UINT32 k = (UINT32)(q + 4);
            str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, q ? setup_pointer_speed_name(q) : "(auto (0))");
            setup.popup_opts[k].cookie = (UINT8)k;
        }
        setup.popup_count = 9;
        setup.popup_selected = (UINT32)(pending_setup_cfg.pointer_speed + 4);
        break;
    }
    case DV_MOUSE_ACCEL: {
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Mouse Acceleration");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(auto (Off))"); setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "On");           setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = pending_setup_cfg.mouse_accel ? 1 : 0;
        break;
    }
    case DV_MOUSE_RATE: {
        static const UINT16 rates[] = { SETUP_MOUSE_RATE_AUTO, SETUP_MOUSE_RATE_GUEST, 10, 20, 40, 60, 80, 100, 200 };
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Report Rate");
        setup.popup_count = 0;
        setup.popup_selected = 0;
        for (UINT32 k = 0; k < sizeof rates / sizeof rates[0]; k++) {
            UINT16 save = pending_setup_cfg.mouse_rate;
            pending_setup_cfg.mouse_rate = rates[k];
            resolve_dynamic_value(DV_MOUSE_RATE, setup.popup_opts[k].label, POPUP_LABEL_MAX);
            pending_setup_cfg.mouse_rate = save;
            setup.popup_opts[k].cookie = (UINT8)k;
            if (rates[k] == save) setup.popup_selected = k;
            setup.popup_count++;
        }
        break;
    }
    case DV_PCSPK_PREFER:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Prefer Host PC Speaker");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "No");  setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Yes"); setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = pending_setup_cfg.pcspk_prefer_host ? 1 : 0;
        break;
    case DV_AUDIO_OUT:
    case DV_AUDIO_IN: {
        /* (auto) [(none) for input] + this computer's devices; cookie = list index,
         * 0xFF (auto), 0xFD (none), 0xFE keep a stored one that is not here. */
        static host_audio_dev_t ad[16];
        BOOLEAN in = dyn == DV_AUDIO_IN;
        const char *id = in ? pending_setup_cfg.audio_in : pending_setup_cfg.audio_out;
        int na = host_audio_devices(in, ad, 16);
        str_copy(setup.popup_title, POPUP_LABEL_MAX, in ? "Microphone" : "Output Device");
        UINT32 n = 0;
        setup.popup_selected = 0;
        auto_audio_label(in, ad, na, setup.popup_opts[n].label, POPUP_LABEL_MAX);   /* §host-cfg */
        setup.popup_opts[n++].cookie = 0xFF;
        if (in) {
            if (str_eq(id, "none")) setup.popup_selected = n;
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "(none)"); setup.popup_opts[n++].cookie = 0xFD;
        }
        BOOLEAN found = !id[0] || str_eq(id, "none");
        for (int k = 0; k < na && n < POPUP_MAX_OPTS; k++) {
            if (str_eq(ad[k].id, id)) { setup.popup_selected = n; found = TRUE; }
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, ad[k].label);
            setup.popup_opts[n++].cookie = (UINT8)k;
        }
        if (!found && n < POPUP_MAX_OPTS) {
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, id);
            str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " (not here)");
            setup.popup_selected = n;
            setup.popup_opts[n++].cookie = 0xFE;
        }
        setup.popup_count = n;
        break;
    }

    case DV_FDD_A_TYPE:
    case DV_FDD_B_TYPE: {
        UINTN i = (dyn == DV_FDD_A_TYPE) ? 0 : 1;
        str_copy(setup.popup_title, POPUP_LABEL_MAX,
                 (dyn == DV_FDD_A_TYPE) ? "Floppy A" : "Floppy B");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(none)");
        setup.popup_opts[0].cookie = FDD_TYPE_NONE;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "5.25\"");
        setup.popup_opts[1].cookie = FDD_TYPE_1_2M;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "3.5\" HD");
        setup.popup_opts[2].cookie = FDD_TYPE_1_44M;
        str_copy(setup.popup_opts[3].label, POPUP_LABEL_MAX, "3.5\" ED");
        setup.popup_opts[3].cookie = FDD_TYPE_2_88M;
        setup.popup_count = 4;
        UINT8 want = FDD_TYPE_NONE;
        switch (pending_topology.fdd[i].type) {
        case FDD_TYPE_360K:
        case FDD_TYPE_1_2M:  want = FDD_TYPE_1_2M;  break;
        case FDD_TYPE_720K:
        case FDD_TYPE_1_44M: want = FDD_TYPE_1_44M; break;
        case FDD_TYPE_2_88M: want = FDD_TYPE_2_88M; break;
        default:             want = FDD_TYPE_NONE;  break;
        }
        for (UINT32 k = 0; k < setup.popup_count; k++)
            if (setup.popup_opts[k].cookie == want) {
                setup.popup_selected = k;
                break;
            }
        break;
    }

    case DV_EXT_MEMORY: {
        /* Cookie = index into the machine's RAM list (UINT8 can't hold 1024).
         * Exclude choices above host_ram_cap_mb so the user can't pick
         * a size we'd just clamp at next boot.  Cap == 0 (probe failed
         * or ran in a context that didn't probe — e.g. running off a
         * snapshot path) means "show everything", honest fallback. */
        UINT32 cap = host_ram_cap_mb();
        const devspec_machine_t *m = pend_machine();
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Extended Memory");
        UINT32 n = 0;
        for (UINT32 i = 0; i < m->nram && n < POPUP_MAX_OPTS; i++) {
            UINT32 mb = m->ram_mb[i];
            if (cap > 0 && mb > cap) continue;
            setup.popup_opts[n].label[0] = 0;
            fmt_mb(setup.popup_opts[n].label, POPUP_LABEL_MAX, mb);
            setup.popup_opts[n].cookie = (UINT8)i;     /* original index */
            if (pending_setup_cfg.ram_mb == mb)
                setup.popup_selected = n;
            n++;
        }
        setup.popup_count = n;
        break;
    }

    case DV_ONB_SERIAL: case DV_ONB_PARALLEL: {
        BOOLEAN ser = dyn == DV_ONB_SERIAL;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, ser ? "Onboard Serial" : "Onboard Parallel");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX,
                 ser ? "COM1 3F8h IRQ4 + COM2 2F8h IRQ3" : "LPT1 378h IRQ7");
        setup.popup_opts[0].cookie = 1;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Disabled");
        setup.popup_opts[1].cookie = 0;
        setup.popup_count = 2;
        setup.popup_selected = (ser ? pending_setup_cfg.serial_enabled : pending_setup_cfg.parallel_enabled) ? 0 : 1;
        break;
    }

    case DV_ONB_USB: {
        /* §usb-ctl — a board without PCI has no PIIX3, so no controller to turn on. */
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        BOOLEAN pci = !md || md->bus == MACHINE_BUS_PCI;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Onboard USB");
        UINT32 n = 0;
        if (pci) {
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "Enabled (UHCI, 2 ports)");
            setup.popup_opts[n++].cookie = 1;
        }
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, pci ? "Disabled" : "None (no PCI)");
        setup.popup_opts[n++].cookie = 0;
        setup.popup_count = n;
        setup.popup_selected = pci && pending_setup_cfg.usb_controller ? 0 : n - 1;
        break;
    }

    case DV_ONB_AUDIO:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Onboard Audio");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Creative CT5880 (AC'97)");
        setup.popup_opts[0].cookie = 1;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Disabled");
        setup.popup_opts[1].cookie = 0;
        setup.popup_count = 2;
        setup.popup_selected = pending_setup_cfg.onboard_audio ? 0 : 1;
        break;
    case DV_OB_MIC:  jack_popup(pending_setup_cfg.onboard_mic_in,  TRUE,  "Mic In");  break;
    case DV_OB_LINE: jack_popup(pending_setup_cfg.onboard_line_in, FALSE, "Line In"); break;

    case DV_USB2_CARD: {
        /* §7A E4 — an add-in PCI card: a board without PCI has no slot for it. */
        const machine_def_t *md = machine_def(pending_setup_cfg.machine);
        BOOLEAN pci = !md || md->bus == MACHINE_BUS_PCI;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "USB 2.0 Card");
        UINT32 n = 0;
        str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, pci ? "None" : "None (no PCI)");
        setup.popup_opts[n++].cookie = 0;
        if (pci) {
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "VIA VT6212 (PCI, 4 ports)");
            setup.popup_opts[n++].cookie = 1;
        }
        setup.popup_count = n;
        setup.popup_selected = pci && pending_setup_cfg.usb2_card ? 1 : 0;
        break;
    }

    case DV_MACHINE: {
        /* Machines this build can stand up (machine_available: an instrument
         * machine needs its period ROM embedded). */
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Board");
        UINT32 n = 0;
        for (UINT8 id = 0; id < 8 && n < POPUP_MAX_OPTS; id++) {
            /* Every board — one whose BIOS ROM is not here yet still takes a ROM File. */
            if (!machine_def(id)) continue;
            const devspec_machine_t *m = devcfg_machine_by_name(machine_id_name(id));
            if (!m || m->hidden) continue;                                                           /* a test board is ini only */
            if (devcfg_class_of_machine(m) != devcfg_class_of_machine(pend_machine())) continue;   /* this class's boards */
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, m->label);
            setup.popup_opts[n].cookie = id;
            if (pending_setup_cfg.machine == id) setup.popup_selected = n;
            n++;
        }
        setup.popup_count = n;
        break;
    }

    case DV_POST_STYLE:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "POST Screen Style");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Award"); setup.popup_opts[0].cookie = 0;
        setup.popup_count = 1;
        setup.popup_selected = 0;
        break;
    case DV_POST_PERIOD:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "With a Period BIOS");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Hide"); setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Show"); setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = pending_setup_cfg.post_with_period_bios ? 1 : 0;
        break;
    case DV_POST_LOGO: {
        const char *v = pending_setup_cfg.post_logo;
        const BOOLEAN file = v[0] && !str_eq(v, POST_LOGO_AUTO);
        UINT32 k = 0;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Logo");
        str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, "(auto)"); setup.popup_opts[k++].cookie = 0;
        str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, "(none)"); setup.popup_opts[k++].cookie = 1;
        if (file) {                                                    /* the user's — kept as it is */
            const char *b = v;
            for (const char *q = v; *q; q++) if ((*q == '/' || *q == ':') && q[1]) b = q + 1;
            str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, "File: ");
            str_append(setup.popup_opts[k].label, POPUP_LABEL_MAX, b);
            setup.popup_opts[k++].cookie = 0xFE;
        }
        str_copy(setup.popup_opts[k].label, POPUP_LABEL_MAX, "BMP File...");    /* the Picker */
        setup.popup_opts[k++].cookie = 0xFD;
        setup.popup_count = k;
        setup.popup_selected = file ? 2 : v[0] ? 0 : 1;
        break;
    }
    case DV_POST_RES:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Resolution");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "640x350 (EGA)");      setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "720x400 (VGA text)"); setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = pending_setup_cfg.post_res ? 1 : 0;
        break;
    case DV_MACH_CLASS:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Machine Class");
        setup.popup_count = 0;
        setup.popup_selected = 0;
        for (UINTN k = 0; k < DEVSPEC_CLASS_COUNT && setup.popup_count < POPUP_MAX_OPTS; k++) {
            UINT32 n = setup.popup_count++;
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, "PC/AT Compatible: ");
            str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, devspec_mclasses[k].label);
            setup.popup_opts[n].cookie = (UINT32)k;
            setup.popup_opts[n].disabled = devspec_mclasses[k].board < 0;
            if ((INT32)k == devcfg_class_of_machine(pend_machine())) setup.popup_selected = n;
        }
        break;

    case DV_CPU_MODEL: {
        const devspec_machine_t *m = pend_machine();
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "CPU Type");
        UINT32 n = 0;
        for (UINT32 i = 0; i < m->ncpus && n < POPUP_MAX_OPTS; i++) {
            UINT8 model = m->cpus[i];
            str_copy(setup.popup_opts[n].label, POPUP_LABEL_MAX, devspec_cpus[model].label);
            setup.popup_opts[n].cookie = model;
            if (pending_setup_cfg.cpu_model == model) setup.popup_selected = n;
            n++;
        }
        setup.popup_count = n;
        break;
    }

    case DV_CPU_MHZ: {
        UINT32 bins[8];
        UINTN nb = cpu_clock_bins(pending_setup_cfg.cpu_model, bins, 8);
        UINT32 cur = pending_setup_cfg.cpu_mhz ? pending_setup_cfg.cpu_mhz
                                               : cpu_clock_default_mhz(pending_setup_cfg.cpu_model);
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "CPU Clock");
        UINT32 n = 0;
        for (UINTN i = 0; i < nb && n < POPUP_MAX_OPTS; i++) {
            setup.popup_opts[n].label[0] = 0;
            str_append_u32(setup.popup_opts[n].label, POPUP_LABEL_MAX, bins[i]);
            str_append(setup.popup_opts[n].label, POPUP_LABEL_MAX, " MHz");
            setup.popup_opts[n].cookie = (UINT8)i;
            if (bins[i] == cur) setup.popup_selected = n;
            n++;
        }
        setup.popup_count = n;
        break;
    }

    case DV_CPU_CORES: {
        const devspec_machine_t *m = pend_machine();
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "CPU Cores");
        UINT32 n = 0;
        for (UINT32 i = 0; i < m->ncores && n < POPUP_MAX_OPTS; i++) {
            setup.popup_opts[n].label[0] = 0;
            str_append_u32(setup.popup_opts[n].label, POPUP_LABEL_MAX, m->cores[i]);
            setup.popup_opts[n].cookie = (UINT8)i;
            n++;
        }
        setup.popup_count = n;
        break;
    }

    case DV_BOOT_TIMEOUT: {
        /* Phoenix BIOS 식 프리셋 — 0 = 즉시 (init 끝나는 즉시 게스트 인계).
         * 1/3/5/10 = 최소 노출 시간.  cookie = 초.  쿠키가 UINT8 (0..255)
         * 라 더 큰 프리셋도 추가 가능하지만 실용 범위 cap. */
        static const UINT8 secs[] = {0, 1, 3, 5, 10};
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Setup Timeout");
        for (UINT32 i = 0; i < sizeof(secs); i++) {
            char tmp[POPUP_LABEL_MAX + 1];
            tmp[0] = 0;
            str_append_u32(tmp, sizeof(tmp), secs[i]);
            str_append(tmp, sizeof(tmp), (secs[i] == 1) ? " second"
                                                        : " seconds");
            str_copy(setup.popup_opts[i].label, POPUP_LABEL_MAX, tmp);
            setup.popup_opts[i].cookie = secs[i];
            if (pending_setup_cfg.post_dwell_sec == secs[i])
                setup.popup_selected = i;
        }
        setup.popup_count = sizeof(secs);
        break;
    }

    case DV_STRETCH_MODE:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Stretch Mode");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Integer");
        setup.popup_opts[0].cookie = STRETCH_MODE_INTEGER;
        /* Least change first: Integer → Fit → Stretch (11-18). */
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Fit");
        setup.popup_opts[1].cookie = STRETCH_MODE_FIT;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "Stretch");
        setup.popup_opts[2].cookie = STRETCH_MODE_STRETCH;
        setup.popup_count = 3;
        setup.popup_selected = EDMON.stretch_mode == STRETCH_MODE_FIT ? 1
                             : EDMON.stretch_mode == STRETCH_MODE_STRETCH ? 2 : 0;
        break;

    case DV_SCALE_CAP:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Scale Cap");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "(auto)");
        setup.popup_opts[0].cookie = SCALE_CAP_AUTO;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "1x");
        setup.popup_opts[1].cookie = SCALE_CAP_1X;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "2x");
        setup.popup_opts[2].cookie = SCALE_CAP_2X;
        str_copy(setup.popup_opts[3].label, POPUP_LABEL_MAX, "3x");
        setup.popup_opts[3].cookie = SCALE_CAP_3X;
        str_copy(setup.popup_opts[4].label, POPUP_LABEL_MAX, "4x");
        setup.popup_opts[4].cookie = SCALE_CAP_4X;
        setup.popup_count = 5;
        setup.popup_selected = (UINT32)EDMON.scale_cap;
        break;

    case DV_AA_ENABLED:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Anti-Aliasing");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Off");
        setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "On");
        setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = EDMON.aa_enabled ? 1 : 0;
        break;

    case DV_CRT_ENABLED:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "CRT Effect");
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Off");
        setup.popup_opts[0].cookie = 0;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "On");
        setup.popup_opts[1].cookie = 1;
        setup.popup_count = 2;
        setup.popup_selected = EDMON.crt_enabled ? 1 : 0;
        break;

    case DV_CRT_SCANLINE:
    case DV_CRT_MASK: {
        crt_strength_t cur;
        const char *title;
        if (dyn == DV_CRT_SCANLINE) { cur = EDMON.crt_scanline; title = "Scanline"; }
        else                        { cur = EDMON.crt_mask;     title = "RGB Mask"; }
        str_copy(setup.popup_title, POPUP_LABEL_MAX, title);
        str_copy(setup.popup_opts[0].label, POPUP_LABEL_MAX, "Off");
        setup.popup_opts[0].cookie = CRT_STRENGTH_OFF;
        str_copy(setup.popup_opts[1].label, POPUP_LABEL_MAX, "Light");
        setup.popup_opts[1].cookie = CRT_STRENGTH_LIGHT;
        str_copy(setup.popup_opts[2].label, POPUP_LABEL_MAX, "Medium");
        setup.popup_opts[2].cookie = CRT_STRENGTH_MEDIUM;
        str_copy(setup.popup_opts[3].label, POPUP_LABEL_MAX, "Strong");
        setup.popup_opts[3].cookie = CRT_STRENGTH_STRONG;
        setup.popup_count = 4;
        setup.popup_selected = (UINT32)cur;
        break;
    }

    default:
        /* 미구현 dyn — popup 안 띄움 */
        return;
    }

    setup.popup_active = (setup.popup_count > 0);
}

/* popup 에서 commit (Enter) — 선택된 cookie 를 pending model 에 적용. */

/* ==================================================================
 * §mach-change (user 12-06) — changing the machine is a decision, not a pick.
 * Machine Class ▶ another class walks New Machine's questions (Manager wizard: Paravirtual Devices (PCI) ·
 * Memory · Video Card · Sound Card), each a notice box (the question · what it means) then its list, and
 * ends with what changes and a Yes/No.  Only Yes changes the working copy; Esc / right click anywhere on
 * the way leaves the machine as it was.  Board (another board of the same class) = the summary only.
 * Not asked: name, disks, FreeDOS — the drives stay; a drive on a VirtIO position the new machine does not
 * have moves to a free IDE position (the guest may need its driver — said in the summary).
 * ================================================================== */
typedef enum { MC_NONE, MC_PV, MC_RAM, MC_VIDEO, MC_SOUND, MC_SUMMARY } mc_step_t;
static struct {
    mc_step_t   step;
    BOOLEAN     noticing;          /* the step's notice box is up — its list comes next */
    BOOLEAN     confirming;        /* the summary's Yes/No is up */
    BOOLEAN     class_change;      /* FALSE = another board of the class (summary only) */
    UINT8       board;             /* machine id */
    BOOLEAN     pv;
    UINT32      ram_mb;
    UINT8       video, sound;
    UINT32      ram_list[POPUP_MAX_OPTS];
    setup_cfg_t was_cfg;           /* the working copy before the summary applied the change */
    topology_t  was_topo;
    BOOLEAN     was_dirty;
} mc;

static const devspec_machine_t *mc_mach(void)
{
    const devspec_machine_t *m = devcfg_machine_by_name(machine_id_name(mc.board));
    return m ? m : &devspec_machines[0];
}
static const devspec_mclass_t *mc_class(void)
{
    INT32 k = devcfg_class_of_machine(mc_mach());
    return &devspec_mclasses[k >= 0 && k < DEVSPEC_CLASS_COUNT ? k : DEVSPEC_CLASS_DEFAULT];
}
static BOOLEAN mc_pci(void) { return mc_mach()->bus == DEVBUS_PCI; }
static UINT8 mc_slot_default(UINT8 cls)
{
    const devspec_machine_t *m = mc_mach();
    for (UINTN i = 0; i < m->nslots; i++) if (m->slots[i].cls == cls) return m->slots[i].def_dev;
    return DEV_NONE;
}
/* the old machine's card in its first slot of this class (DEV_NONE: none / no such slot) */
static UINT8 mc_old_dev(UINT8 cls)
{
    INT32 si = devcfg_slot_of_class(&pending_setup_cfg.devs, cls, 0);
    return si >= 0 ? pending_setup_cfg.devs.slot[si].dev : DEV_NONE;
}
static BOOLEAN mc_fits(UINT8 d) { return d != DEV_NONE && DEVSPEC_DEV_FITS(mc_mach(), d) && (mc.pv || !devspec_devs[d].paravirt); }
/* New Machine's video suggestion for the answer to Paravirtual Devices */
static UINT8 mc_video_suggested(void)
{
    const devspec_mclass_t *c = mc_class();
    if (mc.pv && c->pv_video) return c->pv_video;
    return c->video_dev ? c->video_dev : mc_slot_default(DEVCLS_VIDEO);
}

static void mc_reset(void) { mc.step = MC_NONE; mc.noticing = mc.confirming = FALSE; }

static UINTN mc_nsteps(void) { return mc_pci() ? 4 : 3; }
static UINTN mc_stepno(mc_step_t st) { return (UINTN)st - (mc_pci() ? 0 : 1); }

static void mc_notice(mc_step_t st)
{
    static char title[64], l0[64];
    static const char *lines[4];
    UINT32 n = 0;
    mc.step = st;
    snprintf(title, sizeof title, "Change Machine - %u of %u", (unsigned)mc_stepno(st), (unsigned)mc_nsteps());
    switch (st) {
    case MC_PV:
        lines[n++] = "Use paravirtual devices?";
        lines[n++] = "";
        lines[n++] = "VirtIO, Glide pass-through: today's VM devices.";
        lines[n++] = "Faster, but the guest needs their drivers.";
        break;
    case MC_RAM:
        lines[n++] = "Choose the memory size.";
        lines[n++] = "";
        snprintf(l0, sizeof l0, "The suggested size is what a top %s had.", mc_class()->top);
        lines[n++] = l0;
        break;
    case MC_VIDEO:
        lines[n++] = "Choose the video card.";
        lines[n++] = "";
        lines[n++] = "More cards and every option are in Devices.";
        break;
    default:
        lines[n++] = "Choose the sound card.";
        lines[n++] = "";
        lines[n++] = "More cards and every option are in Devices.";
        break;
    }
    ui_modal_info_lines(title, lines, n, UI_MODAL_LINES_LEFT);
    mc.noticing = TRUE;
    setup.dirty = TRUE;
}

static void mc_add(UINT32 *n, const char *label, const char *mark, UINT8 cookie, BOOLEAN cur)
{
    if (*n >= POPUP_MAX_OPTS) return;
    str_copy(setup.popup_opts[*n].label, POPUP_LABEL_MAX, label);
    if (mark) { str_append(setup.popup_opts[*n].label, POPUP_LABEL_MAX, "  - "); str_append(setup.popup_opts[*n].label, POPUP_LABEL_MAX, mark); }
    setup.popup_opts[*n].cookie = cookie;
    setup.popup_opts[*n].disabled = FALSE;
    if (cur) setup.popup_selected = *n;
    (*n)++;
}

static void mc_open_list(void)
{
    const devspec_machine_t *m = mc_mach();
    const devspec_mclass_t *c = mc_class();
    UINT32 n = 0;
    char a[32], top[48];
    setup.popup_selected = 0;
    switch (mc.step) {
    case MC_PV:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Paravirtual Devices");
        mc_add(&n, "No", "devices of the period", 0, !mc.pv);
        mc_add(&n, "Yes", "VirtIO on, VM-standard cards", 1, mc.pv);
        break;
    case MC_RAM:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Memory");
        snprintf(top, sizeof top, "suggested - a top %s", c->top);
        for (UINT8 i = 0; i < m->nram && n < POPUP_MAX_OPTS; i++) {
            a[0] = 0; fmt_mb(a, sizeof a, m->ram_mb[i]);
            mc.ram_list[n] = m->ram_mb[i];
            mc_add(&n, a, m->ram_mb[i] == c->ram_mb ? top : NULL, (UINT8)n, m->ram_mb[i] == mc.ram_mb);
        }
        break;
    case MC_VIDEO:
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Video Card");
        for (UINT8 d = 1; d < DEV_COUNT; d++)
            if (devspec_devs[d].cls == DEVCLS_VIDEO && !devspec_devs[d].hidden && mc_fits(d))
                mc_add(&n, devspec_devs[d].label, d == mc_video_suggested()
                       ? (mc.pv && c->pv_video ? "suggested - Win9x, XP, Linux" : "suggested - a card of the period") : NULL,
                       d, d == mc.video);
        break;
    default: {
        BOOLEAN onboard = FALSE;
        const machine_def_t *md = machine_def(mc.board);
        onboard = md && md->chipset == MACHINE_CHIPSET_I845_ICH2;
        str_copy(setup.popup_title, POPUP_LABEL_MAX, "Sound Card");
        mc_add(&n, "None", onboard ? "the board's own CT5880 sound stays on" : NULL, DEV_NONE, mc.sound == DEV_NONE);
        for (UINT8 d = 1; d < DEV_COUNT; d++)
            if (devspec_devs[d].cls == DEVCLS_SOUND && !devspec_devs[d].hidden && mc_fits(d))
                mc_add(&n, devspec_devs[d].label, NULL, d, d == mc.sound);
        break;
    }
    }
    setup.popup_count = n;
    setup.popup_dyn = DV_MCHG;
    setup.popup_active = n > 0;
    setup.dirty = TRUE;
}

static void mc_summary(void);

/* Machine Class ▶ another class (class_change) or Board ▶ another board of the class — the flow's start. */
static void mc_begin(UINT8 board, BOOLEAN class_change)
{
    mc_reset();
    mc.board = board;
    mc.class_change = class_change;
    const devspec_machine_t *m = mc_mach();
    /* what the flow offers first: what the machine has now, where the new board takes it (Enter Enter … keeps it) */
    mc.pv = mc_pci() && setup_virtio_on(&pending_setup_cfg);
    {                                                  /* or a VM-world card in it (Glide pass-through without VirtIO) */
        const devspec_machine_t *om = pend_machine();
        for (UINTN si = 0; si < om->nslots && mc_pci(); si++)
            if (pending_setup_cfg.devs.slot[si].dev != DEV_NONE && devspec_devs[pending_setup_cfg.devs.slot[si].dev].paravirt) mc.pv = TRUE;
    }
    mc.ram_mb = m->ram_mb[0];
    for (UINTN i = 0; i < m->nram; i++) if (m->ram_mb[i] <= pending_setup_cfg.ram_mb) mc.ram_mb = m->ram_mb[i];
    UINT8 v = mc_old_dev(DEVCLS_VIDEO), so = mc_old_dev(DEVCLS_SOUND);
    mc.video = mc_fits(v) ? v : mc_video_suggested();
    INT32 ssi = -1;
    for (UINTN i = 0; i < m->nslots; i++) if (m->slots[i].cls == DEVCLS_SOUND) { ssi = (INT32)i; break; }
    mc.sound = so == DEV_NONE || mc_fits(so) ? so : (ssi >= 0 ? m->slots[ssi].def_dev : DEV_NONE);
    if (class_change) mc_notice(mc_pci() ? MC_PV : MC_RAM);
    else              mc_summary();
}

/* A list's pick — the next step's notice, or the summary. */
static void mc_pick(UINT8 cookie)
{
    switch (mc.step) {
    case MC_PV: {
        BOOLEAN on = cookie != 0;
        if (on != mc.pv) {                                 /* another answer: the video suggestion follows it */
            mc.pv = on;
            if (!mc_fits(mc.video) || devspec_devs[mc.video].paravirt != on) mc.video = mc_video_suggested();
            if (mc.sound != DEV_NONE && !mc_fits(mc.sound)) mc.sound = DEV_NONE;
        }
        mc_notice(MC_RAM);
        break;
    }
    case MC_RAM:   if (cookie < POPUP_MAX_OPTS) mc.ram_mb = mc.ram_list[cookie]; mc_notice(MC_VIDEO); break;
    case MC_VIDEO: mc.video = cookie; mc_notice(MC_SOUND); break;
    case MC_SOUND: mc.sound = cookie; mc_summary(); break;
    default: break;
    }
}

/* A drive on a position the changed machine does not have (VirtIO off) → a free IDE position.  Returns the
 * summary lines it adds. */
#define MC_LINES 16                                 /* ui_modal MODAL_LINES_MAX_N */
#define MC_W     54                                 /* a line (ui_modal MODAL_LINE_MAX_W 56, a margin) */
static void mc_line(const char **lines, char buf[][64], UINT32 *n, const char *text)
{
    if (*n >= MC_LINES - 3) return;                  /* the last three: blank · the question (mc_summary) */
    str_copy(buf[*n], 64, text);
    lines[*n] = buf[*n];
    (*n)++;
}
static BOOLEAN mc_ide_used(ide_position_t p)
{
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++) if (pending_topology.hdd[i].present && pending_topology.hdd[i].ide == p) return TRUE;
    for (UINTN i = 0; i < TOPO_MAX_CD; i++)  if (pending_topology.cd[i].present  && pending_topology.cd[i].ide == p)  return TRUE;
    return FALSE;
}
/* «what: was -> now» — on two lines when it does not fit one */
static void mc_change(const char **lines, char buf[][64], UINT32 *n, const char *what, const char *was, const char *now)
{
    char t[160];
    snprintf(t, sizeof t, "%s: %s -> %s", what, was, now);
    if (strlen(t) <= MC_W) { mc_line(lines, buf, n, t); return; }
    snprintf(t, sizeof t, "%s: %s", what, was);      mc_line(lines, buf, n, t);
    snprintf(t, sizeof t, "  -> %s", now);            mc_line(lines, buf, n, t);
}
static void mc_move_drive(ide_position_t *pos, const char *what, const char **lines, char buf[][64], UINT32 *n, BOOLEAN *moved)
{
    if (!(TOPO_POS_IS_VIRTIO(*pos) || TOPO_POS_IS_VSCSI(*pos)) || setup_storage_pos_live(&pending_setup_cfg, *pos)) return;
    char t[96];
    for (int p = IDE_PRIMARY_MASTER; p <= IDE_SECONDARY_SLAVE; p++) {
        if (!setup_ide_channel_on(&pending_setup_cfg, p / 2) || mc_ide_used((ide_position_t)p)) continue;
        snprintf(t, sizeof t, "IDE %s", ide_pos_label((ide_position_t)p));
        mc_change(lines, buf, n, what, ide_pos_label(*pos), t);
        *pos = (ide_position_t)p;
        *moved = TRUE;
        return;
    }
    snprintf(t, sizeof t, "%s at %s: no free IDE place - waits", what, ide_pos_label(*pos));
    mc_line(lines, buf, n, t);
}

/* Apply the choices to the working copy (kept aside), say what changed, ask Yes/No. */
static void mc_summary(void)
{
    static char buf[MC_LINES][64], t[96];
    static const char *lines[MC_LINES];
    UINT32 n = 0;
    mc.step = MC_SUMMARY;
    mc.was_cfg = pending_setup_cfg;
    mc.was_topo = pending_topology;
    mc.was_dirty = pending_dirty;
    const setup_cfg_t *w = &mc.was_cfg;
    const devspec_machine_t *om = devcfg_machine_by_name(machine_id_name(w->machine));

    pend_set_machine(mc.board);                           /* board · CPU · RAM · the cards that still fit */
    if (mc.class_change) {
        dev_slots_t *d = &pending_setup_cfg.devs;
        const devspec_machine_t *m = mc_mach();
        const devspec_mclass_t *c = mc_class();
        pending_setup_cfg.ram_mb = mc.ram_mb;
        if (mc_pci()) pending_setup_cfg.virtio = mc.pv;
        INT32 vs = devcfg_slot_of_class(d, DEVCLS_VIDEO, 0), ss = devcfg_slot_of_class(d, DEVCLS_SOUND, 0);
        INT32 as = devcfg_slot_of_class(d, DEVCLS_ADDON3D, 0), ns = devcfg_slot_of_class(d, DEVCLS_NIC, 0);
        if (vs >= 0) devcfg_set_dev(d, (UINTN)vs, mc.video);
        if (ss >= 0) devcfg_set_dev(d, (UINTN)ss, mc.sound);
        for (UINTN si = 0; si < m->nslots; si++)           /* No: no VM-world card stays (as VirtIO ▶ Off) */
            if (!mc.pv && d->slot[si].dev != DEV_NONE && devspec_devs[d->slot[si].dev].paravirt && (INT32)si != vs)
                devcfg_set_dev(d, si, m->slots[si].def_dev);
        if (mc.pv) {                                       /* Yes: the class's VM-world cards only where the slot is empty —
                                                            * a card the machine has and the board takes stays (a Win98 NE2000) */
            if (as >= 0 && c->pv_addon3d && d->slot[as].dev == DEV_NONE) devcfg_set_dev(d, (UINTN)as, c->pv_addon3d);
            if (ns >= 0 && c->pv_nic && d->slot[ns].dev == DEV_NONE) devcfg_set_dev(d, (UINTN)ns, c->pv_nic);
        }
    }

    /* what changed */
    snprintf(t, sizeof t, "Board: %s", mc_mach()->label); mc_line(lines, buf, &n, t);
    if (w->cpu_model != pending_setup_cfg.cpu_model) {
        mc_change(lines, buf, &n, "CPU", devspec_cpus[w->cpu_model].label, devspec_cpus[pending_setup_cfg.cpu_model].label);
    }
    if (w->ram_mb != pending_setup_cfg.ram_mb) {
        char a[24] = "", b[24] = "";
        fmt_mb(a, sizeof a, w->ram_mb); fmt_mb(b, sizeof b, pending_setup_cfg.ram_mb);
        snprintf(t, sizeof t, "Memory: %s -> %s", a, b); mc_line(lines, buf, &n, t);
    }
    if (setup_virtio_on(w) != setup_virtio_on(&pending_setup_cfg)) {
        snprintf(t, sizeof t, "VirtIO: %s", setup_virtio_on(&pending_setup_cfg) ? "On" : "Off"); mc_line(lines, buf, &n, t);
    }
    const devspec_machine_t *nm = mc_mach();
    for (UINTN si = 0; si < nm->nslots; si++) {            /* a slot whose card is not the one it had */
        UINT8 now = pending_setup_cfg.devs.slot[si].dev, was = DEV_NONE;
        if (om) for (UINTN k = 0; k < om->nslots; k++)
            if (str_eq(om->slots[k].name, nm->slots[si].name)) was = w->devs.slot[k].dev;
        if (now == was) continue;
        mc_change(lines, buf, &n, nm->slots[si].label, was ? devspec_devs[was].label : "None", now ? devspec_devs[now].label : "None");
    }
    if (om) for (UINTN k = 0; k < om->nslots; k++) {      /* a card whose slot the new board does not have */
        UINT8 was = w->devs.slot[k].dev;
        BOOLEAN has = FALSE;
        for (UINTN si = 0; si < nm->nslots; si++) if (str_eq(om->slots[k].name, nm->slots[si].name)) has = TRUE;
        if (has || was == DEV_NONE) continue;
        mc_change(lines, buf, &n, om->slots[k].label, devspec_devs[was].label, "(not on this board)");
    }
    if (machine_def(mc.board) && machine_def(mc.board)->post_needs_jit && pending_setup_cfg.exec_engine == 2)
        mc_line(lines, buf, &n, "Engine: this board needs Hybrid or JIT to start");    /* §post-jit */
    BOOLEAN moved = FALSE;
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++)
        if (pending_topology.hdd[i].present) mc_move_drive(&pending_topology.hdd[i].ide, "Hard disk", lines, buf, &n, &moved);
    for (UINTN i = 0; i < TOPO_MAX_CD; i++)
        if (pending_topology.cd[i].present) mc_move_drive(&pending_topology.cd[i].ide, cd_type_label(pending_topology.cd[i].type), lines, buf, &n, &moved);
    if (moved) mc_line(lines, buf, &n, "  (the OS may need the IDE driver to start)");
    if (n >= MC_LINES - 3) { str_copy(buf[n - 1], 64, "  ... and more (Devices shows them all)"); }
    str_copy(buf[n], 64, "");                                                  lines[n] = buf[n]; n++;
    str_copy(buf[n], 64, "Change the machine?  Applies after Save & Reset."); lines[n] = buf[n]; n++;
    ui_modal_confirm_lines(mc.class_change ? "Change Machine - Summary" : "Change Board", lines, n);
    mc.confirming = TRUE;
    setup.dirty = TRUE;
}

/* ==================================================================
 * §rom-ask (user 2027-01-02) — a board or card that needs a ROM file is taken together with the file.
 * The pick that makes a ROM needed (Board · Machine Class · a card · Video BIOS ▶ Card ROM) opens the Picker at once; without a
 * file chosen the whole pick is undone, so no machine is left waiting for a ROM.  Save asks too for a board / video ROM that is
 * missing already (an older or hand-written SETUP.INI): such a machine would quietly start as another one.
 * ================================================================== */
static struct {
    BOOLEAN     on, save;
    UINT32      done;                    /* bit 0 = the board · bit 1 + si = a slot: answered */
    char        label[40];               /* save: the Save & Exit action to go on with */
    setup_cfg_t was_cfg;
    topology_t  was_topo;
    BOOLEAN     was_dirty;
} rg;
static void rom_ask_begin(const setup_cfg_t *was, const topology_t *topo, BOOLEAN dirty);
/* Every frame: a notice box closed → its list; the summary answered → keep or put the machine back. */
static void mc_tick(void)
{
    if (mc.noticing && !ui_modal_is_visible()) {
        mc.noticing = FALSE;
        if (ui_modal_was_cancelled()) { mc_reset(); setup.dirty = TRUE; return; }
        mc_open_list();
    }
    if (mc.confirming && !ui_modal_is_visible()) {
        mc.confirming = FALSE;
        if (ui_modal_was_cancelled()) {                    /* No / Esc / right click — as it was */
            pending_setup_cfg = mc.was_cfg;
            pending_topology = mc.was_topo;
            pending_dirty = mc.was_dirty;
            build_slot_forms();
        } else {
            rom_ask_begin(&mc.was_cfg, &mc.was_topo, mc.was_dirty);    /* §rom-ask — No file = the machine as it was */
            pending_touched();
            build_slot_forms();
            if (!rg.on) ui_toast_show("Machine changed - Save & Reset to start it");
        }
        mc_reset();
        setup.dirty = TRUE;
    }
}

static void invoke_saveexit_action(const char *label);
static void picker_file_tools(void);

static char g_rom_last[sizeof pending_setup_cfg.sysrom_ref];   /* the ROM file picked last */
static void rom_picker_open(UINT16 dyn)
{
    static char title[80];
    const char *ref;
    str_copy(title, sizeof title, "Select ROM File: ");
    if (dyn == DV_SYSROM_FILE) {
        str_append(title, sizeof title, pend_machine()->short_label);
        ref = pending_setup_cfg.sysrom_ref;
    } else {
        UINT8 d = pending_setup_cfg.devs.slot[dyn - DV_ROM_FIRST].dev;
        str_append(title, sizeof title, devspec_devs[d].label);
        ref = setup_cfg_rom_ref(&pending_setup_cfg, d);
    }
    if (!ref[0]) ref = g_rom_last;                         /* the next ROM is mostly in the same folder */
    ui_picker_open(title, PICKER_FILTER_ROM, dyn, ref);
    ui_picker_set_has_media(rom_builtin(dyn));             /* the third button = «Use Built-in ROM» — there is no clearing */
    picker_file_tools();
    setup.dirty = TRUE;
}
/* The next ROM to ask for, 0 = none. */
static UINT16 rom_ask_next(void)
{
    const setup_cfg_t *c = &pending_setup_cfg, *w = &rg.was_cfg;
    if (cfg_needs_sysrom(c) && !(rg.done & 1u)) {
        if (rg.save ? !c->sysrom_ref[0] && !rom_builtin(DV_SYSROM_FILE) : c->machine != w->machine) return DV_SYSROM_FILE;
    }
    for (UINTN si = 0; si < pend_machine()->nslots; si++) {
        const UINT16 dyn = (UINT16)(DV_ROM_FIRST + si);
        const UINT8 d = c->devs.slot[si].dev;
        if (!cfg_slot_needs_rom(c, si) || (rg.done >> (si + 1) & 1u) || setup_cfg_rom_ref(c, d)[0]) continue;
        if (rg.save ? dev_has_video_bios(d) && !rom_builtin(dyn)
                    : !(c->machine == w->machine && w->devs.slot[si].dev == d && cfg_slot_needs_rom(w, si))) return dyn;
    }
    return 0;
}
_Static_assert(DEVSPEC_SLOT_MAX < 31, "rg.done is 32 bits");
static void rom_ask_answered(UINT16 dyn) { rg.done |= dyn == DV_SYSROM_FILE ? 1u : 1u << (dyn - DV_ROM_FIRST + 1); }
/* The pick is in the working copy; was = before it. */
static void rom_ask_begin(const setup_cfg_t *was, const topology_t *topo, BOOLEAN dirty)
{
    rg.save = FALSE; rg.done = 0;
    rg.was_cfg = *was; rg.was_topo = *topo; rg.was_dirty = dirty;
    if (cfg_needs_sysrom(&pending_setup_cfg) && pending_setup_cfg.machine != was->machine)
        pending_setup_cfg.sysrom_ref[0] = 0;               /* another board's ROM */
    rg.on = rom_ask_next() != 0;
}
static void rom_ask_cancel(void)
{
    if (!rg.on) return;
    rg.on = FALSE;
    setup.dirty = TRUE;
    if (rg.save) { ui_toast_show("Not saved - a ROM file is missing"); return; }
    pending_setup_cfg = rg.was_cfg;
    pending_topology  = rg.was_topo;
    pending_touched();                                     /* the pick had gone live already */
    pending_dirty = rg.was_dirty;
    build_slot_forms();
    ui_toast_show("No ROM file chosen - nothing changed");
}
static void rom_ask_tick(void)
{
    if (!rg.on || ui_picker_is_active() || ui_modal_is_visible()) return;
    const UINT16 dyn = rom_ask_next();
    if (dyn) { rom_picker_open(dyn); return; }
    rg.on = FALSE;
    build_slot_forms();
    if (rg.save) invoke_saveexit_action(rg.label);
    else if (rg.was_cfg.machine != pending_setup_cfg.machine) ui_toast_show("Machine changed - Save & Reset to start it");
    setup.dirty = TRUE;
}
/* Is the picked file one the device can use?  FALSE = said why, the Picker stays. */
static BOOLEAN rom_file_fits(UINT16 dyn, const char *ref)
{
    char p[512];
    UINT8 h[2] = { 0, 0 };
    if (EFI_ERROR(fs_ref_host_path(ref, p, sizeof p))) return TRUE;      /* cannot look: as before */
    FILE *f = fopen(p, "rb");
    if (!f) return TRUE;
    size_t got = fread(h, 1, 2, f);
    long sz = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
    fclose(f);
    if (dyn == DV_SYSROM_FILE) {
        if (sz == 65536 || sz == 131072 || sz == 262144) return TRUE;
        modal_wrapped("ROM File", "Not a system BIOS ROM: it has to be 64, 128 or 256 KB.");
        return FALSE;
    }
    const UINT8 d = pending_setup_cfg.devs.slot[dyn - DV_ROM_FIRST].dev;
    if (dev_has_video_bios(d) && !(got == 2 && h[0] == 0x55 && h[1] == 0xAA)) {
        modal_wrapped("ROM File", "Not a video BIOS ROM: it does not begin with the mark every card ROM has (55 AA).");
        return FALSE;
    }
    if ((d == DEV_SBAWE32 || d == DEV_SBAWE64) && sz != 1048576) {
        modal_wrapped("ROM File", "Not the card's sample ROM: it has to be 1 MB.");
        return FALSE;
    }
    return TRUE;
}

static void popup_commit_pick(void);
static void popup_commit(void)
{
    static setup_cfg_t was; static topology_t topo;
    const BOOLEAN dirty = pending_dirty;
    was = pending_setup_cfg; topo = pending_topology;
    popup_commit_pick();
    if (mc.step == MC_NONE && !rg.on) rom_ask_begin(&was, &topo, dirty);     /* a machine change asks after its Yes (mc_tick) */
}

static void popup_commit_pick(void)
{
    if (setup.popup_selected >= setup.popup_count) return;
    UINT8 cookie = setup.popup_opts[setup.popup_selected].cookie;

    if (setup.popup_dyn == DV_MCHG) { mc_pick(cookie); return; }   /* §mach-change */
    if (setup.popup_dyn == DV_MACRO_ENABLE) {                       /* live — the setting and the engine */
        if (pending_setup_cfg.macro_enabled != (cookie != 0)) { pending_setup_cfg.macro_enabled = cookie != 0; pending_touched(); }
        if (macro_engine_up() && macro_enabled() != (cookie != 0)) macro_set_enabled(cookie != 0);
        return;
    }
    if (setup.popup_dyn >= DV_VCAP_FIRST && setup.popup_dyn <= DV_VCAP_LAST) {   /* §vidcap — live */
        UINT8 *f = vcap_field(setup.popup_dyn);
        if (*f != cookie) { *f = cookie; pending_touched(); }
        return;
    }

    if (DV_IS_SLOT(setup.popup_dyn)) {
        UINTN si = (UINTN)(setup.popup_dyn - DV_SLOT_FIRST);
        dev_slots_t *d = &pending_setup_cfg.devs;
        if (si >= pend_machine()->nslots || d->slot[si].dev == cookie) return;
        UINT8 g = devspec_devs[cookie].group;
        INT32 other = g ? devcfg_slot_of_group(d, g) : -1;
        if (other >= 0 && (UINTN)other != si) {
            static char why[160];
            str_copy(why, sizeof why, "Only one card of this family can be fitted - ");
            str_append(why, sizeof why, pend_machine()->slots[other].label);
            str_append(why, sizeof why, " already has one.");
            modal_wrapped("Slot", why);
            return;
        }
        devcfg_set_dev(d, si, cookie);
        pending_touched();
        build_slot_forms();               /* the device's option rows change with it */
        {   /* a COM/LPT device is a cable — plugged / pulled at once */
            UINT8 cls = pend_machine()->slots[si].cls;
            if (cls == DEVCLS_COM || cls == DEVCLS_LPT) machine_port_devices_sync();
        }
        return;
    }
    if (DV_IS_OPT(setup.popup_dyn)) {
        UINTN si = g_optdv[setup.popup_dyn - DV_OPT_FIRST].si, p = g_optdv[setup.popup_dyn - DV_OPT_FIRST].p;
        UINT8 oid = devspec_devs[pending_setup_cfg.devs.slot[si].dev].opts[p];
        if (opt_is_prt_host(oid)) {
            if (cookie == 0xFE) return;
            if (prt_host_id_at(cookie, opt_text_slot(si, p), DEVSPEC_TEXT_LEN)) {
                pending_touched();
                build_slot_forms();
                machine_port_devices_sync();      /* a cable device: live */
            }
            return;
        }
        if (opt_is_com_host(oid)) {
            char *t = opt_text_slot(si, p);
            if (cookie == 0xFE) return;
            const char *id = cookie == 0xFF ? "" : cookie == 0xFD ? COM_PASS_AUTO : cookie < g_com_n ? g_com_l[cookie].id : t;
            for (UINTN s2 = 0; id[0] && cookie != 0xFD && s2 < pend_machine()->nslots; s2++)
                if (s2 != si && pending_setup_cfg.devs.slot[s2].dev == DEV_HOST_SERIAL &&
                    str_eq(devcfg_text(&pending_setup_cfg.devs, (INT32)s2, DEVOPT_COM_HOST), id)) {
                    static char why[120];
                    str_copy(why, sizeof why, pend_machine()->slots[s2].label);
                    str_append(why, sizeof why, " is connected to it already.  One port of this computer goes to one "
                                                "COM port.");
                    modal_wrapped("Host Port", why);
                    return;
                }
            BOOLEAN denied = cookie < g_com_n && g_com_l[cookie].denied;
            str_copy(t, DEVSPEC_TEXT_LEN, id);
            pending_touched();
            build_slot_forms();
            machine_port_devices_sync();          /* a cable: live */
            if (denied) {
                static char msg[260];
                str_copy(msg, sizeof msg, "This user may not open ");
                str_append(msg, sizeof msg, g_com_l[cookie].node);
                str_append(msg, sizeof msg, ".  On most Linux systems the group «dialout» (Arch, openSUSE: «uucp») may: "
                                            "add yourself to it, then log out and in again.");
                modal_wrapped("Host Port", msg);
            }
            return;
        }
        if (opt_is_jack(oid)) { jack_apply(opt_text_slot(si, p), DEVSPEC_TEXT_LEN, cookie); return; }
        if (opt_is_nic_text(oid)) {
            char *t = opt_text_slot(si, p);
            const UINTN cap = DEVSPEC_TEXT_LEN;
            if (oid == DEVOPT_NIC_BACKEND) {
                if (cookie == 0) str_copy(t, cap, "nat");
                else if (cookie == 1) str_copy(t, cap, "bridge");
                else {
                    /* the cookie's interface name is the popup label after "Bridge: " */
                    for (UINT32 i = 0; i < setup.popup_count; i++)
                        if (setup.popup_opts[i].cookie == cookie) {
                            str_copy(t, cap, "bridge:");
                            str_append(t, cap, setup.popup_opts[i].label + 8);
                        }
                }
            } else if (oid == DEVOPT_NIC_IPX) {
                if (cookie == 0) str_copy(t, cap, "off");
                else if (cookie == 1) str_copy(t, cap, "server");
                else {
                    g_input_dyn = setup.popup_dyn; g_input_kind = cookie == 2 ? 1 : 2;
                    ui_modal_input(cookie == 2 ? "IPX Server Port" : "IPX Server (host[:port])",
                                   cookie == 2 ? "213" : (strncmp(t, "server", 6) && strcmp(t, "off") ? t : ""),
                                   cookie == 2 ? 5 : 60);
                    return;
                }
            } else {
                if (cookie == 0) str_copy(t, cap, "auto");
                else {
                    g_input_dyn = setup.popup_dyn; g_input_kind = 3;
                    ui_modal_input("MAC Address (xx:xx:xx:xx:xx:xx)", strcmp(t, "auto") ? t : "52:54:00:", 17);
                    return;
                }
            }
            pending_touched();
            build_slot_forms();
            return;
        }
        pending_setup_cfg.devs.slot[si].ch[p] = cookie;
        pending_touched();
        build_slot_forms();               /* conflict marks / help follow the new value */
        {   /* a COM/LPT device's options are live like its cable (the printer's paper) */
            UINT8 cls = pend_machine()->slots[si].cls;
            if (cls == DEVCLS_COM || cls == DEVCLS_LPT) machine_port_devices_sync();
        }
        return;
    }
    if (setup.popup_dyn == DV_MON_HOST1 || setup.popup_dyn == DV_MON_HOST2) {
        char *spec = pending_setup_cfg.mon[setup.popup_dyn == DV_MON_HOST2 ? 1 : 0].host;
        UINTN cap = sizeof pending_setup_cfg.mon[0].host;
        if (cookie == 0xFE) return;                       /* keep the pinned-but-absent one */
        if (cookie == 0xFD)      str_copy(spec, cap, "none");
        else if (cookie == 0xFF) spec[0] = 0;
        else {
            static display_cand_t cand[8];
            int nc = host_display_outputs(cand, 8);
            if (cookie < nc) display_pref_make(spec, cap, &cand[cookie]);
        }
        pending_touched();
        build_slot_forms();                               /* ▶ Settings row comes / goes */
        return;
    }

    switch (setup.popup_dyn) {
    case DV_ONB_SERIAL:
        pending_setup_cfg.serial_enabled = cookie != 0;
        pending_touched();
        break;
    case DV_ONB_PARALLEL:
        pending_setup_cfg.parallel_enabled = cookie != 0;
        pending_touched();
        break;
    case DV_ONB_USB:
        pending_setup_cfg.usb_controller = cookie != 0;
        pending_touched();
        break;
    case DV_USB2_CARD:
        pending_setup_cfg.usb2_card = cookie != 0;
        pending_touched();
        break;
    case DV_ONB_AUDIO:
        pending_setup_cfg.onboard_audio = cookie != 0;
        pending_touched();
        build_slot_forms();            /* Devices ▶ Audio gains / loses its Onboard Audio rows */
        break;
    case DV_OB_MIC:  jack_apply(pending_setup_cfg.onboard_mic_in,  sizeof pending_setup_cfg.onboard_mic_in,  cookie); break;
    case DV_OB_LINE: jack_apply(pending_setup_cfg.onboard_line_in, sizeof pending_setup_cfg.onboard_line_in, cookie); break;
    case DV_IDE_PM: ide_apply_cookie(IDE_PRIMARY_MASTER,   cookie); break;
    case DV_IDE_PS: ide_apply_cookie(IDE_PRIMARY_SLAVE,    cookie); break;
    case DV_IDE_SM: ide_apply_cookie(IDE_SECONDARY_MASTER, cookie); break;
    case DV_IDE_SS: ide_apply_cookie(IDE_SECONDARY_SLAVE,  cookie); break;
    case DV_VIRTIO_BLK1: case DV_VIRTIO_BLK2: case DV_VIRTIO_BLK3: case DV_VIRTIO_BLK4:
    case DV_VSCSI_T1: case DV_VSCSI_T2: case DV_VSCSI_T3: case DV_VSCSI_T4:
        if (setup_storage_pos_live(&pending_setup_cfg, dv_ide_pos(setup.popup_dyn)))
            ide_apply_cookie(dv_ide_pos(setup.popup_dyn), cookie);
        break;
    case DV_STC_IDE:                   /* §stor-ctl — the drives stay at their positions (unseen while off) */
        pending_setup_cfg.ide_channels = cookie;
        pending_touched();
        break;
    case DV_STC_VBLK:
        pending_setup_cfg.virtio_blk_n = cookie;
        pending_touched();
        break;
    case DV_STC_VSCSI:
        pending_setup_cfg.virtio_scsi_n = cookie;
        pending_touched();
        break;
    case DV_VIRTIO:
        virtio_switch(cookie != 0);
        break;
    case DV_IVSHMEM:                    /* §v4 — the details (Devices ▶ Host Connection) stay as they are */
        pending_setup_cfg.ivshmem = cookie != 0;
        pending_touched();
        break;
    case DV_IVSH_MODE:
        pending_setup_cfg.ivshmem_mode = cookie;
        pending_touched();
        break;
    case DV_IVSH_SIZE:
        if (setup.popup_opts[setup.popup_selected].disabled) {
            char m[160];
            snprintf(m, sizeof m, "Does not fit: this board has %u MB of PCI memory below 4 GB left for it "
                     "(a 32-bit guest cannot use more).", (unsigned)(ivshmem_window_left() >> 20));
            modal_wrapped("Shared Memory Size", m);
            break;
        }
        pending_setup_cfg.ivshmem_mb = (UINT16)(1u << cookie);
        pending_touched();
        break;
    case DV_IVSH_VECTORS:
        pending_setup_cfg.ivshmem_vectors = (UINT8)(1u << cookie);
        pending_touched();
        break;

    case DV_USB_PORT1: case DV_USB_PORT2: case DV_USB_PORT3: case DV_USB_PORT4:
    case DV_USB_PORT5: case DV_USB_PORT6: case DV_USB_PORT7: case DV_USB_PORT8:
        usb_port_apply((UINT32)TOPO_POS_USB_INDEX(dv_ide_pos(setup.popup_dyn)), cookie);
        break;

    case DV_HDD_SRC_PM: case DV_HDD_SRC_PS: case DV_HDD_SRC_SM: case DV_HDD_SRC_SS:
    case DV_HDD_SRC_U1: case DV_HDD_SRC_U2: case DV_HDD_SRC_U3: case DV_HDD_SRC_U4:
    case DV_HDD_SRC_U5: case DV_HDD_SRC_U6: case DV_HDD_SRC_U7: case DV_HDD_SRC_U8:
    case DV_HDD_SRC_V1: case DV_HDD_SRC_V2: case DV_HDD_SRC_V3: case DV_HDD_SRC_V4:
    case DV_HDD_SRC_S1: case DV_HDD_SRC_S2: case DV_HDD_SRC_S3: case DV_HDD_SRC_S4: {
        if (usb_src_port(setup.popup_dyn) >= 0) { usb_src_apply((UINT32)usb_src_port(setup.popup_dyn), cookie); break; }
        ide_position_t pos = dv_ide_pos(setup.popup_dyn);
        setup.src_pos = pos;
        if (cookie == COOKIE_SRC_EMPTY) {
            hdd_set_empty(pos);
        } else if (cookie == COOKIE_SRC_PASS) {
            setup.popup_chain = DV_HDD_PASS;          /* opened once this popup closes */
        } else if (cookie == COOKIE_SRC_NEW) {
            /* §save-picker — where first (the Disk Pool unless another volume is chosen),
             * then the size (that volume's free space), then the name. */
            static char title[64];
            str_copy(title, sizeof title, "New Disk Image - Choose Its Folder: ");
            str_append(title, sizeof title, ide_pos_label(pos));
            ui_picker_open_save(title, PICKER_FILTER_DISK, DV_HDD_NEW, "pool:/");
            picker_file_tools();
        } else {
            /* Hard disk images live in the shared pool (DESIGN-INSTALL-LAYOUT.md) — the
             * Picker opens there (its first volume), on the current image when there is
             * one; an image on another volume opens on that volume. */
            static char ref[TOPO_PATH_MAX + 16];
            const hdd_slot_t *h = hdd_at(pos);
            if (h && h->id_type == HDD_IDENTITY_IMAGE && disk_image_is_ref(h->image))
                str_copy(ref, sizeof ref, h->image);
            else {
                str_copy(ref, sizeof ref, "pool:/");
                if (h && h->id_type == HDD_IDENTITY_IMAGE) str_append(ref, sizeof ref, h->image);
            }
            static char title[64];
            str_copy(title, sizeof title, "Select Disk Image: ");
            str_append(title, sizeof title, ide_pos_label(pos));
            ui_picker_open(title, PICKER_FILTER_DISK, setup.popup_dyn, ref);
            picker_file_tools();
        }
        break;
    }

    case DV_CD_MEDIA_PM: case DV_CD_MEDIA_PS: case DV_CD_MEDIA_SM: case DV_CD_MEDIA_SS:
    case DV_CD_MEDIA_V1: case DV_CD_MEDIA_V2: case DV_CD_MEDIA_V3: case DV_CD_MEDIA_V4: {
        const INT32 i = cd_slot_index(dv_ide_pos(setup.popup_dyn));
        if (i < 0) break;
        if (cookie == COOKIE_CDM_IMAGE) open_media_picker(setup.popup_dyn);
        else cd_media_set(i, cookie == COOKIE_CDM_NONE);
        break;
    }

    case DV_HDD_NEW: {
        /* §new-disk — made in the pool once named (an empty file the guest partitions) and put in
         * the slot like a picked image: the slot change is a reboot item, the file is not.
         * Leaving Setup without saving keeps the file; the Picker then lists it. */
        if (cookie == NEW_DISK_OTHER) {             /* §disk-sizes — typed; new_disk_tick takes it */
            static char def[24];
            mgr_size_text(new_disk_class()->disk_mb, def, sizeof def);
            g_new_disk_pos = setup.src_pos;
            ui_modal_input("Size: 340 MB, 80 GB, ...", def, 15);
            g_new_disk_size_asking = TRUE;
            break;
        }
        if (cookie >= new_disk_class()->ndisk_sizes) break;
        if (setup.popup_opts[setup.popup_selected].disabled) {
            modal_wrapped("New Disk Image", "Not enough free space on that volume.");
            break;
        }
        g_new_disk_mb  = new_disk_class()->disk_sizes[cookie];
        g_new_disk_pos = setup.src_pos;
        new_disk_ask_name();
        break;
    }

    case DV_HDD_PASS:
        if (cookie_is_mbr(cookie)) {
            UINT8 hd_idx; cookie_decode_mbr(cookie, &hd_idx);
            static char why[200];
            if (passthrough_block_reason(hd_idx, setup.src_pos, why, sizeof why)) {
                modal_wrapped("Disk In Use", why);     /* refused — it stays where it is */
                break;
            }
            /* §pass-warn (2026-11-24 user): a GPT / too-big disk for this machine's class — asked first */
            const devspec_machine_t *bm = devcfg_machine_by_name(machine_id_name(pending_setup_cfg.machine));
            INT32 cls = bm ? devcfg_class_of_machine(bm) : -1;
            static char whyw[320];
            char brief[40];
            const char *usb = getenv("OSA_FROM_USB");
            if (cls >= 0 && cls < DEVSPEC_CLASS_COUNT &&
                pass_warn(&devspec_mclasses[cls], host_disk_get(hd_idx), TOPO_POS_IS_USB(setup.src_pos), whyw, sizeof whyw, brief, sizeof brief)) {
                pass_warn_ask(setup.src_pos, hd_idx, whyw);
                break;
            }
            if (usb && *usb == '1') {                  /* §bm-install — a machine on the boot USB: allowed, said first */
                snprintf(whyw, sizeof whyw, "%s", PASS_USB_WARN);
                pass_warn_ask(setup.src_pos, hd_idx, whyw);
                break;
            }
            hdd_set_passthrough(setup.src_pos, hd_idx);
        }
        break;

    case DV_BOOT_1ST: case DV_BOOT_2ND: case DV_BOOT_3RD: {
        UINT32 idx = (UINT32)(setup.popup_dyn - DV_BOOT_1ST);
        if (idx >= BOOT_CFG_MAX_ENTRIES) break;
        if (idx >= pending_boot_cfg.priority_count) {
            for (UINT32 i = pending_boot_cfg.priority_count; i <= idx; i++)
                pending_boot_cfg.priority[i] = (UINT8)0xFF;
            pending_boot_cfg.priority_count = (UINT8)(idx + 1);
        }
        pending_boot_cfg.priority[idx] = cookie;
        /* priority_count 정리 — trailing 0xFF 제거 */
        while (pending_boot_cfg.priority_count > 0 &&
               pending_boot_cfg.priority[pending_boot_cfg.priority_count - 1] == 0xFF)
            pending_boot_cfg.priority_count--;
        pending_touched();
        break;
    }

    case DV_USB_AUTO_MOUNT:
        pending_setup_cfg.usb_auto_mount  = (cookie != 0);
        pending_touched();
        break;
    case DV_USB_AUTO_FLOPPY:
        pending_setup_cfg.usb_auto_floppy = (cookie != 0);
        pending_touched();
        break;
    case DV_USB_AUTO_CD:
        pending_setup_cfg.usb_auto_cd     = (cookie != 0);
        pending_touched();
        break;
    case DV_PCSPK_ENABLED:
        pending_setup_cfg.pcspk_enabled   = (cookie != 0);
        pending_touched();
        break;
    case DV_VIDEO_MONITOR:
        pending_setup_cfg.video_monitor = cookie ? 1 : 0;
        pending_touched();
        break;
    case DV_VIDEO2_MONITOR:                      /* Video Card takes the other one */
        if (cookie == 0xFF) break;               /* (no card) */
        pending_setup_cfg.video_monitor = cookie ? 0 : 1;
        pending_touched();
        break;
    case DV_MON_MODEL:
    case DV_MON2_MODEL: {                        /* §mon-model — the model of the monitor that card is on */
        if (cookie == 0xFF || cookie == 0xFE) break;          /* (no card) · the file, unchanged */
        UINT32 mon = CARD_MON_IDX(pending_setup_cfg, setup.popup_dyn == DV_MON2_MODEL ? 1u : 0u);
        if (cookie == 0xFD) {                                 /* EDID File... — the Picker, at the current file */
            const char *v = GUEST_MON_EDID(pending_setup_cfg, mon);
            int is_ref = 0;
            for (const char *q = v; q[0] && q[1]; q++) if (q[0] == ':' && q[1] == '/') { is_ref = 1; break; }
            ui_picker_open(mon ? "Select EDID File: Monitor-2" : "Select EDID File: Monitor-1", PICKER_FILTER_EDID,
                           setup.popup_dyn, is_ref ? v : "");
            picker_file_tools();
            setup.dirty = TRUE;
            break;
        }
        const char *name = cookie == 0xFC ? MONITOR_HOST : monitor_model_at(cookie)->name;
        if (mon == 1) str_copy(pending_setup_cfg.monitor2_edid, sizeof pending_setup_cfg.monitor2_edid, name);
        else {
            /* Monitor-2 «the same as Monitor-1» stays what it was when Monitor-1 changes */
            if (!pending_setup_cfg.monitor2_edid[0] && devcfg_video2_present(&pending_setup_cfg.devs))
                str_copy(pending_setup_cfg.monitor2_edid, sizeof pending_setup_cfg.monitor2_edid,
                         pending_setup_cfg.monitor_edid[0] ? pending_setup_cfg.monitor_edid : MONITOR_MODEL_DEFAULT);
            str_copy(pending_setup_cfg.monitor_edid, sizeof pending_setup_cfg.monitor_edid, name);
        }
        pending_touched();
        break;
    }
    case DV_PCSPK_BACKEND:
        pending_setup_cfg.pcspk_backend   = cookie;
        pending_touched();
        break;
    case DV_PCSPK_PREFER:
        pending_setup_cfg.pcspk_prefer_host = cookie != 0;
        pending_touched();
        break;
    case DV_USB_KBD_PS2:   pending_setup_cfg.usb_kbd_ps2   = cookie != 0; pending_touched(); if (!cookie) usb_role_ask(0); break;
    case DV_USB_MOUSE_PS2: pending_setup_cfg.usb_mouse_ps2 = cookie != 0; pending_touched(); if (!cookie) usb_role_ask(1); break;
    case DV_USB_PRINTER:   pending_setup_cfg.usb_printer   = cookie != 0; pending_touched(); break;
    case DV_PS2_KBD:
    case DV_PS2_MOUSE: {
        char *id = setup.popup_dyn == DV_PS2_MOUSE ? pending_setup_cfg.ps2_mouse_dev : pending_setup_cfg.ps2_kbd_dev;
        if (cookie == 0xFE) break;
        if (cookie == 0xFF) id[0] = 0;
        else {
            static host_input_dev_t idv[16];
            int ni = host_input_devices(setup.popup_dyn == DV_PS2_MOUSE, idv, 16);
            if (cookie < ni) str_copy(id, sizeof pending_setup_cfg.ps2_kbd_dev, idv[cookie].id);
        }
        pending_touched();
        break;
    }
    case DV_MOUSE_SPEED: pending_setup_cfg.mouse_speed = cookie < 5 ? (UINT8)cookie : 0; pending_touched(); break;
    case DV_POINTER_SPEED: pending_setup_cfg.pointer_speed = cookie <= 8 ? (INT8)(cookie - 4) : 0; pending_touched(); break;
    case DV_MOUSE_ACCEL:   pending_setup_cfg.mouse_accel = cookie ? 1 : 0; pending_touched(); break;
    case DV_MOUSE_RATE: {
        static const UINT16 rates[] = { SETUP_MOUSE_RATE_AUTO, SETUP_MOUSE_RATE_GUEST, 10, 20, 40, 60, 80, 100, 200 };
        if (cookie < sizeof rates / sizeof rates[0]) pending_setup_cfg.mouse_rate = rates[cookie];
        pending_touched();
        break;
    }
    case DV_AUDIO_OUT:
    case DV_AUDIO_IN: {
        char *id = setup.popup_dyn == DV_AUDIO_IN ? pending_setup_cfg.audio_in : pending_setup_cfg.audio_out;
        UINTN cap = sizeof pending_setup_cfg.audio_out;
        if (cookie == 0xFE) break;
        char was[sizeof pending_setup_cfg.audio_out];
        str_copy(was, sizeof was, id);
        if (cookie == 0xFF)      id[0] = 0;
        else if (cookie == 0xFD) str_copy(id, cap, "none");
        else {
            static host_audio_dev_t ad[16];
            int na = host_audio_devices(setup.popup_dyn == DV_AUDIO_IN, ad, 16);
            if (cookie < na) str_copy(id, cap, ad[cookie].id);
        }
        if (!no_machine() && !str_eq(was, id)) {          /* §out-live */
            setup_cfg_set_live(&pending_setup_cfg);
            if (setup.popup_dyn == DV_AUDIO_IN) host_audio_in_rescan();
            else if (!audio_output_switch()) {
                str_copy(id, cap, was);                   /* the sound goes on where it was */
                setup_cfg_set_live(&pending_setup_cfg);
                (void)audio_output_switch();
                modal_wrapped("Output Device", "This device could not be opened (in use, or nothing is connected to it). The sound stays on the one it was on.");
                break;
            }
        }
        pending_touched();
        break;
    }

    case DV_EXEC_ENGINE: {
        BOOLEAN note = FALSE;
        const char *msg = engine_apply((UINT8)cookie, &note);
        if (!note && cookie == 2 && machine_def(pending_setup_cfg.machine) && machine_def(pending_setup_cfg.machine)->post_needs_jit) {
            note = TRUE;                         /* §post-jit */
            msg = "This board's BIOS cannot start on Host CPU (Direct): the next start stops at a black screen.  "
                  "Choose Hybrid or JIT for it.";
        }
        if (note) modal_wrapped("Engine", msg);   /* 못 바꿨다 · 다음 부팅부터 — 성공은 행 값이 보여 준다 */
        break;
    }
    case DV_HV_APIC:                             /* boot item — the partition is made with it */
        pending_setup_cfg.hv_apic = (UINT8)cookie;
        pending_touched();
        break;
    case DV_HOST_VOLUME:                                  /* the computer's file, not this machine's */
        if (cookie == 0xFF) host_vol_set(host_vol_get(NULL), TRUE);
        else                host_vol_set((UINT8)cookie, FALSE);
        break;
    case DV_CPU_SPEED:
        if (no_machine()) {                      /* §setup-novm — stored, for the next start */
            pending_setup_cfg.cpu_speed = cookie;
            pending_touched();
            break;
        }
        if (speed_no_pacer()) {
            modal_wrapped("CPU Speed", "This boot's JIT runs without the pacer (JIT_PACE knob) - CPU Speed needs it.");
            break;
        }
        pending_setup_cfg.cpu_speed = cookie;
        pending_touched();
        exec_apply_speed();                      /* now, or when the JIT next runs */
        break;
    case DV_FF:
        if (!jit_ff_available()) {
            modal_wrapped("Fast Forward", "This boot's JIT runs an old pacer mode (JIT_PACE=2 or 3) - Fast Forward needs JIT_PACE 0, 1, 4 or 5, or the Host CPU (Direct) engine.");
            break;
        }
        /* ×N also becomes the hotkey's rate (stored); Off keeps the last rate. */
        if (cookie > 1) { pending_setup_cfg.ff_rate = cookie; pending_touched(); }
        (void)jit_ff_set(cookie);
        break;

    /* Debug output 항목들 — display 그룹과 같은 라이브 패턴 (즉시 효과
     * + 자동 영속).  Diagnostics 토글은 효과가 즉시 보여야 (Host Log
     * 갤러리 / Host COM1 stream) 디버깅에 쓸 만하다. */
    case DV_DBGPORT_E9:
        pending_setup_cfg.dbgport_e9_enabled  = (cookie != 0);
        pending_touched();
        break;
    case DV_DBGPORT_402:
        pending_setup_cfg.dbgport_402_enabled = (cookie != 0);
        pending_touched();
        break;
    case DV_DEBUG_OUTPUT:
        pending_setup_cfg.debug_output        = (debug_output_t)cookie;
        pending_touched();
        break;

    case DV_FDD_A_TYPE:
    case DV_FDD_B_TYPE: {
        UINTN i = (setup.popup_dyn == DV_FDD_A_TYPE) ? 0 : 1;
        fdd_type_t newt = (fdd_type_t)cookie;
        if (newt != pending_topology.fdd[i].type) {
            pending_topology.fdd[i].type = newt;
            pending_touched();
        }
        break;
    }

    case DV_BOOT_TIMEOUT:
        pending_setup_cfg.post_dwell_sec = (UINT8)cookie;
        pending_touched();
        break;

    case DV_POST_STYLE: pending_setup_cfg.post_style = 0; pending_touched(); break;
    case DV_POST_LOGO:
        if (cookie == 0xFE) break;                            /* the file, unchanged */
        if (cookie == 0xFD) {                                 /* BMP File... — the Picker, at the current file */
            const char *v = pending_setup_cfg.post_logo;
            ui_picker_open("Select POST Logo (BMP)", PICKER_FILTER_IMAGE, DV_POST_LOGO, str_eq(v, POST_LOGO_AUTO) ? "" : v);
            picker_file_tools();
            setup.dirty = TRUE;
            break;
        }
        str_copy(pending_setup_cfg.post_logo, sizeof pending_setup_cfg.post_logo, cookie ? "" : POST_LOGO_AUTO);
        pending_touched();
        break;
    case DV_POST_RES:   pending_setup_cfg.post_res = cookie ? 1 : 0; pending_touched(); break;
    case DV_POST_PERIOD: pending_setup_cfg.post_with_period_bios = cookie ? TRUE : FALSE; pending_touched(); break;
    case DV_MACH_CLASS:
        /* Another class = its product board (devspec CLASSES) — §mach-change: New Machine's questions, a summary,
         * Yes/No; nothing changes before Yes. */
        if (cookie < DEVSPEC_CLASS_COUNT && devspec_mclasses[cookie].board >= 0
            && (INT32)cookie != devcfg_class_of_machine(pend_machine())) {
            UINT8 id;
            if (machine_lookup(devspec_machines[devspec_mclasses[cookie].board].name, &id)) mc_begin(id, TRUE);
        }
        break;
    case DV_MACHINE:                                       /* another board of the class — §mach-change: the summary */
        if (cookie != pending_setup_cfg.machine && machine_def(cookie)) mc_begin(cookie, FALSE);
        break;

    case DV_CPU_MODEL:
        if (cookie != pending_setup_cfg.cpu_model && cookie < DEVSPEC_CPU_COUNT) {
            pending_setup_cfg.cpu_model = cookie;
            pending_setup_cfg.cpu_mhz   = 0;          /* the new part's top bin */
            pending_touched();
        }
        break;

    case DV_CPU_MHZ: {
        UINT32 bins[8];
        UINTN nb = cpu_clock_bins(pending_setup_cfg.cpu_model, bins, 8);
        if (cookie < nb) {
            /* The top bin is stored as 0 — "this part's best", the ini default. */
            pending_setup_cfg.cpu_mhz =
                bins[cookie] == cpu_clock_default_mhz(pending_setup_cfg.cpu_model) ? 0 : (UINT16)bins[cookie];
            pending_touched();
        }
        break;
    }

    case DV_CPU_CORES:
        break;      /* one choice today — nothing to store (smp is a build key) */

    case DV_EXT_MEMORY:
        if (cookie < pend_machine()->nram) {
            pending_setup_cfg.ram_mb = pend_machine()->ram_mb[cookie];
            pending_touched();
            /* Apply only on next reboot — boot_alloc_guest_memory reads
             * setup_cfg_get()->ram_mb. No live preview. */
        }
        break;

    /* Display Configuration 필드들 — 즉시 라이브 반영, disk 영속화는 Save
     * & Exit 가 담당 (RTC 시간과 같은 모델).  Discard 시 라이브 상태는
     * 그대로 유지되어 in-session 시각 효과는 사라지지 않지만, /SETUP.INI
     * 가 미변경이라 다음 부팅에선 옛 값으로 복귀. */
    case DV_STRETCH_MODE:
        EDMON.stretch_mode = (stretch_mode_t)cookie;
        pending_touched();
        apply_shown_display();
        break;

    case DV_SCALE_CAP:
        EDMON.scale_cap = (scale_cap_t)cookie;
        pending_touched();
        apply_shown_display();
        break;

    case DV_AA_ENABLED:
        EDMON.aa_enabled = (cookie != 0);
        pending_touched();
        apply_shown_display();
        break;

    case DV_CRT_ENABLED:
        EDMON.crt_enabled = (cookie != 0);
        pending_touched();
        apply_shown_display();
        break;

    case DV_CRT_SCANLINE:
        EDMON.crt_scanline = (crt_strength_t)cookie;
        pending_touched();
        apply_shown_display();
        break;

    case DV_CRT_MASK:
        EDMON.crt_mask = (crt_strength_t)cookie;
        pending_touched();
        apply_shown_display();
        break;

    default: break;
    }
}

/* Open the popup a commit asked for (setup.popup_chain), once the committing one is closed. */
static void popup_run_chain(void)
{
    UINT16 d = setup.popup_chain;
    setup.popup_chain = 0;
    if (d) popup_build_for_dyn(d);
}

/* popup 키 처리 — TRUE 반환이면 popup 이 swallow 한 키. */
static BOOLEAN popup_handle_key(UINT16 key, BOOLEAN down)
{
    if (!setup.popup_active || !down) return setup.popup_active;

    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        if (sc == 0x48 /* Up */) {
            if (setup.popup_selected > 0) setup.popup_selected--;
            else setup.popup_selected = setup.popup_count - 1;
            setup.dirty = TRUE;
        } else if (sc == 0x50 /* Down */) {
            setup.popup_selected = (setup.popup_selected + 1) % setup.popup_count;
            setup.dirty = TRUE;
        }
        return TRUE;
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x1C /* Enter */) {
        popup_commit();
        setup.popup_active = FALSE;
        popup_run_chain();
        setup.dirty = TRUE;
    } else if (sc == 0x01 /* Esc */) {
        setup.popup_active = FALSE;
        if (setup.popup_dyn == DV_MCHG) mc_reset();       /* §mach-change — nothing applied yet */
        setup.dirty = TRUE;
    }
    return TRUE;
}

/* ================================================================== */
/* Inline Date/Time editor                                             */
/*                                                                     *
 * 행 진입 → buffer freeze → 필드 단위 편집 → Esc/last-field-Enter 시  *
 * commit.  popup 안 띄움.  필드 입력 키:                              *
 *   ↑/↓     : 현재 필드 ±1 (wrap), edit_dt_typed 리셋                  *
 *   ←/→     : 이전/다음 필드 (wrap), 떠나는 필드 clamp + typed 리셋   *
 *   Tab/Enter: 다음 필드.  Enter 가 마지막 필드면 commit + 종료        *
 *   0..9     : 슬라이딩 누산 (year 4자리 / 그 외 2자리 채우면 다음     *
 *              필드로 자동 전진)                                       *
 *   Esc      : commit + 종료                                            *
 * ================================================================== */

static BOOLEAN dt_is_leap(UINT16 y)
{
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static UINT8 dt_days_in_month(UINT8 m, UINT16 y)
{
    static const UINT8 tbl[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (m < 1 || m > 12) return 31;
    if (m == 2 && dt_is_leap(y)) return 29;
    return tbl[m - 1];
}

/* 한 필드의 [min..max].  day 의 max 는 (year, month) 로 결정.            */
static void dt_field_range(UINT8 dyn, UINT8 field, UINT16 yr, UINT8 mo,
                           UINT16 *out_min, UINT16 *out_max)
{
    UINT16 lo = 0, hi = 0;
    if (dyn == DV_SYS_DATE) {
        switch (field) {
        case 0: lo = 1980; hi = 2099; break;     /* year */
        case 1: lo = 1;    hi = 12;   break;     /* month */
        case 2: lo = 1;    hi = dt_days_in_month(mo, yr); break;
        }
    } else { /* DV_SYS_TIME */
        switch (field) {
        case 0: lo = 0; hi = 23; break;          /* hour */
        case 1: lo = 0; hi = 59; break;          /* minute */
        case 2: lo = 0; hi = 59; break;          /* second */
        }
    }
    *out_min = lo; *out_max = hi;
}

/* 현재 필드값을 [min..max] 로 강제. */
static void dt_clamp_current_field(void)
{
    UINT16 lo, hi;
    if (setup.edit_dt_dyn == DV_SYS_DATE) {
        dt_field_range(DV_SYS_DATE, setup.edit_dt_field,
                       setup.edit_dt_year, setup.edit_dt_month, &lo, &hi);
        switch (setup.edit_dt_field) {
        case 0:
            if (setup.edit_dt_year < lo) setup.edit_dt_year = lo;
            if (setup.edit_dt_year > hi) setup.edit_dt_year = (UINT16)hi;
            break;
        case 1:
            if (setup.edit_dt_month < lo) setup.edit_dt_month = (UINT8)lo;
            if (setup.edit_dt_month > hi) setup.edit_dt_month = (UINT8)hi;
            break;
        case 2:
            if (setup.edit_dt_day < lo) setup.edit_dt_day = (UINT8)lo;
            if (setup.edit_dt_day > hi) setup.edit_dt_day = (UINT8)hi;
            break;
        }
        /* year/month 가 바뀌면 day max 도 줄어들 수 있어 후행 clamp. */
        UINT8 dim = dt_days_in_month(setup.edit_dt_month, setup.edit_dt_year);
        if (setup.edit_dt_day < 1)   setup.edit_dt_day = 1;
        if (setup.edit_dt_day > dim) setup.edit_dt_day = dim;
    } else {
        UINT8 *p = (setup.edit_dt_field == 0) ? &setup.edit_dt_hour
                : (setup.edit_dt_field == 1) ? &setup.edit_dt_minute
                                              : &setup.edit_dt_second;
        dt_field_range(DV_SYS_TIME, setup.edit_dt_field,
                       0, 0, &lo, &hi);
        if (*p < lo) *p = (UINT8)lo;
        if (*p > hi) *p = (UINT8)hi;
    }
}

/* 행 진입 — 현재 vCMOS 값을 buffer 에 snapshot. */
static void edit_dt_start(UINT8 dyn)
{
    UINT16 yr; UINT8 mo, dy, hh, mm, ss;
    cmos_get_datetime(&yr, &mo, &dy, &hh, &mm, &ss);
    setup.edit_dt_year   = yr;
    setup.edit_dt_month  = mo;
    setup.edit_dt_day    = dy;
    setup.edit_dt_hour   = hh;
    setup.edit_dt_minute = mm;
    setup.edit_dt_second = ss;
    setup.edit_dt_dyn    = dyn;
    setup.edit_dt_field  = 0;
    setup.edit_dt_typed  = 0;
    setup.editing_dt     = TRUE;
}

/* commit → cmos_set_datetime + 종료. DATE 편집이면 시간은 현재 vCMOS    *
 * 값을 그대로 가져가고, TIME 편집이면 날짜를 그대로.  buffer 의 다른    *
 * 절반은 진입 시점의 snapshot 이니 약간 stale 일 수 있으나 ms 단위라    *
 * 사용자 인지 임팩트 없음.                                              */
/* Buffer 폐기 + 종료 — vCMOS 안 건드림.  Esc 경로 전용. */
static void edit_dt_cancel(void)
{
    if (!setup.editing_dt) return;
    setup.editing_dt = FALSE;
    setup.dirty = TRUE;
}

static void edit_dt_commit_and_exit(void)
{
    if (!setup.editing_dt) return;
    dt_clamp_current_field();

    UINT16 yr; UINT8 mo, dy, hh, mm, ss;
    if (setup.edit_dt_dyn == DV_SYS_DATE) {
        yr = setup.edit_dt_year;
        mo = setup.edit_dt_month;
        dy = setup.edit_dt_day;
        /* 시간은 진입 후 흘렀을 수 있으니 지금 다시 읽음 */
        cmos_get_datetime(NULL, NULL, NULL, &hh, &mm, &ss);
    } else {
        cmos_get_datetime(&yr, &mo, &dy, NULL, NULL, NULL);
        hh = setup.edit_dt_hour;
        mm = setup.edit_dt_minute;
        ss = setup.edit_dt_second;
    }
    cmos_set_datetime(yr, mo, dy, hh, mm, ss);
    /* Date/time is a live item — recorded now, not at Save (DESIGN-SETUP-LAYOUT.md §5). */
    if (!cmos_save_to_disk()) ui_toast_show("Could not record date/time");

    setup.editing_dt = FALSE;
    setup.dirty = TRUE;
}

/* 필드 이동 — clamp 후 advance. wrap 양방향. auto 가 TRUE 면 자동 전진  *
 * (자릿수 채워서 호출됐을 때) — 마지막 필드 이상 진행 안 함.            */
static void edit_dt_advance_field(INT8 dir, BOOLEAN auto_from_typed)
{
    dt_clamp_current_field();
    setup.edit_dt_typed = 0;

    INT32 nf = (INT32)setup.edit_dt_field + dir;
    if (auto_from_typed) {
        /* 자릿수 다 채워서 호출 → 마지막 필드면 그대로 머무름 */
        if (nf > 2) { setup.edit_dt_field = 2; return; }
        if (nf < 0) { setup.edit_dt_field = 0; return; }
    } else {
        if (nf > 2) nf = 0;
        if (nf < 0) nf = 2;
    }
    setup.edit_dt_field = (UINT8)nf;
}

static void edit_dt_arrow(INT8 delta)
{
    setup.edit_dt_typed = 0;
    UINT16 lo, hi;
    dt_field_range(setup.edit_dt_dyn, setup.edit_dt_field,
                   setup.edit_dt_year, setup.edit_dt_month, &lo, &hi);

    if (setup.edit_dt_dyn == DV_SYS_DATE) {
        UINT16 *yp = NULL; UINT8 *bp = NULL;
        if      (setup.edit_dt_field == 0) yp = &setup.edit_dt_year;
        else if (setup.edit_dt_field == 1) bp = &setup.edit_dt_month;
        else                                bp = &setup.edit_dt_day;

        if (yp) {
            INT32 v = (INT32)(*yp) + delta;
            if (v < (INT32)lo) v = (INT32)hi;
            if (v > (INT32)hi) v = (INT32)lo;
            *yp = (UINT16)v;
        } else {
            INT32 v = (INT32)(*bp) + delta;
            if (v < (INT32)lo) v = (INT32)hi;
            if (v > (INT32)hi) v = (INT32)lo;
            *bp = (UINT8)v;
        }
        /* day 가 새 month/year 의 max 를 넘으면 같이 clamp. */
        UINT8 dim = dt_days_in_month(setup.edit_dt_month, setup.edit_dt_year);
        if (setup.edit_dt_day > dim) setup.edit_dt_day = dim;
    } else {
        UINT8 *p = (setup.edit_dt_field == 0) ? &setup.edit_dt_hour
                : (setup.edit_dt_field == 1) ? &setup.edit_dt_minute
                                              : &setup.edit_dt_second;
        INT32 v = (INT32)(*p) + delta;
        if (v < (INT32)lo) v = (INT32)hi;
        if (v > (INT32)hi) v = (INT32)lo;
        *p = (UINT8)v;
    }
}

static void edit_dt_type_digit(UINT8 d)
{
    UINT8 maxw = (setup.edit_dt_dyn == DV_SYS_DATE && setup.edit_dt_field == 0)
                 ? 4 : 2;
    UINT32 mod = (maxw == 4) ? 10000U : 100U;

    if (setup.edit_dt_dyn == DV_SYS_DATE) {
        if (setup.edit_dt_field == 0) {
            UINT32 v = (setup.edit_dt_typed == 0) ? 0 : setup.edit_dt_year;
            v = (v * 10 + d) % mod;
            setup.edit_dt_year = (UINT16)v;
        } else if (setup.edit_dt_field == 1) {
            UINT32 v = (setup.edit_dt_typed == 0) ? 0 : setup.edit_dt_month;
            v = (v * 10 + d) % mod;
            setup.edit_dt_month = (UINT8)v;
        } else {
            UINT32 v = (setup.edit_dt_typed == 0) ? 0 : setup.edit_dt_day;
            v = (v * 10 + d) % mod;
            setup.edit_dt_day = (UINT8)v;
        }
    } else {
        UINT8 *p = (setup.edit_dt_field == 0) ? &setup.edit_dt_hour
                : (setup.edit_dt_field == 1) ? &setup.edit_dt_minute
                                              : &setup.edit_dt_second;
        UINT32 v = (setup.edit_dt_typed == 0) ? 0 : *p;
        v = (v * 10 + d) % mod;
        *p = (UINT8)v;
    }
    setup.edit_dt_typed++;

    /* 자릿수 채우면 다음 필드로 자동 전진.  마지막 필드면 머무름. */
    if (setup.edit_dt_typed >= maxw) {
        edit_dt_advance_field(+1, TRUE);
    }
}

/* edit_dt_active 일 때 모든 키 흡수.  TRUE 반환은 popup 처럼 caller 가  *
 * 더 이상 처리하지 않게 하는 신호.                                       */
static BOOLEAN edit_dt_handle_key(UINT16 key, BOOLEAN down)
{
    if (!setup.editing_dt || !down) return setup.editing_dt;
    setup.dirty = TRUE;

    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        switch (sc) {
        case 0x48: /* Up   */ edit_dt_arrow(+1); break;
        case 0x50: /* Down */ edit_dt_arrow(-1); break;
        case 0x4B: /* Left */ edit_dt_advance_field(-1, FALSE); break;
        case 0x4D: /* Right*/ edit_dt_advance_field(+1, FALSE); break;
        }
        return TRUE;
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01 /* Esc */) {
        edit_dt_cancel();
        return TRUE;
    }
    if (sc == 0x0F /* Tab */) {
        edit_dt_advance_field(+1, FALSE);
        return TRUE;
    }
    if (sc == 0x1C /* Enter */) {
        if (setup.edit_dt_field >= 2) {
            edit_dt_commit_and_exit();
        } else {
            edit_dt_advance_field(+1, FALSE);
        }
        return TRUE;
    }
    /* 0..9 — 본문 숫자열 (0x0B = '0', 0x02..0x0A = '1'..'9').           */
    if (sc == 0x0B) { edit_dt_type_digit(0); return TRUE; }
    if (sc >= 0x02 && sc <= 0x0A) {
        edit_dt_type_digit((UINT8)(sc - 0x01));
        return TRUE;
    }
    return TRUE;  /* 그 외 키도 모두 흡수 — 편집 중엔 외부로 안 새게 */
}

/* ================================================================== */
/* Inline Hotkey Capture                                               */
/*                                                                     *
 * Tools > Hotkey Bindings 행에서 Enter 진입.  사용자가 누르는 modifier *
 * (Ctrl/Alt/Shift) 는 mods_live 에 누적되며 value 셀에 라이브 프리뷰  *
 * 로 보인다.  modifier 가 아닌 키가 눌리는 순간 validate → commit.    *
 *                                                                     *
 * 정책 (driver/hotkey.h 참조):                                        *
 *   - Ctrl 또는 Alt 가 mods 에 반드시 있어야 함 (없으면 reject)        *
 *   - 다른 user action 과 겹치면 자동 swap (old binding 으로 교환)     *
 * commit / clear 직후 pending_touched() 로 g_cfg 즉시 동기 (RTC 모델). *
 * ================================================================== */

static void edit_hk_compute_mods_now(void)
{
    UINT8 m = 0;
    if (kbd_dev_is_pressed(0x1D) || kbd_dev_is_pressed(KBD_KEY_E0(0x1D)))
        m |= HOTKEY_MOD_CTRL;
    if (kbd_dev_is_pressed(0x38) || kbd_dev_is_pressed(KBD_KEY_E0(0x38)))
        m |= HOTKEY_MOD_ALT;
    if (kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36))
        m |= HOTKEY_MOD_SHIFT;
    setup.edit_hk_mods_live = m;
    /* mods 전부 떼면 modifier-hold 세션 종료 — 다음 세션은 fresh */
    if (m == 0) setup.edit_hk_session_committed = FALSE;
}

static void edit_hk_start(UINT16 dyn)
{
    setup.edit_hk_dyn               = dyn;
    setup.edit_hk_mods_live         = 0;
    setup.edit_hk_has_buffer        = FALSE;
    setup.edit_hk_buf_mods          = 0;
    setup.edit_hk_buf_key           = 0;
    setup.edit_hk_session_committed = FALSE;

    /* 다른 inline 편집기 (date/time) 와 같은 결: 진입 시 현재 값을 buffer
     * 에 미리 채운다.  즉시 Enter 누르면 같은 값 재-commit (no observable
     * change).  modifier down 이 들어오면 buffer 폐기 후 live preview 로 *
     * 전환된다 (= 새 chord 입력 시작). 현재 binding 이 비어있으면 buffer  *
     * 도 비운 채 시작.                                                     */
    hotkey_action_t a = dv_to_hotkey_action(dyn);
    if (a < HOTKEY_ACTION_COUNT) {
        const hotkey_binding_t *b = &pending_setup_cfg.hotkeys[a];
        if (b->key || hotkey_is_auto(b)) {          /* (auto) is a value too (§4.2) */
            setup.edit_hk_has_buffer = TRUE;
            setup.edit_hk_buf_mods   = b->mods;
            setup.edit_hk_buf_key    = b->key;
        }
    }

    setup.editing_hk = TRUE;
    edit_hk_compute_mods_now();  /* 진입 시 이미 Ctrl/Alt 잡혀 있을 수 있음 */
}

static void edit_hk_cancel(void)
{
    setup.editing_hk = FALSE;
    setup.dirty = TRUE;
}

static void edit_hk_persist_and_exit(void)
{
    pending_touched();
    setup.editing_hk = FALSE;
    setup.dirty = TRUE;
}

/* (mods, key) 검증 → buffer staging.  거부 케이스 (modifier 부족, 고정
 * chord, 미지 key) 는 toast 띄우고 buffer 유지.  validate 통과 시 buffer
 * 덮어쓰기.                                                              */
static void edit_hk_stage_chord(UINT8 mods, UINT16 key)
{
    if (!(mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT))) {
        ui_toast_show("Need Ctrl or Alt");
        return;
    }
    if (!hotkey_keyname(key)) {
        ui_toast_show("Unsupported key");
        return;
    }
    const hotkey_binding_t nb = { .mods = mods, .key = key }, sw = setup_cfg_hotkey(&pending_setup_cfg, HOTKEY_ACTION_SWITCHER);
    if (hotkey_available(HOTKEY_ACTION_SWITCHER) && hotkey_same(&nb, &sw)) {
        ui_toast_show("That is Switch Machine's key (Manager > Settings)");
        return;
    }
    setup.edit_hk_buf_mods         = mods;
    setup.edit_hk_buf_key          = key;
    setup.edit_hk_has_buffer       = TRUE;
    setup.edit_hk_session_committed = TRUE;
}

/* Buffer 값을 pending 에 쓰고 종료.  buffer 가 비어있으면 (0,0) commit
 * = unbound 결과.  충돌 시 swap (다른 action 이 같은 chord 면 그 action
 * 이 이 target 의 이전 binding 으로 교환).  성공 toast 없음 — 값 셀
 * 변화가 그 자체로 피드백.                                              */
static void edit_hk_commit(void)
{
    hotkey_action_t target = dv_to_hotkey_action(setup.edit_hk_dyn);
    if (target >= HOTKEY_ACTION_COUNT) { edit_hk_cancel(); return; }

    UINT8  mods = setup.edit_hk_has_buffer ? setup.edit_hk_buf_mods : 0;
    UINT16 key  = setup.edit_hk_has_buffer ? setup.edit_hk_buf_key  : 0;

    /* Swap — 빈 buffer commit (key==0) 일 땐 다른 action 과 충돌할 일이
     * 없으니 검사 자체를 skip. */
    /* §4.2 — an (auto) action that inherits this chord needs nothing: the machine's own
     * pick wins and its (auto) gives no key (setup_cfg_hotkey). */
    if (key) {
        hotkey_binding_t old_target = pending_setup_cfg.hotkeys[target];
        for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++) {
            if ((hotkey_action_t)i == target) continue;
            const hotkey_binding_t *b = &pending_setup_cfg.hotkeys[i];
            if (!hotkey_is_auto(b) && b->key && b->key == key && b->mods == mods) {
                pending_setup_cfg.hotkeys[i] = old_target;
                if (i == HOTKEY_ACTION_OPEN_MENU && !old_target.key && !hotkey_is_auto(&old_target))
                    pending_setup_cfg.hotkeys[i] = hotkey_auto();   /* §11.14 — the menu is never left with none */
                break;
            }
        }
    }

    if (target == HOTKEY_ACTION_OPEN_MENU && !key && mods != HOTKEY_MODS_AUTO) {   /* §11.14 — off is not offered: (auto) */
        mods = HOTKEY_MODS_AUTO;
        ui_toast_show("The menu hotkey cannot be off - (auto): the one in Manager > Settings");
    }
    pending_setup_cfg.hotkeys[target].mods = mods;
    pending_setup_cfg.hotkeys[target].key  = key;
    edit_hk_persist_and_exit();
}

BOOLEAN ui_setup_hotkey_capturing(void)
{
    return setup.editing_hk || ui_manager_hotkey_capturing();   /* Manager ▶ Settings too (§4.2) */
}

/* editing_hk 일 때 모든 키 흡수.  TRUE 면 caller 가 더 이상 처리 X.   */
static BOOLEAN edit_hk_handle_key(UINT16 key, BOOLEAN down)
{
    if (!setup.editing_hk) return FALSE;
    setup.dirty = TRUE;

    /* Modifier 의 up/down 양쪽 다 라이브 mods 만 갱신.  buffer 는 안
     * 건드림 — 사용자가 modifier 만 잠깐 누른다고 기존 staged 값을 잃으면
     * 안 됨.  유효 chord 가 staging 으로 들어올 때만 buffer 덮어쓰기.
     * 화면에서는 mods_live != 0 인 동안 live preview 가 buffer 표시를
     * 일시적으로 가리고, modifier 떼면 buffer 가 다시 보임 (draw 쪽).      */
    if (hotkey_key_is_modifier(key)) {
        edit_hk_compute_mods_now();
        return TRUE;
    }
    if (!down) return TRUE;

    /* Esc — 명시적 취소 (buffer 폐기).                                 */
    if (key == 0x01 /* Esc */) {
        edit_hk_cancel();
        return TRUE;
    }

    /* Modifier 없는 Del — buffer 비움 (commit 은 안 함; 사용자가 Enter
     * 추가로 눌러야 commit = unbind).  modifier+Del (Ctrl+Del 등) 은 보통
     * chord 후보로 staging 으로 흘려 바인딩 가능. */
    if (setup.edit_hk_mods_live == 0 && key == KBD_KEY_E0(0x53) /* Del */) {
        setup.edit_hk_has_buffer        = FALSE;
        setup.edit_hk_buf_mods          = 0;
        setup.edit_hk_buf_key           = 0;
        setup.edit_hk_session_committed = FALSE;
        return TRUE;
    }

    /* Modifier 없는 Backspace — buffer = (auto): the user's own hotkey (§4.2 · Manager ▶
     * Settings).  Enter commits it like any other value. */
    if (setup.edit_hk_mods_live == 0 && key == 0x0E /* Backspace */) {
        setup.edit_hk_has_buffer        = TRUE;
        setup.edit_hk_buf_mods          = HOTKEY_MODS_AUTO;
        setup.edit_hk_buf_key           = 0;
        setup.edit_hk_session_committed = FALSE;
        return TRUE;
    }

    /* Modifier 없는 Enter — 현재 buffer (chord 또는 빈 값) 그대로 commit.
     * 빈 buffer commit 은 결과적으로 unbind.  modifier+Enter (Ctrl+Enter
     * 등) 는 chord 후보로 staging 으로 흘림 (Ctrl+Enter 바인딩 가능).    */
    if (setup.edit_hk_mods_live == 0 && key == 0x1C /* Enter */) {
        edit_hk_commit();
        return TRUE;
    }

    /* 그 외 — 현재 mods + 이 key 로 chord staging 시도.                */
    edit_hk_stage_chord(setup.edit_hk_mods_live, key);
    return TRUE;
}

/* ================================================================== */
/* Read-only view mode (bracketed TEXT)                                */
/*                                                                     *
 * Storage Configuration 의 Primary Master 같은 잘리는 read-only 행에   *
 * 들어 있는 긴 값(예: 디스크 모델명)을 ←→ 커서로 스크롤하며 읽기.     *
 * Enter 진입 → freezed snapshot 으로 buffer 채움 → ←→/Home/End 로     *
 * 스크롤 → Esc 종료. ONEOF 는 popup 으로 이미 전체 라벨 노출되니 제외. *
 * ================================================================== */

static void view_start(const setup_item_t *it)
{
    if (it->dyn != DV_NONE) {
        resolve_dynamic_value(it->dyn, setup.view_buf, sizeof(setup.view_buf));
    } else if (it->value) {
        str_copy(setup.view_buf, sizeof(setup.view_buf), it->value);
    } else {
        setup.view_buf[0] = 0;
    }
    UINT32 n = 0;
    const unsigned char *p = (const unsigned char *)setup.view_buf;
    while (*p && n < sizeof setup.view_cp / sizeof setup.view_cp[0]) {
        UINT32 cp;
        p += ui_next_cp(p, &cp);
        if (ui_cp_is_combining(cp)) continue;        /* the scroll view draws whole cells */
        setup.view_cp[n++] = cp;
    }
    setup.view_len     = n;
    setup.view_scroll  = 0;
    setup.viewing_text = TRUE;
}

/* viewport 를 1칸 씩 좌/우 시프트.  값이 viewport 폭 안에 들어가면      *
 * (= scroll 가능 범위 0) 무동작.                                         */
/* Largest view_scroll that still fills the window — the tail that fits VALUE_W_ONEOF. */
static UINT32 view_max_scroll(void)
{
    UINT32 cells = 0, k = setup.view_len;
    while (k > 0 && cells + ui_cp_cells(setup.view_cp[k - 1]) <= VALUE_W_ONEOF)
        cells += ui_cp_cells(setup.view_cp[--k]);
    return k;
}

static void view_scroll_by(INT32 delta)
{
    INT32 max_s = (INT32)view_max_scroll();
    if (max_s == 0) return;
    INT32 s = (INT32)setup.view_scroll + delta;
    if (s < 0)        s = 0;
    if (s > max_s)    s = max_s;
    setup.view_scroll = (UINT32)s;
}

static BOOLEAN view_handle_key(UINT16 key, BOOLEAN down)
{
    if (!setup.viewing_text || !down) return setup.viewing_text;
    setup.dirty = TRUE;

    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        switch (sc) {
        case 0x4B: view_scroll_by(-1); break;     /* Left */
        case 0x4D: view_scroll_by(+1); break;     /* Right */
        case 0x47:                                  /* Home */
            setup.view_scroll = 0;
            break;
        case 0x4F:                                  /* End */
            setup.view_scroll = view_max_scroll();
            break;
        }
        return TRUE;
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01 /* Esc */ || sc == 0x1C /* Enter */) {
        /* read-only view 라 commit/cancel 구분이 무의미 — 두 키 모두    *
         * 단순 종료.  Enter 는 진입한 키이기도 해서 한 번 더 누르면 나  *
         * 가는 토글 직관성도 좋다.                                        */
        setup.viewing_text = FALSE;
    }
    /* 그 외 키 (Tab, 0..9 등) 도 흡수 — view 중엔 외부로 안 새게. */
    return TRUE;
}

/* popup 그림. ui_modal 과 동일 미감 (Turbo Vision 더블라인 + 그림자, 파랑bg).
 * Setup body 위에 inline 으로 직접 덮어 그림. */
/* Popup geometry — draw_popup 와 hit-test 가 공유.  setup.popup_active
 * 일 때만 의미 있음. */
static void popup_geometry(UINT32 *out_cx, UINT32 *out_cy,
                           UINT32 *out_w, UINT32 *out_h,
                           UINT32 *out_visible, UINT32 *out_first)
{
    UINT32 max_w = 0;
    UINT32 tlen = ui_strwidth_cells(setup.popup_title);
    if (tlen > max_w) max_w = tlen;
    for (UINT32 i = 0; i < setup.popup_count; i++) {
        UINT32 ll = ui_strwidth_cells(setup.popup_opts[i].label);
        if (ll > max_w) max_w = ll;
    }
    UINT32 box_w = max_w + 4;
    if (box_w < 24) box_w = 24;
    if (box_w > 60) box_w = 60;

    UINT32 max_visible = SCREEN_ROWS - 4;
    UINT32 visible = (setup.popup_count > max_visible) ? max_visible : setup.popup_count;
    UINT32 box_h = visible + 4;

    UINT32 first = 0;
    if (setup.popup_selected >= visible)
        first = setup.popup_selected - visible + 1;

    if (out_cx)      *out_cx      = (SCREEN_COLS - box_w) / 2;
    if (out_cy)      *out_cy      = (SCREEN_ROWS - box_h) / 2;
    if (out_w)       *out_w       = box_w;
    if (out_h)       *out_h       = box_h;
    if (out_visible) *out_visible = visible;
    if (out_first)   *out_first   = first;
}

static void draw_popup(surface_t *s)
{
    if (!setup.popup_active) return;

    UINT32 box_w, box_h, visible, first;
    UINT32 cx, cy;
    popup_geometry(&cx, &cy, &box_w, &box_h, &visible, &first);

    ui_draw_shadow_box(s, cx, cy, box_w, box_h,
                       CGA_WHITE, CGA_BLUE,
                       TRUE  /* inline_shadow — Setup body 위 */,
                       TRUE  /* doubleline */);

    /* Title — 노란 글씨, 박스 상단 가운데 */
    UINT32 tlen = strlen_ascii(setup.popup_title);
    if (tlen > 0) {
        UINT32 tx = cx + (box_w - tlen) / 2;
        ui_draw_string(s, tx, cy + 1, setup.popup_title, CGA_YELLOW, CGA_BLUE);
    }

    /* Title-content separator (row cy+2) — ╠═╣ */
    {
        UINT32 row = cy + 2;
        ui_draw_char(s, cx * UI_CELL_W,            row * UI_CELL_H, 0xCC,
                     CGA_WHITE, CGA_BLUE);
        ui_draw_char(s, (cx + box_w - 1) * UI_CELL_W, row * UI_CELL_H, 0xB9,
                     CGA_WHITE, CGA_BLUE);
        for (UINT32 i = 1; i < box_w - 1; i++)
            ui_draw_char(s, (cx + i) * UI_CELL_W, row * UI_CELL_H, 0xCD,
                         CGA_WHITE, CGA_BLUE);
    }

    /* 옵션 행들 — popup_geometry 가 first 를 계산.                       */
    for (UINT32 i = 0; i < visible; i++) {
        UINT32 idx = first + i;
        if (idx >= setup.popup_count) break;
        UINT32 row = cy + 3 + i;
        BOOLEAN is_sel = (idx == setup.popup_selected);
        UINT32 fg = setup.popup_opts[idx].disabled ? CGA_DARK_GRAY
                  : is_sel ? CGA_BLACK : CGA_WHITE;
        UINT32 bg = is_sel ? CGA_LIGHT_CYAN : CGA_BLUE;

        /* 선택된 행 배경 채우기 (좌우 1 cell padding 안쪽) */
        if (is_sel) {
            ui_fill_rect(s,
                         (cx + 1) * UI_CELL_W, row * UI_CELL_H,
                         (box_w - 2) * UI_CELL_W, UI_CELL_H, bg);
        }
        {   char lb[POPUP_LABEL_MAX + 1];                 /* never past the box (60 cells max) */
            truncate_to_cells(lb, sizeof lb, setup.popup_opts[idx].label, box_w > 4 ? box_w - 4 : 0);
            ui_draw_string(s, cx + 2, row, lb, fg, bg); }
    }
}

/* Inline DATE/TIME row 그리기.  Edit 모드면 buffer + active 필드 인버스, *
 * 아니면 vCMOS 라이브 값.  bracketed `[YYYY/MM/DD]` / `[HH:MM:SS]` —     *
 * 다른 ONEOF 와 같은 "편집 가능" 시각.  Main 탭의 다른 bare 항목과 다른  *
 * 모양인 점은 의도적 — 사용자한테 "이건 편집 가능" 신호.                 */
static void draw_dt_field(surface_t *s, UINT32 col, UINT32 row,
                          UINT8 width, UINT16 value,
                          BOOLEAN active, UINT32 fg_norm, UINT32 bg_norm)
{
    /* width = 4 (year) 또는 2 (그 외). */
    char buf[5];
    if (width == 4) {
        buf[0] = (char)('0' + ((value / 1000) % 10));
        buf[1] = (char)('0' + ((value / 100)  % 10));
        buf[2] = (char)('0' + ((value / 10)   % 10));
        buf[3] = (char)('0' + ( value         % 10));
        buf[4] = 0;
    } else {
        buf[0] = (char)('0' + ((value / 10) % 10));
        buf[1] = (char)('0' + ( value       % 10));
        buf[2] = 0;
    }

    UINT32 fg = fg_norm, bg = bg_norm;
    if (active) {
        /* 인버스: 회색 본바탕 위에 파랑 배경 + 흰 글자 — 가장 강한 신호.   */
        ui_fill_rect(s, col * UI_CELL_W, row * UI_CELL_H,
                     width * UI_CELL_W, UI_CELL_H, CGA_BLUE);
        fg = CGA_WHITE;
        bg = CGA_BLUE;
    }
    ui_draw_string(s, col, row, buf, fg, bg);
}

static void draw_dt_row(surface_t *s, UINT32 row,
                        const setup_item_t *it, BOOLEAN selected)
{
    /* label */
    UINT32 label_fg = selected ? CGA_WHITE : CGA_BLUE;
    if (it->label) {
        ui_draw_string(s, LEFT_LABEL_COL, row, it->label,
                       label_fg, CGA_LIGHT_GRAY);
    }

    BOOLEAN editing_this = setup.editing_dt && setup.edit_dt_dyn == it->dyn;

    /* value 색: 편집 가능 = BLUE, 선택 행이면 WHITE — ONEOF 와 동일.      */
    UINT32 v_fg = selected ? CGA_WHITE : ROW_FG(it);
    UINT32 v_bg = CGA_LIGHT_GRAY;

    /* 데이터 소스: 편집 중이면 buffer, 아니면 라이브 vCMOS. */
    UINT16 yr; UINT8 mo, dy, hh, mm, ss;
    if (editing_this) {
        yr = setup.edit_dt_year;
        mo = setup.edit_dt_month;
        dy = setup.edit_dt_day;
        hh = setup.edit_dt_hour;
        mm = setup.edit_dt_minute;
        ss = setup.edit_dt_second;
    } else {
        cmos_get_datetime(&yr, &mo, &dy, &hh, &mm, &ss);
    }

    UINT32 col = LEFT_VALUE_COL;
    ui_draw_char(s, col * UI_CELL_W, row * UI_CELL_H, '[', v_fg, v_bg);
    col++;

    if (it->dyn == DV_SYS_DATE) {
        draw_dt_field(s, col, row, 4, yr,
                      editing_this && setup.edit_dt_field == 0, v_fg, v_bg);
        col += 4;
        ui_draw_char(s, col * UI_CELL_W, row * UI_CELL_H, '/', v_fg, v_bg);
        col++;
        draw_dt_field(s, col, row, 2, mo,
                      editing_this && setup.edit_dt_field == 1, v_fg, v_bg);
        col += 2;
        ui_draw_char(s, col * UI_CELL_W, row * UI_CELL_H, '/', v_fg, v_bg);
        col++;
        draw_dt_field(s, col, row, 2, dy,
                      editing_this && setup.edit_dt_field == 2, v_fg, v_bg);
        col += 2;
    } else { /* DV_SYS_TIME */
        draw_dt_field(s, col, row, 2, hh,
                      editing_this && setup.edit_dt_field == 0, v_fg, v_bg);
        col += 2;
        ui_draw_char(s, col * UI_CELL_W, row * UI_CELL_H, ':', v_fg, v_bg);
        col++;
        draw_dt_field(s, col, row, 2, mm,
                      editing_this && setup.edit_dt_field == 1, v_fg, v_bg);
        col += 2;
        ui_draw_char(s, col * UI_CELL_W, row * UI_CELL_H, ':', v_fg, v_bg);
        col++;
        draw_dt_field(s, col, row, 2, ss,
                      editing_this && setup.edit_dt_field == 2, v_fg, v_bg);
        col += 2;
    }
    ui_draw_char(s, col * UI_CELL_W, row * UI_CELL_H, ']', v_fg, v_bg);
}

static void draw_body_bg(surface_t *s)
{
    /* Body 전체 회색. */
    ui_fill_rect(s, 0, BODY_ROW0 * UI_CELL_H,
                 SCREEN_COLS * UI_CELL_W,
                 (BODY_ROW_END + 1 - BODY_ROW0) * UI_CELL_H,
                 CGA_LIGHT_GRAY);

    /* 수직 분할선 col 48 (body 전체 높이). */
    for (UINT32 r = BODY_ROW0; r <= BODY_ROW_END; r++) {
        ui_draw_char(s, BODY_DIV_COL * UI_CELL_W, r * UI_CELL_H,
                     0xB3 /* │ */, CGA_DARK_GRAY, CGA_LIGHT_GRAY);
    }

    /* 우측 help/legend 사이 수평 분할선 row 13 (col 49..79 만). */
    for (UINT32 c = BODY_DIV_COL + 1; c < SCREEN_COLS; c++) {
        ui_draw_char(s, c * UI_CELL_W, RIGHT_HELP_END * UI_CELL_H,
                     0xC4 /* ─ */, CGA_DARK_GRAY, CGA_LIGHT_GRAY);
    }
}

/* ---- list scrolling — a form taller than the body (a sound slot with its
 * card's options, say) scrolls so the selected row is always on screen.  In
 * VISIBLE rows (hidden items take no row). */
static UINT32 list_scroll[FORM_COUNT];

static UINT32 list_first_row(const setup_form_t *f) { return f->title ? BODY_ROW0 + 3 : BODY_ROW0 + 1; }
static UINT32 list_rows(const setup_form_t *f)      { return BODY_ROW_END - list_first_row(f); }

static void list_ensure_visible(void)
{
    const setup_form_t *f = current_form();
    /* A catalog form can be rebuilt shorter (a card taken out) — keep the
     * selection on a row that still exists. */
    if (setup.selected_item[setup.current_form] >= f->item_count ||
        !item_is_selectable(&f->items[setup.selected_item[setup.current_form]]))
        setup.selected_item[setup.current_form] = first_selectable_item(f);
    UINT32 sel = setup.selected_item[setup.current_form], v = 0, sel_v = 0, total = 0, first_sel_v = (UINT32)-1;
    for (UINT32 i = 0; i < f->item_count; i++) {
        if (!item_is_visible(&f->items[i])) continue;
        if (i == sel) sel_v = v;
        if (first_sel_v == (UINT32)-1 && item_is_selectable(&f->items[i])) first_sel_v = v;
        v++;
    }
    total = v;
    UINT32 nvis = list_rows(f), *sc = &list_scroll[setup.current_form];
    if (sel_v == first_sel_v) *sc = 0;                 /* top row: show the heading above it */
    if (sel_v < *sc) *sc = sel_v;
    if (sel_v >= *sc + nvis) *sc = sel_v - nvis + 1;
    if (total <= nvis) *sc = 0;
    else if (*sc > total - nvis) *sc = total - nvis;
}

static void draw_left_items(surface_t *s)
{
    const setup_form_t *f = current_form();
    UINT8 sel = setup.selected_item[setup.current_form];
    list_ensure_visible();
    UINT32 skip = list_scroll[setup.current_form], vcount = 0;

    /* row 행 배치 — 우측 help 패널 (label row 3 / blank row 4 / body row 5+) 과
     * 동일 리듬:
     *   root form : tab(1) → blank(2) → items(3+)
     *   sub  form : tab(1) → blank(2) → title(3) → blank(4) → items(5+) */
    UINT32 row = BODY_ROW0 + 1;
    if (f->title) {
        ui_draw_string(s, LEFT_LABEL_COL, BODY_ROW0 + 1, f->title,
                       CGA_YELLOW, CGA_LIGHT_GRAY);
        row = BODY_ROW0 + 3;
    }

    /* 항목 리스트.  hidden 항목은 행 차지 안 함 (자연스레 reflow).  위로 밀린
     * 행은 건너뛰고 (list_scroll), 위아래로 더 있으면 ↑ ↓ 표시. */
    if (skip) ui_draw_char(s, (BODY_DIV_COL - 1) * UI_CELL_W, row * UI_CELL_H, 0x18, CGA_YELLOW, CGA_LIGHT_GRAY);
    for (UINT32 i = 0; i < f->item_count && row < BODY_ROW_END; i++) {
        const setup_item_t *it = &f->items[i];
        if (!item_is_visible(it)) continue;
        if (vcount++ < skip) continue;
        BOOLEAN selected = (i == sel) && item_is_selectable(it);

        switch (it->type) {
        case SETUP_ITEM_GAP:
            /* 빈 줄 — 아무 것도 안 그림 (배경은 이미 회색). */
            break;

        case SETUP_ITEM_SUBTITLE:
            /* 섹션 헤더 — 노랑, label 만. */
            if (it->label) {
                ui_draw_string(s, LEFT_LABEL_COL, row, it->label,
                               CGA_YELLOW, CGA_LIGHT_GRAY);
            }
            break;

        case SETUP_ITEM_TEXT:
            {
                /* DATE/TIME 은 편집 가능한 inline 행 — 별도 그림 경로. */
                if (it->dyn == DV_SYS_DATE || it->dyn == DV_SYS_TIME) {
                    draw_dt_row(s, row, it, selected);
                    break;
                }
                /* 선택 행: 글자색만 흰색 (배경 그대로). 비선택: 파랑 · 라이브 값 칸만 마젠타. */
                UINT32 label_fg = selected ? CGA_WHITE : CGA_BLUE;
                /* Picker-trigger Media 행은 Enter 가 popup 처럼 *picker
                 * 모달* 을 띄우므로 ONEOF 와 동일한 "편집 가능" 시각
                 * 신호 (파랑 [...]) 가 맞다.  나머지 read-only TEXT 는
                 * 검정 [...] 으로 변경 불가 신호.  Hotkey 행도 Enter 로
                 * inline 캡처에 들어가므로 같은 "편집 가능" 시각.       */
                hotkey_action_t hk_act = dv_to_hotkey_action(it->dyn);
                BOOLEAN editable_text =
                    (it->dyn == DV_FDD_A_MEDIA ||
                     it->dyn == DV_FDD_B_MEDIA ||
                     dv_is_cd_media(it->dyn) ||
                     dv_is_hdd_src(it->dyn) ||
                     DV_IS_ROM(it->dyn) || it->dyn == DV_SYSROM_FILE ||
                     it->dyn == DV_IVSH_NAME || it->dyn == DV_IVSH_SERVER ||
                     it->dyn == DV_POST_MARK ||
                     hk_act < HOTKEY_ACTION_COUNT);
                UINT32 value_fg = selected ? CGA_WHITE
                                            : (editable_text ? ROW_FG(it)
                                                              : CGA_BLACK);
                /* dyn_label rows carry a fact about the machine in the LEFT
                 * column (the PCI inventory's address + chip), so resolve it
                 * the same way the value column is resolved. */
                char lbl_buf[POPUP_LABEL_MAX + 1];
                const char *lstr = it->label;
                if (it->dyn_label != DV_NONE) {
                    resolve_dynamic_label(it->dyn_label, lbl_buf, sizeof(lbl_buf));
                    if (lbl_buf[0]) lstr = lbl_buf;
                }
                if (lstr) {
                    ui_draw_string(s, LEFT_LABEL_COL, row, lstr,
                                   label_fg, CGA_LIGHT_GRAY);
                }
                char dyn_buf[POPUP_LABEL_MAX + 1];
                const char *vstr = it->value;
                if (it->dyn != DV_NONE) {
                    resolve_dynamic_value(it->dyn, dyn_buf, sizeof(dyn_buf));
                    if (it->type == SETUP_ITEM_ONEOF) value_column_short(it->dyn, dyn_buf, sizeof(dyn_buf));
                    /* Visibility-only DV (resolver writes nothing) keeps   *
                     * the static value.  Empty resolver output also leaves *
                     * `value` intact for items that legitimately have no   *
                     * dynamic state to expose. */
                    if (dyn_buf[0]) vstr = dyn_buf;
                }
                /* Capture preview — 네 가지 표시 상태:
                 *   live preview only :  mods!=0 && !session_committed
                 *     → "Ctrl+_" non-inverted (modifier 만, 아직 chord 없음)
                 *   buffer (inverted)  :  has_buffer && (mods==0 || session)
                 *     → "Ctrl+G" inverted (staged chord — 즉시 표시)
                 *   blank (inverted)   :  !has_buffer && mods==0
                 *     → " " 1-cell inverted (commit 시 빈 값)
                 *   blank (inverted)   :  나머지 (예: !has_buf && mods!=0
                 *                                 && session — 발생 불가) */
                if (setup.editing_hk && setup.edit_hk_dyn == it->dyn) {
                    BOOLEAN show_live_preview = (setup.edit_hk_mods_live != 0)
                                            && !setup.edit_hk_session_committed;
                    if (show_live_preview) {
                        UINTN n = 0;
                        UINT8 m = setup.edit_hk_mods_live;
                        if (m & HOTKEY_MOD_CTRL) {
                            const char *p = "Ctrl+";
                            while (*p && n + 1 < sizeof(dyn_buf)) dyn_buf[n++] = *p++;
                        }
                        if (m & HOTKEY_MOD_ALT) {
                            const char *p = "Alt+";
                            while (*p && n + 1 < sizeof(dyn_buf)) dyn_buf[n++] = *p++;
                        }
                        if (m & HOTKEY_MOD_SHIFT) {
                            const char *p = "Shift+";
                            while (*p && n + 1 < sizeof(dyn_buf)) dyn_buf[n++] = *p++;
                        }
                        if (n + 1 < sizeof(dyn_buf)) dyn_buf[n++] = '_';
                        dyn_buf[n] = 0;
                    } else if (setup.edit_hk_has_buffer) {
                        hotkey_binding_t b = {
                            .mods = setup.edit_hk_buf_mods,
                            .key  = setup.edit_hk_buf_key,
                        };
                        hk_value_text(dv_to_hotkey_action(setup.edit_hk_dyn), &b, dyn_buf, sizeof(dyn_buf));
                    } else {
                        dyn_buf[0] = ' ';
                        dyn_buf[1] = 0;
                    }
                    vstr = dyn_buf;
                }
                if (!vstr) vstr = "";
                if (it->slot_brackets) {
                    /* ONEOF 와 동일한 [...] 시각 — Storage 같은 슬롯
                     * 화면에서 통일감을 위해 read-only TEXT 도 같은 폭
                     * (VALUE_W_ONEOF=18) 로 잘라서 그린다.  닫는 ']' 가
                     * 잘리는 길이는 사용자 선택사항 — 표시 가능한 만큼
                     * 만 보여준다.  view mode 진입 시엔 frozen buffer +
                     * 스크롤 + 인버스 커서로 그려 잘린 부분 스크롤 가독.  */
                    BOOLEAN viewing_this = setup.viewing_text && selected;
                    /* Inverted = "commit 후보" = live preview 가 아닌 모든
                     * 상태.  live preview 는 modifier 만 들고 있고 아직   *
                     * chord staging 이 안 일어난 경우만 (= session !committed). */
                    BOOLEAN hk_inverted  = setup.editing_hk
                                        && setup.edit_hk_dyn == it->dyn
                                        && !(setup.edit_hk_mods_live != 0
                                             && !setup.edit_hk_session_committed);
                    if (viewing_this) {
                        /* 글자 단위 커서 없이 visible 영역 전체를 인버트 *
                         * — 박스 테마 색 (read-only TEXT = 검정) 배경 +  *
                         * 흰 글자.  ←→/Home/End 는 viewport 자체를       *
                         * 이동시키므로 처음부터 → 누르면 곧바로 스크롤.   */
                        ui_draw_char(s, LEFT_VALUE_COL * UI_CELL_W,
                                     row * UI_CELL_H,
                                     '[', value_fg, CGA_LIGHT_GRAY);
                        UINT32 used = 0;             /* cells drawn — full-width characters take two */
                        for (UINT32 idx = setup.view_scroll; idx < setup.view_len; idx++) {
                            UINT32 w = ui_cp_cells(setup.view_cp[idx]);
                            if (used + w > VALUE_W_ONEOF) break;
                            UINT32 cx = (LEFT_VALUE_COL + 1 + used) * UI_CELL_W;
                            UINT32 cy = row * UI_CELL_H;
                            ui_draw_cp(s, cx, cy, setup.view_cp[idx], CGA_WHITE, CGA_BLACK);
                            used += w;
                        }
                        UINT32 close_at = LEFT_VALUE_COL + 1 + (view_max_scroll() > 0 ? VALUE_W_ONEOF : used);
                        ui_draw_char(s, close_at * UI_CELL_W, row * UI_CELL_H,
                                     ']', value_fg, CGA_LIGHT_GRAY);
                    } else if (hk_inverted) {
                        /* Buffer 미확정 — date editor 의 active field 와 *
                         * 같은 결로 inner 영역만 파란 bg + 흰 글자.       */
                        char tbuf[VALUE_TBUF];
                        truncate_to_cells(tbuf, sizeof(tbuf), vstr, VALUE_W_ONEOF);
                        UINT32 vlen = ui_strwidth_cells(tbuf);
                        ui_draw_char(s, LEFT_VALUE_COL * UI_CELL_W,
                                     row * UI_CELL_H,
                                     '[', value_fg, CGA_LIGHT_GRAY);
                        ui_fill_rect(s, (LEFT_VALUE_COL + 1) * UI_CELL_W,
                                     row * UI_CELL_H,
                                     vlen * UI_CELL_W, UI_CELL_H,
                                     CGA_BLUE);
                        ui_draw_string(s, LEFT_VALUE_COL + 1, row, tbuf,
                                       CGA_WHITE, CGA_BLUE);
                        ui_draw_char(s, (LEFT_VALUE_COL + 1 + vlen) * UI_CELL_W,
                                     row * UI_CELL_H,
                                     ']', value_fg, CGA_LIGHT_GRAY);
                    } else {
                        char tbuf[VALUE_TBUF];
                        /* §src-label — the HDD Source row is cut in the middle (volume label
                         * in front, file name end behind); the others at the end, as before. */
                        if (dv_is_hdd_src(it->dyn) ||
                            dv_is_cd_media(it->dyn) ||                                    /* media: «(missing)» at the end too */
                            it->dyn == DV_FDD_A_MEDIA || it->dyn == DV_FDD_B_MEDIA)
                            elide_middle_to_cells(tbuf, sizeof(tbuf), vstr, VALUE_W_ONEOF);
                        else
                            truncate_to_cells(tbuf, sizeof(tbuf), vstr, VALUE_W_ONEOF);
                        UINT32 vlen = ui_strwidth_cells(tbuf);
                        ui_draw_char(s, LEFT_VALUE_COL * UI_CELL_W,
                                     row * UI_CELL_H,
                                     '[', value_fg, CGA_LIGHT_GRAY);
                        ui_draw_string(s, LEFT_VALUE_COL + 1, row, tbuf,
                                       value_fg, CGA_LIGHT_GRAY);
                        ui_draw_char(s, (LEFT_VALUE_COL + 1 + vlen) * UI_CELL_W,
                                     row * UI_CELL_H,
                                     ']', value_fg, CGA_LIGHT_GRAY);
                    }
                } else if (*vstr) {
                    /* TEXT value 가용 폭 = col 28..47 = 20 cells.
                     * 넘치면 잘림 (Aptio Classic 풍 무성 truncation). */
                    char tbuf[VALUE_TBUF];
                    truncate_to_cells(tbuf, sizeof(tbuf), vstr, VALUE_W_TEXT);
                    ui_draw_string(s, LEFT_VALUE_COL, row, tbuf,
                                   value_fg, CGA_LIGHT_GRAY);
                }
            }
            break;

        case SETUP_ITEM_SUBMENU:
            {
                /* "▶ Label" 형식.  drilldown 진입 가능 항목임을 지칭하는
                 * glyph (CP437 0x10) 를 노랑으로 앞에 붙임. */
                UINT32 label_fg = selected ? CGA_WHITE : CGA_BLUE;
                /* Leading spaces indent the whole row (a slot's ▶ Settings). */
                UINT32 ind = 0;
                while (it->label && it->label[ind] == ' ') ind++;
                ui_draw_char(s, (LEFT_LABEL_COL + ind) * UI_CELL_W, row * UI_CELL_H,
                             0x10 /* ► */, CGA_YELLOW, CGA_LIGHT_GRAY);
                if (it->label) {
                    ui_draw_string(s, LEFT_LABEL_COL + ind + 2, row, it->label + ind,
                                   label_fg, CGA_LIGHT_GRAY);
                }
                /* Machine tab: a read-only summary of what is behind the row. */
                if (it->dyn == DV_SUM_BOARD || it->dyn == DV_SUM_CPU || it->dyn == DV_SUM_ONB
                    || (it->dyn >= DV_STOR_IDE && it->dyn <= DV_STOR_FDD)) {
                    char sum[POPUP_LABEL_MAX + 1];
                    resolve_dynamic_value(it->dyn, sum, sizeof sum);
                    ui_draw_string(s, LEFT_VALUE_COL, row, sum,
                                   selected ? CGA_WHITE : CGA_DARK_GRAY, CGA_LIGHT_GRAY);
                }
            }
            break;

        case SETUP_ITEM_ONEOF:
            {
                /* TEXT 와 동일하게 그리되, value 를 [...] 으로 감싸 편집
                 * 가능 시각.  값 자체는 dyn 이 있으면 동적, 없으면 static.
                 * 폭 산수: col 28..47 = 20 cells = '[' + value + ']' →
                 * value 최대 VALUE_W_ONEOF (= 18) cells. */
                UINT32 label_fg = selected ? CGA_WHITE : CGA_BLUE;
                UINT32 value_fg = selected ? CGA_WHITE : ROW_FG(it);
                /* A card (or its option) that collides with another card's: red. */
                if (DV_IS_SLOT(it->dyn) && slot_any_conflict((UINTN)(it->dyn - DV_SLOT_FIRST)))
                    value_fg = selected ? CGA_LIGHT_RED : CGA_RED;
                if (DV_IS_OPT(it->dyn) &&
                    slot_opt_conflict(g_optdv[it->dyn - DV_OPT_FIRST].si, g_optdv[it->dyn - DV_OPT_FIRST].p, NULL, 0))
                    value_fg = selected ? CGA_LIGHT_RED : CGA_RED;
                if (it->label) {
                    ui_draw_string(s, LEFT_LABEL_COL, row, it->label,
                                   label_fg, CGA_LIGHT_GRAY);
                }
                char dyn_buf[POPUP_LABEL_MAX + 1];
                const char *vstr = it->value;
                if (it->dyn != DV_NONE) {
                    resolve_dynamic_value(it->dyn, dyn_buf, sizeof(dyn_buf));
                    value_column_short(it->dyn, dyn_buf, sizeof(dyn_buf));
                    vstr = dyn_buf;
                }
                if (!vstr) vstr = "";
                char tbuf[VALUE_TBUF];
                truncate_to_cells(tbuf, sizeof(tbuf), vstr, VALUE_W_ONEOF);
                UINT32 vlen = ui_strwidth_cells(tbuf);
                /* '[' + 잘린 value + ']' — 닫는 ']' 위치는 항상 column 끝
                 * (col 47 미만) 이라 우측 분할선/패널 침범 없음. */
                ui_draw_char(s, LEFT_VALUE_COL * UI_CELL_W, row * UI_CELL_H,
                             '[', value_fg, CGA_LIGHT_GRAY);
                ui_draw_string(s, LEFT_VALUE_COL + 1, row, tbuf,
                               value_fg, CGA_LIGHT_GRAY);
                ui_draw_char(s, (LEFT_VALUE_COL + 1 + vlen) * UI_CELL_W,
                             row * UI_CELL_H,
                             ']', value_fg, CGA_LIGHT_GRAY);
            }
            break;
        }
        row++;
    }
    {   /* more below? */
        UINT32 total = 0;
        for (UINT32 i = 0; i < f->item_count; i++) if (item_is_visible(&f->items[i])) total++;
        if (total > skip + list_rows(f))
            ui_draw_char(s, (BODY_DIV_COL - 1) * UI_CELL_W, (BODY_ROW_END - 1) * UI_CELL_H, 0x19,
                         CGA_YELLOW, CGA_LIGHT_GRAY);
    }
}

/* 우측 help panel 의 한 줄 그림 (잘라서 1줄만). */
static void draw_right_text(surface_t *s, UINT32 row, const char *text,
                            UINT32 fg)
{
    if (!text) return;
    UINT32 max_cols = SCREEN_COLS - RIGHT_PANEL_COL - 1;
    char buf[80];
    UINT32 n = 0;
    for (const char *p = text; *p && n < max_cols && n < sizeof(buf) - 1;
         p++, n++)
        buf[n] = *p;
    buf[n] = 0;
    ui_draw_string(s, RIGHT_PANEL_COL, row, buf, fg, CGA_LIGHT_GRAY);
}

/* 여러 줄 word-wrap.  공백에서 줄바꿈, 없으면 강제 자르기.
 * row_start..row_end_inclusive 범위 내에서 쓸 수 있는 만큼 쓰고 초과는 버림. */
static void draw_wrapped_text(surface_t *s,
                              UINT32 row_start, UINT32 row_end_incl,
                              const char *text, UINT32 fg)
{
    if (!text) return;
    UINT32 max_cols = SCREEN_COLS - RIGHT_PANEL_COL - 1;
    char buf[80];
    const char *p = text;
    UINT32 row = row_start;

    while (*p && row <= row_end_incl) {
        /* 선두 공백 건너뛰기 (단, 첫 줄 아니면 — 의도적 줄바꿈 허용 안 함) */
        while (*p == ' ') p++;
        if (!*p) break;

        /* 최대 max_cols 까지 스캔, 마지막 공백 위치 기록. */
        UINT32 n = 0;
        UINT32 last_space = 0;   /* 0 = 없음 */
        while (p[n] && n < max_cols) {
            if (p[n] == ' ') last_space = n;
            n++;
        }

        UINT32 line_len;
        if (p[n] && last_space > 0) {
            /* 끝에 닿지 않았고 공백이 있었으면 거기서 wrap. */
            line_len = last_space;
        } else {
            /* 끝에 닿았거나 공백이 없어 강제 break. */
            line_len = n;
        }

        if (line_len > sizeof(buf) - 1) line_len = sizeof(buf) - 1;
        for (UINT32 i = 0; i < line_len; i++)
            buf[i] = p[i];
        buf[line_len] = 0;

        ui_draw_string(s, RIGHT_PANEL_COL, row, buf, fg, CGA_LIGHT_GRAY);
        row++;
        p += line_len;
    }
}

/* §4.2 — a hotkey / video-capture row whose value is (auto) (in the hotkey capture: the
 * staged (auto)): the right panel says what that gives here, before the help.  FALSE =
 * not such a row. */
static BOOLEAN auto_now_text(const setup_item_t *it, char *out, UINTN cap)
{
    if (it->dyn >= DV_VCAP_FIRST && it->dyn <= DV_VCAP_LAST && it->dyn != DV_VCAP_FIRST + VCAP_ROW_SOURCE) {
        if (*vcap_field(it->dyn) != VCAP_AUTO) return FALSE;
        snprintf(out, cap, "Now: %s (OS Adapter Manager > Settings).", vcap_auto_label(it->dyn));
        return TRUE;
    }
    hotkey_action_t a = dv_to_hotkey_action(it->dyn);
    if (a >= HOTKEY_ACTION_COUNT) return FALSE;
    BOOLEAN aut = setup.editing_hk && setup.edit_hk_dyn == it->dyn
                ? setup.edit_hk_has_buffer && setup.edit_hk_buf_mods == HOTKEY_MODS_AUTO
                : hotkey_is_auto(&pending_setup_cfg.hotkeys[a]);
    if (!aut) return FALSE;
    hotkey_binding_t r = setup_cfg_hotkey_inherited(&pending_setup_cfg, a);
    char k[HOTKEY_STR_MAX];
    hotkey_format_display(&r, k, sizeof k);
    if (r.key || !pref_cfg_get()->hotkeys[a].key)
        snprintf(out, cap, "Now: %s (OS Adapter Manager > Settings).", k);
    else
        snprintf(out, cap, "Now: (none) - this machine uses that key for another action.");
    return TRUE;
}

static void draw_right_help(surface_t *s)
{
    const setup_form_t *f = current_form();
    UINT8 sel = setup.selected_item[setup.current_form];
    if (sel >= f->item_count) return;

    const setup_item_t *it = &f->items[sel];
    if (!item_is_selectable(it)) return;

    /* 우측 상단에도 한 줄 여백.  BODY_ROW0=2 이니 실제 내용은 row 3 부터. */
    UINT32 label_row = BODY_ROW0 + 1;
    UINT32 body_row0 = BODY_ROW0 + 3;           /* label 아래 한 줄 gap */
    UINT32 body_row_end = RIGHT_HELP_END - 1;   /* 수평 분할선 바로 위까지 */

    /* 첫 줄: 항목 이름.  좌측 들여쓰기용 leading space 는 우측 패널엔
     * 어울리지 않으므로 트림. */
    if (it->label) {
        const char *label = it->label;
        while (*label == ' ') label++;
        if (*label)
            draw_right_text(s, label_row, label, CGA_BLUE);
    }

    /* 두 번째부터: help 본문 wrap — (auto) 면 그것이 주는 값을 앞에 (§4.2). */
    static char help[640];
    char now[160];
    const char *lim = host_limit_note(it->dyn);           /* «Bare metal only.» · «Linux only.» first */
    if (auto_now_text(it, now, sizeof now)) {
        snprintf(help, sizeof help, "%s%s%s  %s", lim ? lim : "", lim ? "  " : "", now, it->help ? it->help : "");
        draw_wrapped_text(s, body_row0, body_row_end, help, CGA_BLUE);
    } else if (lim) {
        snprintf(help, sizeof help, "%s  %s", lim, it->help ? it->help : "");
        draw_wrapped_text(s, body_row0, body_row_end, help, CGA_BLUE);
    } else if (it->help)
        draw_wrapped_text(s, body_row0, body_row_end, it->help, CGA_BLUE);
}

/* 키 라벨 + 설명 한 줄.  key 는 노랑, desc 는 파랑. */
static void draw_legend_line(surface_t *s, UINT32 row,
                             const char *key, const char *desc)
{
    UINT32 col = RIGHT_PANEL_COL;
    if (key) {
        ui_draw_string(s, col, row, key, CGA_YELLOW, CGA_LIGHT_GRAY);
        col += strlen_ascii(key) + 1;  /* 1 cell gap */
    }
    if (desc) {
        ui_draw_string(s, col, row, desc, CGA_BLUE, CGA_LIGHT_GRAY);
    }
}

static void draw_right_legend(surface_t *s)
{
    UINT32 r = RIGHT_HELP_END + 1;

    /* Inline DATE/TIME 편집 중이면 그 컨텍스트의 키만 짧게 노출 — 일반   *
     * 네비게이션 키들은 모두 흡수돼 의미 없음.                            */
    if (setup.editing_dt) {
        draw_legend_line(s, r++, "\x1B\x1A",  ": Select Field");
        draw_legend_line(s, r++, "\x18\x19",  ": Change Value");
        draw_legend_line(s, r++, "0\x2D 9",   ": Type Digit");
        draw_legend_line(s, r++, "Tab",       ": Next Field");
        draw_legend_line(s, r++, "Enter",     ": Next / Commit");
        draw_legend_line(s, r++, "Esc",       ": Cancel");
        return;
    }

    /* Inline Hotkey 캡처 — staging buffer + Enter commit 모델.           */
    if (setup.editing_hk) {
        draw_legend_line(s, r++, "Ctrl/Alt", ": Modifier");
        draw_legend_line(s, r++, "Shift",    ": Modifier (opt)");
        draw_legend_line(s, r++, "any key",  ": Stage");
        draw_legend_line(s, r++, "Del",      ": (none)");
        draw_legend_line(s, r++, "BkSp",     ": (auto)");
        draw_legend_line(s, r++, "Enter",    ": Commit");
        draw_legend_line(s, r++, "Esc",      ": Cancel");
        return;
    }

    /* Read-only view mode — 스크롤 읽기 키 노출. */
    if (setup.viewing_text) {
        draw_legend_line(s, r++, "\x1B\x1A",     ": Scroll");
        draw_legend_line(s, r++, "Home",         ": Start");
        draw_legend_line(s, r++, "End",          ": End");
        draw_legend_line(s, r++, "Enter/Esc",    ": Exit View");
        return;
    }

    BOOLEAN at_root = at_root_form();
    /* sub-form 에서는 ←→ 가 동작하지 않으니 legend 도 ↑↓ 만.  Esc 는
     * "Previous" 로 의미가 바뀐다. */
    draw_legend_line(s, r++, "\x1B\x1A",  at_root ? ": Select Screen" : ": (in sub-menu)");
    draw_legend_line(s, r++, "\x18\x19",  ": Select Item");
    draw_legend_line(s, r++, "Enter",     ": Select");
    draw_legend_line(s, r++, "F1",        ": General Help");
    draw_legend_line(s, r++, "F9",        ": Setup Defaults");
    draw_legend_line(s, r++, "F10",       setup_only() ? ": Save & Exit" : ": Save & Reset");
    draw_legend_line(s, r++, "Esc",       at_root ? ": Exit" : ": Previous");
}

/* ================================================================== */
/* Top-level draw                                                      */
/* ================================================================== */

static void draw_all(void)
{
    surface_t *s = &hypervisor_surface;
    if (!s->pixels) return;

    /* §picker-overlay (2026-12-19 user) — the Media menu / hotkeys' Picker sits over the guest like the menu it came
     * from; Setup is only the code behind it.  Nothing to show before it opens and after it closes (used = 0). */
    if (g_media_overlay) {
        rect_t r = { 0, 0, 0, 0 };
        if (ui_picker_is_active()) {
            ui_picker_draw_onto(s, TRUE);
            ui_picker_rect_px(&r);
        }
        s->used = r;
        s->dirty = r;
        return;
    }

    /* 전체 배경 한 번 회색으로 — title/version bar 가 위에 덮어 그림. */
    ui_fill_rect(s, 0, 0,
                 SCREEN_COLS * UI_CELL_W, SCREEN_ROWS * UI_CELL_H,
                 CGA_LIGHT_GRAY);

    draw_title_bar(s);
    draw_tab_bar(s);
    draw_body_bg(s);
    draw_left_items(s);
    draw_right_help(s);
    draw_right_legend(s);
    draw_version_bar(s);

    /* popup 은 본체 위에 마지막에 덮어 그림 */
    if (setup.popup_active) draw_popup(s);

    /* Picker 모달 — popup 보다도 더 상위 (둘이 동시에 활성될 일은 없지만
     * 코드상 picker 가 가장 마지막). */
    ui_picker_draw_onto(s, FALSE);

    s->used.x = 0;
    s->used.y = 0;
    s->used.w = SCREEN_COLS * UI_CELL_W;
    s->used.h = SCREEN_ROWS * UI_CELL_H;
    /* ★DELIBERATELY the whole surface — do not "optimize" this to a per-widget
     * dirty rect without a mechanism that cannot under-report.
     *
     * Cost, measured on bare metal (2026-08-06): one redraw here — even the 1 Hz
     * clock digit — drives a full 720x400 composite blit, a full 1440x800 integer
     * upscale and a 5.12 MB flush copy, ~4.2 ms.  That is small in absolute terms
     * (the Setup screen redraws ~2.4x/s, ~1% of a core) and the conservative
     * marking is why the UI is reliable.
     *
     * Under-reporting dirty is the failure this codebase has already paid for:
     * 30a95a3b (publish-gap dirty loss = the structural cause of a PERMANENT
     * afterimage on real hardware), 18e5849a (compositor dirty consume race,
     * persistent afterimage), a2bc93b6 (gate missing four inputs — an invisible
     * modal).  A declared-dirty scheme regresses the moment one draw path forgets
     * to declare.  The only safe reduction is CONTENT-derived damage (diff the
     * composed surface against the previous frame and take the bounding box),
     * which cannot under-report by construction. */
    s->dirty  = s->used;
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void ui_setup_enter(void)
{
    /* form 별 selected_item 을 첫 selectable 로 초기화 — 매 진입마다
     * 일관된 시작점. */
    setup.current_tab  = 0;
    setup.current_form = tabs[0].root_form;
    setup.settings_si  = -1;
    pending_reload_from_singleton();   /* the forms built from the catalog need the machine */
    for (UINT32 i = 0; i < FORM_COUNT; i++)
        setup.selected_item[i] = first_selectable_item(&forms[i]);
    setup.popup_active = FALSE;
    setup.editing_dt   = FALSE;
    setup.editing_hk   = FALSE;
    setup.viewing_text = FALSE;
    setup.last_rtc_tick_tsc = tsc_rdtsc();

    /* leftover picker state (e.g. forced ACTIVE→SETUP cycle while picker
     * was open) — Setup 진입은 항상 root 본문부터 보여야 한다. */
    if (ui_picker_is_active())
        ui_picker_dismiss();
    rom_ask_cancel();                    /* §rom-ask — Setup was left with the question open */
    {
        ui_picker_result_t junk;
        (void)ui_picker_consume_result(&junk);
    }

    /* pending 작업본을 현재 싱글턴 상태로 초기화 — 편집 누적은 여기서만. */
    pending_reload_from_singleton();

    draw_all();
    setup.dirty = FALSE;
}

void ui_setup_leave(void)
{
    /* hypervisor_surface.used 는 ui.c 가 ACTIVE/RUNNING 복귀 시 적절히
     * 처리한다 (draw_layer1_menu 가 메뉴 박스로 축소, 또는
     * clear_overlay_used 가 0). */
}

void ui_setup_set_pre_vm(BOOLEAN flag)
{
    setup_pre_vm = flag;
}

BOOLEAN ui_setup_is_pre_vm(void)
{
    return setup_pre_vm;
}

/* 탭 전환 — sub-form 에 들어가 있다 해도 root 로 끌어내고 탭만 이동. */
static void switch_tab(UINT8 new_tab)
{
    setup.current_tab  = new_tab;
    setup.current_form = tabs[new_tab].root_form;
    setup.dirty = TRUE;
}

/* Save & Exit 액션 — Tools/SaveExit 폼의 항목 위에서 Enter 시 분기.
 * label 매칭으로 액션 식별 (간단). */
static void invoke_saveexit_action(const char *label);

/* Forward — definitions sit later in the file with the rest of the
 * Save & Exit machinery; ui_setup_tick uses do_save_silent. */
static BOOLEAN do_save_silent(void);
static BOOLEAN label_eq(const char *a, const char *b);

/* Save & Exit / Discard & Exit / Save & Reboot 액션이 만든 종료 요청.
 * ui_setup_consume_exit_request() 가 polling 후 cleared. */
static ui_setup_exit_t setup_exit_request;

/* Save & Exit 탭의 5 액션은 모두 Yes/No confirm modal 경유.  사용자가
 * 항목 위에서 Enter 누르면 modal 띄우고 pending_action 에 어떤 액션을
 * 대기 중인지 기록.  ui_setup_tick 이 modal dismiss 를 본 뒤 cancelled
 * 상태에 따라 분기 (No/Esc 면 액션 스킵, Yes 면 액션 실행). */
typedef enum {
    PA_NONE = 0,
    PA_SAVE_RESET,
    PA_SAVE_EXIT,
    PA_DISCARD_EXIT,
    PA_LOAD_DEFAULTS,
    PA_DISCARD,
    PA_DELETE_DISK,         /* §del-disk · §file-tools — g_del_path, from any Setup Picker */
    PA_NEW_DISK_SIZE,       /* §pass-warn — g_new_disk_mb, over the class's limit: go on to its name */
    PA_PASSTHROUGH,         /* §pass-warn — g_pass_pos · g_pass_idx, after «not recommended» */
} pending_action_t;
static UINT8 pending_action;
static ide_position_t g_pass_pos;     /* §pass-warn — what PA_PASSTHROUGH applies */
static UINT8          g_pass_idx;
static void warn_ask(const char *title, const char *why, const char *question, pending_action_t act)
{
    static char body[420], buf[10][52];
    const char *lines[10];
    snprintf(body, sizeof body, "%s  %s", why, question);
    UINT32 n = 0;                                  /* wrapped at words, like modal_wrapped */
    for (const char *t = body; *t && n < 10; ) {
        while (*t == ' ') t++;
        UINT32 len = 0, cut = 0;
        while (t[len] && len < 50) { if (t[len] == ' ') cut = len; len++; }
        if (t[len] && cut) len = cut;
        snprintf(buf[n], sizeof buf[n], "%.*s", (int)len, t);
        lines[n] = buf[n]; n++;
        t += len;
    }
    ui_modal_confirm_lines(title, lines, n);
    pending_action = act;
    setup.dirty = TRUE;
}
static void pass_warn_ask(ide_position_t pos, UINT8 idx, const char *why)
{
    g_pass_pos = pos;
    g_pass_idx = idx;
    warn_ask("Passthrough Not Advised", why, "Use the disk anyway?", PA_PASSTHROUGH);
}

/* §file-tools — F5 copy · F6 rename · F8 / Del delete on a file in ANY Setup Picker, on any
 * volume (2026-11-19 user: the host's volumes are written anyway — an image on one is changed
 * by the guest, snapshots and the install folder live there; a passthrough disk cannot even be
 * picked).  What stays guarded is not «whose folder» but:
 *   - a file in use: in the running machine (HDD slot · inserted floppy / CD) — not copied
 *     while the guest may write it (HDD · floppy), not renamed or deleted; one a slot, a drive
 *     or a ROM / BMP setting names in the edits being made is not deleted either;
 *   - references follow a rename: the edits being made, the live machine and the saved
 *     TOPOLOGY.INI / SETUP.INI (HDD images · media `image` / `last` · ROM files · POST BMPs);
 *   - a read-only volume says so before trying.
 * A copy lands next to its original.  Delete asks; PA_DELETE_DISK unlinks it. */
enum { REF_HDD, REF_FDD, REF_CD, REF_LAST, REF_CFG };

typedef struct {
    const char *host;           /* the file, resolved */
    const char *newname;        /* rename: the new last path component */
    BOOLEAN     hit;
    UINT8       kind;           /* of the first hit */
    char        where[96];
} ref_ctx_t;

/* A reference → the host path it names ("" if none / unresolvable). */
static void ref_host(const char *ref, UINT8 kind, char *out, UINTN cap)
{
    out[0] = 0;
    if (!ref || !*ref) return;
    if (kind == REF_HDD) {                       /* a pool name or another volume's file */
        if (!disk_image_host_path(ref, out, cap, FALSE)) out[0] = 0;
        return;
    }
    if (EFI_ERROR(fs_ref_host_path(ref, out, cap))) out[0] = 0;
}

/* Visit one reference: record the first match (find) and, with ctx->newname, rename it. */
static void ref_visit(char *ref, UINTN cap, UINT8 kind, const char *where, ref_ctx_t *x)
{
    char h[TOPO_PATH_MAX + 512];
    ref_host(ref, kind, h, sizeof h);
    if (!h[0] || strcmp(h, x->host)) return;
    if (!x->hit && kind != REF_LAST) { x->hit = TRUE; x->kind = kind; snprintf(x->where, sizeof x->where, "%s", where); }
    if (x->newname) {
        char *slash = strrchr(ref, '/');
        UINTN keep = slash ? (UINTN)(slash + 1 - ref) : 0;
        if (keep + strlen(x->newname) < cap) snprintf(ref + keep, cap - keep, "%s", x->newname);
    }
}

static void ref_walk_topo(topology_t *t, ref_ctx_t *x)
{
    static char w[96];
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++)
        if (t->hdd[i].present && t->hdd[i].id_type == HDD_IDENTITY_IMAGE) {
            snprintf(w, sizeof w, "the hard disk at %s", ide_pos_label(t->hdd[i].ide));
            ref_visit(t->hdd[i].image, sizeof t->hdd[i].image, REF_HDD, w, x);
        }
    for (UINTN i = 0; i < TOPO_MAX_FDD; i++) {
        snprintf(w, sizeof w, "the floppy in drive %c", (char)('A' + i));
        ref_visit(t->fdd[i].image, sizeof t->fdd[i].image, REF_FDD, w, x);
        ref_visit(t->fdd[i].last,  sizeof t->fdd[i].last,  REF_LAST, w, x);
    }
    for (UINTN i = 0; i < TOPO_MAX_CD; i++)
        if (t->cd[i].present) {
            snprintf(w, sizeof w, "the CD in %s", ide_pos_label(t->cd[i].ide));
            ref_visit(t->cd[i].image, sizeof t->cd[i].image, REF_CD, w, x);
            ref_visit(t->cd[i].last,  sizeof t->cd[i].last,  REF_LAST, w, x);
        }
}

static void ref_walk_cfg(setup_cfg_t *c, ref_ctx_t *x)
{
    static char w[96];
    for (UINTN i = 0; i < SETUP_ROMS; i++)
        if (c->roms[i].ref[0]) {
            snprintf(w, sizeof w, "the ROM file of the %s", c->roms[i].dev < DEV_COUNT ? devspec_devs[c->roms[i].dev].label : "device");
            ref_visit(c->roms[i].ref, sizeof c->roms[i].ref, REF_CFG, w, x);
        }
    ref_visit(c->sysrom_ref, sizeof c->sysrom_ref, REF_CFG, "the System BIOS ROM file", x);
    if (monitor_model_find(c->monitor_edid) == MONITOR_FIND_FILE)  ref_visit(c->monitor_edid,  sizeof c->monitor_edid,  REF_CFG, "Monitor-1's EDID file", x);
    if (c->monitor2_edid[0] && monitor_model_find(c->monitor2_edid) == MONITOR_FIND_FILE)
        ref_visit(c->monitor2_edid, sizeof c->monitor2_edid, REF_CFG, "Monitor-2's EDID file", x);
    if (!str_eq(c->post_logo, POST_LOGO_AUTO))
        ref_visit(c->post_logo,  sizeof c->post_logo,  REF_CFG, "the POST logo", x);
    ref_visit(c->post_mark,  sizeof c->post_mark,  REF_CFG, "the POST cert mark", x);
}

/* In the running machine (a guest has run since this Setup's POST)?  kinds: bitmask of 1<<REF_*. */
static BOOLEAN file_in_running_guest(const char *host, UINT32 kinds, ref_ctx_t *x)
{
    memset(x, 0, sizeof *x);
    x->host = host;
    const topology_t *live = topology_get();
    if (setup_pre_vm || !live) return FALSE;
    static topology_t t;
    t = *live;
    ref_walk_topo(&t, x);
    return x->hit && (kinds & (1u << x->kind));
}

/* Resolve the Picker's ref, check the volume is writable.  FALSE = refused (said why). */
static BOOLEAN file_tool_target(const char *ref, const char *title, char *host, UINTN cap)
{
    if (EFI_ERROR(fs_ref_host_path(ref, host, cap))) return FALSE;
    char dir[TOPO_PATH_MAX + 512];
    snprintf(dir, sizeof dir, "%s", host);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    struct statvfs v;
    if (!statvfs(slash ? dir : ".", &v) && (v.f_flag & ST_RDONLY)) {
        const char *ro = getenv("OSA_HOST_RO");
        modal_wrapped(title, ro && *ro
            ? "This drive is read-only - Windows did not shut down completely (Fast Startup).  "
              "Start Windows, hold Shift and click Shut down, then try again."
            : "This volume is read-only.");
        return FALSE;
    }
    return TRUE;
}

/* §pool-lock — the file is a hard disk image another machine has open (its flock):
 * refused, whatever this machine's own settings say.  TRUE = refused (said why). */
static BOOLEAN file_busy_elsewhere(const char *host, const char *name)
{
    if (!disk_image_busy_elsewhere(host)) return FALSE;
    static char why[200];
    char who[64];
    disk_pool_holder(host, who, sizeof who);       /* its .osaw says who (§pool-gen) */
    if (who[0]) snprintf(why, sizeof why, "%s is open in the machine \"%s\" right now.  Power that machine off first.", name, who);
    else        snprintf(why, sizeof why, "%s is open in another machine right now.  Power that machine off first.", name);
    modal_wrapped("File In Use", why);
    return TRUE;
}

static char    g_del_path[TOPO_PATH_MAX + 512], g_del_name[TOPO_PATH_MAX];
static char    g_copy_host[TOPO_PATH_MAX + 512];
static BOOLEAN g_copy_asking;
static char    g_ren_host[TOPO_PATH_MAX + 512];
static BOOLEAN g_ren_asking;

static const char *split_dir(char *path);

static void file_picker_delete(const char *ref, const char *name, UINT64 size_bytes)
{
    static char why[360], body[200];
    char host[TOPO_PATH_MAX + 512];
    ref_ctx_t x;
    if (pending_action != PA_NONE || g_copy_asking || g_ren_asking) return;
    if (!file_tool_target(ref, "Delete File", host, sizeof host)) return;
    if (file_busy_elsewhere(host, name)) return;
    BOOLEAN running = file_in_running_guest(host, ~0u, &x);
    if (!running) {                               /* the edits being made */
        memset(&x, 0, sizeof x);
        x.host = host;
        ref_walk_topo(&pending_topology, &x);
        if (!x.hit) ref_walk_cfg(&pending_setup_cfg, &x);
    }
    if (x.hit) {
        snprintf(why, sizeof why, "%s is %s%s.  %s first%s.", name, x.where,
                 running ? " in the running machine" : "",
                 x.kind == REF_CFG ? "Clear that setting" : x.kind == REF_HDD ? "Set that position to (none) or give it another disk"
                                                          : "Eject it",
                 running && x.kind == REF_HDD ? ", Save & Reset" : "");
        modal_wrapped("File In Use", why);
        return;
    }
    /* §pool-refs — a pool image another machine of this install has as a hard disk
     * (its TOPOLOGY.INI or TOPOLOGY.DEFAULTS.INI): refused, with their names. */
    {
        const char *pool = disk_pool_dir();
        char dir[TOPO_PATH_MAX + 512], inst[TOPO_PATH_MAX + 512], users[160];
        snprintf(dir, sizeof dir, "%s", host);
        const char *nm = split_dir(dir);
        if (pool && !strcmp(dir, pool) && mgr_install_of_pool(pool, inst, sizeof inst)
            && mgr_pool_users(inst, meta_machine_name(), nm, users, sizeof users)) {
            snprintf(why, sizeof why, "%s is a hard disk of the machine %s.  Take it out of that "
                     "machine's Setup first.", name, users);
            modal_wrapped("File In Use", why);
            return;
        }
    }
    snprintf(g_del_path, sizeof g_del_path, "%s", host);
    snprintf(g_del_name, sizeof g_del_name, "%s", name);
    UINT64 kb = size_bytes >> 10;
    if (kb >= (1u << 20))  snprintf(body, sizeof body, "Delete %s (%llu GB)?  Everything in it is lost.", name, (unsigned long long)(kb >> 20));
    else if (kb >= 1024)   snprintf(body, sizeof body, "Delete %s (%llu MB)?  Everything in it is lost.", name, (unsigned long long)(kb >> 10));
    else                   snprintf(body, sizeof body, "Delete %s (%llu KB)?  Everything in it is lost.", name, (unsigned long long)kb);
    ui_modal_confirm("Delete File", body);
    pending_action = PA_DELETE_DISK;
    setup.dirty = TRUE;
}

static void file_picker_copy(const char *ref, const char *name, UINT64 size_bytes)
{
    (void)size_bytes;
    static char why[220], def[TOPO_PATH_MAX + 8];
    char host[TOPO_PATH_MAX + 512];
    ref_ctx_t x;
    if (pending_action != PA_NONE || g_copy_asking || g_ren_asking) return;
    if (!file_tool_target(ref, "Copy File", host, sizeof host)) return;
    if (file_busy_elsewhere(host, name)) return;
    if (file_in_running_guest(host, (1u << REF_HDD) | (1u << REF_FDD), &x)) {
        snprintf(why, sizeof why, "%s is %s in the running machine - the guest may be writing it, "
                 "so a copy now would not be whole.  Copy it with the machine powered off "
                 "(or eject it first).", name, x.where);
        modal_wrapped("File In Use", why);
        return;
    }
    snprintf(g_copy_host, sizeof g_copy_host, "%s", host);
    snprintf(def, sizeof def, "%s", name);
    char *dot = strrchr(def, '.');
    char ext[16] = "";
    if (dot && strlen(dot) < sizeof ext) { snprintf(ext, sizeof ext, "%s", dot); *dot = 0; }
    str_append(def, sizeof def, "-COPY");
    str_append(def, sizeof def, ext);
    ui_modal_input("Copy File - Name of the Copy", def, 64);
    g_copy_asking = TRUE;
    setup.dirty = TRUE;
}

static void file_picker_rename(const char *ref, const char *name, UINT64 size_bytes)
{
    (void)size_bytes;
    static char why[220];
    char host[TOPO_PATH_MAX + 512];
    ref_ctx_t x;
    if (pending_action != PA_NONE || g_copy_asking || g_ren_asking) return;
    if (!file_tool_target(ref, "Rename File", host, sizeof host)) return;
    if (file_busy_elsewhere(host, name)) return;
    if (file_in_running_guest(host, ~0u, &x)) {
        snprintf(why, sizeof why, "%s is %s in the running machine.  Rename it with the machine "
                 "powered off%s.", name, x.where, x.kind == REF_HDD ? "" : ", or eject it first");
        modal_wrapped("File In Use", why);
        return;
    }
    snprintf(g_ren_host, sizeof g_ren_host, "%s", host);
    ui_modal_input("Rename File - New Name", name, 64);
    g_ren_asking = TRUE;
    setup.dirty = TRUE;
}

/* Split a host path into its folder (in place) and name. */
static const char *split_dir(char *path)
{
    char *s = strrchr(path, '/');
    if (!s) return path;
    *s = 0;
    return s + 1;
}

/* §self-update (DESIGN-SELF-UPDATE.md §5) — Main ▶ Version Number: Enter asks; the download runs on
 * its own (osa-install update-fetch) and the toast says how it goes.  Never automatic. */
static BOOLEAN g_update_asking;
static void update_ask(void)
{
    static char body[300];
    switch (su_state()) {
    case SU_AVAILABLE: case SU_FAILED:
        if (su_state() == SU_FAILED)
            snprintf(body, sizeof body, "The last download failed (%.120s).  Try again to download OS Adapter %s (about %u MB)?",
                     su_error(), su_version(), su_size_mb());
        else
            snprintf(body, sizeof body, "OS Adapter %s is out (this is %s).  Download it (about %u MB)?  It starts from the "
                     "next start; nothing changes until then.", su_version(), su_installed(), su_size_mb());
        modal_wrapped_confirm("OS Adapter Update", body);
        g_update_asking = TRUE;
        break;
    case SU_RUNNING:
        snprintf(body, sizeof body, "Downloading OS Adapter %s: %u of %u MB", su_version(), su_progress_mb(), su_size_mb());
        ui_toast_show(body);
        break;
    case SU_READY:
        snprintf(body, sizeof body, "OS Adapter %s is ready - it starts from the next start", su_version());
        ui_toast_show(body);
        break;
    default:
        break;
    }
}
static void update_tick(void)
{
    static su_state_t last = SU_NONE;
    static char msg[160];
    if (g_update_asking && !ui_modal_is_visible()) {
        g_update_asking = FALSE;
        setup.dirty = TRUE;
        if (!ui_modal_was_cancelled()) {
            if (su_start() == 0) { snprintf(msg, sizeof msg, "Downloading OS Adapter %s...", su_version()); ui_toast_show(msg); }
            else ui_toast_show("Could not start the update download");
        }
    }
    su_state_t st = su_state();
    if (st != last) {
        if (last == SU_RUNNING && st == SU_READY) {
            snprintf(msg, sizeof msg, "OS Adapter %s is ready - it starts from the next start", su_version());
            ui_toast_show(msg);
        } else if (last == SU_RUNNING && st == SU_FAILED) {
            snprintf(msg, sizeof msg, "The update download failed: %.100s", su_error());
            ui_toast_show(msg);
        }
        last = st;
        setup.dirty = TRUE;
    }
    if (st == SU_AVAILABLE || st == SU_FAILED || st == SU_RUNNING) setup.dirty = TRUE;     /* blink · progress */
}

static void file_rename_tick(void)
{
    static char err[200], got[300], msg[160], dir[TOPO_PATH_MAX + 512];
    if (!g_ren_asking || ui_modal_is_visible()) return;
    g_ren_asking = FALSE;
    setup.dirty = TRUE;
    if (ui_modal_was_cancelled()) return;
    snprintf(dir, sizeof dir, "%s", g_ren_host);
    const char *old = split_dir(dir);
    if (EFI_ERROR(mgr_rename_disk_image(dir, old, ui_modal_input_text(), got, sizeof got, err, sizeof err))) {
        modal_wrapped("Rename File", err);
        return;
    }
    if (!strcmp(got, old)) return;
    /* Follow the references: the edits · the live machine · the saved files. */
    ref_ctx_t x;
    memset(&x, 0, sizeof x);
    x.host = g_ren_host;
    x.newname = got;
    static topology_t t;
    static setup_cfg_t c;
    ref_walk_topo(&pending_topology, &x);
    ref_walk_cfg(&pending_setup_cfg, &x);
    const topology_t *lt = topology_get();
    if (lt) { t = *lt; ref_walk_topo(&t, &x); topology_set_live(&t); }
    const setup_cfg_t *lc = setup_cfg_get();
    if (lc) { c = *lc; ref_walk_cfg(&c, &x); setup_cfg_set_live(&c); }
    if (!EFI_ERROR(topology_load(&t)))  { BOOLEAN h = x.hit; x.hit = FALSE; ref_walk_topo(&t, &x); if (x.hit) topology_write_disk(&t); x.hit = x.hit || h; }
    if (!EFI_ERROR(setup_cfg_load(&c))) { BOOLEAN h = x.hit; x.hit = FALSE; ref_walk_cfg(&c, &x);  if (x.hit) setup_cfg_write_disk(&c); x.hit = x.hit || h; }
    if (x.hit) pending_touched();
    /* A pool image: every machine of the install that names it follows too — this one's
     * TOPOLOGY.DEFAULTS.INI included (its TOPOLOGY.INI is already the new name above). */
    const char *pool = disk_pool_dir();
    if (pool && !strcmp(dir, pool))
        mgr_pool_rename_refs(pool, NULL, old, got);
    snprintf(msg, sizeof msg, "Renamed %.40s to %.40s", old, got);
    ui_toast_show(msg);
    ui_picker_refresh();
    build_slot_forms();
}

/* §new-disk — the size is chosen (g_new_disk_mb · g_new_disk_pos): ask the name next
 * (DESIGN-INSTALL-LAYOUT.md §이름 · 만들기): <machine>-<drive>.IMG offered — the drive letter this
 * slot's disk would get (C: for the first hard disk in IDE order).  new_disk_tick makes it once
 * the name is in. */
static void new_disk_ask_name(void)
{
    static char def[160];
    char letter = 'C';
    for (UINT32 p = 0; p < (UINT32)g_new_disk_pos; p++) {
        UINTN si = 0;
        if (pending_slot_at((ide_position_t)p, &si) == SLOT_KIND_HDD
            && pending_topology.hdd[si].id_type != HDD_IDENTITY_NONE) letter++;
    }
    mgr_default_disk_name(new_disk_dir(), meta_machine_name(), letter, def, sizeof def);
    mgr_size_text(g_new_disk_mb, g_new_disk_size, sizeof g_new_disk_size);
    ui_modal_input("New Disk Image - Name", def, 64);
    g_new_disk_asking = TRUE;
    setup.dirty = TRUE;
}

static BOOLEAN g_new_disk_making;      /* on the worker (mgr_new_disk_start) */
static char    g_new_disk_name[300];
static void new_disk_making_tick(void);

/* §new-disk — the name is in: make the image in the pool (new_disk_making_tick puts it in the slot). */
static void new_disk_tick(void)
{
    static char err[200];
    if (g_new_disk_making) { new_disk_making_tick(); return; }
    if (g_new_disk_size_asking && !ui_modal_is_visible()) {     /* §disk-sizes — «Other size...» typed */
        g_new_disk_size_asking = FALSE;
        if (ui_modal_was_cancelled()) return;
        UINT32 mb; static char why[160];
        if (!mgr_parse_size(ui_modal_input_text(), &mb, why, sizeof why)) { modal_wrapped("New Disk Image", why); return; }
        const char *dir = new_disk_dir();
        BOOLEAN sparse = TRUE;
        UINT64 free_mb = dir ? mgr_vol_free_mb(dir, &sparse) : 0;
        if (mb + (UINT64)MGR_VOL_RESERVE_MB > free_mb) { modal_wrapped("New Disk Image", "Not enough free space on that volume."); return; }
        g_new_disk_mb = mb;
        static char whyw[320];
        if (image_size_warn(new_disk_class(), mb, TOPO_POS_IS_USB(g_new_disk_pos), whyw, sizeof whyw))
            warn_ask("Size Not Advised", whyw, "Make it anyway?", PA_NEW_DISK_SIZE);
        else
            new_disk_ask_name();
        return;
    }
    if (!g_new_disk_asking || ui_modal_is_visible()) return;
    g_new_disk_asking = FALSE;
    setup.dirty = TRUE;
    if (ui_modal_was_cancelled()) return;
    if (EFI_ERROR(mgr_new_disk_start(new_disk_dir(), g_new_disk_mb, ui_modal_input_text(),
                                     g_new_disk_name, sizeof g_new_disk_name, err, sizeof err))) {
        modal_wrapped("New Disk Image", err);
        return;
    }
    g_new_disk_making = TRUE;
}

/* §image-fill — being made: a box says how far (Esc stops it; nothing else in Setup meanwhile), then it goes in the slot. */
static void new_disk_making_tick(void)
{
    static char err[200], msg[160], l1[100], pr[64];
    static UINT64 t0, shown;                            /* ms · 0 = not started, box not up */
    const char *got = g_new_disk_name;
    EFI_STATUS st;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    UINT64 now = (UINT64)ts.tv_sec * 1000 + (UINT64)ts.tv_nsec / 1000000;
    if (!t0) { t0 = now; shown = 0; }
    if (!mgr_create_poll(&st, err, sizeof err)) {
        static BOOLEAN stop;
        if (!shown) stop = FALSE;
        if (shown && !stop && !ui_modal_is_visible()) { stop = TRUE; mgr_create_cancel(); }
        if (!stop && now - (shown ? shown : t0) >= (shown ? 1000u : 300u)) {
            shown = now;
            if (!mgr_create_progress(pr, sizeof pr)) snprintf(pr, sizeof pr, "finishing");
            snprintf(l1, sizeof l1, "Writing %.40s", got);
            const char *ln[] = { l1, pr, "" };
            ui_modal_progress_lines("New Disk Image", ln, 3);
            setup.dirty = TRUE;
        }
        return;
    }
    if (shown && ui_modal_is_visible()) ui_modal_dismiss();
    t0 = 0;
    g_new_disk_making = FALSE;
    setup.dirty = TRUE;
    if (EFI_ERROR(st)) { modal_wrapped("New Disk Image", err); return; }
    /* `image =`: a pool name (with its sub-folder) · or the other volume's ref + name. */
    static char img[TOPO_PATH_MAX + 320];
    if (!g_new_disk_dir_ref[0])                         snprintf(img, sizeof img, "%s", got);
    else if (!strncmp(g_new_disk_dir_ref, "pool:/", 6)) snprintf(img, sizeof img, "%s%s", g_new_disk_dir_ref + 6, got);
    else                                                snprintf(img, sizeof img, "%s%s", g_new_disk_dir_ref, got);
    hdd_set_image(g_new_disk_pos, img);
    snprintf(msg, sizeof msg, "Created %.60s (%s) - applies after Save & Reset", got, g_new_disk_size);
    ui_toast_show(msg);
}

/* The tick's half of copy: start it once the name is in, then show its progress. */
static void file_copy_tick(void)
{
    static char msg[160], err[200], got[300], dir[TOPO_PATH_MAX + 512];
    static UINT32 last_pct = 101;
    if (g_copy_asking && !ui_modal_is_visible()) {
        g_copy_asking = FALSE;
        if (!ui_modal_was_cancelled()) {
            snprintf(dir, sizeof dir, "%s", g_copy_host);
            const char *src = split_dir(dir);
            if (EFI_ERROR(mgr_copy_disk_start(dir, src, ui_modal_input_text(), got, sizeof got, err, sizeof err)))
                modal_wrapped("Copy File", err);
            else
                last_pct = 101;
        }
        setup.dirty = TRUE;
    }
    UINT32 pct = 0;
    int st = mgr_copy_disk_poll(&pct, got, sizeof got);
    if (st == 1 && pct / 5 != last_pct / 5) {          /* a toast every 5 % */
        last_pct = pct;
        snprintf(msg, sizeof msg, "Copying to %.60s ... %u %%", got, (unsigned)pct);
        ui_toast_show(msg);
    } else if (st == 2) {
        snprintf(msg, sizeof msg, "Copied to %.60s", got);
        ui_toast_show(msg);
        ui_picker_refresh();
        setup.dirty = TRUE;
    } else if (st == 3) {
        snprintf(err, sizeof err, "The copy failed (%s).  Nothing was left behind.", got);
        modal_wrapped("Copy File", err);
        setup.dirty = TRUE;
    }
}

/* Every Setup Picker gets the three file keys. */
static void picker_file_tools(void)
{
    ui_picker_set_delete_cb(file_picker_delete);
    ui_picker_set_copy_cb(file_picker_copy);
    ui_picker_set_rename_cb(file_picker_rename);
}


void ui_setup_handle_key(UINT16 key, BOOLEAN down)
{
    /* Hotkey 캡처는 modifier 의 up/down 양쪽 다 봐야 라이브 미리보기가
     * 정확 (Ctrl 떼면 표시에서 사라져야 함).  나머지 sub-state 는 down
     * 만 의미 있으니 아래 게이트로 통과시킨다. */
    if (setup.editing_hk) {
        edit_hk_handle_key(key, down);
        return;
    }

    if (!down) return;

    /* Picker 모달이 가장 안쪽 sub-state — popup 보다도 우선.  Esc 외 키도
     * picker 가 swallow 해서 Setup body 로 새지 않게 한다. */
    if (ui_picker_is_active()) {
        ui_picker_handle_key(key, down);
        setup.dirty = TRUE;
        return;
    }

    /* popup 활성 시 모든 키 popup 으로 */
    if (setup.popup_active) {
        popup_handle_key(key, down);
        return;
    }

    /* inline date/time 편집 중이면 모든 키를 그쪽으로. */
    if (setup.editing_dt) {
        edit_dt_handle_key(key, down);
        return;
    }
    /* editing_hk 는 이 함수 진입부에서 이미 라우팅 — modifier up 도 잡으려고
     * `!down` 게이트보다 위에 둠. */

    /* read-only view mode 도 마찬가지 — Esc 외 키는 모두 view 가 흡수. */
    if (setup.viewing_text) {
        view_handle_key(key, down);
        return;
    }

    BOOLEAN at_root = at_root_form();

    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        switch (sc) {
        case 0x4B: /* Left — 이전 탭 (sub-form 에선 무시) */
            if (at_root) {
                UINT8 nt = (setup.current_tab == 0)
                    ? (UINT8)(TAB_COUNT - 1)
                    : (UINT8)(setup.current_tab - 1);
                switch_tab(nt);
            }
            break;
        case 0x4D: /* Right — 다음 탭 (sub-form 에선 무시) */
            if (at_root) {
                switch_tab((UINT8)((setup.current_tab + 1) % TAB_COUNT));
            }
            break;
        case 0x48: /* Up — 이전 항목 */
            {
                const setup_form_t *f = current_form();
                UINT8 sel = setup.selected_item[setup.current_form];
                setup.selected_item[setup.current_form] =
                    navigate_item(f, sel, -1);
                setup.dirty = TRUE;
            }
            break;
        case 0x50: /* Down — 다음 항목 */
            {
                const setup_form_t *f = current_form();
                UINT8 sel = setup.selected_item[setup.current_form];
                setup.selected_item[setup.current_form] =
                    navigate_item(f, sel, +1);
                setup.dirty = TRUE;
            }
            break;
        }
        return;
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x0F /* Tab */) {
        if (at_root)
            switch_tab((UINT8)((setup.current_tab + 1) % TAB_COUNT));
        return;
    }
    /* F1 — General Help.  본문은 이 UI 의 메타 안내 (BIOS Setup 과의 차이,
     * 항목 종류, 변경 시점 두 종류) 만.  항목별 시점/특성은 우측 패널
     * description 이 책임 — 그래야 사용자가 항목 위에 있을 때 바로 보인다.
     * 백엔드 누설 회피 ("hypervisor" / "guest" 같은 구현 단어 사용 안 함). */
    if (sc == 0x3B /* F1 */) {
        if (pending_action == PA_NONE) {
            static const char *const help_lines[] = {
                "",
                "This Setup configures the PC inside this app",
                "and the app's own features.",
                "",
                "Items come in two kinds:",
                "  PC hardware  - RAM, disks, display, sound, ...",
                "  App features - snapshots, hotkeys, debug ports, ...",
                "",
                "Magenta items apply and are kept at once -",
                "no Save needed, and they survive a reboot.",
                "Blue items apply after Save & Reset.",
            };
            ui_modal_info_lines("General Help", help_lines,
                                sizeof(help_lines) / sizeof(help_lines[0]),
                                UI_MODAL_LINES_LEFT);
            setup.dirty = TRUE;
        }
        return;
    }
    /* F9 / F10 — Aptio 표준 단축키.  Save & Exit 폼의 같은 라벨 항목과
     * 동일 경로 (confirm modal + pending_action dispatch).  이미 다른
     * confirm 이 떠있으면 중복 트리거 방지. */
    if (sc == 0x43 /* F9 */) {
        if (pending_action == PA_NONE)
            invoke_saveexit_action("Load Setup Defaults");
        return;
    }
    if (sc == 0x44 /* F10 */) {
        if (pending_action == PA_NONE)
            invoke_saveexit_action(setup_only() ? "Save Changes and Exit" : "Save Changes and Reset");
        return;
    }
    if (sc == 0x1C /* Enter */) {
        const setup_form_t *f = current_form();
        UINT8 sel = setup.selected_item[setup.current_form];
        if (sel < f->item_count) {
            const setup_item_t *it = &f->items[sel];
            if (it->type == SETUP_ITEM_SUBMENU && it->submenu_id == FORM_MON_SETTINGS) {
                setup_edit_mon = it->dyn == DV_MON_HOST2 ? 1 : 0;
                str_copy(mon_settings_title, sizeof mon_settings_title,
                         setup_edit_mon ? "Guest Monitor-2 Settings" : "Guest Monitor-1 Settings");
                setup.current_form = FORM_MON_SETTINGS;
                setup.selected_item[FORM_MON_SETTINGS] = first_selectable_item(&forms[FORM_MON_SETTINGS]);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_SUBMENU && it->submenu_id == FORM_SLOT_SETTINGS) {
                /* A slot's ▶ Settings — build the page for that slot, remember where
                 * Esc goes back to (the slot's own page, not the tab root). */
                setup.settings_si     = (INT32)(it->dyn - DV_SLOT_FIRST);
                setup.settings_parent = setup.current_form;
                build_slot_forms();
                setup.current_form = FORM_SLOT_SETTINGS;
                setup.selected_item[FORM_SLOT_SETTINGS] = first_selectable_item(&forms[FORM_SLOT_SETTINGS]);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_SUBMENU && it->dyn >= DV_STOR_IDE && it->dyn <= DV_STOR_VSCSI &&
                       !stor_ctl_on(it->dyn)) {
                /* §stor-hidden — the row is there for the drives waiting at it; nothing to edit until it is on */
                modal_wrapped("Controller Off", it->dyn == DV_STOR_IDE
                    ? "The board's IDE is off, so its drives wait unseen.  Turn it on in Machine > Storage Controllers."
                    : "This VirtIO controller is off, so its drives wait unseen.  Turn it on in Machine > Board & BIOS > "
                      "VirtIO and Machine > Storage Controllers.");
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_SUBMENU) {
                if (it->submenu_id == FORM_TOOLS_MACRO) build_macro_form();   /* the rules as the engine has them now */
                setup.current_form = it->submenu_id;
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_ONEOF && DV_IS_SLOT(it->dyn) &&
                       slot_port_off((UINTN)(it->dyn - DV_SLOT_FIRST))) {
                modal_wrapped("Port Off", "This port is switched off on the board.  "
                              "Turn it on in Machine > Integrated Peripherals first.");
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_ONEOF) {
                popup_build_for_dyn(it->dyn);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       (it->dyn == DV_SYS_DATE || it->dyn == DV_SYS_TIME)) {
                /* Inline date/time 편집 진입 — popup 안 띄움 */
                edit_dt_start(it->dyn);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       dv_to_hotkey_action(it->dyn) < HOTKEY_ACTION_COUNT) {
                /* Hotkey 캡처 모달 진입 — 본문 위에 중앙 박스 띄움. */
                edit_hk_start(it->dyn);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_SAVEEXIT) {
                /* Save & Exit 4 액션 */
                invoke_saveexit_action(it->label);
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_TOOLS_DIAG &&
                       label_eq(it->label, "View Host Log")) {
                /* Layer 3 Host Log app 진입 — ui.c 가 SETUP → HOSTLOG 전이 */
                setup_exit_request = UI_SETUP_EXIT_HOSTLOG;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_TOOLS_DIAG &&
                       label_eq(it->label, "View Execution State")) {
                /* Layer 3 Execution State app 진입 */
                setup_exit_request = UI_SETUP_EXIT_EXEC;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_TOOLS_DIAG &&
                       label_eq(it->label, "View Memory")) {
                /* Layer 3 Memory Viewer app 진입 */
                setup_exit_request = UI_SETUP_EXIT_MEMVIEW;
            } else if (it->type == SETUP_ITEM_TEXT && setup.current_form == FORM_TOOLS_MACRO &&
                       label_eq(it->label, "Open Macro Editor...")) {
                setup_exit_request = UI_SETUP_EXIT_MACROAPP;       /* §mac-app — ui.c opens the Layer 3 app */
            } else if (it->type == SETUP_ITEM_TEXT && setup.current_form == FORM_TOOLS_MACRO &&
                       label_eq(it->label, "Stop Running Actions")) {
                macro_stop_actions();
                modal_wrapped("Stop Running Actions", "Every running action has ended.  The rules stay as they are.");
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_TOOLS_SNAP &&
                       label_eq(it->label, "Manage Snapshots")) {
                /* Layer 3 Snapshot Manager 진입 */
                setup_exit_request = UI_SETUP_EXIT_SNAPSHOT;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_MAIN_USB &&
                       label_eq(it->label, "USB Device Defaults")) {
                /* Layer 3 USB Device Defaults 진입 */
                setup_exit_request = UI_SETUP_EXIT_USBDISKS;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_TOOLS_SHOT &&
                       label_eq(it->label, "Open Screenshot Gallery")) {
                /* Layer 3 Screenshot Gallery 진입 */
                ui_screenshot_set_videos(FALSE);
                setup_exit_request = UI_SETUP_EXIT_SCREENSHOT;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_TOOLS_VIDEO &&
                       label_eq(it->label, "Open Video Folder...")) {
                /* §vidcap — the same Layer 3 screen over VIDEO/ (list · delete) */
                ui_screenshot_set_videos(TRUE);
                setup_exit_request = UI_SETUP_EXIT_SCREENSHOT;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       setup.current_form == FORM_TOOLS &&
                       label_eq(it->label, "About")) {
                /* About 박스 다이얼로그 (단행 Info 와 같은 dismiss 규칙).
                 * 콘텐츠 = 정체성 + 라이선스.  번들 컴포넌트는 LICENSE
                 * 파일에 두고 사용자 다이얼로그엔 노출 안 함.            */
                static const char *const about_lines[] = {
                    "",
                    "OS Adapter " OSA_VERSION " (experimental)",
                    "Build: " __DATE__,
                    "",
                    "GPL-2.0 Licensed",
                };
                ui_modal_info_lines("About", about_lines,
                                    sizeof(about_lines) / sizeof(about_lines[0]),
                                    UI_MODAL_LINES_CENTER);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT && (dv_is_hdd_src(it->dyn) || dv_is_cd_media(it->dyn))) {
                /* Source · CD Media = a popup like a ONEOF, whose choices lead on to the
                 * Picker or the passthrough list. */
                popup_build_for_dyn(it->dyn);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT &&
                       (it->dyn == DV_FDD_A_MEDIA ||
                        it->dyn == DV_FDD_B_MEDIA)) {
                /* Media 슬롯 행의 bracketed value 자체가 picker 진입점
                 * (BIOS Setup 컨벤션 — feedback_setup_value_conventions).
                 * trigger 로 dyn 을 echo back, ui_setup_tick 의
                 * consume_result 가 어느 슬롯인지 판별. */
                open_media_picker(it->dyn);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT && it->dyn == DV_VERSION) {
                update_ask();                                 /* §self-update — only when there is one */
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT && it->dyn == DV_POST_MARK) {
                ui_picker_open("Select Cert Mark (BMP)", PICKER_FILTER_IMAGE, it->dyn, pending_setup_cfg.post_mark);
                picker_file_tools();
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT && (it->dyn == DV_IVSH_NAME || it->dyn == DV_IVSH_SERVER)) {
                /* §v4 — typed: checked when the dialog closes (ui_setup_tick) */
                BOOLEAN nm = it->dyn == DV_IVSH_NAME;
                g_input_dyn = it->dyn; g_input_kind = nm ? 4 : 5;
                ui_modal_input(nm ? "IVSHMEM - Shared Memory Name" : "IVSHMEM - Server Socket",
                               nm ? pending_setup_cfg.ivshmem_name : pending_setup_cfg.ivshmem_server,
                               nm ? (UINT32)sizeof pending_setup_cfg.ivshmem_name - 1
                                  : (UINT32)sizeof pending_setup_cfg.ivshmem_server - 1);
                setup.dirty = TRUE;
            } else if (it->type == SETUP_ITEM_TEXT && it->dyn == DV_SYSROM_FILE) {
                rom_picker_open(it->dyn);
            } else if (it->type == SETUP_ITEM_TEXT && DV_IS_ROM(it->dyn)) {
                rom_picker_open(it->dyn);                  /* ▶ ROM File — the Picker, starting at the current file */
            } else if (it->type == SETUP_ITEM_TEXT && it->slot_brackets) {
                /* Read-only view mode — bracketed TEXT 의 잘린 값을      *
                 * ←→ 로 스크롤 읽기. ONEOF 는 popup 으로 별개 경로.     */
                view_start(it);
                setup.dirty = TRUE;
            }
        }
        return;
    }
}

BOOLEAN ui_setup_handle_escape(void)
{
    /* Picker 가 가장 안쪽 sub-state — Esc 면 cancel 로 dismiss + setup
     * 모드 유지. */
    if (ui_picker_is_active()) {
        ui_picker_handle_escape();
        setup.dirty = TRUE;
        return TRUE;
    }
    /* inline editor 가 가장 안쪽 — Esc 는 buffer 폐기 + 종료.  vCMOS 변경
     * 은 Enter (마지막 필드에서) 만의 책임이다.                            */
    if (setup.editing_dt) {
        edit_dt_cancel();
        return TRUE;
    }
    /* inline hotkey 캡처 — Esc 는 취소 (commit 안 함; date/time 과 다른
     * 정책 — date 는 이미 부분 진행한 값을 살리는 게 자연스럽지만 키
     * 바인딩은 누른 적 없으니 살릴 의미가 없다). */
    if (setup.editing_hk) {
        edit_hk_cancel();
        return TRUE;
    }
    /* read-only view mode — Esc 로 종료. */
    if (setup.viewing_text) {
        setup.viewing_text = FALSE;
        setup.dirty = TRUE;
        return TRUE;
    }
    /* popup 이 가장 안쪽 컨텍스트 — 그게 켜져 있으면 그것부터 닫는다. */
    if (setup.popup_active) {
        setup.popup_active = FALSE;
        if (setup.popup_dyn == DV_MCHG) mc_reset();       /* §mach-change — nothing applied yet */
        setup.dirty = TRUE;
        return TRUE;
    }
    if (at_root_form()) {
        /* Universal live-edit 모델에선 Discard 가 비파괴 — 살아 있는
         * g_cfg/boot_cfg/topology 싱글턴이 사용자의 모든 편집을 이미
         * 들고 있고 Discard 가 하는 일은 "disk write 안 함" 뿐.  버려지는
         * 정보가 없으니 확인 모달 없이 즉시 종료. */
        if (pending_action != PA_NONE) {
            /* 이미 다른 confirm 모달이 떠 있으면 (예: Save & Exit 모달)
             * 중복 트리거 방지 — 그쪽이 dismiss 될 때까지 대기. */
            return TRUE;
        }
        setup_exit_request = UI_SETUP_EXIT_RUNNING;
        setup.dirty = TRUE;
        return TRUE;
    }
    /* ▶ Settings goes back to the page that opened it. */
    if (setup.current_form == FORM_POST_SETTINGS) {
        setup.current_form = FORM_BOOT;
        setup.dirty = TRUE;
        return TRUE;
    }
    if (setup.current_form == FORM_MON_SETTINGS) {
        setup.current_form = FORM_MAIN_DISPLAY;
        setup.dirty = TRUE;
        return TRUE;
    }
    if (setup.current_form == FORM_SLOT_SETTINGS) {
        setup.current_form = setup.settings_parent;
        setup.settings_si  = -1;
        setup.dirty = TRUE;
        return TRUE;
    }
    /* sub-form 에서 root 로 pop.  sub-form 의 selected_item 은 그대로
     * 유지 (다음 진입 시 재현 — 일관된 위치 기억). */
    setup.current_form = tabs[setup.current_tab].root_form;
    setup.dirty = TRUE;
    return TRUE;
}

/* ================================================================== */
/* Mouse hit-test + handlers                                           */
/* ================================================================== */

/* (px, py) → 본문 항목 인덱스.  -1 = 본문 영역 밖이거나 selectable 아닌
 * 항목 (GAP/SUBTITLE/숨김) 위.  draw_left_items 의 row 배치와 동기 유지. */
static INT32 hit_test_body(INT32 px, INT32 py)
{
    if (px < 0 || py < 0) return -1;
    UINT32 col = (UINT32)px / UI_CELL_W;
    UINT32 row = (UINT32)py / UI_CELL_H;
    if (col >= BODY_DIV_COL) return -1;        /* 우측 패널 — no-op */
    if (row < BODY_ROW0 || row > BODY_ROW_END) return -1;

    const setup_form_t *f = current_form();
    UINT32 cur_row = list_first_row(f), skip = list_scroll[setup.current_form], vcount = 0;

    for (UINT32 i = 0; i < f->item_count && cur_row < BODY_ROW_END; i++) {
        const setup_item_t *it = &f->items[i];
        if (!item_is_visible(it)) continue;
        if (vcount++ < skip) continue;
        if (cur_row == row)
            return item_is_selectable(it) ? (INT32)i : -1;
        cur_row++;
    }
    return -1;
}

/* (px, py) → 탭 인덱스 (0..TAB_COUNT-1).  -1 = 탭바 row 밖 또는 탭 사이 gap. */
static INT32 hit_test_tab(INT32 px, INT32 py)
{
    if (px < 0 || py < 0) return -1;
    UINT32 col = (UINT32)px / UI_CELL_W;
    UINT32 row = (UINT32)py / UI_CELL_H;
    if (row != TAB_ROW) return -1;

    /* draw_tab_bar 와 동일 배치: col=1 시작, 각 탭 (name_len + 2) cell,
     * 다음 탭까지 1 cell gap. */
    UINT32 c = 1;
    for (UINT32 i = 0; i < TAB_COUNT; i++) {
        UINT32 label_len = strlen_ascii(tabs[i].name);
        UINT32 tab_w = label_len + 2;
        if (col >= c && col < c + tab_w)
            return (INT32)i;
        c += tab_w + 1;
    }
    return -1;
}

/* (px, py) → popup 옵션 인덱스.  -1 = popup 영역 밖.  popup 이 떠 있을
 * 때만 의미. */
static INT32 hit_test_popup(INT32 px, INT32 py)
{
    if (!setup.popup_active) return -1;
    if (px < 0 || py < 0) return -1;
    UINT32 col = (UINT32)px / UI_CELL_W;
    UINT32 row = (UINT32)py / UI_CELL_H;

    UINT32 cx, cy, box_w, box_h, visible, first;
    popup_geometry(&cx, &cy, &box_w, &box_h, &visible, &first);

    /* 박스 내부만 (테두리 포함하면 클릭 시 옵션 안 잡힘 → 테두리 제외). */
    if (col < cx + 1 || col >= cx + box_w - 1) return -1;
    /* 옵션 행은 cy+3 부터 visible 줄. */
    UINT32 row0 = cy + 3;
    if (row < row0 || row >= row0 + visible) return -1;

    UINT32 idx = first + (row - row0);
    if (idx >= setup.popup_count) return -1;
    return (INT32)idx;
}

void ui_setup_handle_hover(INT32 px, INT32 py)
{
    /* 모달은 ui.c 가 별도로 라우팅 — 여기 안 옴. */
    if (ui_picker_is_active()) {
        ui_picker_handle_hover(px, py);
        return;
    }
    if (setup.popup_active) {
        INT32 hit = hit_test_popup(px, py);
        if (hit >= 0 && (UINT32)hit != setup.popup_selected) {
            setup.popup_selected = (UINT32)hit;
            setup.dirty = TRUE;
        }
        return;
    }

    /* 본문 hover — 항목이 바뀌면 selected_item 갱신. */
    INT32 hit = hit_test_body(px, py);
    if (hit >= 0) {
        UINT8 cur = setup.selected_item[setup.current_form];
        if ((UINT8)hit != cur) {
            setup.selected_item[setup.current_form] = (UINT8)hit;
            setup.dirty = TRUE;
        }
    }
    /* 탭바 hover 는 무시 — 시각 변화 없음 (Aptio 도 클릭만 반응). */
}

BOOLEAN ui_setup_handle_click(INT32 px, INT32 py, UINT8 button)
{
    /* Picker 가 가장 안쪽 sub-state — popup 보다도 우선.  좌/우클릭 모두
     * picker 자기 정책으로 처리 (우클릭은 Esc 등가 dismiss). */
    if (ui_picker_is_active()) {
        BOOLEAN handled = ui_picker_handle_click(px, py, button);
        setup.dirty = TRUE;
        return handled;
    }

    if (button == 1) {
        /* Right-click = Esc 등가.  popup / view mode / inline editor /
         * sub-form 우선순위는 escape 핸들러가 알아서 처리. */
        if (!setup.traits.right_click_dismisses) return TRUE;
        /* handle_escape 가 FALSE 반환 = 최상위 root 에서 호출됨 →
         * SETUP 자체를 종료해야 함.  호출자에게 위임. */
        return ui_setup_handle_escape();
    }
    if (button != 0) return TRUE;

    /* Hotkey 캡처 중에는 좌클릭 swallow — body click 이 가상 Enter 로
     * dispatch 되면 그 시점 modifier 상태와 합쳐 Ctrl+Enter 같은 의도
     * 외 바인딩이 commit 됨. */
    if (setup.editing_hk) return TRUE;

    /* 우선순위 popup → 본문 → 탭바.  화면 위에 떠 있는 것부터. */
    if (setup.popup_active) {
        INT32 hit = hit_test_popup(px, py);
        if (hit >= 0) {
            setup.popup_selected = (UINT32)hit;
            popup_commit();
            setup.popup_active = FALSE;
            popup_run_chain();
            setup.dirty = TRUE;
        }
        /* popup 외 영역 클릭은 swallow (실수로 dismiss 방지 — Esc 가
         * 명시적 dismiss 경로). */
        return TRUE;
    }

    /* 탭바 먼저 시도 — body 와 row 가 안 겹쳐 우선순위 무관하지만
     * 코드 정렬상 탭바를 먼저 본다. */
    INT32 tab = hit_test_tab(px, py);
    if (tab >= 0 && at_root_form()) {
        if ((UINT8)tab != setup.current_tab) {
            setup.current_tab  = (UINT8)tab;
            setup.current_form = tabs[tab].root_form;
            setup.dirty = TRUE;
        }
        return TRUE;
    }

    /* 본문 — 항목 활성화 (Enter 등가).  Submenu/ONEOF/Save&Exit 분기는
     * ui_setup_handle_key 의 Enter 경로와 동일.  Enter 는 scancode 0x1C 의
     * non-E0 키. */
    INT32 hit = hit_test_body(px, py);
    if (hit >= 0) {
        setup.selected_item[setup.current_form] = (UINT8)hit;
        setup.dirty = TRUE;
        ui_setup_handle_key(0x1C /* Enter */, TRUE);
    }
    return TRUE;
}

/* ================================================================== */
/* File picker result handler                                          */
/*                                                                      */
/* trigger 는 picker open 시 echo back 한 dyn 값 (DV_FDD_*_MEDIA /     */
/* DV_CD_MEDIA_*).  결과를 받으면:                                      */
/*   1. fs_volume_format_ref 로 영구 ref 텍스트 빌드                    */
/*   2. floppy 면 image size sniff → live 와 pending FDD 양측의 form-  */
/*      factor 호환성 검사 → 3-way (live insert / pending only / reject)*/
/*   3. CD 면 그대로 live insert + pending 저장 (호환성 검사 없음)     */
/*                                                                      */
/* pending 은 working copy — 사용자가 Save & Exit 할 때 topology_save  */
/* 가 디스크에 영구화한다.                                              */
/* ================================================================== */

/* The Picker for a removable-media row (CD / floppy) — the Storage rows and the
 * Media hotkeys (ui_setup_open_media_oneshot) open it the same way. */
static void open_media_picker(UINT16 dyn)
{
    const char *title;
    ui_picker_filter_t filter;
    const char *initial_ref = NULL;
    switch (dyn) {
    case DV_FDD_A_MEDIA:
        title = "Select Floppy Image: Floppy A";
        filter = PICKER_FILTER_FLOPPY;
        initial_ref = pending_topology.fdd[0].image; break;
    case DV_FDD_B_MEDIA:
        title = "Select Floppy Image: Floppy B";
        filter = PICKER_FILTER_FLOPPY;
        initial_ref = pending_topology.fdd[1].image; break;
    case DV_CD_MEDIA_PM:
    case DV_CD_MEDIA_PS:
    case DV_CD_MEDIA_SM:
    case DV_CD_MEDIA_SS:
    case DV_CD_MEDIA_V1: case DV_CD_MEDIA_V2: case DV_CD_MEDIA_V3: case DV_CD_MEDIA_V4: {
        ide_position_t pos = dv_ide_pos(dyn);
        static char cd_title[64];
        str_copy(cd_title, sizeof cd_title, "Select CD Image: ");
        str_append(cd_title, sizeof cd_title, ide_pos_label(pos));
        title = cd_title;
        filter = PICKER_FILTER_ISO_CD;
        for (UINTN i = 0; i < TOPO_MAX_CD; i++) {
            if (pending_topology.cd[i].present &&
                pending_topology.cd[i].ide == pos) {
                initial_ref = pending_topology.cd[i].image;
                break;
            }
        }
        break;
    }
    default:
        title = "Select File"; filter = PICKER_FILTER_ALL; break;
    }
    /* §media-place — it opens where an image was last picked, whatever drive that was for; on the image in this drive when that
     * is the same folder.  Before the first pick: at the image in the drive, else OS Adapter's own folder. */
    static char start[TOPO_PATH_MAX];
    const BOOLEAN in = initial_ref && initial_ref[0];
    if (media_place_ref(start, sizeof start, !in)) {
        const char *cut = in ? strrchr(initial_ref, '/') : NULL;
        if (!cut || strncmp(start, initial_ref, (size_t)(cut - initial_ref) + 1) || start[cut - initial_ref + 1]) initial_ref = start;
    }
    ui_picker_open(title, filter, dyn, initial_ref);
    if (in) ui_picker_has_media();
    picker_file_tools();
}

static void handle_picker_result(const ui_picker_result_t *r)
{
    /* §save-picker — New Disk Image's folder.  Then the size popup (its free space). */
    if (r->trigger == DV_HDD_NEW) {
        char ref[TOPO_PATH_MAX], host[TOPO_PATH_MAX + 512];
        if (EFI_ERROR(fs_volume_format_ref(r->volume_idx, r->path, ref, sizeof ref))) {
            ui_modal_info("Setup", "Cannot encode volume reference.");
            return;
        }
        if (!strncmp(ref, "meta:", 5)) {
            modal_wrapped("New Disk Image", "A hard disk image goes in the Disk Pool (or on another volume), not in the machine folder.");
            return;                                   /* picker stays open */
        }
        if (EFI_ERROR(fs_ref_host_path_rw(ref, host, sizeof host, TRUE))) {
            modal_wrapped("New Disk Image", "Cannot open that volume for writing.");
            return;
        }
        struct statvfs v;
        if (!statvfs(host, &v) && (v.f_flag & ST_RDONLY)) {
            modal_wrapped("New Disk Image", "That volume is read-only.");
            return;
        }
        size_t hl = strlen(host);
        while (hl > 1 && host[hl - 1] == '/') host[--hl] = 0;
        if (!strcmp(ref, "pool:/")) { g_new_disk_dir_ref[0] = 0; g_new_disk_dir_host[0] = 0; }
        else {
            str_copy(g_new_disk_dir_ref, sizeof g_new_disk_dir_ref, ref);
            str_copy(g_new_disk_dir_host, sizeof g_new_disk_dir_host, host);
        }
        serial_printf("[disk] new image folder %a (%a)\n", ref, host);
        ui_picker_close();
        popup_build_for_dyn(DV_HDD_NEW);
        return;
    }
    if (r->trigger == DV_POST_LOGO || r->trigger == DV_POST_MARK) {
        char *dst = r->trigger == DV_POST_LOGO ? pending_setup_cfg.post_logo : pending_setup_cfg.post_mark;
        if (r->ejected) dst[0] = 0;
        else if (EFI_ERROR(fs_volume_format_ref(r->volume_idx, r->path, dst, sizeof pending_setup_cfg.post_logo))) {
            ui_modal_info("Setup", "Cannot encode volume reference.");
            return;
        }
        pending_touched();
        ui_toast_show("Saved (next boot)");
        ui_picker_close();
        return;
    }
    if (r->trigger == DV_MON_MODEL || r->trigger == DV_MON2_MODEL) {   /* §mon-model — an EDID file for that monitor */
        UINT32 mon = CARD_MON_IDX(pending_setup_cfg, r->trigger == DV_MON2_MODEL ? 1u : 0u);
        char *dst = mon ? pending_setup_cfg.monitor2_edid : pending_setup_cfg.monitor_edid;
        if (!mon && !pending_setup_cfg.monitor2_edid[0] && devcfg_video2_present(&pending_setup_cfg.devs))
            str_copy(pending_setup_cfg.monitor2_edid, sizeof pending_setup_cfg.monitor2_edid,   /* Monitor-2 keeps what it was */
                     pending_setup_cfg.monitor_edid[0] ? pending_setup_cfg.monitor_edid : MONITOR_MODEL_DEFAULT);
        if (r->ejected) {                                     /* Clear EDID File — back to the default model */
            if (mon) dst[0] = 0;                              /* Monitor-2: the same as Monitor-1 */
            else str_copy(dst, sizeof pending_setup_cfg.monitor_edid, MONITOR_MODEL_DEFAULT);
        } else if (EFI_ERROR(fs_volume_format_ref(r->volume_idx, r->path, dst, sizeof pending_setup_cfg.monitor_edid))) {
            ui_modal_info("Setup", "Cannot encode volume reference.");
            return;
        }
        pending_touched();
        ui_toast_show("Saved (next boot)");
        ui_picker_close();
        return;
    }
    /* ▶ ROM File (setup_cfg [roms]) — any volume.  ejected = «Use Built-in ROM».  Reboot item. */
    if (r->trigger == DV_SYSROM_FILE || DV_IS_ROM(r->trigger)) {
        char ref[sizeof pending_setup_cfg.sysrom_ref] = "";
        if (!r->ejected) {
            if (EFI_ERROR(fs_volume_format_ref(r->volume_idx, r->path, ref, sizeof ref))) {
                ui_modal_info("Setup", "Cannot encode volume reference.");
                return;
            }
            if (!rom_file_fits(r->trigger, ref)) return;   /* picker stays open */
        }
        if (r->trigger == DV_SYSROM_FILE) str_copy(pending_setup_cfg.sysrom_ref, sizeof pending_setup_cfg.sysrom_ref, ref);
        else setup_cfg_rom_set(&pending_setup_cfg, pending_setup_cfg.devs.slot[r->trigger - DV_ROM_FIRST].dev, ref);
        if (ref[0]) str_copy(g_rom_last, sizeof g_rom_last, ref);
        if (rg.on) rom_ask_answered(r->trigger);
        pending_touched();
        ui_toast_show("Saved (next boot)");
        ui_picker_close();
        return;
    }

    /* HDD Source → Disk Image File (DESIGN-SETUP-LAYOUT.md §3.1).  A reboot item:
     * the slot names the file, the disk is attached at the next boot.  An image in
     * the shared pool goes in as its pool name (`image = WIN95-C.IMG`); one on another
     * host volume as that volume's reference (`image = mbr:…/1:/…` — DESIGN-INSTALL-
     * LAYOUT.md §참조 꼴).  The machine folder holds no disks. */
    if (dv_is_hdd_src(r->trigger)) {
        ide_position_t pos = dv_ide_pos(r->trigger);
        if (r->ejected) {
            hdd_set_empty(pos);
            ui_toast_show("Saved (next boot)");
            ui_picker_close();
            return;
        }
        char ref[TOPO_PATH_MAX];
        if (EFI_ERROR(fs_volume_format_ref(r->volume_idx, r->path, ref, sizeof ref))) {
            ui_modal_info("Setup", "Cannot encode volume reference.");
            return;
        }
        if (!strncmp(ref, "meta:", 5)) {
            ui_modal_info("Setup", "A hard disk image goes in the Disk Pool (or on another volume), not in the machine folder.");
            return;                                  /* picker stays open */
        }
        if (!strncmp(ref, "pool:/", 6)) memmove(ref, ref + 6, strlen(ref + 6) + 1);
        hdd_set_image(pos, ref);
        ui_toast_show("Saved (next boot)");
        ui_picker_close();
        return;
    }

    /* Eject — slot 비우기.  fs_volume / path 무관하므로 ref 빌드 단계
     * 건너뛰고 곧장 dispatch.  pending_topology 의 image/last 두 필드를
     * 모두 빈 문자열로 — last 까지 비워야 다음 picker 가 prev path 로
     * 잘못 되돌아가지 않음.  live insert 의 정확한 대칭으로 eject_live
     * 가 image_disk_destroy + FDC/CD detach 까지 수행. */
    if (r->ejected) {
        if (r->trigger == DV_FDD_A_MEDIA || r->trigger == DV_FDD_B_MEDIA) {
            UINT8 slot = (r->trigger == DV_FDD_A_MEDIA) ? 0 : 1;
            pending_topology.fdd[slot].image[0] = 0;
            pending_topology.fdd[slot].last[0]  = 0;
            disk_media_eject_floppy_live(slot);
            pending_touched();
            ui_toast_show("Floppy ejected");
            ui_picker_close();
            return;
        }
        if (dv_is_cd_media(r->trigger)) {
            ide_position_t target = dv_ide_pos(r->trigger);
            const INT32 i = cd_slot_index(target);
            if (i >= 0) cd_media_set(i, FALSE);              /* back to (auto) */
            ui_toast_show("CD ejected");
            ui_picker_close();
            return;
        }
        /* Unknown trigger — fall through to picker_close so user isn't
         * stuck with a stale modal.  Shouldn't happen since open() routes
         * only the 5 media-slot dyns. */
        ui_picker_close();
        return;
    }

    /* 1. ref text 빌드.  pending_topology.image 와 매 helper 호출 (parser
     *    가 mutate) 에 줄 backup 모두 필요. */
    char ref_persist[TOPO_PATH_MAX];
    if (EFI_ERROR(fs_volume_format_ref(r->volume_idx, r->path,
                                       ref_persist, sizeof(ref_persist)))) {
        ui_modal_info("Setup", "Cannot encode volume reference.");
        /* picker 는 active 유지 — 사용자가 다른 파일을 시도할 수 있게. */
        return;
    }

    if (r->trigger == DV_FDD_A_MEDIA || r->trigger == DV_FDD_B_MEDIA) {
        UINT8 slot = (r->trigger == DV_FDD_A_MEDIA) ? 0 : 1;

        char ref_tmp[TOPO_PATH_MAX];
        str_copy(ref_tmp, sizeof(ref_tmp), ref_persist);
        fdd_type_t img_density = FDD_TYPE_NONE;
        EFI_STATUS s = disk_image_classify_floppy(ref_tmp, &img_density);
        if (EFI_ERROR(s) || img_density == FDD_TYPE_NONE) {
            ui_modal_info("Setup",
                "Image size doesn't match a standard floppy format.");
            return;
        }

        /* Pending-first policy: the user's configured (pending) drive
         * type is their stated intent.  An image that fits live but
         * not pending would be silently ejected on next reboot — refuse
         * the load so the experience matches the stated configuration.
         * live compatibility only decides whether to do an immediate
         * insert vs deferred persist. */
        fdd_type_t pend_drv = pending_topology.fdd[slot].type;
        if (!disk_drive_accepts_media(pend_drv, img_density)) {
            ui_modal_info("Setup",
                "Image does not fit the configured drive type.");
            return;
        }

        const topology_t *live_t = topology_get();
        fdd_type_t live_drv = live_t ? live_t->fdd[slot].type : FDD_TYPE_NONE;
        BOOLEAN live_ok = disk_drive_accepts_media(live_drv, img_density);

        /* Persist into working copy.  `last` mirrors `image` so Setup
         * can recover the basename if the volume becomes unreachable. */
        str_copy(pending_topology.fdd[slot].image,
                 sizeof(pending_topology.fdd[slot].image), ref_persist);
        str_copy(pending_topology.fdd[slot].last,
                 sizeof(pending_topology.fdd[slot].last), ref_persist);

        if (live_ok) {
            char ref_live[TOPO_PATH_MAX];
            str_copy(ref_live, sizeof(ref_live), ref_persist);
            EFI_STATUS is = disk_media_insert_floppy_live(slot, ref_live);
            if (EFI_ERROR(is)) {
                ui_modal_info("Setup", "Live insert failed.");
                return;     /* keep picker open */
            }
            ui_toast_show("Floppy inserted");
        } else {
            ui_toast_show("Saved (next boot)");
        }
        media_place_picked(ref_persist);
        pending_touched();
        ui_picker_close();
        return;
    }

    if (dv_is_cd_media(r->trigger)) {
        ide_position_t target = dv_ide_pos(r->trigger);
        UINT8 cd_slot = 0xFF;
        for (UINTN i = 0; i < TOPO_MAX_CD; i++) {
            if (pending_topology.cd[i].present &&
                pending_topology.cd[i].ide == target) {
                cd_slot = (UINT8)i; break;
            }
        }
        if (cd_slot == 0xFF) {
            ui_modal_info("Setup", "No CD drive at this position.");
            return;
        }

        str_copy(pending_topology.cd[cd_slot].image,
                 sizeof(pending_topology.cd[cd_slot].image), ref_persist);
        pending_topology.cd[cd_slot].none = FALSE;
        str_copy(pending_topology.cd[cd_slot].last,
                 sizeof(pending_topology.cd[cd_slot].last), ref_persist);

        BOOLEAN not_live = !disk_cd_live_at(cd_slot, (UINT8)target);   /* a drive added in this visit — no drive yet */
        if (no_machine() || not_live) {          /* §setup-novm — stored, for the next start (no drive to insert into:
                                                  * the CD pick failed «Live insert failed» from the Manager's Settings) ·
                                                  * likewise a drive added in this Setup visit — it exists after Save & Reset */
            media_place_picked(ref_persist);
            pending_touched();
            ui_toast_show("CD set for the next start");
            ui_picker_close();
            return;
        }
        char ref_live[TOPO_PATH_MAX];
        str_copy(ref_live, sizeof(ref_live), ref_persist);
        EFI_STATUS is = disk_media_insert_cd_live(cd_slot, ref_live);
        if (EFI_ERROR(is)) {
            ui_modal_info("Setup", "Live insert failed.");
            return;     /* keep picker open */
        }
        media_place_picked(ref_persist);
        pending_touched();
        ui_toast_show("CD inserted");
        ui_picker_close();
        return;
    }
}

void ui_setup_tick(void)
{
    /* RTC live tick — Main 탭이 보이고 편집 중이 아닐 때 1초마다 redraw  *
     * 강제하여 시계 초 단위가 흐른다.  편집 중엔 buffer freeze 라 강제   *
     * 안 함.                                                              *
     *                                                                     *
     * **raw rdtsc 사용 (tsc_now 아님)** — Setup 모드에선 tsc_pause_begin  *
     * 으로 가상 TSC 가 정지되어 있어 tsc_now() 차이가 0 으로 머문다.      *
     * cadence 자체는 실 wall-clock 기반이어야 cmos_get_datetime() 의 raw  *
     * 기반 시계와 박자가 맞는다.                                          */
    if (setup.current_form == FORM_MAIN && !setup.editing_dt) {
        UINT64 now = tsc_rdtsc();
        if (setup.last_rtc_tick_tsc == 0) setup.last_rtc_tick_tsc = now;
        if (tsc_to_us(now - setup.last_rtc_tick_tsc) >= 1000000ULL) {
            setup.dirty = TRUE;
            setup.last_rtc_tick_tsc = now;
        }
    }

    /* Save & Exit 탭 액션 — confirm modal dismiss 후 분기.
     *   - cancelled (Esc / No / N) : 액션 스킵, Setup 에 남는다.
     *   - confirmed (Enter on Yes / Y / Yes click) : 액션 실행.
     *
     * dismiss 후 setup.dirty=TRUE 로 한 번 redraw 트리거 — modal 그림자
     * 가 끝나는 프레임에서 깔끔히 사라지도록 (composite 는 매 프레임
     * hypervisor 에서 다시 빌드되므로 잔상 자체는 자동 해소되지만, Setup
     * body 가 dirty 라야 setup_tick 이 다시 그려준다). */
    /* A typed NIC value (Connection / IPX / MAC rows) — validate, then store. */
    if (g_input_dyn && !ui_modal_is_visible()) {
        UINT16 dyn = g_input_dyn; UINT8 kind = g_input_kind;
        g_input_dyn = 0;
        if (!ui_modal_was_cancelled() && (kind == 4 || kind == 5)) {     /* §v4 IVSHMEM name / server socket */
            const char *in = ui_modal_input_text();
            BOOLEAN ok = in[0] != 0;
            for (const char *q = in; ok && *q; q++)
                ok = kind == 5 ? (*q != ' ') : (*q != '/' && *q != ' ');
            if (ok && kind == 5) ok = in[0] == '/';
            if (ok) {
                if (kind == 4) str_copy(pending_setup_cfg.ivshmem_name, sizeof pending_setup_cfg.ivshmem_name, in);
                else           str_copy(pending_setup_cfg.ivshmem_server, sizeof pending_setup_cfg.ivshmem_server, in);
                pending_touched();
            } else modal_wrapped("IVSHMEM", kind == 4 ? "The name is one word, without '/' or spaces: osa-ivshmem."
                                                      : "Type the socket's full path, without spaces: /tmp/ivshmem_socket.");
        } else if (!ui_modal_was_cancelled() && DV_IS_OPT(dyn)) {
            const char *in = ui_modal_input_text();
            char *t = opt_text_slot(g_optdv[dyn - DV_OPT_FIRST].si, g_optdv[dyn - DV_OPT_FIRST].p);
            BOOLEAN ok = TRUE;
            if (kind == 1) {                              /* port 1..65535 */
                UINT32 v = 0, nd = 0;
                for (const char *q = in; *q; q++) { if (*q < '0' || *q > '9') ok = FALSE; else { v = v * 10 + (UINT32)(*q - '0'); nd++; } }
                ok = ok && nd && v >= 1 && v <= 65535;
                if (ok) { str_copy(t, DEVSPEC_TEXT_LEN, "server:"); str_append(t, DEVSPEC_TEXT_LEN, in); }
            } else if (kind == 2) {                       /* host[:port] */
                ok = in[0] && in[0] != ':' && strcmp(in, "off") && strncmp(in, "server", 6);
                if (ok) str_copy(t, DEVSPEC_TEXT_LEN, in);
            } else {                                      /* xx:xx:xx:xx:xx:xx */
                ok = strlen(in) == 17;
                for (UINT32 q = 0; ok && q < 17; q++) {
                    char ch = in[q];
                    BOOLEAN hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
                    ok = (q % 3 == 2) ? ch == ':' : hex;
                }
                if (ok) str_copy(t, DEVSPEC_TEXT_LEN, in);
            }
            if (ok) { pending_touched(); build_slot_forms(); }
            else modal_wrapped("Network", kind == 1 ? "A port is a number from 1 to 65535."
                               : kind == 2 ? "Type the server's host name or address, optionally :port."
                               : "A MAC address is six hex pairs: 52:54:00:12:34:56.");
        }
        setup.dirty = TRUE;
    }

    update_tick();
    mc_tick();
    usb_allow_tick();
    usb_role_tick();
    file_copy_tick();
    file_rename_tick();
    new_disk_tick();

    if (pending_action != PA_NONE && !ui_modal_is_visible()) {
        UINT8 act = pending_action;
        pending_action = PA_NONE;
        if (!ui_modal_was_cancelled()) {
            switch (act) {
            case PA_SAVE_RESET:
                if (do_save_silent())
                    host_reset_cold();   /* does not return */
                break;
            case PA_SAVE_EXIT:
                if (do_save_silent())
                    setup_exit_request = UI_SETUP_EXIT_RUNNING;
                break;
            case PA_DISCARD_EXIT:
                /* Legacy path — 현재 메뉴에는 노출 안 됨 (Exit Without
                 * Saving 으로 대체).  방어적으로 보존 — 외부에서 큐잉
                 * 되더라도 안전한 동작을 한다. */
                setup_exit_request = UI_SETUP_EXIT_RUNNING;
                break;
            case PA_LOAD_DEFAULTS:
                pending_load_defaults();
                break;
            case PA_NEW_DISK_SIZE:
                new_disk_ask_name();
                break;
            case PA_PASSTHROUGH:
                hdd_set_passthrough(g_pass_pos, g_pass_idx);
                break;
            case PA_DELETE_DISK: {
                static char msg[96];
                if (unlink(g_del_path) == 0) {
                    char side[sizeof g_del_path + 8];  /* §pool-gen — its write history too */
                    snprintf(side, sizeof side, "%s.osaw", g_del_path);
                    unlink(side);
                    serial_printf("[file] deleted %s\n", g_del_path);
                    snprintf(msg, sizeof msg, "Deleted %.60s", g_del_name);
                } else {
                    snprintf(msg, sizeof msg, "Could not delete %.40s (%s)", g_del_name, strerror(errno));
                }
                ui_toast_show(msg);
                ui_picker_refresh();
                break;
            }
            case PA_DISCARD:
                /* "Undo all in-session edits" — 라이브 싱글턴 + emu_disk +
                 * vCMOS 를 disk 영속본으로 되돌린 뒤 pending 도 재동기. */
                revert_all_to_disk();
                pending_reload_from_singleton();
                break;
            default:
                break;
            }
        }
        setup.dirty = TRUE;
    }

    /* Picker 결과 폴링 — picker 가 닫혔으면 한 tick 안에 처리.  Stage 5:
     * 3-way 분기 (live insert / pending / reject) 결선. */
    {
        ui_picker_result_t r;
        if (ui_picker_consume_result(&r)) {
            if (!r.cancelled)
                handle_picker_result(&r);
            else rom_ask_cancel();                         /* §rom-ask — only a pick that waits for its ROM */
            setup.dirty = TRUE;
        }
        rom_ask_tick();
        /* Opened by a Media hotkey — back to the guest once the Picker is gone. */
        if (g_media_oneshot && !ui_picker_is_active()) {
            g_media_oneshot = FALSE;
            setup_exit_request = UI_SETUP_EXIT_RUNNING;
        }
    }

    /* §hdd-needs-disk — after the Picker's result is in (a picked image must count). */
    hdd_kind_settle();

    if (setup.dirty) {
        draw_all();
        setup.dirty = FALSE;
    }
}

ui_setup_exit_t ui_setup_consume_exit_request(void)
{
    ui_setup_exit_t r = setup_exit_request;
    setup_exit_request = UI_SETUP_EXIT_NONE;
    return r;
}

void ui_setup_mark_dirty(void)
{
    setup.dirty = TRUE;
}

void ui_setup_render_now(void)
{
    draw_all();
    setup.dirty = FALSE;
}

/* ---- Save & Exit actions ---------------------------------------- */

static BOOLEAN label_eq(const char *a, const char *b)
{
    if (!a || !b) return FALSE;
    while (*a && *b) { if (*a != *b) return FALSE; a++; b++; }
    return *a == 0 && *b == 0;
}

/* topology + boot_cfg 를 디스크에 write.  실패 시 모달, 성공 시 TRUE. */
static BOOLEAN do_save_silent(void)
{
    EFI_STATUS st1 = topology_save(&pending_topology);
    EFI_STATUS st2 = boot_cfg_save(&pending_boot_cfg);
    EFI_STATUS st4 = setup_cfg_save(&pending_setup_cfg);
    /* RTC offset (battery-backup) — persisted on every Save & Exit so the *
     * user's date/time edits survive reboots.  Time edits themselves are  *
     * applied to live cmos state immediately at edit-commit (mirrors real *
     * Aptio "time changes are not subject to Discard"); only the on-disk  *
     * persistence is gated by Save & Exit.                                 */
    BOOLEAN st3 = cmos_save_to_disk();
    if (EFI_ERROR(st1) || EFI_ERROR(st2) || EFI_ERROR(st4) || !st3) {
        ui_modal_info("Setup", "Save failed.");
        return FALSE;
    }
    return TRUE;
}

/* Action 분기:
 *   - Save 계열 / Load Defaults / Discard Changes — 디스크 또는 라이브
 *     상태에 변화를 주므로 Yes/No confirm modal 경유.
 *   - Exit Without Saving — 라이브 상태도 디스크도 안 건드림, 잃을 정보
 *     없음.  모달 없이 즉시 종료 (ESC at root 와 같은 의미).
 *   - Save Changes and Reset 은 host_reset_cold() 로 화면이 사라지므로
 *     부팅 화면 + 풀 POST 시각화가 의도된 UX (docs/device/DESIGN-POWER-MANAGEMENT.md
 *     참조). */
static void invoke_saveexit_action(const char *label)
{
    const char *prompt = NULL;
    UINT8 act = PA_NONE;

    if (label_eq(label, "Save Changes and Reset") || label_eq(label, "Save Changes and Exit")) {   /* §rom-ask */
        rg.save = TRUE; rg.done = 0;
        if (rom_ask_next()) { str_copy(rg.label, sizeof rg.label, label); rg.on = TRUE; setup.dirty = TRUE; return; }
    }

    if (label_eq(label, "Save Changes and Reset")) {
        prompt = "Save changes and reset?";
        act    = PA_SAVE_RESET;
    } else if (label_eq(label, "Save Changes and Exit")) {
        /* Running 전용 (pre-VM 에선 DV_PRE_VM_HIDE 로 숨김). */
        prompt = "Save changes and exit?";
        act    = PA_SAVE_EXIT;
    } else if (label_eq(label, "Exit Without Saving")) {
        /* Non-destructive — modal 없이 즉시 종료. */
        setup_exit_request = UI_SETUP_EXIT_RUNNING;
        setup.dirty = TRUE;
        return;
    } else if (label_eq(label, "Load Setup Defaults")) {
        prompt = "Load setup defaults?";
        act    = PA_LOAD_DEFAULTS;
    } else if (label_eq(label, "Discard Changes")) {
        /* Destructive — 라이브 상태를 disk-saved 로 되돌림. */
        prompt = "Undo all in-session edits?";
        act    = PA_DISCARD;
    } else {
        return;
    }

    ui_modal_confirm("Setup", prompt);
    pending_action = act;
    setup.dirty = TRUE;
}

#pragma GCC diagnostic pop

/* ==================================================================== */
/* Hotkeys that change a Setup value (DESIGN-SETUP-LAYOUT.md §3.7)       */
/* ==================================================================== */
/* Called by input_router while the guest runs (Setup is not open): the working
 * copy is reloaded from the live singletons, changed, and pushed back the way
 * a Setup edit is (pending_touched — live items are recorded at once). */

/* `which` = 0..3 CD 1..4 · 4/5 floppy A/B.  CD n = the n-th CD drive in IDE
 * order (PM, PS, SM, SS) — with CDs on Primary Slave and Secondary Master those
 * are CD 1 and CD 2 (2026-11-18 user: numbers, not IDE positions). */
/* §virtio-scsi — the CD drives in order: IDE (PM, PS, SM, SS), then SCSI Target 0–3 (virtio-scsi). */
static const ide_position_t media_cd_order[8] = { IDE_PRIMARY_MASTER, IDE_PRIMARY_SLAVE, IDE_SECONDARY_MASTER, IDE_SECONDARY_SLAVE,
                                                  TOPO_POS_VSCSI1, TOPO_POS_VSCSI2, TOPO_POS_VSCSI3, TOPO_POS_VSCSI4 };
static const UINT16 media_dyn_pos[8] = { DV_CD_MEDIA_PM, DV_CD_MEDIA_PS, DV_CD_MEDIA_SM, DV_CD_MEDIA_SS,
                                         DV_CD_MEDIA_V1, DV_CD_MEDIA_V2, DV_CD_MEDIA_V3, DV_CD_MEDIA_V4 };
static const char *const media_name[6] = { "CD 1", "CD 2", "CD 3", "CD 4", "Floppy A", "Floppy B" };

/* CD n (which 0..3) → index into pending_topology.cd[], or -1.  *pos_out = its IDE position. */
static INT32 media_cd_index_pos(UINT8 which, ide_position_t *pos_out)
{
    UINT8 n = 0;
    for (UINT8 p = 0; p < 8; p++)
        for (UINTN i = 0; i < TOPO_MAX_CD; i++)
            if (pending_topology.cd[i].present && pending_topology.cd[i].ide == media_cd_order[p]
                && setup_storage_pos_live(&pending_setup_cfg, media_cd_order[p])) {   /* §stor-ctl */
                if (n++ == which) { if (pos_out) *pos_out = (ide_position_t)p; return (INT32)i; }   /* index into media_cd_order */
                break;
            }
    return -1;
}
static INT32 media_cd_index(UINT8 which) { return media_cd_index_pos(which, NULL); }

static UINT16 media_dyn_of(UINT8 which)
{
    if (which == 4) return DV_FDD_A_MEDIA;
    if (which == 5) return DV_FDD_B_MEDIA;
    ide_position_t pos = IDE_PRIMARY_MASTER;
    (void)media_cd_index_pos(which, &pos);
    return media_dyn_pos[pos];
}

static BOOLEAN media_drive_present(UINT8 which)
{
    if (which >= 4) return pending_topology.fdd[which - 4].type != FDD_TYPE_NONE;
    return media_cd_index(which) >= 0;
}

static char g_hk_msg[64];

static const char *hk_msg(const char *a, const char *b)
{
    str_copy(g_hk_msg, sizeof g_hk_msg, a);
    if (b) str_append(g_hk_msg, sizeof g_hk_msg, b);
    return g_hk_msg;
}

static void hk_apply_display(void)
{
    apply_shown_display();
}

static const char *strength_name(crt_strength_t v)
{
    return v == CRT_STRENGTH_LIGHT ? "Light" : v == CRT_STRENGTH_MEDIUM ? "Medium"
         : v == CRT_STRENGTH_STRONG ? "Strong" : "Off";
}

BOOLEAN ui_setup_media_check(UINT8 which, const char **why)
{
    if (which >= 6) return FALSE;
    pending_reload_from_singleton();
    if (media_drive_present(which)) return TRUE;
    if (why) *why = which >= 4 ? hk_msg(media_name[which], ": no floppy drive")
                               : hk_msg(media_name[which], ": no such CD drive");
    return FALSE;
}

void ui_setup_media_overlay(BOOLEAN on)
{
    g_media_overlay = on;
    if (!on) g_media_oneshot = FALSE;   /* left by the menu hotkey with the Picker up — the next Setup visit is its own */
}
BOOLEAN ui_setup_is_media_overlay(void) { return g_media_overlay; }

void ui_setup_open_media_oneshot(UINT8 which)
{
    if (which >= 6) return;
    open_media_picker(media_dyn_of(which));
    g_media_oneshot = TRUE;             /* after the Picker is up: the tick leaves when it sees none */
    setup.dirty = TRUE;
}

const char *ui_setup_hotkey_apply(UINT32 act)
{
    pending_reload_from_singleton();
    setup_cfg_t *c = &pending_setup_cfg;
    switch (act) {
    case HOTKEY_ACTION_STRETCH:
        SHOWN_MON(*c).stretch_mode = SHOWN_MON(*c).stretch_mode == STRETCH_MODE_INTEGER ? STRETCH_MODE_FIT
                        : SHOWN_MON(*c).stretch_mode == STRETCH_MODE_FIT ? STRETCH_MODE_STRETCH : STRETCH_MODE_INTEGER;
        pending_touched(); hk_apply_display();
        return hk_msg("Stretch: ", SHOWN_MON(*c).stretch_mode == STRETCH_MODE_INTEGER ? "Integer"
                                 : SHOWN_MON(*c).stretch_mode == STRETCH_MODE_STRETCH ? "Stretch" : "Fit");
    case HOTKEY_ACTION_SCALE_CAP: {
        static const char *const nm[] = { "(auto)", "1x", "2x", "3x", "4x" };
        SHOWN_MON(*c).scale_cap = (scale_cap_t)((SHOWN_MON(*c).scale_cap + 1) % 5);
        pending_touched(); hk_apply_display();
        return hk_msg("Scale Cap: ", nm[SHOWN_MON(*c).scale_cap]);
    }
    case HOTKEY_ACTION_AA:
        SHOWN_MON(*c).aa_enabled = !SHOWN_MON(*c).aa_enabled;
        pending_touched(); hk_apply_display();
        return hk_msg("Anti-aliasing: ", SHOWN_MON(*c).aa_enabled ? "On" : "Off");
    case HOTKEY_ACTION_CRT:
        SHOWN_MON(*c).crt_enabled = !SHOWN_MON(*c).crt_enabled;
        pending_touched(); hk_apply_display();
        return hk_msg("CRT Effect: ", SHOWN_MON(*c).crt_enabled ? "On" : "Off");
    case HOTKEY_ACTION_SCANLINE:
        SHOWN_MON(*c).crt_scanline = (crt_strength_t)((SHOWN_MON(*c).crt_scanline + 1) % 4);
        pending_touched(); hk_apply_display();
        return hk_msg("Scanline: ", strength_name(SHOWN_MON(*c).crt_scanline));
    case HOTKEY_ACTION_RGB_MASK:
        SHOWN_MON(*c).crt_mask = (crt_strength_t)((SHOWN_MON(*c).crt_mask + 1) % 4);
        pending_touched(); hk_apply_display();
        return hk_msg("RGB Mask: ", strength_name(SHOWN_MON(*c).crt_mask));
    case HOTKEY_ACTION_SWITCH_MONITOR:     /* §dual-head — DESIGN-DUAL-HEAD §4: one host output, a KVM switch */
        if (!guest_view_set(guest_view_card() ^ 1u))
            return guest_view_head2() ? "Switch Guest Monitor: Monitor-2 has its own host monitor"
                                      : "Switch Guest Monitor: this machine has one video card";
        hk_apply_display();                /* the shown monitor's Settings now drive the picture */
        compositor_invalidate();
        serial_printf("[view] host display shows video card %u (guest Monitor-%u)\n",
                      (UINT64)guest_view_card() + 1, (UINT64)CARD_MON_IDX(*c, guest_view_card()) + 1);
        return hk_msg("Showing Guest ", CARD_MON_IDX(*c, guest_view_card()) ? "Monitor-2" : "Monitor-1");
    case HOTKEY_ACTION_CPU_SPEED: {
        if (!jit_speed_available()) return "CPU Speed: not available on this engine";
        BOOLEAN to_max = setup_cfg_speed(c) == CPU_SPEED_REALTIME;   /* (auto) resolved per machine · Max or a slowed clock → Real-time */
        c->cpu_speed = to_max ? 2 : 1;
        pending_touched();
        exec_apply_speed();
        return to_max ? "CPU Speed: Max" : "CPU Speed: Real-time";
    }
    case HOTKEY_ACTION_ENGINE_JIT: case HOTKEY_ACTION_ENGINE_HV: case HOTKEY_ACTION_ENGINE_HYBRID: {
        BOOLEAN note;
        return engine_apply(act == HOTKEY_ACTION_ENGINE_JIT ? 1 : act == HOTKEY_ACTION_ENGINE_HV ? 2 : 3, &note);
    }
    case HOTKEY_ACTION_EJECT_CD1: case HOTKEY_ACTION_EJECT_CD2: case HOTKEY_ACTION_EJECT_CD3:
    case HOTKEY_ACTION_EJECT_CD4: case HOTKEY_ACTION_EJECT_FDA: case HOTKEY_ACTION_EJECT_FDB: {
        UINT8 w = (UINT8)(act - HOTKEY_ACTION_EJECT_CD1);
        if (!media_drive_present(w))
            return hk_msg(media_name[w], w >= 4 ? ": no floppy drive" : ": no such CD drive");
        if (w >= 4) {
            UINT8 slot = (UINT8)(w - 4);
            if (!pending_topology.fdd[slot].image[0]) return hk_msg(media_name[w], ": already empty");
            pending_topology.fdd[slot].image[0] = 0;
            pending_topology.fdd[slot].last[0]  = 0;
            disk_media_eject_floppy_live(slot);
        } else {
            INT32 i = media_cd_index(w);
            if (!pending_topology.cd[i].image[0]) return hk_msg(media_name[w], ": already empty");
            cd_media_set(i, FALSE);                          /* back to (auto) */
        }
        pending_touched();
        return hk_msg(media_name[w], ": ejected");
    }
    default:
        return NULL;
    }
}

/* ==================================================================== */
/* Quick menus (ui.c — Performance · Display · Media; DESIGN-SETUP-LAYOUT §3.7) */
/* ==================================================================== */
/* The same values Setup and the value hotkeys change, read and set by the
 * small menus over the guest.  Sets go through pending_touched like a Setup
 * edit (live items are recorded at once). */

int ui_setup_quick_get(quick_var_t v)
{
    pending_reload_from_singleton();
    const setup_cfg_t *c = &pending_setup_cfg;
    switch (v) {
    case QV_FF:        { UINT32 n = jit_ff_get(); return n > 1 ? (int)n : 1; }
    case QV_ENGINE:    return hyb_hybrid_on() || hyb_post_jit() ? 3 : vcpu_cpu() == VCPU_CPU_HV_ONLY ? 2 : 1;   /* 지금 도는 엔진 (auto 는 풀어서) */
    case QV_CPU_SPEED: if (!jit_speed_available()) return 0;          /* 0 = 이 판에선 n/a (HV · 페이서 끈 JIT — Setup 행과 같은 규칙) */
                       return setup_cfg_speed(c);                    /* (auto) per machine */
    case QV_STRETCH:   return (int)SHOWN_MON(*c).stretch_mode;
    case QV_AA:        return SHOWN_MON(*c).aa_enabled ? 1 : 0;
    case QV_CRT:       return SHOWN_MON(*c).crt_enabled ? 1 : 0;
    case QV_SCANLINE:  return (int)SHOWN_MON(*c).crt_scanline;
    case QV_RGB_MASK:  return (int)SHOWN_MON(*c).crt_mask;
    }
    return 0;
}

const char *ui_setup_quick_set(quick_var_t v, int val)
{
    pending_reload_from_singleton();
    setup_cfg_t *c = &pending_setup_cfg;
    switch (v) {
    case QV_FF: {
        if (!jit_ff_available()) return "Fast Forward: not with this pacer mode";
        if (val > 1) { c->ff_rate = (UINT32)val; pending_touched(); }
        int r = jit_ff_set((UINT32)val);
        return r < 0 ? "Fast Forward: not with this pacer mode"
             : r == 2 ? "Fast Forward x2" : r == 4 ? "Fast Forward x4"
             : r == 8 ? "Fast Forward x8" : "Fast Forward off";
    }
    case QV_ENGINE: { BOOLEAN note; return engine_apply((UINT8)val, &note); }
    case QV_CPU_SPEED:
        if (!jit_speed_available()) return "CPU Speed: not available on this engine";
        c->cpu_speed = (UINT8)val;
        pending_touched(); exec_apply_speed();
        { char nm[24]; ui_setup_cpu_speed_name((UINT8)val, nm, sizeof nm); return hk_msg("CPU Speed: ", nm); }
    case QV_STRETCH:
        SHOWN_MON(*c).stretch_mode = (stretch_mode_t)val;
        pending_touched(); hk_apply_display();
        return hk_msg("Stretch: ", val == STRETCH_MODE_FIT ? "Fit" : val == STRETCH_MODE_STRETCH ? "Stretch" : "Integer");
    case QV_AA:
        SHOWN_MON(*c).aa_enabled = val != 0; pending_touched(); hk_apply_display();
        return hk_msg("Anti-aliasing: ", val ? "On" : "Off");
    case QV_CRT:
        SHOWN_MON(*c).crt_enabled = val != 0; pending_touched(); hk_apply_display();
        return hk_msg("CRT Effect: ", val ? "On" : "Off");
    case QV_SCANLINE:
        SHOWN_MON(*c).crt_scanline = (crt_strength_t)(val & 3); pending_touched(); hk_apply_display();
        return hk_msg("Scanline: ", strength_name(SHOWN_MON(*c).crt_scanline));
    case QV_RGB_MASK:
        SHOWN_MON(*c).crt_mask = (crt_strength_t)(val & 3); pending_touched(); hk_apply_display();
        return hk_msg("RGB Mask: ", strength_name(SHOWN_MON(*c).crt_mask));
    }
    return NULL;
}

const char *ui_setup_quick_strength_name(int v) { return strength_name((crt_strength_t)(v & 3)); }

/* Every drive that takes media, in menu order (floppies, then CD 1..n), with the
 * image's file name — the Media menu's rows. */
UINT32 ui_setup_media_list(ui_media_row_t *out, UINT32 max)
{
    pending_reload_from_singleton();
    UINT32 n = 0;
    for (UINT8 w = 4; w < 6 && n < max; w++) {
        if (!media_drive_present(w)) continue;
        out[n].which = w;
        str_copy(out[n].name, sizeof out[n].name, media_name[w]);
        str_copy(out[n].image, sizeof out[n].image, pending_topology.fdd[w - 4].image);
        out[n].by_itself[0] = 0;
        out[n].empty = "(empty)";
        n++;
    }
    for (UINT8 w = 0; w < 4 && n < max; w++) {
        INT32 i = media_cd_index(w);
        if (i < 0) break;
        out[n].which = w;
        str_copy(out[n].name, sizeof out[n].name, media_name[w]);
        str_copy(out[n].image, sizeof out[n].image, pending_topology.cd[i].image);
        out[n].by_itself[0] = 0;
        out[n].empty = pending_topology.cd[i].none ? "(none)" : "(auto)";
        if (!out[n].image[0]) (void)disk_cd_auto_name((UINT8)i, out[n].by_itself, sizeof out[n].by_itself);
        n++;
    }
    return n;
}

const char *ui_setup_media_eject(UINT8 which)
{
    return ui_setup_hotkey_apply((UINT32)(which >= 4 ? HOTKEY_ACTION_EJECT_FDA + (which - 4)
                                                     : HOTKEY_ACTION_EJECT_CD1 + which));
}

/* SETUP_WIDTH_CHECK=1 (diagnostic · 2026-12-08 user: labels cut, e.g. «Release Mouse / Keyboard Grab») — every form as
 * built for this machine: a row name that runs into the value column (or past the divider), a value wider than its
 * column, a name wider than the right panel's title line.  Logged, nothing changes. */
static UINT32 cells_of(const char *t)
{
    UINT32 n = 0;
    for (; *t; t++) if (((UINT8)*t & 0xC0) != 0x80) n++;
    return n;
}
static void setup_width_check(void)
{
    const char *e = getenv("SETUP_WIDTH_CHECK");
    if (!e || *e != '1') return;
    UINT32 bad = 0;
    for (UINT32 fi = 0; fi < FORM_COUNT; fi++) {
        const setup_form_t *f = &forms[fi];
        for (UINT32 i = 0; i < f->item_count; i++) {
            const setup_item_t *it = &f->items[i];
            char lb[POPUP_LABEL_MAX + 1], vb[POPUP_LABEL_MAX + 1];
            const char *l = it->label;
            if (it->dyn_label != DV_NONE) { resolve_dynamic_label(it->dyn_label, lb, sizeof lb); if (lb[0]) l = lb; }
            if (!l) continue;
            UINT32 ind = 0; while (l[ind] == ' ') ind++;
            UINT32 lc = cells_of(l), room;
            BOOLEAN has_val = TRUE;
            switch (it->type) {
            case SETUP_ITEM_GAP: continue;
            case SETUP_ITEM_SUBTITLE: room = BODY_DIV_COL - LEFT_LABEL_COL - 1; has_val = FALSE; break;
            case SETUP_ITEM_SUBMENU:
                has_val = it->dyn == DV_SUM_BOARD || it->dyn == DV_SUM_CPU || it->dyn == DV_SUM_ONB
                       || (it->dyn >= DV_STOR_IDE && it->dyn <= DV_STOR_FDD);
                lc += 2;
                room = (has_val ? LEFT_VALUE_COL : BODY_DIV_COL) - LEFT_LABEL_COL - 1;
                break;
            default: room = LEFT_VALUE_COL - LEFT_LABEL_COL - 1; break;
            }
            if (lc > room) { bad++; serial_printf("[setup-width] form %u row %u: name %u > %u «%a»\n", (UINT64)fi, (UINT64)i, (UINT64)lc, (UINT64)room, l); }
            if (it->type != SETUP_ITEM_SUBTITLE && cells_of(l + ind) > SCREEN_COLS - RIGHT_PANEL_COL - 1) {
                bad++; serial_printf("[setup-width] form %u row %u: right-panel title %u > %u «%a»\n", (UINT64)fi, (UINT64)i,
                                     (UINT64)cells_of(l + ind), (UINT64)(SCREEN_COLS - RIGHT_PANEL_COL - 1), l + ind);
            }
            if (!has_val) continue;
            const char *v = it->value;
            if (it->dyn != DV_NONE) { resolve_dynamic_value(it->dyn, vb, sizeof vb); if (it->type == SETUP_ITEM_ONEOF) value_column_short(it->dyn, vb, sizeof vb); if (vb[0]) v = vb; }
            if (!v) continue;
            UINT32 vroom = it->type == SETUP_ITEM_ONEOF ? VALUE_W_ONEOF : BODY_DIV_COL - LEFT_VALUE_COL - 1;
            if (cells_of(v) > vroom) { bad++; serial_printf("[setup-width] form %u row %u «%a»: value %u > %u «%a»\n", (UINT64)fi, (UINT64)i, l, (UINT64)cells_of(v), (UINT64)vroom, v); }
            /* every choice of the popup against the POPUP's room (popup_geometry: the box grows to the longest name, 60 at most) —
             * not the value column's: what a picked choice shows there is its short name (devspec short · value_column_short) */
            if (it->type == SETUP_ITEM_ONEOF && it->dyn != DV_NONE
                && !(DV_IS_OPT(it->dyn) && opt_is_prt_host(devspec_devs[pending_setup_cfg.devs.slot[g_optdv[it->dyn - DV_OPT_FIRST].si].dev].opts[g_optdv[it->dyn - DV_OPT_FIRST].p]))) {
                popup_build_for_dyn(it->dyn);
                for (UINT32 o = 0; o < setup.popup_count; o++) {
                    const char *ol = setup.popup_opts[o].label;
                    if (cells_of(ol) > 56) { bad++; serial_printf("[setup-width] form %u row %u «%a»: choice %u > 56 «%a»\n", (UINT64)fi, (UINT64)i, l, (UINT64)cells_of(ol), ol); }
                }
                setup.popup_count = 0; setup.popup_dyn = 0;
            }
        }
    }
    serial_printf("[setup-width] %u over\n", (UINT64)bad);
}
