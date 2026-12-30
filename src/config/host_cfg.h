#ifndef HOST_CFG_H
#define HOST_CFG_H

#include <efi.h>
#include "config/setup_cfg.h"   /* crt_strength_t · GUEST_MONITORS */

/*
 * host_cfg.h — the COMPUTER layer (docs/host/DESIGN-SETUP-LAYOUT.md §4.1): what
 * belongs to this computer rather than to one machine.
 *
 *   - host-device values: which host monitor Guest Monitor-1 / -2 is, the audio
 *     output / input device.  A machine stores (auto) (""), and THIS layer says
 *     what (auto) means here; then the backends' own detection.  A machine may
 *     still name a device itself — that wins (and falls back to (auto) on a
 *     computer that does not have it).
 *   - app policies: Log on Spare Monitors · GPU Rendering · Window Size
 *     (§remote-win: the Manager and its machines as desktop windows — a bare-metal run
 *     fills the real monitor and does not read it).  Only
 *     here — a machine does not have them.  (Pause Dimming is the user's taste:
 *     the user layer, pref_cfg.h · §4.2.)
 *
 * One file per computer in the install folder: <install>/manager/hosts/<id>.ini,
 * id = the DMI system UUID (/sys/class/dmi/id/product_uuid), or "x-<crc>" of the
 * board's vendor / product names when the UUID is missing, unreadable (a non-root
 * dev-box run) or junk (all 0 / all F).  OSA_HOST_ID=<id> overrides (tests).  The
 * install folder is $OSA_INSTALL; without one (a plain dev-box machine run) there
 * is no file and the defaults hold.  OS Adapter Manager edits it (Settings ▶ This Computer Only)
 * and uses it itself (its own monitor).
 */

/* what this computer's clock chip holds (config/host_clock.h) — AUTO = not known / as last seen */
typedef enum { HOST_CHIP_AUTO, HOST_CHIP_UTC, HOST_CHIP_LOCAL } host_chip_t;

typedef struct {
    char           mon_host[GUEST_MONITORS][96];   /* display_pref spec · "" = not set */
    char           audio_out[64];                  /* ALSA device id · "" = not set */
    char           audio_in[64];
    BOOLEAN        log_spare_monitors;
    BOOLEAN        gpu_postfx;
    UINT16         win_w, win_h;                   /* §remote-win — the desktop window's picture size · 0 = (auto): a machine's window follows the guest (§win-follow) */
    host_chip_t    chip;                           /* Computer Clock — the user's choice */
    host_chip_t    chip_seen;                      /* … what internet time (or the installer) found */
} host_cfg_t;

void              host_cfg_set_defaults(host_cfg_t *c);

/* This computer's values (loaded on first use; defaults when there is no file). */
const host_cfg_t *host_cfg_get(void);

/* Write c as this computer's file and make it current.  EFI_NOT_FOUND = no
 * install folder; EFI_ACCESS_DENIED = could not write (read-only volume). */
EFI_STATUS        host_cfg_save(const host_cfg_t *c);

const char       *host_cfg_id(void);       /* this computer's id */
const char       *host_cfg_name(void);     /* "<vendor> <product>" for people ("" if unknown) */
BOOLEAN           host_cfg_has_home(void); /* an install folder to keep the file in */

/* The spec a guest monitor's host pick resolves to: the machine's own when it names
 * one (including "none"), else this computer's ("" = still (auto) → detection). */
const char       *host_cfg_mon_spec(const char *machine_spec, int m);
/* The spec of the guest monitor the SECOND video card is on — "none" when no such card or it is not shown · "" = (auto). */
const char       *host_cfg_head2_spec(void);

/* ---- Volume (§host-vol · 2026-12-25 user) — BARE METAL ONLY: there the sound card plays at 0 dB and nothing
 * else turns it down.  In a window the desktop's volume does that, and this layer does not exist: no gain, no
 * rows, no hotkeys (host_vol_ours FALSE — the display backend says which run this is: host/drm.c).
 * This computer's (its speakers), kept in the same file; live — the keys, Setup and the Manager set it from any
 * thread, and a moment after the last change it is written.  Applied by guest/sound/audio.c to what goes to the
 * speaker only: a recording and the guest's own mixer do not see it. */
#define HOST_VOL_DEFAULT  50u          /* percent; the gain is its square: 50 % = -12 dB */
#define HOST_VOL_STEP     5
BOOLEAN           host_vol_ours(void);
UINT8             host_vol_get(BOOLEAN *muted);
void              host_vol_set(UINT8 percent, BOOLEAN muted);
void              host_vol_step(int d);        /* percent; also unmutes */
void              host_vol_mute_toggle(void);
UINT32            host_vol_gain_q15(void);     /* 0 … 32768 (= as is; always, when not ours) */
void              host_vol_text(char *out, UINTN cap);   /* "60 %" · "Muted" */
void              host_vol_flush(void);        /* write a pending change now (before exec / exit) */

/* The audio device id to open: the machine's own, else this computer's ("" = (auto)). */
const char       *host_cfg_audio_dev(const char *machine_id, BOOLEAN capture);

#endif /* HOST_CFG_H */
