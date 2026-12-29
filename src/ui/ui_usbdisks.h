#ifndef UI_USBDISKS_H
#define UI_USBDISKS_H

#include <efi.h>

/*
 * ui_usbdisks.h — Layer 3: «USB Device Defaults» (§usb-list · 2026-12-27 user).
 *
 * Every USB disk this machine has a default for — plugged in or not, as many as there are: Shown (the guest gets it
 * when it is there) / Hidden, and Remove for the ones no longer used.  Giving or taking back a disk now is in
 * Ctrl+Alt+Pause > Media & USB (remembered as its default too).  Opened from Setup > Main > Host USB; Esc goes back there.
 */
void    ui_usbdisks_enter(void);
void    ui_usbdisks_handle_key(UINT16 key);
BOOLEAN ui_usbdisks_handle_click(INT32 px, INT32 py, UINT8 button);     /* FALSE = leave */
void    ui_usbdisks_handle_wheel(INT32 delta);
void    ui_usbdisks_tick(void);

#endif /* UI_USBDISKS_H */
