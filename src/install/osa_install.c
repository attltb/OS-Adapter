/*
 * install/osa_install.c — `osa-install`, the installer core's command line
 * (DESIGN-INSTALL-LAYOUT.md 1 단계).  What the wizards and the privileged helpers
 * call; also how the core is tested without a GUI.
 *
 *   osa-install volumes                         host volumes + why one cannot hold an install
 *   osa-install create --payload DIR --dest DIR [--bare-metal] [--kernel-args "..."]
 *                      [--vol-uuid U --vol-rel PATH]   (tests: an image being built)
 *   osa-install install --payload DIR --dest DIR [--grub-menu yes|no]   (root) ① in one call: create (bare metal) + grub-linux
 *   osa-install find                            install folders on the mounted volumes
 *   osa-install grub-linux --dest DIR [--payload DIR] [--grub-menu yes|no] [--no-update]   (root) §own-grub: our GRUB on
 *                                               the ESP + its firmware entry, and (yes) this Linux's GRUB menu
 *   osa-install grub-linux-remove [--no-update]        (root) the same out
 *   osa-install grub-mark-remove                       (root) our GRUB and its firmware entry out (a package's prerm)
 *   osa-install grub-cfg --dest DIR [--bare-metal] [--kernel-args S] [--default NAME | --default-manager]
 *                                               write DIR/boot/grub/machines.cfg from DIR/machines/
 *   osa-install loader-cfg --dest DIR --vol-uuid U [--vol-rel P]   write DIR/boot/grub/loader.cfg
 *   osa-install grubd-script                    print the grub.d script
 *   osa-install disks                           whole disks (② offers the removable, non-system ones)
 *   osa-install usb --device DEV --payload DIR --yes [--allow-fixed DEV] [--test-serial]
 *                                               (root) ERASE DEV → boot USB
 */
#include "install/osi.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <poll.h>
#include <signal.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "install/osi_linux_int.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include "install/osi_posix_win.h"
#endif

static const char *arg(int argc, char **argv, const char *name)
{
    for (int i = 2; i + 1 < argc; i++) if (!strcmp(argv[i], name)) return argv[i + 1];
    return NULL;
}
static int flag(int argc, char **argv, const char *name)
{
    for (int i = 2; i < argc; i++) if (!strcmp(argv[i], name)) return 1;
    return 0;
}

static void human(uint64_t b, char *out, size_t cap)
{
    const char *u[] = { "B", "KB", "MB", "GB", "TB" };
    double x = (double)b; int k = 0;
    while (x >= 1024 && k < 4) { x /= 1024; k++; }
    snprintf(out, cap, k ? "%.1f %s" : "%.0f %s", x, u[k]);
}

static void usb_progress(const char *s, void *ctx) { (void)ctx; printf("[osa-install] %s...\n", s); fflush(stdout); }

#ifndef _WIN32
/* --mok-password-stdin: one line from stdin (the wizard writes it — not on a command line `ps` shows) */
static const char *mok_password(int argc, char **argv)
{
    static char pw[128];
    static int done;
    if (done) return pw[0] ? pw : NULL;
    done = 1;
    if (!flag(argc, argv, "--mok-password-stdin")) return NULL;
    if (!fgets(pw, sizeof pw, stdin)) pw[0] = 0;
    pw[strcspn(pw, "\r\n")] = 0;
    return pw[0] ? pw : NULL;
}

#else
/* --mok-password-file F: the first line of F, and F is deleted (the wizard writes it into its private temp folder —
 * a password never goes on a command line) */
static const char *mok_password(int argc, char **argv)
{
    static char pw[128];
    const char *f = arg(argc, argv, "--mok-password-file");
    size_t n = 0;
    pw[0] = 0;
    if (!f) return NULL;
    if (osi_plat_read(f, pw, sizeof pw - 1, &n) != 0) n = 0;
    pw[n] = 0;
    pw[strcspn(pw, "\r\n")] = 0;
    remove(f);
    return pw[0] ? pw : NULL;
}
#endif

#ifndef _WIN32
/* our GRUB · its firmware entry out of this computer (the install folder stays) */
static void place_remove(void)
{
    char dir[OSI_PATH_CAP], m[500];
    if (osi_linux_tools_only()) { printf("[osa-install] the boot menu is left as it is (OS Adapter was installed from another system)\n"); return; }
    osi_linux_conf_get("OSA_INSTALL_DIR", dir, sizeof dir);
    osi_place_remove(dir[0] ? dir : NULL, m, sizeof m);
    if (m[0]) printf("[osa-install] %s\n", m);
}

/* --grub-menu yes|no → 1 · 0; not said = -1 */
static int menu_arg(int argc, char **argv)
{
    const char *g = arg(argc, argv, "--grub-menu");
    return !g ? -1 : strcmp(g, "no") != 0;
}

/* the answer for this computer: `want` (-1 = the default: yes where it can be).  -1 = refused (why in err) */
static int menu_decide(int want, char *err, size_t cap)
{
    char why[300];
    const int can = osi_linux_menu_can(why, sizeof why);
    if (want == 1 && !can) { snprintf(err, cap, "cannot add OS Adapter to this Linux's GRUB menu: %s", why); return -1; }
    if (!can) printf("[osa-install] not in this Linux's GRUB menu: %s\n", why);
    return want < 0 ? can : want;
}

/* §own-grub — the boot side of an install: our GRUB on an ESP · its entry in the firmware's boot menu · with `menu` the
 * machines in this Linux's own GRUB menu.  0 = there is a way to start OS Adapter */
static int boot_side(const char *dest, const char *payload, int menu, int no_update, char *err, size_t cap)
{
    char m[500], which[192];
    const int r = osi_place_make(dest, payload, m, sizeof m);
    if (r < 0) { snprintf(err, cap, "%s", m); return -1; }
    if (r > 0 && !menu) { snprintf(err, cap, "OS Adapter's own GRUB cannot be used here: %s", m); return -1; }
    if (r > 0) printf("[osa-install] this Linux's GRUB reads the install folder itself (OS Adapter's own GRUB is not used: %s)\n", m);
    else printf("[osa-install] %s\n", m);
    if (r > 0 && osi_place_far(dest, m, sizeof m)) printf("[osa-install] warning: %s\n", m);
    if (osi_linux_grub_install(NULL, dest, menu, err, cap) != 0) return -1;
    if (!no_update && (menu || osi_linux_menu_there())) {
        if (osi_linux_grub_update(which, sizeof which, err, cap) != 0) return -1;
        printf("[osa-install] %s this Linux's GRUB menu (%s)\n", menu ? "in" : "not in", which);
    }
    if (r == 0) {                                                              /* §boot-name */
        const int f = osi_linux_fw_entry(dest, m, sizeof m);
        printf("[osa-install] %s\n", m);
        if (f != 0 && !menu) { snprintf(err, cap, "%s - add OS Adapter to this Linux's GRUB menu instead", m); return -1; }
    }
    fflush(stdout);
    return 0;
}
#endif

#ifdef _WIN32
/* §mok on Windows: the firmware must trust our shim at all · the certificate staged for enrolment — before anything is copied */
static int win_secure_boot(const char *payload, const char *dest, const char *pw, char *err, size_t cap)
{
    char f[OSI_PATH_CAP + 32], ca[128], m[300];
    if (osi_win_sb_state() == OSI_SB_OFF) return 0;
    snprintf(f, sizeof f, "%s\\EFI\\SHIMX64.CA", payload);
    if (osi_win_shim_trusted(f, ca, sizeof ca) == 0) {
        snprintf(err, cap, "Secure Boot is on, but this computer does not trust the certificate OS Adapter's boot loader is signed with "
                 "(%s - the Microsoft \"third-party\" UEFI CA).  In the firmware settings, allow it (often \"Allow Microsoft 3rd Party "
                 "UEFI CA\"), or turn Secure Boot off; or install on a removable drive instead.", ca);
        return -1;
    }
    snprintf(f, sizeof f, "%s\\bzImage", payload);
    /* (also for the install that starts by our shim already: an unsigned kernel in its place would not start any more) */
    if (osi_secure_boot_on() && osi_pe_signed(f) == 0) return osi_win_sb_enroll(f, dest, pw, m, sizeof m, err, cap);
    if (!pw && osi_win_there_shim()) return 0;             /* (a Windows not started by shim cannot tell «enrolled») */
    if (osi_win_sb_enroll(f, dest, pw, m, sizeof m, err, cap) != 0) return -1;
    if (m[0]) { printf("[osa-install] Secure Boot: %s\n", m); fflush(stdout); }
    return 0;
}

/* §own-grub: our GRUB on the ESP, its entry last in the firmware's boot menu, and this Windows' record of the install */
static int boot_side(const char *dest, const char *payload, int menu, int no_update, char *err, size_t cap)
{
    char guid[64], note[300], d[OSI_PATH_CAP];
    (void)menu; (void)no_update;
    if (osi_win_boot_install(payload, dest, osi_win_sb_state() != OSI_SB_OFF, guid, sizeof guid, note, sizeof note, err, cap) != 0) return -1;
    if (note[0]) printf("[osa-install] %s\n", note);
    snprintf(d, sizeof d, "%s", dest);
    for (char *c = d; *c; c++) if (*c == '/') *c = '\\';
    osi_win_open_to_users(d);                 /* §nt-acl */
    if (osi_win_conf_write(d, guid) != 0) { snprintf(err, cap, "cannot write install.ini"); return -1; }
    printf("[osa-install] firmware boot menu: OS Adapter (%s) - the start order is unchanged, OS Adapter last\n", guid);
    fflush(stdout);
    return 0;
}
#endif

static int usage(void)
{
    fprintf(stderr,
        "usage: osa-install volumes | disks | find | grubd-script\n"
        "       osa-install usb --device DEV --payload DIR --yes [--allow-fixed DEV] [--test-serial]\n"
        "       osa-install create --payload DIR --dest DIR [--bare-metal] [--kernel-args S] [--vol-uuid U --vol-rel P] [--allow-older]\n"
        "       osa-install install --payload DIR --dest DIR [--allow-older] [--grub-menu yes|no]  (create + grub-linux · --allow-older: over a NEWER self-updated folder)\n"
        "                   [--mok-password-stdin (Linux) | --mok-password-file F (Windows)]   (Secure Boot: §mok)\n"
        "                   [--check]   (Windows: only whether it can be done)\n"
        "       osa-install grub-cfg --dest DIR [--bare-metal] [--kernel-args S] [--default NAME | --default-manager]\n"
        "       osa-install loader-cfg --dest DIR --vol-uuid U [--vol-rel P]\n"
        "       osa-install grub-linux --dest DIR [--payload DIR] [--grub-menu yes|no] [--no-update]  |  osa-install grub-linux-remove [--no-update]  |  osa-install grub-mark-remove\n"
        "       osa-install boot-owner   (whose GRUB the computer boots: self · other · unknown)\n"
        "       osa-install clock-net --dir INSTALL --out FILE   (the time from an internet time server — the appliance)\n"
        "       osa-install version [--boot DIR]  |  osa-install version-cmp A B\n"
        "       osa-install there   (Windows: the OS Adapter of this computer: none · here · left · other — §ins-change)\n"
        "       osa-install bundle --dest DIR   (③: the management programs for an install folder made elsewhere)\n"
        "       osa-install own-dir [--mount]   (Linux: the install folder this computer's Manager opens · --mount: its volume too)\n"
        "       osa-install grub-state   (Linux: may OS Adapter be in this Linux's GRUB menu)\n"
        "       osa-install update-check | update-fetch | update-swap --dir INSTALL [--url BASE]   (self-update)\n"
        "       osa-install boot-place-remove --dir INSTALL   (that install out of the computer's boot menu; its folder stays)\n"
        "       osa-install boot-place-sync --dir INSTALL   (our GRUB and the machine names on the EFI system partition — §own-grub)\n"
        "       osa-install boot-names   (only the names, of this Linux's install — os-adapter-boot.service)\n"
        "       osa-install piece-hash --dir BOOT MEMBER...   (a piece's content hash — tools/pieces.conf)\n"
        "       osa-install sb-state [--kernel BZIMAGE]  |  osa-install mok-timeout-restore --dir INSTALL   (Secure Boot · §mok)\n"
        "       osa-install luks-tpm   (root: TPM-sealed LUKS keys this install would make ask for the passphrase once)\n"

        "       osa-install machine-disks --dest INSTALL [MACHINE]   (a machine's hard disks and where they are mounted)\n"
        "       osa-install disk-mount | disk-unmount --image FILE   (into this OS — udisks · «OS Adapter Disks»)\n"
        "       osa-install box-check --dest INSTALL --machine NAME   (may it start on this OS: refuse · phys DEV · ok)\n"
        "       osa-install import-list --from INSTALL --dir INSTALL2  |  import --from INSTALL --dir INSTALL2 [--machine NAME]... [--media KEY]...   (machines with their disks · CD and floppy images)\n"
        "       osa-install pkg-export --from INSTALL --file F.osapkg [--machine NAME]... [--media KEY]...  |  pkg-list --file F.osapkg --dir INSTALL  |  pkg-import --file F.osapkg --dir INSTALL [--machine NAME]... [--media KEY]...  |  pkg-clean --dir INSTALL   (machines with their disks as one file)\n"
        "       osa-install bm-volumes --from USB_INSTALL  |  bm-install --from USB_INSTALL --dev DEV [--folder /PATH] [--machine NAME]... [--media KEY]...   (§bm-install)\n"
        "       osa-install bm-move --from USB_INSTALL --old DEV --dev DEV  |  bm-forget --from USB_INSTALL --old DEV --folder /PATH   (§ins-move: the install to another disk · the old folder deleted)\n"
        "       osa-install move --from INSTALL --dest DIR --payload DIR [--grub-menu yes|no] [--mok-password-stdin | --mok-password-file F] [--cancel-on-stdin | --cancel-file F] [--check]  |  move-forget --dest OLD_DIR   (§ins-move, on a running Linux or Windows)\n"
        "       osa-install allow-usb --port 1-2.3 --id VVVV:PPPP   (root: the user may open that USB device from now on)\n"
        "       osa-install open-disk --dev DEV --socket PATH   (root: a passthrough disk to the box runner)\n"
        "       osa-install open-disk --dev \\\\.\\PhysicalDriveN --pipe PIPE --pid PID   (Windows, administrator: the same)\n");
    return 2;
}

/* §bm-install — the Manager reads these lines: «progress<TAB>DONE<TAB>TOTAL<TAB>WHAT» · «note<TAB>…» · «error<TAB>…» · «done» */
static volatile int g_stop;
#ifdef _WIN32
static HANDLE g_stop_ev;                                 /* the Manager asks for a stop by our own event (there is no SIGTERM) */
static void stoppable(void) { wchar_t n[64]; swprintf(n, 64, L"Local\\osa-install-stop-%lu", GetCurrentProcessId()); g_stop_ev = CreateEventW(NULL, TRUE, FALSE, n); }
static long long now_ms(void) { return (long long)GetTickCount64(); }
#else
static void on_stop(int s) { (void)s; g_stop = 1; }
static void stoppable(void)
{
    struct sigaction sa = { .sa_handler = on_stop };
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);                              /* who reads us is gone: stop in order, not here */
}
static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000ll + t.tv_nsec / 1000000; }
#endif
static int bm_progress(void *ctx, uint64_t done, uint64_t total, const char *what)
{
    static long long last; static char lw[256];
    const long long now = now_ms();
    (void)ctx;
    if (now - last >= 200 || done >= total || strcmp(lw, what)) {
        printf("progress\t%llu\t%llu\t%s\n", (unsigned long long)done, (unsigned long long)total, what); fflush(stdout);
        last = now; snprintf(lw, sizeof lw, "%s", what);
    }
#ifdef _WIN32
    if (g_stop_ev && WaitForSingleObject(g_stop_ev, 0) == WAIT_OBJECT_0) g_stop = 1;
#endif
    return g_stop;
}
/* §machine-pkg: pkg-list --file F --dir INSTALL · pkg-import --file F --dir INSTALL … · pkg-export --from INSTALL --file F … · pkg-clean --dir INSTALL */
static void list_machines(const osi_import_t *m, int n)
{
    for (int i = 0; i < n; i++) {
        printf("machine\t%s\t%llu\t%s\t%s\t", m[i].name, (unsigned long long)(m[i].own + m[i].media), m[i].why, m[i].note);
        for (int k = 0; k < m[i].ndisks; k++) printf("%s%d:%llu", k ? "," : "", m[i].disk[k], (unsigned long long)m[i].disk_bytes[k]);
        printf("\n");
    }
}
static void list_media(const osi_import_media_t *e, int n)
{
    for (int i = 0; i < n; i++) printf("media\t%s\t%d\t%llu\t%d\t%s\n", e[i].key, e[i].files, (unsigned long long)e[i].bytes, e[i].images, e[i].at);
}
static int pkg_main(const char *cmd, int argc, char **argv)
{
    static const char *ms[256], *md[256]; int nm = 0, nd = 0, r = -1;
    char err[512] = "";
    const char *from = arg(argc, argv, "--from"), *dir = arg(argc, argv, "--dir"), *file = arg(argc, argv, "--file");
#ifndef _WIN32
    if (geteuid() == 0) setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
#endif
    for (int i = 2; i + 1 < argc && nm < 256 && nd < 256; i++) {
        if (!strcmp(argv[i], "--machine")) ms[nm++] = argv[++i];
        else if (!strcmp(argv[i], "--media")) md[nd++] = argv[++i];
    }
    if (!strcmp(cmd, "pkg-clean")) { if (!dir) return usage(); osi_pkg_clean(dir); printf("done\n"); return 0; }
    if (!file) return usage();
    stoppable();
    if (!strcmp(cmd, "pkg-list")) {
        static osi_import_t m[256]; static osi_import_media_t e[256]; int ne = 0;
        if (!dir) return usage();
        const int n = osi_pkg_list(file, dir, m, 256, e, 256, &ne, err, sizeof err);
        if (n >= 0) { list_machines(m, n); list_media(e, ne); r = 0; }
    } else if (!strcmp(cmd, "pkg-import")) {
        if (!dir || !(nm + nd)) return usage();
        r = osi_pkg_import(file, dir, ms, nm, md, nd, bm_progress, NULL, err, sizeof err);
    } else if (!strcmp(cmd, "pkg-export")) {
        if (!from || !(nm + nd)) return usage();
#ifndef _WIN32
        char at[OSI_PATH_CAP], top[OSI_PATH_CAP] = "";
        snprintf(at, sizeof at, "%s", file);
        char *s = strrchr(at, '/'); if (s) s[s == at] = 0; else snprintf(at, sizeof at, ".");
        const int rw = osi_bare_rw_begin(at, top, sizeof top, err, sizeof err);      /* bare metal: another drive, only looked at so far */
        if (rw >= 0) r = osi_pkg_export(from, file, ms, nm, md, nd, bm_progress, NULL, err, sizeof err);
        if (rw > 0) osi_bare_rw_end(top);
#else
        r = osi_pkg_export(from, file, ms, nm, md, nd, bm_progress, NULL, err, sizeof err);
#endif
    } else return usage();
    if (r != 0) { printf("error\t%s\n", err); return 1; }
    printf("done\n");
    return 0;
}
static int bm_main(const char *cmd, int argc, char **argv)
{
    static const char *ms[256], *md[256]; int nm = 0, nd = 0;
    char err[512] = "";
    const char *from = arg(argc, argv, "--from"), *dir = arg(argc, argv, "--dir");
    if (!from) return usage();
#ifndef _WIN32
    if (!strncmp(cmd, "bm-", 3)) setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);       /* the appliance gives its programs none */
#endif
    for (int i = 2; i + 1 < argc && nm < 256 && nd < 256; i++) {
        if (!strcmp(argv[i], "--machine")) ms[nm++] = argv[++i];
        else if (!strcmp(argv[i], "--media")) md[nd++] = argv[++i];
    }
#ifndef _WIN32
    if (!strcmp(cmd, "bm-volumes")) {
        static osi_bare_vol_t v[128];
        const int n = osi_bare_volumes(from, v, 128, err, sizeof err);
        if (n < 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        for (int i = 0; i < n; i++)
            printf("volume\t%s\t%s\t%s\t%llu\t%llu\t%s\t%s\t%s\t%d\t%s\t%d\t%llu\n", v[i].dev, v[i].fstype, v[i].label, (unsigned long long)v[i].size,
                   (unsigned long long)v[i].avail, v[i].disk, v[i].os, v[i].dest, v[i].installed, v[i].why, v[i].taken, (unsigned long long)v[i].used);
        return 0;
    }
#endif
    if (!strcmp(cmd, "import-list")) {
        static osi_import_t m[256];
        if (!dir) return usage();
        const int n = osi_import_list(from, dir, m, 256);
        if (n < 0) return 1;
        list_machines(m, n);
        static osi_import_media_t e[256];
        const int ne = osi_import_media(from, e, 256);
        list_media(e, ne);
        return 0;
    }
    stoppable();
    int r;
    if (!strcmp(cmd, "import")) {
        if (!dir || !(nm + nd)) return usage();
        r = osi_import_run(from, dir, ms, nm, md, nd, bm_progress, NULL, err, sizeof err);
    } else if (!strcmp(cmd, "move-files")) {               /* §ins-move without disks: the selftest's */
        if (!dir) return usage();
        r = osi_move_run(from, dir, arg(argc, argv, "--old-path"), arg(argc, argv, "--new-path"), bm_progress, NULL, err, sizeof err);
    }
#ifdef _WIN32
    else return usage();
#else
    else if (!strcmp(cmd, "bm-move") || !strcmp(cmd, "bm-forget")) {
        const char *old = arg(argc, argv, "--old"), *dev = arg(argc, argv, "--dev"), *rel = arg(argc, argv, "--folder");
        if (!old || (cmd[3] == 'm' ? !dev : !rel)) return usage();
        r = cmd[3] == 'm' ? osi_bare_move(from, old, dev, bm_progress, NULL, err, sizeof err) : osi_bare_forget(old, rel, err, sizeof err);
    } else {
        osi_bare_req_t q = { .dev = arg(argc, argv, "--dev"), .rel = arg(argc, argv, "--folder"), .from = from, .machines = ms, .nmachines = nm, .media = md, .nmedia = nd };
        if (!q.dev) return usage();
        r = osi_bare_install(&q, bm_progress, NULL, err, sizeof err);
    }
#endif
    if (r) printf("error\t%s\n", err); else printf("done\n");
    return r ? 1 : 0;
}

/* §ins-move under a running Linux or Windows: `osa-install move --from OLD --dest NEW` · `move-forget --dest OLD` */
static const char *g_cancel;                               /* (Windows) a file: there = stop */
#ifndef _WIN32
static int g_ask_stdin;
static void warn_luks(int mok_new, int menu);
#endif
static int lx_progress(void *ctx, uint64_t done, uint64_t total, const char *what)
{
#ifdef _WIN32
    if (g_cancel) {                                        /* «FILE.ask» there: the wizard is asking «stop?» — wait for the answer (12-26: the
                                                            *  move went on to its end under the question, and Yes stopped nothing) */
        char ask[OSI_PATH_CAP];
        snprintf(ask, sizeof ask, "%s.ask", g_cancel);
        for (int i = 0; !g_stop && osi_plat_exists(ask); i++) { if (i >= 6000) g_stop = 1; Sleep(100); }   /* 10 min: nobody there */
    }
#endif
    if (g_cancel && osi_plat_exists(g_cancel)) g_stop = 1;
#ifndef _WIN32
    if (g_ask_stdin) {                                     /* the wizard: its end of our stdin closed = Cancel, or it is gone */
        struct pollfd p = { .fd = 0, .events = POLLIN };
        char c[64];
        if (poll(&p, 1, 0) > 0 && read(0, c, sizeof c) >= 0) g_stop = 1;
    }
#endif
    return bm_progress(ctx, done, total, what);
}

/* a refusal the Windows wizard says in its own words: --check prints «refuse<TAB>CODE<TAB>ARG» */
static char g_code[16], g_arg[300];
static void no(const char *code, const char *a) { snprintf(g_code, sizeof g_code, "%s", code); snprintf(g_arg, sizeof g_arg, "%s", a ? a : ""); }

/* a folder that is there, by its full path («/…» · «D:/…») */
static int full_path(const char *in, char *out, size_t cap)
{
#ifdef _WIN32
    char t[OSI_PATH_CAP * 2];
    if (!osi_plat_is_abs(in) || in[1] != ':' || strlen(in) >= cap || strstr(in, "\\..") || strstr(in, "/..") || !osi_plat_is_dir(in)) return -1;
    size_t n = 0;
    for (const char *c = in; *c && n + 1 < sizeof t; c++) { const char x = *c == '\\' ? '/' : *c; if (!(x == '/' && n && t[n - 1] == '/')) t[n++] = x; }
    while (n > 2 && t[n - 1] == '/') n--;
    t[n] = 0;
    snprintf(out, cap, "%s", t);
    return 0;
#else
    char real[4096];
    if (!realpath(in, real) || strlen(real) >= cap) return -1;
    snprintf(out, cap, "%s", real);
    return 0;
#endif
}

/* where the new folder goes: one that is not there · an empty one · over one whose install was moved away before (that goes aside) */
static int move_place(const char *dst, char *aside, size_t acap, char *err, size_t cap)
{
    char p[OSI_PATH_CAP + 64]; struct stat st;
    if (aside) aside[0] = 0;                                  /* (NULL: only looked at) */
    if (lstat(dst, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) { snprintf(err, cap, "%s is not a folder", dst); return -1; }
    snprintf(p, sizeof p, "%s/" OSI_MARKER, dst);
    if (access(p, F_OK) == 0) { snprintf(err, cap, "OS Adapter is in %s already", dst); return -1; }
    snprintf(p, sizeof p, "%s/" OSI_MOVING, dst);
    if (access(p, F_OK) == 0) return aside ? osi_plat_rm_tree(dst) : 0;      /* a move that was cut off */
    if (rmdir(dst) == 0) { if (!aside) (void)!mkdir(dst, 0755); return 0; }
    snprintf(p, sizeof p, "%s/" OSI_MARKER_OLD, dst);
    if (access(p, F_OK) != 0) { snprintf(err, cap, "there are files in %s already - choose another folder", dst); return -1; }
    for (int j = 1; aside && j < 100; j++) {
        snprintf(aside, acap, j == 1 ? "%s.old" : "%s.old%d", dst, j);
        if (lstat(aside, &st) != 0 && rename(dst, aside) == 0) return 0;
    }
    if (!aside) return 0;
    aside[0] = 0;
    snprintf(err, cap, "%s cannot be put aside", dst);
    return -1;
}

static int lx_move(int argc, char **argv, char *err, size_t cap)
{
    char src[OSI_PATH_CAP], dst[OSI_PATH_CAP], rel[OSI_PATH_CAP], aside[OSI_PATH_CAP + 16] = "", p[OSI_PATH_CAP + 64], q[OSI_PATH_CAP + 64], who[256], t[4096], have[64], give[64];
    const char *from = arg(argc, argv, "--from"), *dest = arg(argc, argv, "--dest"), *payload = arg(argc, argv, "--payload"), *boot = payload;
    const int check = flag(argc, argv, "--check");         /* only: could it be done? */
    osi_volume_t a, b;
    size_t l = 0;
    int rc = -1, made = 0, switched = 0;
#ifndef _WIN32
    struct stat st;
#endif
    if (!from || !dest || (!payload && !check)) return usage();
    if (!osi_plat_is_abs(dest) || strlen(dest) + 32 > sizeof dst || strstr(dest, "/../")) { no("path", dest); snprintf(err, cap, "not a full path: %s", dest); return -1; }
    if (full_path(from, src, sizeof src) != 0 || osi_marker_read(src, NULL, 0, NULL, 0) != 0) { snprintf(err, cap, "OS Adapter is not in %s", from); return -1; }
    snprintf(dst, sizeof dst, "%s", dest);
#ifdef _WIN32
    for (char *c = dst; *c; c++) if (*c == '\\') *c = '/';
#endif
    for (size_t n = strlen(dst); n > 1 && dst[n - 1] == '/'; ) dst[--n] = 0;
    if (osi_place_check(src, err, cap) != 0) return -1;
    if (osi_folder_in_use(src, who, sizeof who)) {
#ifdef _WIN32
        /* a disk mounted by OS Adapter Disks is held by Windows itself: «close System» helps nobody (12-26) */
        if (!strcmp(who, "System")) { no("mounted", ""); snprintf(err, cap, "a machine's hard disk is mounted - unmount it in " OSI_NAME_DISKS " first"); return -1; }
#endif
        no("inuse", who); snprintf(err, cap, "%s is using the installation - close it first", who); return -1; }
    /* which volume: of the nearest folder above that is there */
    snprintf(p, sizeof p, "%s", dst);
#ifndef _WIN32
    while (stat(p, &st) != 0) { char *s = strrchr(p, '/'); if (s == p) s++; *s = 0; }
#endif
    if (osi_volume_of(src, &a, rel, sizeof rel) != 0 || osi_volume_of(p, &b, rel, sizeof rel) != 0) { no("volume", ""); snprintf(err, cap, "%s is not on a volume of this computer OS Adapter can start from", dst); return -1; }
    if (!strcmp(a.dev, b.dev)) { no("same", ""); snprintf(err, cap, "%s is on the same volume as the installation", dst); return -1; }
    if (b.state != OSI_VOL_OK && b.state != OSI_VOL_FAT32) { no("volume", osi_vol_state_text(b.state)); snprintf(err, cap, "%s: %s", b.dev, osi_vol_state_text(b.state)); return -1; }
    if (osi_disk_in_use(src, b.dev, who, sizeof who)) { no("owndisk", who); snprintf(err, cap, "the machine \"%s\" uses that disk as its own hard disk", who); return -1; }
#ifndef _WIN32
    /* as it was started before, unless told */
    int menu = menu_arg(argc, argv), was = -1;
    char m[500], own[OSI_PATH_CAP], real[4096];
    osi_linux_conf_get("OSA_INSTALL_DIR", own, sizeof own);
    if (own[0] && realpath(own, real) && !strcmp(real, src)) { osi_linux_conf_get("OSA_GRUB_MENU", m, sizeof m); was = strcmp(m, "no") != 0; }
    if ((menu = menu_decide(menu < 0 ? was : menu, err, cap)) < 0) return -1;
    if (was < 0) was = menu;
#else
    enum { menu = 0, was = 0 };
#endif
    if (check) {
        if (move_place(dst, NULL, 0, err, cap) != 0) { no("taken", dst); return -1; }
        if (osi_move_look(src, dst, err, cap) != 0) { if (strstr(err, "free space")) no("room", ""); return -1; }
        return 0;
    }
#ifndef _WIN32
    const int mok_new = osi_linux_sb_state() == OSI_SB_ENROLL;
    snprintf(p, sizeof p, "%s/bzImage", payload);
    if (osi_linux_sb_enroll(p, src, mok_password(argc, argv), m, sizeof m, err, cap) != 0) return -1;
    if (m[0]) printf("[osa-install] Secure Boot: %s\n", m);
    warn_luks(mok_new, menu);
#else
    if (win_secure_boot(payload, src, mok_password(argc, argv), err, cap) != 0) return -1;
#endif

    if (move_place(dst, aside, sizeof aside, err, cap) != 0) return -1;
    const uint64_t sig = osi_folder_sig(src);
    if (osi_plat_mkdirs(dst) != 0) { snprintf(err, cap, "cannot make %s", dst); goto out; }
    made = 1;
    snprintf(p, sizeof p, "%s/" OSI_MOVING, dst);
    if (osi_plat_write_atomic(p, "\n", 1) != 0) { snprintf(err, cap, "cannot write to %s", dst); goto out; }
    printf("[osa-install] step: copying %s to %s\n", src, dst); fflush(stdout);
    if (osi_move_run(src, dst, src, dst, lx_progress, NULL, err, cap) != 0) goto out;

    printf("[osa-install] step: copying OS Adapter\n"); fflush(stdout);
    snprintf(q, sizeof q, "%s/boot", src);                  /* the folder updates itself: its own program when that is newer */
    osi_boot_version(q, have, sizeof have); osi_boot_version(payload, give, sizeof give);
    if (osi_version_cmp(have, give) > 0) boot = q;
    char sm[OSI_PATH_CAP + 64], dm[OSI_PATH_CAP + 64], om[OSI_PATH_CAP + 64];
    snprintf(sm, sizeof sm, "%s/" OSI_MARKER, src); snprintf(dm, sizeof dm, "%s/" OSI_MARKER, dst); snprintf(om, sizeof om, "%s/" OSI_MARKER_OLD, src);
    if (osi_plat_read(sm, t, sizeof t, &l) != 0 || osi_plat_write_atomic(dm, t, l) != 0) { snprintf(err, cap, "cannot write to %s", dst); goto out; }
    osi_folder_req_t fr = { .payload = boot, .dest = dst, .bare_metal = 1, .kernel_args = arg(argc, argv, "--kernel-args"), .allow_older = 1 };
    if (osi_folder_install(&fr, err, cap) != 0) goto out;
#ifndef _WIN32
    if (stat(src, &st) == 0 && st.st_uid) osi_linux_give_roots_to(dst, st.st_uid, st.st_gid);
    else osi_linux_give_to_user(dst);
#endif
    sync();
    /* nobody used it while it was copied */
    if (osi_folder_in_use(src, who, sizeof who)) { snprintf(err, cap, "%s was started while the installation was copied - close it and move again", who); goto out; }
    if (osi_folder_sig(src) != sig) { snprintf(err, cap, "the installation was used while it was copied - move it again"); goto out; }
    if (lx_progress(NULL, 1, 1, "Boot menu")) { snprintf(err, cap, "cancelled"); goto out; }

    printf("[osa-install] step: changing the boot menu\n"); fflush(stdout);
    switched = 1;
    if (boot_side(dst, boot, menu, 0, err, cap) != 0) goto out;
    if (rename(sm, om) != 0) { snprintf(err, cap, "the old folder could not be marked as moved"); goto out; }
    snprintf(p, sizeof p, "%s/" OSI_MOVING, dst); unlink(p);
    rc = 0;
    printf("[osa-install] moved: %s (the old folder %s is kept)\n", dst, src);
out:
    if (rc) {
        char why[500];
        if (made) { snprintf(p, sizeof p, "%s/" OSI_MARKER, dst); unlink(p); }          /* first: one install again */
        if (switched && boot_side(src, boot, was, 0, why, sizeof why) != 0) printf("[osa-install] warning: the boot menu could not be put back: %s\n", why);
        if (made) osi_plat_rm_tree(dst);
        if (aside[0]) (void)!rename(aside, dst);
    }
    sync();
    return rc;
}

static int lx_forget(const char *dir, char *err, size_t cap)
{
    char real[OSI_PATH_CAP], p[OSI_PATH_CAP + 64], q[OSI_PATH_CAP + 64], who[256];
    if (!dir) return usage();
    if (full_path(dir, real, sizeof real) != 0 || !strchr(real, '/') || !strrchr(real, '/')[1]) { snprintf(err, cap, "%s is not there", dir); return -1; }
    snprintf(p, sizeof p, "%s/" OSI_MARKER_OLD, real); snprintf(q, sizeof q, "%s/" OSI_MARKER, real);
    if (access(p, F_OK) != 0 || access(q, F_OK) == 0) { snprintf(err, cap, "%s is not a folder an installation was moved away from", dir); return -1; }
    if (osi_folder_in_use(real, who, sizeof who)) { snprintf(err, cap, "%s is using it - close it first", who); return -1; }
    osi_plat_rm_tree(real);
    if (access(real, F_OK) == 0) { snprintf(err, cap, "%s could not be deleted whole", dir); return -1; }
    printf("[osa-install] deleted: %s\n", real);
    return 0;
}

#ifndef _WIN32
static void warn_luks(int mok_new, int menu)
{   /* §luks-tpm (사용자 12-10 «경고 후 진행») — a TPM-sealed LUKS key this changes a PCR of */
    static char w[8192];
    if (osi_linux_luks_tpm_at_risk(mok_new, menu, w, sizeof w) > 0)
        for (char *l = strtok(w, "\n"); l; l = strtok(NULL, "\n")) printf("[osa-install] warning: %s\n", l);
    fflush(stdout);
}
#endif

int main(int argc, char **argv)
{
#ifdef _WIN32
    /* argv is in Windows' own code page (a Korean folder in CP949); every path in here is UTF-8 */
    wchar_t **wv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wv || !(argv = calloc((size_t)argc + 1, sizeof *argv))) return 1;
    for (int i = 0; i < argc; i++) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wv[i], -1, NULL, 0, NULL, NULL);
        if (!(argv[i] = malloc((size_t)n + 1))) return 1;
        WideCharToMultiByte(CP_UTF8, 0, wv[i], -1, argv[i], n, NULL, NULL);
    }
#endif
    if (argc < 2) return usage();
    const char *cmd = argv[1];
    char err[512] = "";

    if (!strncmp(cmd, "pkg-", 4)) return pkg_main(cmd, argc, argv);
    if (!strncmp(cmd, "bm-", 3) || !strcmp(cmd, "move-files") || !strcmp(cmd, "import-list") || !strcmp(cmd, "import")) return bm_main(cmd, argc, argv);
    if (!strcmp(cmd, "move") || !strcmp(cmd, "move-forget")) {
        stoppable();
#ifndef _WIN32
        g_ask_stdin = flag(argc, argv, "--cancel-on-stdin");
#endif
        g_cancel = arg(argc, argv, "--cancel-file");
        const int r = cmd[4] ? lx_forget(arg(argc, argv, "--dest"), err, sizeof err) : lx_move(argc, argv, err, sizeof err);
        if (r < 0 && g_code[0] && flag(argc, argv, "--check")) printf("refuse\t%s\t%s\n", g_code, g_arg);
        if (r < 0) fprintf(stderr, "osa-install: %s\n", err);
        return r < 0 ? 1 : r;
    }
    if (!strcmp(cmd, "machine-disks")) {         /* the image mount bundle (osi_disks.c) */
        const char *dest = arg(argc, argv, "--dest");
        if (!dest) return usage();
        static char names[256][256];
        int nm = osi_list_machines(dest, names, 256);
        const char *only = argc > 2 && argv[argc - 1][0] != '-' && strcmp(argv[argc - 1], dest) ? argv[argc - 1] : NULL;
        for (int i = 0; i < nm; i++) {
            if (only && strcmp(only, names[i])) continue;
            static osi_mdisk_t d[8];
            int nd = osi_machine_disks(dest, names[i], d, 8);
            printf("%s\n", names[i]);
            for (int k = 0; k < nd; k++) {
                printf("  %s (%s): %s", d[k].slot, d[k].where[0] ? d[k].where : "?", d[k].name);
                if (!d[k].path[0]) { printf("  - %s\n", d[k].why); continue; }
                printf("  %s\n", d[k].path);
                osi_mpart_t mp[16];
                int att = 0, np = osi_disk_state(d[k].path, mp, 16, &att);
                for (int j = 0; j < np; j++) printf("    %s %s\n", mp[j].dev, mp[j].mnt[0] ? mp[j].mnt : "(not mounted)");
            }
        }
        return 0;
    }
    if (!strcmp(cmd, "box-check")) {               /* the box runner, before a machine starts on this OS */
        const char *dest = arg(argc, argv, "--dest"), *m = arg(argc, argv, "--machine");
        if (!dest || !m) return usage();
        char msg[1024], phys[8][48];
        int np = 0;
        if (osi_box_check(dest, m, msg, sizeof msg, phys, &np) != 0) { printf("refuse\t%s\n", msg); return 1; }
        for (int i = 0; i < np; i++) printf("phys\t%s\n", phys[i]);
        printf("ok\n");
        return 0;
    }
#ifdef _WIN32
    if (!strcmp(cmd, "open-disk")) {               /* §win-box: through UAC — one passthrough disk to the runner */
        const char *dev = arg(argc, argv, "--dev"), *pipe = arg(argc, argv, "--pipe"), *pid = arg(argc, argv, "--pid");
        if (!dev || !pipe || !pid) return usage();
        if (osi_open_disk_give(dev, pipe, strtoul(pid, NULL, 10), err, sizeof err) != 0) {
            fprintf(stderr, "osa-install: %s\n", err[0] ? err : "failed");
            return 1;
        }
        return 0;
    }
#else
    if (!strcmp(cmd, "allow-usb")) {               /* §usb-allow: pkexec — one USB device to the user */
        const char *port = arg(argc, argv, "--port"), *id = arg(argc, argv, "--id");
        if (!port || !id) return usage();
        if (osi_usb_allow(port, id, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        return 0;
    }
    if (!strcmp(cmd, "open-disk")) {               /* §box: pkexec — one passthrough disk to the runner */
        const char *dev = arg(argc, argv, "--dev"), *sock = arg(argc, argv, "--socket");
        if (!dev || !sock) return usage();
        if (osi_open_disk_send(dev, sock, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err[0] ? err : "failed"); return 1; }
        return 0;
    }
#endif
    if (!strcmp(cmd, "disk-mount") || !strcmp(cmd, "disk-unmount")) {
        const char *img = arg(argc, argv, "--image");
        if (!img) return usage();
        int m = !strcmp(cmd, "disk-mount");
        int rc = m ? osi_disk_mount(img, err, sizeof err) : osi_disk_unmount(img, err, sizeof err);
        if (rc != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        if (err[0]) printf("[osa-install] note: %s\n", err);
        osi_mpart_t mp[16];
        int att = 0, np = osi_disk_state(img, mp, 16, &att);
        for (int j = 0; j < np; j++) printf("%s %s\n", mp[j].dev, mp[j].mnt[0] ? mp[j].mnt : "(not mounted)");
        if (!att) printf("(not attached)\n");
        return 0;
    }
    if (!strcmp(cmd, "volumes")) {
        static osi_volume_t v[128];
        int n = osi_volumes(v, 128, err, sizeof err);
        if (n < 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        if (flag(argc, argv, "--tsv")) {             /* for the Windows installer's script: one line each */
            for (int i = 0; i < n; i++)
                printf("%s\t%s\t%s\t%llu\t%llu\t%s\t%d\t%s\n", v[i].dev, v[i].fstype, v[i].label,
                       (unsigned long long)v[i].size, (unsigned long long)v[i].avail, v[i].mount, (int)v[i].state,
                       osi_vol_state_text(v[i].state));
            return 0;
        }
        printf("%-16s %-6s %-38s %9s %9s  %-24s %s\n", "DEVICE", "FS", "UUID", "SIZE", "FREE", "MOUNT", "STATE");
        for (int i = 0; i < n; i++) {
            char sz[16], av[16];
            human(v[i].size, sz, sizeof sz);
            if (v[i].mount[0]) human(v[i].avail, av, sizeof av); else snprintf(av, sizeof av, "-");
            const char *st = osi_vol_state_text(v[i].state);
            printf("%-16s %-6s %-38s %9s %9s  %-24s %s\n", v[i].dev, v[i].fstype, v[i].uuid, sz, av,
                   v[i].mount[0] ? v[i].mount : "-", st[0] ? st : "ok");
        }
        return 0;
    }
    if (!strcmp(cmd, "create")) {
        osi_folder_req_t r = {
            .payload = arg(argc, argv, "--payload"), .dest = arg(argc, argv, "--dest"),
            .bare_metal = flag(argc, argv, "--bare-metal"), .kernel_args = arg(argc, argv, "--kernel-args"),
            .vol_uuid = arg(argc, argv, "--vol-uuid"), .vol_rel = arg(argc, argv, "--vol-rel"),
            .allow_older = flag(argc, argv, "--allow-older"),
        };
        if (!r.payload || !r.dest) return usage();
        char id[64], ver[16];
        int existing = osi_marker_read(r.dest, id, sizeof id, ver, sizeof ver) == 0;
#ifndef _WIN32
        if (!r.vol_uuid) {                            /* a real host volume: §mok — the project certificate enrolled? */
            char m[300], kern[OSI_PATH_CAP];
            snprintf(kern, sizeof kern, "%s/bzImage", r.payload);
            if (osi_linux_sb_enroll(kern, r.dest, mok_password(argc, argv), m, sizeof m, err, sizeof err) != 0)
                { fprintf(stderr, "osa-install: %s\n", err); return 1; }
            if (m[0]) printf("[osa-install] Secure Boot: %s\n", m);
        }
#endif
        if (osi_folder_install(&r, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
#ifndef _WIN32
        if (!r.vol_uuid) osi_linux_chip_seed(r.dest);                     /* §host-clock: a folder on this computer */
        osi_linux_give_to_user(r.dest);                                   /* §owner */
#endif
        osi_marker_read(r.dest, id, sizeof id, ver, sizeof ver);
        printf("[osa-install] %s %s (id %s · version %s)\n", existing ? "refreshed" : "created", r.dest, id, ver);
        return 0;
    }
    if (!strcmp(cmd, "install")) {
        /* ① in one privileged call (the wizard's «pkexec osa-install install …» — one password):
         * the install folder, then this host's GRUB entry + update-grub. */
        osi_folder_req_t r = { .payload = arg(argc, argv, "--payload"), .dest = arg(argc, argv, "--dest"),
                               .bare_metal = 1, .kernel_args = arg(argc, argv, "--kernel-args"),
                               .allow_older = flag(argc, argv, "--allow-older") };
        if (!r.dest || (!r.payload && !flag(argc, argv, "--check"))) return usage();
#ifndef _WIN32
        if (!r.payload) return usage();
        /* §own-grub (2026-12-18 user): always our own GRUB; this Linux's GRUB menu too when that is wanted and its own */
        const int menu = menu_decide(menu_arg(argc, argv), err, sizeof err);
        if (menu < 0 || osi_place_check(r.dest, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        const int mok_new = osi_linux_sb_state() == OSI_SB_ENROLL;
        {   /* §mok — Secure Boot on: the project certificate staged for enrolment (the kernel comes signed) */
            char m[300], kern[OSI_PATH_CAP];
            snprintf(kern, sizeof kern, "%s/bzImage", r.payload);
            if (osi_linux_sb_enroll(kern, r.dest, mok_password(argc, argv), m, sizeof m, err, sizeof err) != 0) {
                fprintf(stderr, "osa-install: %s\n", err); return 1;
            }
            if (m[0]) { printf("[osa-install] Secure Boot: %s\n", m); fflush(stdout); }
        }
        warn_luks(mok_new, menu);
#else
        osi_volume_t v; char rel[OSI_PATH_CAP], have[64], give[64], b[OSI_PATH_CAP + 16];
        const int check = flag(argc, argv, "--check");
        if (osi_place_check(r.dest, err, sizeof err) != 0) no("place", "");
        else if (osi_volume_of(r.dest, &v, rel, sizeof rel) != 0 || (v.state != OSI_VOL_OK && v.state != OSI_VOL_FAT32)) {
            const char *w = rel[0] || v.state ? osi_vol_state_text(v.state) : "";
            no("volume", w); snprintf(err, sizeof err, "%s is not on a volume of this computer OS Adapter can start from%s%s", r.dest, w[0] ? ": " : "", w);
        }
        else if (osi_marker_read(r.dest, NULL, 0, NULL, 0) != 0) {        /* a new folder: is there room (12-26, a 512 MB drive was let through) */
            const char *pf = getenv("ProgramFiles");
            uint64_t need = OSI_PROGRAM_ROOM;
            if (check && pf && (pf[0] | 32) == (v.dev[0] | 32)) need += OSI_PROGRAM_ROOM;   /* the setup unpacks itself on this drive first */
            if (v.avail < need) { no("room", ""); snprintf(err, sizeof err, "not enough free space on %s", v.dev); }
        }
        if (err[0]) {
            if (check) printf("refuse\t%s\t%s\n", g_code, g_arg);
            fprintf(stderr, "osa-install: %s\n", err); return 1;
        }
        if (check) return 0;
        if (win_secure_boot(r.payload, r.dest, mok_password(argc, argv), err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        /* the folder updates itself (DESIGN-SELF-UPDATE.md): a newer one keeps its program, the rest is done */
        snprintf(b, sizeof b, "%s\\boot", r.dest);
        osi_boot_version(b, have, sizeof have); osi_boot_version(r.payload, give, sizeof give);
        snprintf(b, sizeof b, "%s\\boot\\bzImage", r.dest);
        const int newer = !r.allow_older && osi_marker_read(r.dest, NULL, 0, NULL, 0) == 0 && osi_plat_exists(b) && osi_version_cmp(have, give) > 0;
        if (newer) { printf("[osa-install] %s has the newer OS Adapter %s already: its program is left as it is\n", r.dest, have); goto boot; }
#endif
        printf("[osa-install] step: copying OS Adapter to %s\n", r.dest); fflush(stdout);
        if (osi_folder_install(&r, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
#ifndef _WIN32
        osi_linux_chip_seed(r.dest);                                      /* §host-clock */
        osi_linux_give_to_user(r.dest);                                   /* §owner */
#endif
#ifdef _WIN32
boot:
#endif
        printf("[osa-install] step: adding the boot menu entry\n"); fflush(stdout);
#ifdef _WIN32
        if (boot_side(r.dest, r.payload, 0, 0, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
#else
        if (boot_side(r.dest, r.payload, menu, 0, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
#endif
        printf("[osa-install] done: %s\n", r.dest);
        return 0;
    }
    if (!strcmp(cmd, "find")) {
        static char out[32][OSI_PATH_CAP];
        int n = osi_find_installs(out, 32);
        for (int i = 0; i < n; i++) {
            char id[64], ver[16];
            osi_marker_read(out[i], id, sizeof id, ver, sizeof ver);
            printf("%s\t%s\t%s\n", out[i], id, ver);
        }
#ifdef _WIN32
        /* §ext4-find: those inside a Linux's ext4 — told, never offered (Windows cannot use them):
         * «linux<TAB>OS<TAB>PATH<TAB>ID<TAB>VERSION<TAB>disk D partition P<TAB>dirty|clean<TAB>D<TAB>P» */
        static osi_win_linux_install_t li[16];
        int nl = osi_win_find_linux_installs(li, 16);
        for (int i = 0; i < nl; i++)
            printf("linux\t%s\t%s\t%s\t%s\tdisk %d partition %d\t%s\t%d\t%d\n", li[i].os[0] ? li[i].os : li[i].label[0] ? li[i].label : "Linux",
                   li[i].in.path, li[i].in.id, li[i].in.ver, li[i].disk, li[i].part, li[i].dirty ? "dirty" : "clean", li[i].disk, li[i].part);
        n += nl;
#endif
        return n ? 0 : 1;
    }
    if (!strcmp(cmd, "disks")) {
        static osi_disk_t d[64];
        int n = osi_disks(d, 64, err, sizeof err);
        if (n < 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        if (flag(argc, argv, "--tsv")) {
            for (int i = 0; i < n; i++)
                printf("%s\t%llu\t%s\t%d\t%d\n", d[i].dev, (unsigned long long)d[i].size, d[i].model, d[i].removable, d[i].system);
            return 0;
        }
        printf("%-14s %9s  %-32s %s\n", "DEVICE", "SIZE", "MODEL", "OFFERED AS A REMOVABLE DRIVE");
        for (int i = 0; i < n; i++) {
            char sz[16];
            human(d[i].size, sz, sizeof sz);
            printf("%-14s %9s  %-32s %s\n", d[i].dev, sz, d[i].model,
                   d[i].system ? "no - this computer's system" : d[i].removable ? "yes" : "no - not removable");
        }
        return 0;
    }
    if (!strcmp(cmd, "usb")) {
        osi_usb_req_t r = { .dev = arg(argc, argv, "--device"), .payload = arg(argc, argv, "--payload"),
                            .allow_fixed = arg(argc, argv, "--allow-fixed"), .test_serial = flag(argc, argv, "--test-serial"),
                            .progress = usb_progress };
        if (!r.dev || !r.payload) return usage();
        if (!flag(argc, argv, "--yes")) { fprintf(stderr, "osa-install: this ERASES %s — pass --yes\n", r.dev); return 2; }
        if (osi_usb_write(&r, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        printf("[osa-install] removable drive ready: %s\n", r.dev);
        return 0;
    }
    if (!strcmp(cmd, "grub-cfg") || !strcmp(cmd, "loader-cfg")) {
        /* The install folder's two GRUB files — tools/make-install-dir.sh calls these, so the
         * test images and the installer write one text (no second copy in the script). */
        const char *dest = arg(argc, argv, "--dest");
        if (!dest) return usage();
        static char txt[65536];
        char path[OSI_PATH_CAP + 64];
        snprintf(path, sizeof path, "%s/boot/grub", dest);
        osi_plat_mkdirs(path);
        if (!strcmp(cmd, "grub-cfg")) {
            char md[OSI_PATH_CAP + 16];
            snprintf(md, sizeof md, "%s/machines", dest);
            const char *def = flag(argc, argv, "--default-manager") ? OSI_DEFAULT_MANAGER : arg(argc, argv, "--default");
            if (osi_machines_cfg_text(md, flag(argc, argv, "--bare-metal"), arg(argc, argv, "--kernel-args"), def,
                                      txt, sizeof txt) != 0) { fprintf(stderr, "osa-install: machines.cfg too big\n"); return 1; }
            snprintf(path, sizeof path, "%s/boot/grub/machines.cfg", dest);
        } else {
            const char *u = arg(argc, argv, "--vol-uuid"), *rel = arg(argc, argv, "--vol-rel");
            if (!u) return usage();
            if (osi_loader_cfg(u, rel ? rel : "", txt, sizeof txt) != 0) return 1;
            snprintf(path, sizeof path, "%s/boot/grub/loader.cfg", dest);
        }
        if (osi_plat_write_atomic(path, txt, strlen(txt)) != 0) { fprintf(stderr, "osa-install: cannot write %s\n", path); return 1; }
        return 0;
    }
    if (!strcmp(cmd, "grubd-script")) { fputs(osi_grubd_script(), stdout); return 0; }
#ifdef _WIN32
    if (!strcmp(cmd, "there")) {                  /* §ins-change — the wizard: none · here<TAB>PATH<TAB>VERSION<TAB>BYTES<TAB>SHIM (in this
                                                   * computer's boot menu) · left<TAB>… (a folder in no menu) · other<TAB>WHERE (not for Windows) */
        char path[OSI_PATH_CAP * 2], id[64], ver[16];
        const int w = osi_win_there(path, sizeof path);
        if (w == 2) {                             /* other<TAB>WHERE (English · older wizards)<TAB>OS<TAB>FOLDER<TAB>DISK<TAB>PARTITION */
            char os[128], f[OSI_PATH_CAP]; int d = -1, pt = -1;
            if (osi_win_there_other(os, sizeof os, f, sizeof f, &d, &pt) != 0) os[0] = f[0] = 0;
            printf("other\t%s\t%s\t%s\t%d\t%d\n", path, os, f, d, pt);
        }
        else if (w) {
            osi_marker_read(path, id, sizeof id, ver, sizeof ver);
            printf("%s\t%s\t%s\t%llu\t%d\n", w == 1 ? "here" : "left", path, ver, (unsigned long long)osi_used_by(path, 1), w == 1 && osi_win_there_shim());
        } else puts("none");
        return 0;
    }
    if (!strcmp(cmd, "bundle")) {                 /* ③ host bundle only: an install folder made elsewhere (another OS · a
                                                   * boot USB) is recorded as this Windows' — the boot side is not ours */
        const char *d = arg(argc, argv, "--dest");
        char id[64], ver[16];
        if (!d) return usage();
        if (osi_marker_read(d, id, sizeof id, ver, sizeof ver) != 0) {
            fprintf(stderr, "osa-install: %s is not an OS Adapter install folder\n", d); return 1;
        }
        const int fixed = osi_win_open_to_users(d);
        if (fixed) printf("[osa-install] %d items made by another system can now be changed from this Windows\n", fixed);
        if (osi_win_conf_write(d, "bundle") != 0) { fprintf(stderr, "osa-install: cannot write install.ini\n"); return 1; }
        printf("[osa-install] done: %s (id %s · version %s) — the bundle only; the boot menu is not touched\n", d, id, ver);
        return 0;
    }
    if (!strcmp(cmd, "in-use")) {                 /* the uninstaller asks first: 0 = nobody · 2 = the Manager or a machine · 3 = a mounted disk · 4 = OS Adapter Disks */
        char dest[OSI_PATH_CAP] = "", guid[160] = "", who[256] = "";
        osi_win_conf_read(dest, sizeof dest, guid, sizeof guid);
        if (dest[0] && osi_folder_in_use(dest, who, sizeof who)) {
            if (!strcmp(who, "System")) return 3;
            if (!strcmp(who, OSI_NAME_MANAGER)) return 2;      /* another program (an editor, a scan …) does not stop the removal */
        }
        wchar_t p[MAX_PATH + 16];
        const DWORD n = GetModuleFileNameW(NULL, p, MAX_PATH);
        wchar_t *sl = n && n < MAX_PATH ? wcsrchr(p, L'\\') : NULL;
        if (sl) {
            wcscpy(sl + 1, L"osa-disks.exe");
            HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);      /* a running program cannot be had for writing */
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            else if (GetLastError() == ERROR_SHARING_VIOLATION) return 4;
        }
        return 0;
    }
    if (!strcmp(cmd, "uninstall")) {              /* the boot entry and our ESP folder; the install folder stays */
        char dest[OSI_PATH_CAP] = "", guid[160] = "";
        osi_win_conf_read(dest, sizeof dest, guid, sizeof guid);
        /* §rm-any (2026-12-26 user): made by another system — --dest DIR = this folder's · --other = the one whose folder Windows
         * cannot open.  What this Windows has recorded is left alone */
        const char *d = arg(argc, argv, "--dest");
        if (d || flag(argc, argv, "--other")) {
            char note[300], id[64];
            if (d && osi_marker_read(d, id, sizeof id, NULL, 0) != 0) { fprintf(stderr, "osa-install: %s is not an OS Adapter install folder\n", d); return 1; }
            const int r = d ? osi_place_remove(d, note, sizeof note) : osi_win_other_remove(note, sizeof note);
            if (note[0]) printf("[osa-install] %s\n", note);
            if (r != 0) return 1;
            osi_win_mok_cancel();
            printf("[osa-install] out of the boot menu; the install folder was left in place\n");
            return 0;
        }
        if (!strcmp(guid, "bundle")) {            /* ③: nothing of ours on the boot side — the ESP is not touched */
            osi_win_conf_write(NULL, NULL);
            if (dest[0]) printf("[osa-install] %s stays as it is (made elsewhere)\n", dest);
            return 0;
        }
        char note[300];
        const int rr = osi_place_remove(dest[0] ? dest : NULL, note, sizeof note);
        if (note[0]) printf("[osa-install] %s\n", note);
        if (rr != 0) return 1;
        osi_win_mok_cancel();                     /* an enrolment request never confirmed goes too (an enrolled MOK stays) */
        osi_win_conf_write(NULL, NULL);
        if (dest[0]) printf("[osa-install] the install folder %s (machines, disk images) was left in place\n", dest);
        return 0;
    }
#else
    if (!strcmp(cmd, "bundle")) {                 /* ③ — as on Windows */
        const char *d = arg(argc, argv, "--dest");
        if (!d) return usage();
        const int r = osi_linux_bundle(d, err, sizeof err);
        if (r < 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        printf(r ? "[osa-install] done: %s is this Linux's own install - nothing to change\n"
                 : "[osa-install] done: %s — the management programs only; the boot menu is not touched\n", d);
        return 0;
    }
    if (!strcmp(cmd, "own-dir")) {                /* os-adapter-manager: this Linux's install folder, where it is now */
        char d[OSI_PATH_CAP];
        if (osi_linux_own_dir(d, sizeof d, flag(argc, argv, "--mount"), err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        puts(d);
        return 0;
    }
    if (!strcmp(cmd, "grub-linux") || !strcmp(cmd, "grub-linux-remove")) {
        char m[400];
        if (!strcmp(cmd, "grub-linux")) {
            const char *dest = arg(argc, argv, "--dest"), *pl = arg(argc, argv, "--payload");
            int want = menu_arg(argc, argv);
            if (!dest) return usage();
            if (osi_marker_read(dest, NULL, 0, NULL, 0) != 0) { fprintf(stderr, "osa-install: %s is not an install folder\n", dest); return 1; }
            if (want < 0 && osi_linux_tools_only()) { printf("[osa-install] the management programs only: the boot menu is left as it is\n"); return 0; }
            if (want < 0 && osi_place_gone()) {                /* §rm-any: a package renewed does not bring it back */
                printf("[osa-install] OS Adapter was removed from the boot menu - run " OSI_NAME_SETUP " to add it again\n");
                return 0;
            }
            if (want < 0) {                                    /* a package renewed: what was chosen at the install */
                osi_linux_conf_get("OSA_GRUB_MENU", m, sizeof m);
                if (!strcmp(m, "no")) want = 0;
            }
            const int menu = menu_decide(want, err, sizeof err);
            if (menu < 0 || boot_side(dest, pl ? pl : "/usr/share/os-adapter/payload", menu, flag(argc, argv, "--no-update"),
                                      err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
            return 0;
        }
        place_remove();
        if (osi_linux_grub_remove(NULL, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
        printf("[osa-install] removed %s\n", OSI_LINUX_GRUBD);
        if (!flag(argc, argv, "--no-update") && osi_linux_menu_there()) {
            char which[192];
            if (osi_linux_grub_update(which, sizeof which, err, sizeof err) != 0) { fprintf(stderr, "osa-install: %s\n", err); return 1; }
            printf("[osa-install] ran %s\n", which);
        }
        return 0;
    }
    if (!strcmp(cmd, "uninstall")) {              /* §rm-any — the wizard's «Remove»: this Linux's own, or one another system made */
        const char *d = arg(argc, argv, "--dest");
        char own[OSI_PATH_CAP], u[64], m[500];
        if (!d) return usage();
        if (osi_marker_read(d, NULL, 0, NULL, 0) != 0) { fprintf(stderr, "osa-install: %s is not an install folder\n", d); return 1; }
        osi_linux_conf_get("OSA_INSTALL_DIR", own, sizeof own);
        if (!strcmp(own, d) && !osi_linux_tools_only()) {
            char *a[] = { argv[0], "grub-linux-remove", NULL };
            return main(2, a);
        }
        /* its folder says which ESP; without that osi_place_remove would take this Linux's own */
        if (osi_place_uuid(d, u, sizeof u) != 0) { fprintf(stderr, "osa-install: %s does not say where its boot files are - remove it from the system that installed it\n", d); return 1; }
        const int r = osi_place_remove(d, m, sizeof m);
        if (m[0]) printf("[osa-install] %s\n", m);
        if (r != 0) { fprintf(stderr, "osa-install: %s\n", m[0] ? m : "OS Adapter was not removed from the boot menu"); return 1; }
        return 0;
    }
    if (!strcmp(cmd, "grub-mark-remove")) {       /* the package's prerm (the name is of before 2026-12-18) */
        place_remove();
        return 0;
    }
    if (!strcmp(cmd, "grub-state")) {             /* may OS Adapter be in this Linux's GRUB menu: yes · no<TAB>why */
        char why[300];
        if (osi_linux_menu_can(why, sizeof why)) puts("yes"); else printf("no\t%s\n", why);
        return 0;
    }
#endif
#ifndef _WIN32
    if (!strcmp(cmd, "mok-timeout-restore")) {    /* the appliance, at start: MokTimeout back once enrolled */
        const char *dir = arg(argc, argv, "--dir");
        if (!dir) return usage();
        char m[300];
        int r = osi_linux_mok_timeout_restore(dir, m, sizeof m);
        if (m[0]) puts(m);
        return r < 0 ? 1 : 0;
    }
    if (!strcmp(cmd, "luks-tpm")) {               /* §luks-tpm: the warnings «install» would print (root) */
        static char w[8192];
        int n = osi_linux_luks_tpm_at_risk(osi_linux_sb_state() == OSI_SB_ENROLL, menu_arg(argc, argv) != 0, w, sizeof w);
        fputs(w, stdout);
        if (!n) puts("none");
        return 0;
    }
    if (!strcmp(cmd, "sb-state")) {               /* §mok: off · enrolled · enroll (the project certificate needs enrolling) */
        int st = osi_linux_sb_state();
        const char *kern = arg(argc, argv, "--kernel");          /* unsigned — Secure Boot is on and this kernel has no signature */
        if (st != OSI_SB_OFF && kern && osi_pe_signed(kern) == 0) { puts("unsigned"); return 0; }
        puts(st == OSI_SB_OFF ? "off" : st == OSI_SB_ENROLLED ? "enrolled" : "enroll");
        return 0;
    }
#else
    if (!strcmp(cmd, "sb-state")) {               /* §mok: off · enrolled · enroll — the wizard's password page ·
                                                   * untrusted<TAB>CA — the firmware does not trust our shim (--shim-ca F) */
        int st = osi_win_sb_state();
        const char *kern = arg(argc, argv, "--kernel");          /* unsigned — Secure Boot is on and this kernel has no signature */
        if (st != OSI_SB_OFF && kern && osi_pe_signed(kern) == 0) { puts("unsigned"); return 0; }
        const char *caf = arg(argc, argv, "--shim-ca");
        char ca[128];
        if (st != OSI_SB_OFF && caf && osi_win_shim_trusted(caf, ca, sizeof ca) == 0) { printf("untrusted\t%s\n", ca); return 0; }
        puts(st == OSI_SB_OFF ? "off" : st == OSI_SB_ENROLLED ? "enrolled" : "enroll");
        return 0;
    }
#endif
    if (!strcmp(cmd, "version")) {                /* this tool's · or a boot/ tree's (--boot DIR) */
        const char *b = arg(argc, argv, "--boot");
        char v[64];
        if (b) osi_boot_version(b, v, sizeof v); else snprintf(v, sizeof v, "%s", OSI_VERSION);
        printf("%s\n", v);
        return 0;
    }
    if (!strcmp(cmd, "version-cmp")) {            /* A B → prints -1 · 0 · 1 */
        if (argc < 4) return usage();
        int c = osi_version_cmp(argv[2], argv[3]);
        printf("%d\n", c < 0 ? -1 : c > 0);
        return 0;
    }
    /* §나눠 받기: piece-hash --dir D MEMBER…  → the piece's content hash (tools/pieces.conf names the members) */
    if (!strcmp(cmd, "piece-hash")) {
        const char *dir = arg(argc, argv, "--dir");
        if (!dir) return usage();
        const char *mem[64];
        int n = 0;
        for (int i = 2; i < argc && n < 64; i++) {
            if (!strcmp(argv[i], "--dir")) { i++; continue; }
            mem[n++] = argv[i];
        }
        if (!n) return usage();
        char hex[129], why[300];
        if (osi_piece_hash(dir, mem, n, hex, why, sizeof why) != 0) { fprintf(stderr, "osa-install: %s\n", why); return 1; }
        puts(hex);
        return 0;
    }
    /* self-update (DESIGN-SELF-UPDATE.md) — --dir = the install folder · --url = where the release is */
    if (!strcmp(cmd, "update-check") || !strcmp(cmd, "update-fetch") || !strcmp(cmd, "update-swap")) {
        const char *dir = arg(argc, argv, "--dir"), *url = arg(argc, argv, "--url");
        if (!dir) return usage();
        if (!url) url = getenv("OSA_UPDATE_URL");
        if (!url || !*url) url = OSI_UPDATE_URL;
        char v[64], why[300];
        int r;
        if (!strcmp(cmd, "update-check")) {
            r = osi_update_check(dir, url, v, sizeof v, why, sizeof why);
            if (r == 0) printf("%s\n", v[0] ? v : "none");
        } else if (!strcmp(cmd, "update-fetch")) {
            r = osi_update_fetch(dir, url, v, sizeof v, why, sizeof why);
            if (r == 0) printf("staged %s\n", v);
        } else {
            r = osi_update_swap(dir, v, sizeof v, why, sizeof why);
            if (r >= 0) printf("%s\n", r ? v : "nothing staged");
            r = r < 0 ? -1 : 0;
        }
        if (r != 0) { fprintf(stderr, "osa-install: %s\n", why); return 1; }
        return 0;
    }
#ifndef _WIN32
    if (!strcmp(cmd, "boot-place-remove")) {      /* an install made from a boot USB has no package to remove */
        const char *dir = arg(argc, argv, "--dir");
        char m[500];
        if (!dir) return usage();
        if (osi_marker_read(dir, NULL, 0, NULL, 0) != 0) { fprintf(stderr, "osa-install: %s is not an install folder\n", dir); return 1; }
        int r = osi_place_remove(dir, m, sizeof m);
        if (m[0]) printf("%s\n", m);
        return r ? 1 : 0;
    }
    if (!strcmp(cmd, "boot-place-sync")) {        /* §own-grub — the appliance: the ESP after the folder */
        const char *dir = arg(argc, argv, "--dir");
        if (!dir) return usage();
        char m[500];
        int r = osi_place_sync(dir, m, sizeof m);
        if (m[0]) printf("%s\n", m);
        return r == 0 ? 0 : 1;
    }
    if (!strcmp(cmd, "boot-names")) {             /* §boot-names — os-adapter-boot.service: the FIFO is fd 3 */
        const char *p = getenv("LISTEN_PID"), *n = getenv("LISTEN_FDS");
        if (p && n && atoi(n) >= 1 && atol(p) == (long)getpid()) {
            char b[4096];                         /* emptied BEFORE the names are read: a change after this starts us again */
            fcntl(3, F_SETFL, fcntl(3, F_GETFL) | O_NONBLOCK);
            for (int i = 0; i < 64 && read(3, b, sizeof b) > 0; i++) { }
            close(3);
        }
        char m[500];
        int r = osi_place_names(m, sizeof m);
        if (m[0]) printf("%s\n", m);
        return r == 0 ? 0 : 1;
    }
    if (!strcmp(cmd, "clock-net")) {              /* §host-clock — appliance-init, once the network is up */
        const char *dir = arg(argc, argv, "--dir"), *out = arg(argc, argv, "--out");
        if (!dir || !out) return usage();
        char m[300] = "";
        int r = osi_linux_clock_net(dir, out, m, sizeof m);
        printf("%s\n", m);
        return r == 0 ? 0 : 1;
    }
    if (!strcmp(cmd, "boot-owner")) {             /* §boot-owner: «self|other|unknown<TAB>ESP folder<TAB>why» */
        osi_owner_t o;
        osi_linux_boot_owner(&o);
        printf("%s\t%s\t%s\t%s\n", o.kind == OSI_OWNER_SELF ? "self" : o.kind == OSI_OWNER_OTHER ? "other" : "unknown",
               o.esp_dir, o.entry, o.why);
        return 0;
    }
#endif
    return usage();
}
