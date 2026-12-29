#ifndef DDC_H
#define DDC_H

#include <efi.h>

/*
 * ddc.h — the monitor on the end of the VGA cable, as the card's DDC2B pins see it:
 * an I²C EEPROM at 0x50 holding the EDID.  The cards own their pin registers (Cirrus
 * SR8 · S3 MMFF20 / ViRGE E8h) and tell this module where they drive the two lines.
 *
 * The guest sees a virtual monitor (docs/device/DESIGN-DEVICE-OPTIONS.md §1.2) — the host's only
 * when asked (`host`, 12-06 user).  `edid_path` = the SETUP.INI value of guest monitor `guest_mon`,
 * the one the card is cabled to (config/monitor_model.h): a model name · `none` = nothing on the pins ·
 * `host` = the host monitor it is shown on, fitted to a card that shows at most max_w × max_h ·
 * else a binary EDID of up to 256 bytes (a volume reference, or a path on the machine folder).
 * NULL, empty, an unusable file or no host monitor = the default model.
 *
 * The EDID is in the snapshot (the monitor is part of the machine): a load gives the guest the
 * monitor it was saved with, whatever the ini or the host says now.
 */
void ddc_init(const char *edid_path, UINT32 guest_mon, UINT16 max_w, UINT16 max_h);

/* The card's drive on the open-collector lines: TRUE = released to the pull-up. */
void ddc_lines(BOOLEAN scl, BOOLEAN sda);

/* What the pins read: SCL is the card's alone, SDA is wired-AND with the monitor. */
BOOLEAN ddc_scl_in(void);
BOOLEAN ddc_sda_in(void);

/* §v2 — the EDID bytes themselves, for a card that publishes them in a register window instead of on the
 * DDC pins (bochs-display / virtio-vga BAR2 + 0, virtio-gpu GET_EDID).  0 past the EEPROM, or with `none`. */
UINT8 ddc_edid_byte(UINT32 i);

#endif /* DDC_H */
