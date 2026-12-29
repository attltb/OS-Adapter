/*
 * host_edid.h — the EDID of the host monitor a guest monitor is shown on (§host-mon, 2026-12-06 user).
 *
 * For SETUP.INI monitor_edid = host (config/monitor_model.h): the guest monitor's host pick
 * ([monitorN] host · this computer's · (auto)) resolved against the connected outputs as drm.c does —
 * Monitor-1 (auto) = the output this session drives (else the first), Monitor-2 (auto) = the first
 * output Monitor-1 is not on.  `none`, or no connected output with an EDID → FALSE.
 */
#ifndef HOST_HOST_EDID_H
#define HOST_HOST_EDID_H

#include <efi.h>

/* out gets up to 256 bytes (*len), name the monitor's name (or its connector) */
BOOLEAN host_monitor_edid(UINT32 guest_mon, UINT8 out[256], UINTN *len, char *name, UINTN name_cap);

#endif
