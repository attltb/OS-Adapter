/*
 * src/host/ui_screen_stubs.c — UI-campaign increment 1 link stubs.
 *
 * Increment UI-1 links the hypervisor UI CORE (src/ui/ui.c) + the input router
 * (src/driver/input_router.c) + the light overlays (ui_modal.c / ui_toast.c).
 * ui.c is the hub: it dispatches the Layer-2/Layer-3 fullscreen utilities
 * (Setup, Snapshot, Screenshot, Host Log, Execution State, Memory Viewer) via a
 * uniform enter / leave / tick / handle_* / consume_exit_request contract.
 *
 * Those six sub-screens are heavy (ui_setup.c alone is ~4.6k LOC) and pull their
 * own backends (snapshot engine, png, fs_volume) — they land in later increments.
 * Until then this file satisfies the entry points ui.c calls into them with
 * inert stubs: enter/leave/tick do nothing, handlers report "not consumed", and
 * consume_exit_request returns *_EXIT_NONE so the user simply stays put (the
 * Layer-1 menu's "Setup…"/"Snapshot…" items become no-ops, but the menu itself,
 * the hotkey toggle and the guest-pause are fully live from ui.c).
 *
 * UI-campaign increment 2 links ui_setup.c REAL (Del→Setup), so its stubs are
 * gone from here.  ui_setup launches the file picker (ui_picker.c) for image
 * mounting, which pulls the whole host-FS traversal stack (fs_volume + fs_dir) —
 * a heavy sub-feature deferred to a later increment.  Until then ui_picker_* is
 * stubbed inert (is_active=FALSE, open=no-op, consume_result=FALSE): Setup runs
 * and is navigable, but "Select Image" does nothing yet.
 *
 * screenshot_capture (tools/screenshot.c → png) is likewise deferred.
 *
 * early_del: the boot-phase DEL latch (header: src/driver/early_del.h).  The
 * DEL source is the kbd_dev key-event path (on_kbd_dev_key_event ->
 * early_del_set); set/was_pressed/clear below are the functional latch, read by
 * vmm_main during boot to open pre-VM Setup before the guest launches.
 */
#include <stdio.h>
#include "boot.h"
#include "ui/ui_snapshot.h"
#include "ui/ui_screenshot.h"
#include "ui/ui_hostlog.h"
#include "ui/ui_exec.h"
#include "ui/ui_memview.h"
#include "ui/ui_picker.h"
#include "tools/screenshot.h"
#include "driver/early_del.h"

/* File picker (ui_picker.c) now links REAL — over fs/volume.c (KEEP) + the
 * fs_posix kernel-mount FS backend (host_disk enumeration + fs_volume picker). */

/* §ram-cap — the guest-RAM popup's upper bound: what this computer has free plus the RAM this machine holds already
 * (a restart gives it back).  It used to be the machine's own size, so Setup opened from a running machine never
 * offered more than it had (user 2027-01-02: «64 MB is the most this class takes?»). */
extern UINT32 g_guest_ram_mb;                               /* 0 in the Manager: no machine */
UINT64 host_free_ram_mb(void)
{
#ifdef _WIN32
    return osa_win_free_ram_mb();
#else
    char l[128];
    unsigned long long kb = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(l, sizeof l, f)) if (sscanf(l, "MemAvailable: %llu", &kb) == 1) break;
    if (f) fclose(f);
    return kb >> 10;
#endif
}
UINT32 host_ram_cap_mb(void)
{
    UINT64 mb = host_free_ram_mb();
    return mb ? (UINT32)(mb + g_guest_ram_mb) : 0;
}

/* host_reset_cold now links REAL from src/host/reset.c (power-management reset). */

/* Snapshot (ui_snapshot.c) now links REAL (snapshot UI increment b). */

/* Screenshot gallery (ui_screenshot.c) now links REAL (screenshot increment b). */

/* Host Log (ui_hostlog.c) now links REAL (UI-campaign increment 5). */

/* Execution State (ui_exec.c) now links REAL (UI-campaign increment 4). */

/* Memory Viewer (ui_memview.c) now links REAL (UI-campaign increment 3). */

/* Screenshot tool (tools/screenshot.c → png/lodepng) now links REAL
 * (screenshot increment a). */

/* -------------------------------- early_del ----------------------------- */
static BOOLEAN g_del_pressed;
void    early_del_set(void)         { g_del_pressed = TRUE;  }
BOOLEAN early_del_was_pressed(void) { return g_del_pressed; }
void    early_del_clear(void)       { g_del_pressed = FALSE; }
