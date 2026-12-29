/*
 * host/ro_volume.c — §ro-run (2026-12-25 user): the host volume is read-only for this power-on.
 *
 * Windows' Fast Startup makes an ordinary «Shut down» a hibernation of its kernel: the NTFS volume stays open in
 * hiberfil.sys, and writing to it from here would corrupt it when Windows resumes.  appliance-init then keeps the volume
 * read-only and says why in OSA_HOST_RO.  A guest started like that got an I/O error for every write; an XP does not
 * survive that.  So the user is asked first, and «run» gives the guest's hard disks a copy-on-write overlay in RAM
 * (disk_blockdev.c §lib-cow): the guest sees disks that work, the volume is never written, and the changes are gone when
 * the PC is turned off.  The overlay outlives a guest reset and a trip through the Manager (the same Linux, a tmpfs).
 */
#include "host/ro_volume.h"
#include "tools/serial.h"

#ifdef _WIN32                          /* the box runner on Windows: its folder is on a volume Windows itself writes */
BOOLEAN ro_volume_overlay(const char *path, char *out, UINTN cap) { (void)path; (void)out; (void)cap; return FALSE; }
void ro_volume_ask(void) {}
#else
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>
#include "ui/ui.h"
#include "ui/ui_modal.h"

#define RO_DIR      "/run/osa-ro"
#define RO_REBOOT   "/run/osa-reboot"  /* appliance-init: restart the PC instead of turning it off */

extern UINT32 g_guest_ram_mb;
void host_power_off(void);
void host_pause_idle(void);
void host_display_promote(void);

static UINT64 mem_available_mb(void)
{
    char l[128];
    unsigned long long kb = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    while (fgets(l, sizeof l, f)) if (sscanf(l, "MemAvailable: %llu", &kb) == 1) break;
    fclose(f);
    return kb / 1024;
}

/* The tmpfs, bounded: when it is full the guest gets a write error, not the VMM the OOM killer.  Half of what the guest's
 * own RAM leaves (at least a quarter of what is free: that RAM may be taken already), on top of what is in it. */
static BOOLEAN overlay_dir(void)
{
    static int ready;                  /* 0 = not tried · 1 = there · -1 = no */
    if (ready) return ready > 0;
    ready = -1;
    if (mkdir(RO_DIR, 0700) && errno != EEXIST) return FALSE;
    struct stat d, up;                 /* mounted already?  By device: the initramfs root is a tmpfs too */
    struct statfs s;
    if (stat(RO_DIR, &d) || stat(RO_DIR "/..", &up) || statfs(RO_DIR, &s)) return FALSE;
    BOOLEAN there = d.st_dev != up.st_dev;
    UINT64 used = there ? (UINT64)(s.f_blocks - s.f_bfree) * (UINT64)s.f_bsize >> 20 : 0;
    UINT64 avail = mem_available_mb(), room = avail > g_guest_ram_mb ? (avail - g_guest_ram_mb) / 2 : 0;
    if (room < avail / 4) room = avail / 4;
    char opt[64];
    snprintf(opt, sizeof opt, "size=%lluk,mode=700", (unsigned long long)(used + room + 1) * 1024);
    if (mount("tmpfs", RO_DIR, "tmpfs", there ? MS_REMOUNT : 0, opt)) {
        serial_printf("[ro-run] no overlay in RAM (%a)\n", strerror(errno));
        return FALSE;
    }
    serial_printf("[ro-run] overlay in RAM: %a (%ld MB in use, %ld MB free)\n", opt, (INT64)used, (INT64)avail);
    ready = 1;
    return TRUE;
}

BOOLEAN ro_volume_overlay(const char *path, char *out, UINTN cap)
{
    if (!getenv("OSA_HOST_RO") || !access(path, W_OK) || errno != EROFS || !overlay_dir()) return FALSE;
    UINT64 h = 0xcbf29ce484222325ull;                       /* FNV-1a of the path: a name of bounded length */
    for (const char *p = path; *p; p++) h = (h ^ (UINT8)*p) * 0x100000001b3ull;
    return snprintf(out, cap, RO_DIR "/%016llx", (unsigned long long)h) < (int)cap;
}

void ro_volume_ask(void)
{
    /* A command, not a walk through the Control Panel: Windows 11 hides that (user 2026-12-25). */
    static const char *const hibernated[] = {
        "Windows did not shut down completely (Fast Startup), so",
        "this drive is read-only.  If you run the machine now,",
        "everything it changes is lost when the PC turns off.",
        "",
        "To fix it, start Windows, right-click the Start button,",
        "open Terminal (Admin) and type:",
        "    powercfg /h off",
        "Then shut down as usual.  It will not happen again.",
        "(This also turns off Hibernate.)",
    };
    static const char *const dirty[] = {
        "Windows marked this drive to be checked for errors, so",
        "it is read-only.  If you run the machine now, everything",
        "it changes is lost when the PC turns off.",
        "",
        "To fix it, start Windows, right-click the Start button,",
        "open Terminal (Admin) and type:",
        "    chkdsk C: /f        (C: = this drive's letter)",
        "Answer Y, restart into Windows to let it check, then",
        "shut down.",
    };
    static const char *const other[] = {
        "This drive could not be opened for writing, so it is",
        "read-only.  If you run the machine now, everything it",
        "changes is lost when the PC turns off.",
    };
    const char *ro = getenv("OSA_HOST_RO");
    if (!ro || !*ro || getenv("OSA_SETUP_ONLY") || getenv("OSA_HOST_RO_RUN")) return;
    const char *const *l = other;
    UINT32 n = sizeof other / sizeof *other;
    if (strstr(ro, "hibernated"))  { l = hibernated; n = sizeof hibernated / sizeof *hibernated; }
    else if (strstr(ro, "dirty"))  { l = dirty;      n = sizeof dirty / sizeof *dirty; }

    host_display_promote();
    ui_modal_3way_lines("This drive is read-only", l, n,
                        "Restart PC", "Run, No Saving", getenv("OSA_FROM_MANAGER") ? "Back" : "Power Off");
    ui_boot_asking(TRUE);
    serial_printf("[ro-run] asking (%a)\n", ro);
    while (ui_modal_is_visible()) host_pause_idle();
    ui_boot_asking(FALSE);

    int b = ui_modal_was_cancelled() ? 2 : ui_modal_button_idx();
    serial_printf("[ro-run] answer: %a\n", b == 0 ? "restart the PC" : b == 1 ? "run without saving" : "back / power off");
    if (b == 1) { setenv("OSA_HOST_RO_RUN", "1", 1); return; }
    if (b == 0) {
        int fd = open(RO_REBOOT, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0) close(fd);
        unsetenv("OSA_FROM_MANAGER");                       /* not back to the Manager: the VMM ends */
    }
    host_power_off();
}
#endif
