/* drm_spare.h — host monitors no guest monitor uses (Host Displays ▶ Log on Spare Monitors). */
#ifndef HOST_DRM_SPARE_H
#define HOST_DRM_SPARE_H

#include <stdint.h>
#include <xf86drmMode.h>
#include "host/display_pref.h"

/* Once we own the GPU's DRM device and the guest's output is lit: every other output
 * either shows the Host Log (logcon, the option on) or is switched off — no signal,
 * so the monitor goes to standby.  Before this the kernel console's last frame stayed
 * frozen there (fbcon stops drawing once the VT is in KD_GRAPHICS).  Runs on its own
 * thread (modesets of other outputs stay off the present path); idempotent per fd. */
void drm_spare_takeover(int fd, uint32_t guest_crtc, uint32_t guest_conn);
/* §mon-follow — give every other output back (switched off, buffers freed); drm_spare_takeover may be called again.
 * The caller has let go of head 2 first (drm.c head2_drop). */
void drm_spare_stop(void);
/* §multi — the main monitor goes to another program: 1 = the other monitors stay lit (and go on); 0 = none is, stop. */
int  drm_spare_keep(void);

/* §dual-head — guest Monitor-2's output, once this module has lit it: its CRTC,
 * connector and mode (1), else 0.  drm.c's GPU path then takes it over
 * (drm_spare_head2_take — ask until it answers 1: this module has finished its
 * last CPU frame, so card 1's publish ring never has two readers). */
int  drm_spare_head2(uint32_t *crtc, uint32_t *conn, drmModeModeInfo *mode);
int  drm_spare_head2_take(void);   /* 1 once this module has stopped reading card 1 */
void drm_spare_head2_back(void);   /* … and the other way: this module shows it again (before drm.c frees its buffers) */
int  drm_spare_done(void);         /* the other outputs have what they get (or nothing is asked) */

/* drm.c — a connector as a monitor-preference candidate (name + EDID identity). */
void host_drm_conn_cand(int fd, const drmModeConnector *c, display_cand_t *d);

#endif /* HOST_DRM_SPARE_H */
