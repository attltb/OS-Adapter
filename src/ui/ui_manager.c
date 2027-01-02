#define _GNU_SOURCE          /* sched_setaffinity · environ */
/*
 * ui_manager.c — OS Adapter Manager (ui_manager.h).
 *
 * The machine list: Enter starts the selected machine by re-executing the VMM with
 * that machine folder as META_MOUNT (the same image swap a guest reboot uses —
 * host/reset.c), Power Off ends.  New Machine… is a wizard of pages — name · class
 * · memory · video · sound · C: (new image → size → FreeDOS | passthrough | none) ·
 * summary — and manager_create.c makes the folder.  → on a machine opens its menu:
 * Start · Settings… (that machine's Setup, then back here) · Rename… · Hide from /
 * Show in Boot Menu · Remove… (DESIGN-INSTALL-LAYOUT.md stage 4).
 *
 * Everything runs on the present worker (ui_tick): key handling marks the screen
 * dirty, the tick redraws the whole surface once and leaves it alone until the
 * next change.
 */

#include <time.h>
#include "host/selfupdate.h"   /* §self-update (DESIGN-SELF-UPDATE.md §5) */
#include "boot.h"   /* host_free_ram_mb */
#include "ui/ui_manager.h"
#include "ui/ui_vmenu.h"
#include "ui/ui_term.h"         /* §mgr-term */
#include "ui/ui_draw.h"     /* ui_fill_rect — §mgr-start launch screen */
#include "ui/pass_warn.h"       /* §pass-warn */
#include "ui/version.h"
#include "render/render_ctx.h"
#include "config/ini.h"
#include "fs/meta.h"
#include "tools/serial.h"
#include "tools/host_disk.h"
#include "ui/manager_create.h"
#include "ui/mgr_install.h"     /* §bm-install — «Install on This Computer» */
#include "ui/mgr_files.h"       /* §machine-pkg — the file list */
#include "ui/media_place.h"
#include "guest/disk/disk_pool.h"
#include "ui/ui.h"
#include "host/cpu_pin.h"
#include "host/shortcut.h"        /* §shortcut */
#include "host/runreg.h"          /* §multi — the machines that run now */
#include "guest/disk/disk.h"     /* disk_image_busy_elsewhere — §pool-lock */
#include "config/devcfg.h"
#include "config/machine_order.h"   /* §mach-order */
#include "guest/machine.h"     /* machine_def — does the board carry its own sound chip (CT5880) */
#include "config/host_cfg.h"   /* §host-cfg — Settings ▶ This Computer Only */
#include "config/pref_cfg.h"   /* §4.2 — Settings: the user's own (hotkeys · video capture · display) */
#include "driver/hotkey.h"
#include "tools/debug/config.h"   /* DEBUG_MODE — debug-only hotkey rows */
#include "host/display_pref.h"
#include "host/audio.h"
#include "driver/kbd_dev.h"
#include "driver/input_router.h"
#include "vmm.h"
#include "fs/volume.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

void host_reset_cold(void);
void host_power_off(void);

#define MGR_MAX_MACHINES 32

typedef struct {
    char   name[64];        /* folder name = the machine's name (GRUB entry too) */
    UINT32 ram_mb;          /* [system] ram_mb, 0 = not set */
    char   board[24];       /* [system] machine ("" = not set — the product PII board) */
    BOOLEAN hidden;         /* not a GRUB entry (MACHINE.INI) */
    BOOLEAN running;        /* §multi — in a window of its own now (run_poll) */
} mgr_machine_t;

typedef enum { ROW_MACHINE, ROW_NEW, ROW_INSTALL, ROW_SETTINGS, ROW_POWER } row_kind_t;
typedef struct { row_kind_t kind; int machine; } mgr_row_t;

/* New Machine wizard pages.  PG_LIST is the machine list itself. */
typedef enum {
    PG_LIST, PG_NAME, PG_SETUPTYPE, PG_OS, PG_MEDIA, PG_MEDIA_FILE,   /* §os-preset */
    PG_CLASS, PG_PARAVIRT, PG_RAM, PG_VIDEO, PG_SOUND, PG_YEAR, PG_DISK, PG_SIZE, PG_SIZETYPE, PG_DISKNAME, PG_PASS,
    PG_FREEDOS, PG_SUMMARY,
    PG_MACHINE, PG_RENAME, PG_REMOVE, PG_CLONE, PG_TURNOFF, PG_OFFWAIT, PG_OFFASK, PG_CORES, PG_NOSTART,   /* the per-machine menu */
    /* Settings (DESIGN-SETUP-LAYOUT §4.2): the user's own groups, then this computer's (§4.1) */
    PG_SETTINGS, PG_HK_CATS, PG_HK_LIST, PG_HK_KEY, PG_VCAP, PG_DISPLAY, PG_CLOCK, PG_PREF_PICK,
    PG_HOST, PG_HOST_PICK,
    PG_UPDATE,                                    /* §self-update: a newer release — update? */
    PG_INS_VOL, PG_INS_THERE, PG_INS_MACH, PG_INS_MEDIA, PG_INS_SUM, PG_INS_RUN, PG_INS_END,   /* §bm-install: onto this computer, from the boot USB */
    PG_X_FILE, PG_X_MACH, PG_X_MEDIA, PG_X_NAME, PG_X_RUN,          /* §machine-pkg: machines as one file, out (Ctrl+E) and in (Ctrl+I) */
} page_t;

static BOOLEAN is_field_page(page_t p);
static char   *field_buf(void);
static void    go(page_t p);
static void    go_back(void);
static void    build_page(page_t p);
static const char *settings_note(page_t p);
static const char *wrap_note(const char *t, int w, int lines);
enum { HS_MON1 = 1, HS_MON2, HS_AOUT, HS_VOL, HS_AIN, HS_LOGSPARE, HS_GPU, HS_CLOCK, HS_WIN };   /* This Computer Only rows */
static void update_status_line(void);
static const char *ins_note(page_t p);
static void launch_failed(void);
static BOOLEAN is_ins_page(page_t p) { return p >= PG_INS_VOL && p <= PG_INS_END; }
static BOOLEAN is_x_page(page_t p) { return p >= PG_X_FILE && p <= PG_X_RUN; }
static const char *x_note(page_t p);
static INT32 build_x_page(page_t p);

#define OPT_MAX 400      /* (a folder's files; every other page has a few) */
typedef struct {
    char    label[96];
    char    info[48];       /* right column, dim */
    BOOLEAN off;            /* shown, not selectable */
    BOOLEAN more;           /* «>» — opens a page of its own */
    BOOLEAN gap, rule;      /* an empty row above it (rule: with a line — another kind of row) */
    BOOLEAN heading;        /* a subtitle (shown with off: not selectable) */
    UINT8   icon;           /* UI_VMENU_ICON_* */
    INT32   val;
} opt_t;
static void x_commit(const opt_t *o);

static struct {
    char          install[512];
    mgr_machine_t m[MGR_MAX_MACHINES];
    int           n;
    mgr_row_t     rows[MGR_MAX_MACHINES + 4];
    int           nrows, sel;
    UINT32        w, h;             /* surface size */
    ui_vmenu_theme_t  th;           /* the look (ui_vmenu) */
    ui_vmenu_layout_t lay;          /* where the last draw put each row — mouse hit-tests */
    BOOLEAN       ptr_on;           /* the mouse has moved: the pointer is drawn (§mgr-mouse) */
    INT32         ptr_x, ptr_y;     /* the cursor at the last poll */
    BOOLEAN       dirty;
    char          status[400];      /* one line under the box (a refusal, "not yet", …) — wraps */
    BOOLEAN       status_info;      /* status is news, not a refusal (drawn white, not red) */
    BOOLEAN       cores_ok;         /* §multi — «Start Anyway»: the user knows no core is free */
    BOOLEAN       off_knows;        /* PG_TURNOFF — its OS turns itself off at the power button (ui_switcher.c moff_rows) */
    UINT64        off_ms;           /* PG_OFFWAIT — when its power button was pressed */
    UINT32        off_sec;
    BOOLEAN       launch_only;      /* §mgr-start — started with --start <machine>: never the Manager's pages; the machine's power-off ends the program */
    char          why[400];         /* PG_NOSTART — why it was not started */
    enum { ACT_NONE, ACT_START, ACT_POWER, ACT_CREATE, ACT_SETTINGS } act;
    char          cur[64];                  /* the machine the per-machine menu is about (= mgr_machine_t.name) */
    /* wizard */
    page_t        pg;
    page_t        back[16];         /* pages to Esc back to */
    int           nback;
    opt_t         opt[OPT_MAX];
    int           nopt, osel;
    mgr_new_t     nw;
    BOOLEAN       order_dirty;      /* §mach-order — moved, not written yet (order_flush) */
    UINT64        order_ms;         /* … when it was last moved */
    BOOLEAN       storage_scanned;  /* host disks enumerated (passthrough list) */
    UINT32        size_armed;       /* §pass-warn — the image size (MB) a first Enter warned about (0 none) */
    INT32         pass_armed;       /* §pass-warn — the risky disk a first Enter warned about (-1 none) */
    mgr_pool_disk_t rm[6];          /* PG_REMOVE — the pool disks the machine names (§pool-refs) */
    UINTN         nrm, nrm_own;     /* … and how many of them no other machine names */
    char          select_after[64];         /* select this machine after a rescan */
    host_cfg_t    hc;               /* This Computer Only — the values being edited (§host-cfg) */
    int           hrow;             /* … the setting PG_HOST_PICK chooses for (HS_*) */
    pref_cfg_t    pc;               /* Settings — the user's own values being edited (§4.2) */
    int           hkcat, hkact;     /* PG_HK_LIST's category · PG_HK_KEY's action */
    int           prow;             /* PG_PREF_PICK's setting: vcap_rows index, or PR_DIM */
    int           srow;             /* the Settings row last opened (selected again on the way back) */
    UINT8         mods;             /* Ctrl / Alt / Shift held now (every key event updates it) */
} mg;

enum { PR_DIM = 100, PR_TZ, PR_NET };

/* ---- machines ----------------------------------------------------------- */

static EFI_STATUS ram_cb(const char *sec, const char *key, const char *val, void *ctx)
{
    mgr_machine_t *m = (mgr_machine_t *)ctx;
    if (ini_streq_ci(sec, "system") && ini_streq_ci(key, "ram_mb"))
        m->ram_mb = (UINT32)strtoul(val, NULL, 10);
    if (ini_streq_ci(sec, "system") && ini_streq_ci(key, "machine"))
        snprintf(m->board, sizeof m->board, "%s", val);
    return EFI_SUCCESS;
}

/* The class a machine's board belongs to (devspec CLASSES). */
static const char *machine_class_label(const mgr_machine_t *m)
{
    const devspec_machine_t *b = m->board[0] ? devcfg_machine_by_name(m->board) : NULL;
    return devspec_mclasses[devcfg_class_of_machine(b ? b : &devspec_machines[0])].label;
}

static void read_machine_ini(const char *dir, mgr_machine_t *m)
{
    char path[800], buf[16384];
    snprintf(path, sizeof path, "%s/SETUP.INI", dir);
    FILE *f = fopen(path, "rb");
    m->ram_mb = 0; m->board[0] = 0;
    if (!f) return;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    (void)ini_parse(buf, n, ram_cb, m);
}

static char g_order[MGR_ORDER_CAP];                         /* §mach-order — for machine_cmp */
static int machine_cmp(const void *a, const void *b)
{
    return machine_order_cmp(g_order, ((const mgr_machine_t *)a)->name, ((const mgr_machine_t *)b)->name);
}

/* §remote — the Manager on the host OS (the remote Manager · DESIGN-INSTALL-LAYOUT.md §번들):
 * OSA_REMOTE=1.  Power Off is Quit (this window, not the computer).  Start = the box runner (§box):
 * the machine runs in a window on this OS, with its own settings — after a check of its disks. */
#include "host/seat.h"
#include "ui/ui_switcher.h"
/* §multi — machines run beside the Manager: in windows on a desktop, or taking turns on the screen (bare metal · host/seat.h) */
static BOOLEAN multi(void) { const char *r = getenv("OSA_REMOTE"); return (r && atoi(r) > 0) || seat_on(); }
static BOOLEAN remote(void) { const char *r = getenv("OSA_REMOTE"); return r && atoi(r) > 0; }

/* §box — run a helper and read what it says.  Exit status, or -1. */
static int run_capture(char *const argv[], char *out, size_t cap)
{
    int fd[2];
    if (pipe(fd)) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return -1; }
    if (pid == 0) {
        dup2(fd[1], 1); close(fd[0]); close(fd[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(fd[1]);
    size_t o = 0;
    ssize_t r;
    while (o + 1 < cap && (r = read(fd[0], out + o, cap - o - 1)) > 0) o += (size_t)r;
    out[o] = 0;
    close(fd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* osa-install: next to this program (the dev-box's build/), else the package's. */
const char *osa_install_path(void)
{
    static char p[600];
    char self[512];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n > 0) {
        self[n] = 0;
        char *sl = strrchr(self, '/');
        if (sl) { *sl = 0; snprintf(p, sizeof p, "%s/osa-install", self); if (access(p, X_OK) == 0) return p; }
    }
    if (access("/usr/bin/osa-install", X_OK) == 0) return "/usr/bin/osa-install";
    if (access("/usr/local/bin/osa-install", X_OK) == 0) return "/usr/local/bin/osa-install";
    return NULL;
}

/* §box — the runner's runtime folder ($XDG_RUNTIME_DIR/os-adapter): the passthrough handoff socket · the
 * «a machine here uses this disk» marks (osi_disks.c in_box reads them: OS Adapter Disks refuses those). */
static void box_rt(char *out, size_t cap)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && *rt) snprintf(out, cap, "%s/os-adapter", rt);
    else           snprintf(out, cap, "/run/user/%u/os-adapter", (unsigned)getuid());
}
static void box_mark_path(const char *dev, char *out, size_t cap)
{
    char rt[300], name[128];
    box_rt(rt, sizeof rt);
    size_t o = 0;
    for (const char *c = dev; *c && o + 1 < sizeof name; c++) name[o++] = *c == '/' ? '%' : *c;
    name[o] = 0;
    snprintf(out, cap, "%s/box/%s", rt, name);
}
/* Back in the Manager: the machine this process ran is off — its marks go, and the passthrough disks it had
 * (the descriptors came along through the re-exec) are let go. */
static void box_marks_clear(void)
{
    const char *hd = getenv("KVM_HOST_DISKS");
#ifdef _WIN32
    /* §win-box: the disk and volume handles (inherited through the execv) — closing the volumes' gives them back */
    for (const char *f = hd; f && (f = strchr(f, ':')); f++)
        if ((f[1] == 'h' || f[1] == 'v') && f[2] == '=') osa_win_close_handle(strtoull(f + 3, NULL, 16));
    unsetenv("KVM_HOST_DISKS");
    return;
#endif
    for (const char *f = hd ? strstr(hd, ":fd=") : NULL; f; f = strstr(f + 4, ":fd=")) {
        int fd = atoi(f + 4);
        if (fd > 2) close(fd);
    }
    unsetenv("KVM_HOST_DISKS");
    char rt[300], d[400];
    box_rt(rt, sizeof rt);
    snprintf(d, sizeof d, "%s/box", rt);
    DIR *dir = opendir(d);
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        if (e->d_name[0] == '.') continue;
        char p[700];
        snprintf(p, sizeof p, "%s/%s", d, e->d_name);
        FILE *f = fopen(p, "r");
        long pid = 0;
        if (f) { if (fscanf(f, "%ld", &pid) != 1) pid = 0; fclose(f); }
        if (pid == (long)getpid() || (pid > 0 && kill((pid_t)pid, 0) != 0)) unlink(p);
    }
    if (dir) closedir(dir);
}

/* §multi — the machine that was just started has them: its marks say its process, not ours */
static void box_marks_give(long to)
{
#ifndef _WIN32
    char rt[300], d[400];
    box_rt(rt, sizeof rt);
    snprintf(d, sizeof d, "%s/box", rt);
    DIR *dir = opendir(d);
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        char p[700];
        long pid = 0;
        if (e->d_name[0] == '.') continue;
        snprintf(p, sizeof p, "%s/%s", d, e->d_name);
        FILE *f = fopen(p, "r");
        if (f) { if (fscanf(f, "%ld", &pid) != 1) pid = 0; fclose(f); }
        if (pid == (long)getpid() && (f = fopen(p, "w"))) { fprintf(f, "%ld\n", to); fclose(f); }
    }
    if (dir) closedir(dir);
#else
    (void)to;
#endif
}

/* §box — one passthrough disk: «pkexec osa-install open-disk» opens it as root (the administrator password —
 * polkit keeps it a few minutes) and sends the descriptor back over a socket of ours.  fd, or -1 (why). */
static int box_get_disk(const char *tool, const char *dev, char *why, size_t cap)
{
    char rt[300], sp[400];
    box_rt(rt, sizeof rt);
    mkdir(rt, 0700);
    snprintf(sp, sizeof sp, "%s/open-%d.sock", rt, (int)getpid());
    unlink(sp);
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sp);
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 1) != 0) {
        snprintf(why, cap, "cannot make the socket for %s", dev);
        if (ls >= 0) close(ls);
        return -1;
    }
    /* the elevation: pkexec — OSA_BOX_ELEVATE replaces it (tests: «sudo -n») */
    char elev[128];
    snprintf(elev, sizeof elev, "%s", getenv("OSA_BOX_ELEVATE") ? getenv("OSA_BOX_ELEVATE") : "pkexec");
    char *argv[16]; int n = 0;
    for (char *t = strtok(elev, " "); t && n < 8; t = strtok(NULL, " ")) argv[n++] = t;
    argv[n++] = (char *)tool; argv[n++] = "open-disk"; argv[n++] = "--dev"; argv[n++] = (char *)dev;
    argv[n++] = "--socket"; argv[n++] = sp; argv[n] = NULL;
    pid_t pid = fork();
    if (pid == 0) { execvp(argv[0], argv); _exit(127); }
    int fd = -1;
    why[0] = 0;
    for (int waited = 0; pid > 0 && fd < 0 && !why[0]; ) {
        struct pollfd pf = { ls, POLLIN, 0 };
        if (poll(&pf, 1, 250) == 1) {
            int c = accept(ls, NULL, NULL);
            if (c >= 0) fcntl(c, F_SETFD, FD_CLOEXEC);
            char msg[600] = "";
            union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } cb;
            struct iovec io = { msg, sizeof msg - 1 };
            struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cb.b, .msg_controllen = sizeof cb.b };
            if (c >= 0 && recvmsg(c, &m, 0) > 0) {
                struct cmsghdr *h = CMSG_FIRSTHDR(&m);
                if (h && h->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(h), sizeof fd);
                else snprintf(why, cap, "%s", msg);
            } else snprintf(why, cap, "no answer for %s", dev);
            if (c >= 0) close(c);
            break;
        }
        int st;
        if (waitpid(pid, &st, WNOHANG) == pid) {           /* gone without a word: cancelled, or no polkit */
            pid = 0;
            snprintf(why, cap, WIFEXITED(st) && (WEXITSTATUS(st) == 126 || WEXITSTATUS(st) == 127)
                     ? "the administrator password was not given" : "%s could not be opened", dev);
        }
        if ((waited += 250) > 300000) snprintf(why, cap, "no answer for %s", dev);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
    close(ls);
    unlink(sp);
    if (fd >= 0) fcntl(fd, F_SETFD, 0);                     /* it goes along into the machine (re-exec) */
    return fd;
}

/* §box — may this machine start here?  KVM · its disks (osa-install box-check: a disk the host has mounted is
 * refused, one OUR mount bundle mounted is unmounted first).  FALSE = mg.status says why. */
/* §box-lib (12-08 사용자) — 시험 하니스 (tools/wbox.sh <ini>) 가 그 ini 의 라이브러리 디스크를 붙이게: OSA_BOX_LIB_DISKS =
 *   «<머신>=<KVM_HOST_DISKS 꼴 목록>;<머신>=…» 이면 그 머신을 Start 할 때만 목록 끝에 붙인다 (doskit · winkit = 이미지 + :cow
 *   덧씌우기 · tools/win-lib-disks.sh) — 머신의 슬롯은 identity (MBR 서명 · 볼륨 일련) 로 그 디스크를 찾는다.  Picker 전용
 *   (media) 은 디스크가 아니라 OSA_FOLDER_VOLUMES (원본 폴더 · §folder-vol) 로 따로 온다.  제품 경로 (바로가기) 엔 이 변수가 없다. */
static void box_lib_disks(const mgr_machine_t *m, char *list, size_t cap)
{
    const char *e = getenv("OSA_BOX_LIB_DISKS");
    size_t nl = strlen(m->name);
    for (const char *p = e; p && *p; p = strchr(p, ';') ? strchr(p, ';') + 1 : NULL) {
        if (strncmp(p, m->name, nl) || p[nl] != '=') continue;
        const char *v = p + nl + 1, *end = strchr(v, ';');
        size_t vl = end ? (size_t)(end - v) : strlen(v);
        if (!vl || (vl == 4 && !strncmp(v, "none", 4))) return;
        size_t o = strlen(list);
        snprintf(list + o, cap - o, "%s%.*s", o ? "," : "", (int)vl, v);
        return;
    }
}
/* §multi — a passthrough disk is one machine's at a time */
static BOOLEAN disk_taken(const char *disk)
{
    char who[80];
    if (!runreg_disk_user(disk, who, sizeof who)) return FALSE;
    const char *n = strstr(disk, "PhysicalDrive");           /* Windows: as its Disk Management says it */
    snprintf(mg.status, sizeof mg.status, "Not started: %s%.60s is in use by \"%.60s\".  Turn that machine off first.", n ? "Disk " : "", n ? n + 13 : disk, who);
    return TRUE;
}
static BOOLEAN box_prepare(const mgr_machine_t *m)
{
    mg.status_info = FALSE;
#ifdef _WIN32
    /* §win-box (DESIGN-WINDOWS-PORT 3 단계): the JIT runs without a hypervisor; image disks open as files; an image
     * OS Adapter Disks has attached is detached first (osa-install box-check); each passthrough disk is opened through
     * UAC (host/win/box_win.c) — its volumes locked and dismounted while the machine has it. */
    {
        const char *wt = osa_win_tool("osa-install.exe");
        if (!wt) { snprintf(mg.status, sizeof mg.status, "osa-install.exe is missing - reinstall OS Adapter."); return FALSE; }
        char wargs[1400];
        snprintf(wargs, sizeof wargs, "box-check --dest \"%s\" --machine \"%s\"", mg.install, m->name);
        static char wout[4096];
        int wrc = osa_win_run_capture(wt, wargs, wout, sizeof wout);
        serial_printf("[box] box-check '%a' rc %d: %a\n", m->name, (INT64)wrc, wout);
        char wphys[8][48];
        int wn = 0;
        for (char *l = wout; l && *l; ) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            if (!strncmp(l, "refuse\t", 7)) { snprintf(mg.status, sizeof mg.status, "%s", l + 7); return FALSE; }
            if (!strncmp(l, "phys\t", 5) && wn < 8) { snprintf(wphys[wn++], 48, "%s", l + 5); wphys[wn - 1][strcspn(wphys[wn - 1], " \t")] = 0; }
            l = e ? e + 1 : NULL;
        }
        if (wrc != 0) { snprintf(mg.status, sizeof mg.status, "The disk check failed (osa-install box-check: %d).", wrc); return FALSE; }
        for (int i = 0; i < wn; i++) if (disk_taken(wphys[i])) return FALSE;
        char wlist[4096] = "";
        for (int i = 0; i < wn; i++) {
            char ans[600];
            if (osa_win_open_disk(wt, wphys[i], ans, sizeof ans) != 0) {
                setenv("KVM_HOST_DISKS", wlist[0] ? wlist : "none", 1);
                box_marks_clear();                           /* the ones already opened go back */
                snprintf(mg.status, sizeof mg.status, "Not started: %s", ans);
                return FALSE;
            }
            size_t o = strlen(wlist);                        /* «\\.\PhysicalDrive3:h=1a4:v=1b0» */
            snprintf(wlist + o, sizeof wlist - o, "%s%s", o ? "," : "", wphys[i]);
            for (char *t = strtok(ans, " "); t; t = strtok(NULL, " ")) {
                o = strlen(wlist);
                snprintf(wlist + o, sizeof wlist - o, ":%s", t);
            }
        }
        box_lib_disks(m, wlist, sizeof wlist);
        setenv("KVM_HOST_DISKS", wlist[0] ? wlist : "none", 1);
        setenv("KVM_HOST_OPTICAL", "auto", 0);               /* §cd-live */
        serial_printf("[box] start '%a' · KVM_HOST_DISKS=%a\n", m->name, wlist[0] ? wlist : "none");
        return TRUE;
    }
#endif
    if (access("/dev/kvm", R_OK | W_OK) != 0) {
        snprintf(mg.status, sizeof mg.status, access("/dev/kvm", F_OK) == 0
                 ? "Machines cannot run here: no access to /dev/kvm (add yourself to the kvm group)."
                 : "Machines cannot run here: this computer has no KVM (virtualization off in the firmware?).");
        return FALSE;
    }
    const char *tool = osa_install_path();
    if (!tool) { snprintf(mg.status, sizeof mg.status, "osa-install is missing - reinstall OS Adapter."); return FALSE; }
    char *argv[] = { (char *)tool, "box-check", "--dest", mg.install, "--machine", (char *)m->name, NULL };
    static char out[4096];
    int rc = run_capture(argv, out, sizeof out);
    serial_printf("[box] box-check '%a' rc %d: %a\n", m->name, (INT64)rc, out);
    char phys[8][48];
    int nphys = 0;
    for (char *l = out; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "refuse\t", 7)) { snprintf(mg.status, sizeof mg.status, "%s", l + 7); return FALSE; }
        if (!strncmp(l, "phys\t", 5) && nphys < 8) snprintf(phys[nphys++], 48, "%s", l + 5);
        l = e ? e + 1 : NULL;
    }
    if (rc != 0) { snprintf(mg.status, sizeof mg.status, "The disk check failed (osa-install box-check: %d).", rc); return FALSE; }
    /* §box: no disk of this computer but the machine's own — its passthrough disks, opened for it as root */
    char list[4096] = "";
    int fds[8];
    for (int i = 0; i < nphys; i++) if (disk_taken(phys[i])) return FALSE;
    for (int i = 0; i < nphys; i++) {
        char why[600];
        fds[i] = box_get_disk(tool, phys[i], why, sizeof why);
        if (fds[i] < 0) {
            for (int k = 0; k < i; k++) close(fds[k]);
            snprintf(mg.status, sizeof mg.status, "Not started: %s", why);
            return FALSE;
        }
        size_t o = strlen(list);
        snprintf(list + o, sizeof list - o, "%s%s:fd=%d", o ? "," : "", phys[i], fds[i]);
        char mp[700];
        box_mark_path(phys[i], mp, sizeof mp);
        char d[700];
        snprintf(d, sizeof d, "%s", mp);
        char *sl = strrchr(d, '/');
        if (sl) { *sl = 0; mkdir(d, 0700); }
        FILE *f = fopen(mp, "w");
        if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }   /* the re-exec keeps this pid */
    }
    box_lib_disks(m, list, sizeof list);
    setenv("KVM_HOST_DISKS", list[0] ? list : "none", 1);
    setenv("KVM_HOST_OPTICAL", "auto", 0);       /* §cd-live */
    serial_printf("[box] start '%a' · KVM_HOST_DISKS=%a\n", m->name, list[0] ? list : "none");
    return TRUE;
}

/* ---- §multi (2026-12-31 user · docs/host/DESIGN-MULTI-MACHINE.md) — machines run beside the Manager ------------------
 * On a desktop OS Start opens the machine in a window of its own and the Manager stays; more than one may run.  Which ones
 * run is the table in host/runreg.c.  Two machines never share a disk that is written: refused before the start, with who
 * has it.  (--start <machine> is as before: this process becomes the machine.) */
static void machine_dir(const char *name, char *out, size_t cap) { snprintf(out, cap, "%s/machines/%s", mg.install, name); }
static BOOLEAN machine_runs(const char *name)
{
    char d[700];
    if (!multi()) return FALSE;
    machine_dir(name, d, sizeof d);
    return runreg_state(d, NULL) == RUN_ON;
}
/* what changed since the last look: the list's heartbeats (§vm-beat), and a word about one that is gone */
static void run_poll(void)
{
    BOOLEAN page = FALSE;
    if (!multi()) return;
    for (int i = 0; i < mg.n; i++) {
        char d[700];
        machine_dir(mg.m[i].name, d, sizeof d);
        run_state_t st = runreg_state(d, NULL);
        BOOLEAN on = st == RUN_ON;
        if (on == mg.m[i].running) continue;
        mg.m[i].running = on;
        mg.dirty = TRUE;
        if (!strcmp(mg.m[i].name, mg.cur)) page = TRUE;
        if (!on && !strcmp(mg.m[i].name, mg.cur) && (mg.pg == PG_TURNOFF || mg.pg == PG_OFFWAIT || mg.pg == PG_OFFASK)) go_back();
        serial_printf("[manager] '%a' %a\n", mg.m[i].name, on ? "runs" : st == RUN_DIED ? "is gone (a crash?)" : "is off");
        if (on || (mg.pg != PG_LIST && mg.pg != PG_MACHINE)) continue;
        mg.status_info = st != RUN_DIED;
        if (st == RUN_DIED)
            snprintf(mg.status, sizeof mg.status, "\"%.60s\" stopped because of an error in OS Adapter.  HOSTLOG.TXT in its folder has the details.", mg.m[i].name);
        else snprintf(mg.status, sizeof mg.status, "\"%.60s\" is off.", mg.m[i].name);
    }
    if (page && mg.pg == PG_MACHINE) build_page(PG_MACHINE);
}
/* started (by a shortcut, from the switcher) since its page was opened: its folder must stay as it is */
static BOOLEAN now_runs(void)
{
    if (!machine_runs(mg.cur)) return FALSE;
    mg.status_info = FALSE;
    snprintf(mg.status, sizeof mg.status, "\"%.60s\" runs now.  Turn it off first.", mg.cur);
    return TRUE;
}
static void run_show(const char *name)                      /* its window to the front */
{
    char d[700];
    uint32_t pid = 0;
    machine_dir(name, d, sizeof d);
    if (runreg_state(d, &pid) != RUN_ON) return;
    if (seat_on()) { seat_go(pid); return; }
#ifdef _WIN32
    osa_win_let_front(pid);
#endif
    runreg_request(d, RUN_REQ_SHOW);
}

/* a pool disk of this machine that a running machine writes to (one of its own runs, or shares it) */
static BOOLEAN disk_in_use(const char *name, char *disk, size_t dcap, char *who, size_t wcap)
{
    BOOLEAN busy = FALSE;
    who[0] = 0;
    mgr_pool_disk_t *d = calloc(16, sizeof *d);
    UINTN nd = d ? mgr_machine_pool_disks(mg.install, name, d, 16) : 0;
    for (UINTN i = 0; i < nd && !busy; i++) {
        char p[900];
        snprintf(p, sizeof p, "%s/disks/%s", mg.install, d[i].name);
        if (access(p, W_OK) != 0 || !disk_image_busy(p)) continue;   /* a read-only image is shared */
        disk_pool_holder(p, who, wcap);
        snprintf(disk, dcap, "%s", d[i].name);
        busy = TRUE;
    }
    free(d);
    return busy;
}
/* May it run beside the ones that do?  FALSE = mg.status says why.  Alone: nothing is asked. */
static BOOLEAN run_fits(const mgr_machine_t *m)
{
    char disk[256], who[64], dir[700];
    mg.status_info = FALSE;
    machine_dir(m->name, dir, sizeof dir);
    if (runreg_in_setup(dir)) {
        snprintf(mg.status, sizeof mg.status, "\"%.60s\" was not started: its settings are open in the Manager.", m->name);
        return FALSE;
    }
    for (int i = 0; runreg_any(1) && i < 30; i++) usleep(100000);   /* one resets: its disks are let go for a moment, not free */
    if (disk_in_use(m->name, disk, sizeof disk, who, sizeof who)) {
        snprintf(mg.status, sizeof mg.status, "\"%.60s\" was not started: its hard disk %.80s is in use by %s%.60s%s.  Turn that machine off first.",
                 m->name, disk, who[0] ? "\"" : "", who[0] ? who : "another machine", who[0] ? "\"" : "");
        return FALSE;
    }
    UINT64 mb = host_free_ram_mb();
    if (mb && runreg_any(0) && mb < (UINT64)m->ram_mb + 256) {
        snprintf(mg.status, sizeof mg.status, "\"%.60s\" was not started: it needs %u MB of memory and this computer has %u MB free.  Turn off a running machine first.",
                 m->name, (unsigned)m->ram_mb, (unsigned)mb);
        return FALSE;
    }
    return TRUE;
}

/* §multi (2026-12-31 user) — said only when no core is left for one more: the machines that run have one each, and the last
 * is this program's own work (drawing, sound).  Never a refusal. */
static BOOLEAN no_core_left(char *out, size_t cap)
{
    const int run = runreg_machines(), cores = host_cores();
    if (run < 1 || cores < 1 || run + 1 < cores) return FALSE;
    snprintf(out, cap, "%d processor core%s, %d machine%s already running:\nno core is free for one more.  All of them can become slower.",
             cores, cores == 1 ? "" : "s", run, run == 1 ? "" : "s");
    return TRUE;
}

static void scan_machines(void)
{
    char dir[600];
    mg.n = 0;
    snprintf(dir, sizeof dir, "%s/machines", mg.install);
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && mg.n < MGR_MAX_MACHINES) {
            /* A name that does not fit is skipped, not cut: a cut name would start
             * a folder that does not exist. */
            if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof mg.m[0].name) continue;
            char p[sizeof dir + sizeof mg.m[0].name + 1];
            struct stat st;
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            if (stat(p, &st) || !S_ISDIR(st.st_mode)) continue;
            mgr_machine_t *m = &mg.m[mg.n++];
            memcpy(m->name, e->d_name, strlen(e->d_name) + 1);
            read_machine_ini(p, m);
            m->hidden = mgr_machine_hidden(mg.install, m->name);
            m->running = machine_runs(m->name);
        }
        closedir(d);
    }
    mgr_order_load(mg.install, g_order, sizeof g_order);
    qsort(mg.m, (size_t)mg.n, sizeof mg.m[0], machine_cmp);

    mg.nrows = 0;
    for (int i = 0; i < mg.n; i++) mg.rows[mg.nrows++] = (mgr_row_t){ ROW_MACHINE, i };
    mg.rows[mg.nrows++] = (mgr_row_t){ ROW_NEW, -1 };
    mg.rows[mg.nrows++] = (mgr_row_t){ ROW_SETTINGS, -1 };
    if (!remote() && mi_offered()) mg.rows[mg.nrows++] = (mgr_row_t){ ROW_INSTALL, -1 };
    mg.rows[mg.nrows++] = (mgr_row_t){ ROW_POWER, -1 };
    mg.sel = 0;
    /* ★§mgr-start (2026-11-27 user) — `osa-manager.exe --start <machine>` (os-adapter-manager on Linux): the Manager as a
     *   VM launcher.  Select it and Start it at once (ui_manager_tick — the same Start as Enter: the box check, a
     *   passthrough's admin prompt), and powering it off ends the program instead of coming back here (start_machine). */
    {   const char *st = getenv("OSA_MANAGER_START");
        if (st && *st) {
            BOOLEAN hit = FALSE;
            for (int i = 0; i < mg.nrows; i++)
                if (mg.rows[i].kind == ROW_MACHINE && !strcmp(mg.m[mg.rows[i].machine].name, st)) { mg.sel = i; hit = TRUE; }
            snprintf(mg.cur, sizeof mg.cur, "%.63s", st);
            mg.launch_only = TRUE;
            if (hit) { mg.act = ACT_START; serial_printf("[manager] --start '%s'\n", st); }
            else {
                snprintf(mg.status, sizeof mg.status, "There is no machine named \"%s\".", st);
                launch_failed();
            }
            unsetenv("OSA_MANAGER_START");
        }
    }
    /* Back from a machine it started (host/reset.c §manager-return): select that one. */
    const char *last = mg.select_after[0] ? mg.select_after : getenv("OSA_MANAGER_LAST");
    if (last) {
        for (int i = 0; i < mg.nrows; i++)
            if (mg.rows[i].kind == ROW_MACHINE && !strcmp(mg.m[mg.rows[i].machine].name, last)) mg.sel = i;
        unsetenv("OSA_MANAGER_LAST");
        mg.select_after[0] = 0;
    }
    serial_printf("[manager] %s: %d machine(s)\n", dir, mg.n);
}

/* ---- drawing — what each page says; how it looks is ui_vmenu's --------- */

/* Every page: its title, the key hint, the status line, the two footer lines. */
static void screen_base(ui_vmenu_screen_t *sc, const char *title, const char *hint)
{
    static char foot0[64], foot1[700];
    memset(sc, 0, sizeof *sc);
    sc->title = title;
    sc->hint = hint;
    sc->status = mg.status;
    sc->status_info = mg.status_info;
    snprintf(foot0, sizeof foot0, "* OS Adapter %s", OSA_VERSION);
    /* appliance-init says where the folder is as the user knows it (its path on the
     * volume + the volume) — mg.install is our own mount path (/host/…). */
    const char *where = getenv("OSA_INSTALL_LABEL");
    snprintf(foot1, sizeof foot1, "* Install folder: %s", where && *where ? where : mg.install);
    sc->foot[0] = foot0;
    sc->foot[1] = foot1;
}

static void draw_list(surface_t *s)
{
    static ui_vmenu_row_t rows[MGR_MAX_MACHINES + 4];
    /* §mgr-icons — what kind of row it is, at a glance: a machine, or one of the
     * Manager's own actions (under a dividing line) */
    static const UINT8 icon_of[] = { [ROW_MACHINE] = UI_VMENU_ICON_MACHINE, [ROW_NEW] = UI_VMENU_ICON_PLUS, [ROW_INSTALL] = UI_VMENU_ICON_INSTALL,
                                     [ROW_SETTINGS] = UI_VMENU_ICON_GEAR, [ROW_POWER] = UI_VMENU_ICON_POWER };
    static char info[MGR_MAX_MACHINES][64];
    ui_vmenu_screen_t sc;
    screen_base(&sc, "OS Adapter Manager",
                mg.rows[mg.sel].kind == ROW_MACHINE && mg.m[mg.rows[mg.sel].machine].running
                                                    ? "Enter = Show    → = Machine Menu    ↑↓ = Select    Shift+↑↓ = Move"
              : mg.rows[mg.sel].kind == ROW_MACHINE ? "Enter = Start    → = Machine Menu    ↑↓ = Select    Shift+↑↓ = Move"
                                                    : "Enter = Select    ↑↓ = Move");
    if (mg.n == 0) sc.note = "No machines yet.\nChoose New Machine to create the first one.";
    for (int i = 0; i < mg.nrows; i++) {
        const mgr_row_t *r = &mg.rows[i];
        rows[i] = (ui_vmenu_row_t){0};
        if (r->kind == ROW_MACHINE) {
            const mgr_machine_t *m = &mg.m[r->machine];
            if (m->ram_mb) snprintf(info[r->machine], sizeof info[0], "%s%s  %4u MB", m->hidden ? "hidden  " : "",
                                    machine_class_label(m), (unsigned)m->ram_mb);
            else           snprintf(info[r->machine], sizeof info[0], "%s%s", m->hidden ? "hidden  " : "", machine_class_label(m));
            rows[i].label = m->name;
            rows[i].info = info[r->machine];
            rows[i].more = TRUE;
            rows[i].icon = icon_of[ROW_MACHINE];
            rows[i].beat = m->running;                /* §vm-beat */
        } else {
            rows[i].label = r->kind == ROW_NEW ? "New Machine" : r->kind == ROW_INSTALL ? "Install on This Computer" : r->kind == ROW_SETTINGS ? "Settings"
                         : multi() && runreg_any(0) ? "Close Manager" : remote() ? "Quit" : "Power Off";
            rows[i].rule_before = r->kind == ROW_NEW && mg.n > 0;
            rows[i].icon = icon_of[r->kind];
            rows[i].soft = TRUE;                      /* the actions recede behind the machines */
        }
    }
    sc.rows = rows;
    sc.nrows = mg.nrows;
    sc.sel = mg.sel;
    sc.max_rows = 10;                                 /* §vm-sbar — the list scrolls past ten (12-08 사용자) */
    ui_vmenu_draw(&mg.th, s, &sc, &mg.lay);
}

/* ---- New Machine wizard ------------------------------------------------- */

#define VOL_RESERVE_MB MGR_VOL_RESERVE_MB
static UINT64 vol_free_mb(BOOLEAN *sparse) { return mgr_vol_free_mb(mg.install, sparse); }

static const char *size_note(void)
{
    static char note[96];
    BOOLEAN sparse;
    UINT64 mb = vol_free_mb(&sparse);
    char a[24];
    if (mb >= 1024) snprintf(a, sizeof a, "%.1f GB", (double)mb / 1024.0);
    else            snprintf(a, sizeof a, "%llu MB", (unsigned long long)mb);
    snprintf(note, sizeof note, sparse ? "%s free.  The image grows as the guest writes."
                                       : "%s free.  The whole image is written now.", a);
    return note;
}

/* The class New Machine is making, and its board. */
static const devspec_mclass_t  *nw_class(void) { return &devspec_mclasses[mg.nw.mclass < DEVSPEC_CLASS_COUNT ? mg.nw.mclass : DEVSPEC_CLASS_DEFAULT]; }
static const devspec_machine_t *nw_board(void) { INT8 b = nw_class()->board; return &devspec_machines[b >= 0 ? b : 0]; }
/* §nm-pv — the class can take the VM world's devices (they are PCI cards). */
static BOOLEAN nw_pv_offered(void) { return nw_class()->board >= 0 && nw_board()->bus == DEVBUS_PCI; }
/* §ct5880 — the board carries its own sound chip (the i845 board's CT5880 — on unless Setup turns it off). */
static BOOLEAN nw_onboard_audio(void)
{
    UINT8 id;
    const machine_def_t *md = machine_lookup(nw_board()->name, &id) ? machine_def(id) : NULL;
    return md && md->chipset == MACHINE_CHIPSET_I845_ICH2;
}

/* §os-preset (docs/host/DESIGN-OS-PRESETS.md · 2026-12-22 user) — «Recommended for an Operating System»: the OS picked
 * (devspec_ospresets index, -1 = Custom) and the drive the Installation Media page is choosing a file for. */
static INT8             nw_os = -1;
static BOOLEAN          nw_custom;
static mgr_media_kind_t nw_media_pick;
#define MEDIA_CD_EXT     ".iso;.cue;.ccd;.mds;.img"            /* as the Picker's CD filter */
#define MEDIA_FLOPPY_EXT ".img;.ima;.vfd;.flp"

static const char *media_note(void)
{
    static char n[400];
    const char *w = mf_where();
    const size_t l = strlen(w);
    if (l > 58) for (w += l - 55; (*w & 0xC0) == 0x80; ) w++;
    size_t o = (size_t)snprintf(n, sizeof n, "%s\n%s%s", nw_media_pick == MGR_MEDIA_FLOPPY ? "Choose a floppy image (.img .ima .vfd .flp)."
                                                                                       : "Choose a CD image (.iso .cue .ccd .mds .img).",
                                w != mf_where() ? "..." : "", w);
    if (mf_more()) snprintf(n + o, sizeof n - o, "\n(More is in this folder than can be shown.)");
    return n;
}

static const char *page_question(page_t p)
{
    switch (p) {
    case PG_NAME:    return "Name";
    case PG_SETUPTYPE: return "Setup Type";
    case PG_OS:      return "Operating System";
    case PG_MEDIA: case PG_MEDIA_FILE: return "Installation Media";
    case PG_CLASS:   return "Machine Class";
    case PG_PARAVIRT: return "Paravirtual Devices";
    case PG_RAM:     return "Memory";
    case PG_VIDEO:   return "Video Card";
    case PG_SOUND:   return "Sound Card";
    case PG_YEAR:    return "Clock";
    case PG_DISK:    return "Hard Disk (C:)";
    case PG_SIZE:    return "Disk Image Size";
    case PG_SIZETYPE: return "Disk Image Size";
    case PG_DISKNAME: return "Disk Image Name";
    case PG_PASS:    return "Physical Disk";
    case PG_FREEDOS: return "Operating System";
    case PG_SUMMARY: return "Summary";
    case PG_MACHINE: return mg.cur;
    case PG_RENAME:  return "Rename";
    case PG_REMOVE:  return "Remove";
    case PG_CLONE:   return "Clone";
    case PG_TURNOFF: return "Turn Off";
    case PG_OFFWAIT: return "Turning Off";
    case PG_OFFASK:  return "Turn Off";
    case PG_CORES: case PG_NOSTART: return "Start";
    case PG_HOST:    return "This Computer Only";
    case PG_SETTINGS: return "Settings";
    case PG_UPDATE:  return "OS Adapter Update";
    default:         return "";
    }
}

static const char *switcher_note(void)
{
    static char n[200];
    char k[HOTKEY_STR_MAX];
    hotkey_format_display(&pref_cfg_get()->hotkeys[HOTKEY_ACTION_SWITCHER], k, sizeof k);
    snprintf(n, sizeof n, "Boots the machine.  This Manager stays open, and other\nmachines may run too.\n%s goes from one to another.", k);
    return n;
}

/* §mgr-start — --start could not start it: says why, and the program ends (2027-01-02 user: not the Manager in its place) */
static void launch_failed(void)
{
    snprintf(mg.why, sizeof mg.why, "%s", mg.status);
    serial_printf("[manager] --start '%a' failed: %a\n", mg.cur, mg.why);
    mg.act = ACT_NONE;
    mg.pg = PG_LIST; mg.nback = 0;
    go(PG_NOSTART);
    mg.dirty = TRUE;
}

static BOOLEAN off_known(void)
{
    char d[700];
    uint32_t pid = 0;
    machine_dir(mg.cur, d, sizeof d);
    return runreg_state(d, &pid) == RUN_ON && runreg_button_known(pid) ? TRUE : FALSE;
}

#ifdef _WIN32
#define SHORTCUT_LABEL "Create Desktop Shortcut"
#else
#define SHORTCUT_LABEL "Add to Applications"
#endif
static const char *page_note(page_t p)
{
    switch (p) {
    case PG_NAME:    return "The machine's folder and its GRUB menu entry take this name.";
    case PG_OS:      return "A machine that OS was checked on.  Everything can be\n"
                            "changed later in the machine's Setup.";
    case PG_MEDIA:   return "An installation CD or boot floppy image of yours.  The\n"
                            "machine starts from it first.";
    case PG_MEDIA_FILE: return media_note();
    case PG_CLASS:   return "The kind of computer; its board, CPU and BIOS follow.";
    case PG_PARAVIRT: return "VirtIO, Glide pass-through: today's VM devices.\n"
                             "Faster, but the guest needs their drivers.";
    case PG_RAM: {
        static char n[120];
        snprintf(n, sizeof n, "Extended memory.\nThe suggested size is what a top %s had.", nw_class()->top);
        return n;
    }
    case PG_VIDEO:   return "More cards and every option are in the machine's Setup.";
    case PG_SOUND:   return "More cards and every option are in the machine's Setup.";
    case PG_DISK:    return "A disk image lives in the shared disk pool.";
    case PG_DISKNAME: return "Its file name in the disk pool.";
    case PG_SIZE:    return size_note();
    case PG_SIZETYPE: {                         /* §disk-sizes — a size the list does not have */
        static char n[160];
        snprintf(n, sizeof n, "%s\nType it with MB or GB: 340 MB, 80 GB, 1.5 GB.", size_note());
        return n;
    }
    case PG_PASS:    return "The whole disk goes to the guest; the host stops using it.";
    case PG_FREEDOS: return "FreeDOS 1.4, set up for this machine's sound card.";
    case PG_RENAME:  return "Its folder and its GRUB menu entry take the new name.";
    case PG_REMOVE:  return "Deletes its settings and snapshots.";
    case PG_CLONE:   return "A new machine: these settings, the same (shared) hard disks.";
    case PG_TURNOFF: {                              /* what the row under the bar does */
        const int v = mg.nopt ? mg.opt[mg.osel].val : 0;
        return v == 1 && !mg.off_knows ? "Its operating system cannot shut itself down: what is not saved in it is lost."
             : v == 2 ? "Presses its power button: its operating system shuts down by itself."
             : v == 1 ? "Like pulling the plug: what the machine has not saved is lost." : "The machine keeps running.";
    }
    case PG_OFFWAIT: {
        static char n[80];
        snprintf(n, sizeof n, "Its power button was pressed.  %u s", mg.off_sec);
        return n;
    }
    case PG_OFFASK:  return "It is still running: its operating system did not shut down.\nTurning it off now loses what is not saved there.";
    case PG_CORES: {
        static char n[200];
        return no_core_left(n, sizeof n) ? n : "";
    }
    case PG_NOSTART: return wrap_note(mg.why, 60, 2);
    case PG_MACHINE: {                              /* what the row under the bar does */
        int v = mg.nopt ? mg.opt[mg.osel].val : 0;
        BOOLEAN hid = mgr_machine_hidden(mg.install, mg.cur);
        switch (v) {
        case 1: return remote() ? "Runs the machine in a window on this computer.\n"
                                  "This Manager stays open; other machines may run too."
                                : seat_on() ? switcher_note()
                                : "Boots the machine.  Turning it off brings you back here.\n";
        case 7: return remote() ? "Brings the machine's window to the front.\n" : "Shows the machine, as you left it.\n";
        case 8: return "Shuts the machine down, or ends it at once.\n"
                       "The next page asks first.";
        case 2: return "Opens the machine's own Setup.\n"
                       "Leaving Setup brings you back here.";
        case 3: return "Gives the machine a new name - its folder and its GRUB\n"
                       "boot-menu entry follow.";
        case 6: return "A new machine with a copy of these settings.  It uses the\n"
                       "same hard disk images (shared), not copies of them.";
        case 4: return hid ? "Puts it back into the GRUB boot menu.\n"
                           : "Leaves it out of the GRUB boot menu; it can still be\n"
                             "started from here.";
#ifdef _WIN32
        case 9: return "Puts a shortcut on the Windows desktop.  It starts this\n"
                       "machine by itself, without the Manager.";
#else
        case 9: return "Adds this machine to this computer's applications list.\n"
                       "It starts from there by itself, without the Manager.";
#endif
        case 5: return "Deletes the machine's settings and snapshots.  The next\n"
                       "page asks what to do with its hard disks.";
        default: return "Back to the machine list.\n";   /* every note two lines: the box keeps its height */
        }
    }
    case PG_INS_VOL: case PG_INS_THERE: case PG_INS_MACH: case PG_INS_MEDIA: case PG_INS_SUM: case PG_INS_RUN: case PG_INS_END:
        return ins_note(p);
    case PG_X_FILE: case PG_X_MACH: case PG_X_MEDIA: case PG_X_NAME: case PG_X_RUN:
        return x_note(p);
    case PG_SETTINGS: case PG_HK_CATS: case PG_HK_LIST: case PG_HK_KEY:
    case PG_VCAP: case PG_DISPLAY: case PG_CLOCK: case PG_PREF_PICK:
        return settings_note(p);
    case PG_HOST: {
        static char n[200];
        const char *nm = host_cfg_name();
        /* §box-baremetal — the monitors are the bare-metal boot's (this computer can boot OS Adapter too): kept
         * editable, not used by a window on this desktop — said here, not after the value (2026-12-08 user) */
        const opt_t *o = mg.osel < mg.nopt ? &mg.opt[mg.osel] : NULL;
        if (remote() && o
            && (o->val == HS_MON1 || o->val == HS_MON2 || o->val == HS_LOGSPARE)) {
            snprintf(n, sizeof n, "Bare metal only: used when OS Adapter starts this\n"
                                  "computer itself, not by a window on this desktop.");
            return n;
        }
        snprintf(n, sizeof n, "%s%.42s%s"
                 "Monitors, sound devices and display policies of this\n"
                 "computer.  A machine's (auto) device means the one here.",
                 nm[0] ? "This computer: " : "", nm, nm[0] ? "\n" : "");
        return n;
    }
    case PG_UPDATE: {                               /* §self-update — never automatic: the user says yes */
        static char n[300];
        switch (su_state()) {
        case SU_RUNNING:
            snprintf(n, sizeof n, "Downloading OS Adapter %s: %u of %u MB.\nYou can leave this page; it goes on in the background.",
                     su_version(), su_progress_mb(), su_size_mb());
            break;
        case SU_READY:
            snprintf(n, sizeof n, "OS Adapter %s is ready.\nIt starts from the next start (Power Off, then start again).", su_version());
            break;
        case SU_FAILED:
            snprintf(n, sizeof n, "The download failed: %s", su_error());
            return wrap_note(n, 60, 2);
        default:
            snprintf(n, sizeof n, "OS Adapter %s is out (this is %s) - about %u MB.\n"
                     "It starts from the next start; nothing changes until then.",
                     su_version(), su_installed(), su_size_mb());
        }
        return n;
    }
    case PG_HOST_PICK: {
        /* what the setting does (Setup-help style), then the shared rule */
        static const char *const what[] = {
            [1] = "A machine's Guest Monitor-1 when left at (auto).\n"
                  "(auto) here = the first connected monitor.",
            [2] = "A machine's Guest Monitor-2 when left at (auto).\n"
                  "(auto) here = the first one Monitor-1 does not use.\n"
                  "(none) = no monitor.",
            [3] = "Where a machine's sound plays when left at (auto).\n"
                  "(auto) here = the desktop's sound, else the first card.",
            [4] = "How loud this computer plays.  Also the keyboard's\n"
                  "volume keys, and Ctrl+Alt+Up / Down in a machine.",
            [5] = "The microphone a machine's Mic In uses when left at\n"
                  "(auto).",
            [6] = "Monitors no guest monitor uses show the Host Log.\n"
                  "No = they are switched off.",
            [7] = "Scale and filter the picture on the graphics chip.\n"
                  "No = the CPU does it (slower).",
            [8] = "How this computer keeps the time while it is off.\n"
                  "(auto) = found out from the internet time.  Wrong by\n"
                  "whole hours without a network? Choose the other one.",
            [9] = "The size of OS Adapter's window on this desktop.\n"
                  "(auto) = a machine's window follows the guest's\n"
                  "screen size, at the largest whole scale that fits.\n"
                  "The Manager window changes from its next start.",
        };
        static char n[640];
        snprintf(n, sizeof n, "%s\n\n%s", mg.hrow >= 1 && mg.hrow <= 9 ? what[mg.hrow] : "",
                 mg.hrow == HS_VOL ? "Every machine on this computer uses it, at once."
                                   : "Every machine uses it from its next start.");
        return n;
    }
    default:         return "";
    }
}

static void add_opt(const char *label, const char *info, BOOLEAN off, INT32 val)
{
    if (mg.nopt >= OPT_MAX) return;
    opt_t *o = &mg.opt[mg.nopt++];
    memset(o, 0, sizeof *o);                         /* no flags left from the last page */
    snprintf(o->label, sizeof o->label, "%s", label);
    snprintf(o->info, sizeof o->info, "%s", info ? info : "");
    o->off = off; o->val = val;
}

static void size_text(UINT64 mb, char *out, UINTN cap)
{
    if (mb >= 1024 && mb % 1024 == 0) snprintf(out, cap, "%llu GB", (unsigned long long)(mb / 1024));
    else if (mb >= 1024)              snprintf(out, cap, "%.1f GB", (double)mb / 1024.0);
    else                              snprintf(out, cap, "%llu MB", (unsigned long long)mb);
}

static void host_disk_text(host_disk_t *hd, char *out, UINTN cap)
{
    const char *bp = host_disk_blockdev_path(hd);
    char model[48];
    snprintf(model, sizeof model, "%.40s", hd->model);
    for (int i = (int)strlen(model) - 1; i >= 0 && model[i] == ' '; i--) model[i] = 0;
    if (bp && strncmp(bp, "/dev/", 5)) {                   /* a file-backed disk: its file name */
        const char *b = strrchr(bp, '/');
        snprintf(model, sizeof model, "%.40s", b ? b + 1 : bp);
    }
    snprintf(out, cap, "%s", model[0] ? model : "(no model)");
}

/* ---- This Computer Only… (§host-cfg — DESIGN-SETUP-LAYOUT.md §4.1) ------------- */

static const char *const hs_names[] = { "", "Guest Monitor-1", "Guest Monitor-2", "Audio Output", "Volume", "Microphone",
                                        "Log on Spare Monitors", "GPU Rendering", "Computer Clock", "Window Size" };
static const char *const dim_label[] = { "Off", "Light", "Medium", "Strong" };
static const char *const chip_label[] = { "(auto)", "UTC", "Local time" };

/* Time Zone's choices: POSIX TZ strings (no zone files needed) */
static const struct { const char *label, *tz; } zones[] = {
    { "(not set)", "" }, { "Honolulu", "HST10" }, { "Anchorage", "AKST9AKDT,M3.2.0,M11.1.0" },
    { "Los Angeles", "PST8PDT,M3.2.0,M11.1.0" }, { "Denver", "MST7MDT,M3.2.0,M11.1.0" },
    { "Chicago", "CST6CDT,M3.2.0,M11.1.0" }, { "New York", "EST5EDT,M3.2.0,M11.1.0" }, { "Sao Paulo", "<-03>3" },
    { "UTC", "UTC0" }, { "London", "GMT0BST,M3.5.0/1,M10.5.0" }, { "Paris, Berlin, Rome", "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Athens, Helsinki", "EET-2EEST,M3.5.0/3,M10.5.0/4" }, { "Moscow", "MSK-3" }, { "Dubai", "<+04>-4" },
    { "Karachi", "PKT-5" }, { "Delhi", "IST-5:30" }, { "Bangkok, Jakarta", "<+07>-7" },
    { "Beijing, Singapore", "CST-8" }, { "Seoul", "KST-9" }, { "Tokyo", "JST-9" },
    { "Sydney", "AEST-10AEDT,M10.1.0,M4.1.0/3" }, { "Auckland", "NZST-12NZDT,M9.5.0,M4.1.0/3" },
};
#define N_ZONES ((int)(sizeof zones / sizeof zones[0]))
static int zone_at(const char *tz) { for (int i = 0; i < N_ZONES; i++) if (!strcmp(zones[i].tz, tz)) return i; return -1; }
/* a zone the installer took from the system and the list does not have: «UTC+9» */
static const char *zone_name(const char *tz)
{
    static char b[32];
    int i = zone_at(tz), h = 0, m = 0;
    if (i >= 0) return zones[i].label;
    const char *p = tz;
    if (*p == '<') { p = strchr(p, '>'); if (!p) return tz; p++; }
    else while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) p++;
    BOOLEAN west = *p != '-';
    if (*p == '-' || *p == '+') p++;
    if (sscanf(p, "%d:%d", &h, &m) < 1) return tz;
    snprintf(b, sizeof b, m ? "UTC%c%d:%02d" : "UTC%c%d", west ? '-' : '+', h, m);
    return b;
}

int host_display_outputs(display_cand_t *out, int max);
/* §remote-win — the picture room on this desktop (host/sdl_fb.c) · the DRM build has no desktop window */
__attribute__((weak)) BOOLEAN host_window_room(UINT32 *w, UINT32 *h) { (void)w; (void)h; return FALSE; }

/* Window Size's fixed choices (4:3 — the Manager's own layout · most guest pictures) */
static const UINT16 win_sizes[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1152, 864 }, { 1280, 960 },
                                       { 1440, 1080 }, { 1600, 1200 }, { 1920, 1440 }, { 2048, 1536 }, { 2560, 1920 } };
#define N_WIN_SIZES ((int)(sizeof win_sizes / sizeof win_sizes[0]))

static void hs_value(int hs, char *out, UINTN cap)
{
    const host_cfg_t *h = &mg.hc;
    switch (hs) {
    case HS_MON1: case HS_MON2: {
        const char *spec = h->mon_host[hs == HS_MON2];
        if (!spec[0])               { snprintf(out, cap, "(auto)"); return; }
        if (!strcmp(spec, "none"))  { snprintf(out, cap, "(none)"); return; }
        display_cand_t cand[8];
        int nc = host_display_outputs(cand, 8);
        char lab[48];
        display_pref_label(spec, cand, nc, lab, sizeof lab);
        snprintf(out, cap, "%s%s", lab, nc && display_pref_pick(spec, cand, nc) < 0 ? " (not here)" : "");
        return;
    }
    case HS_AOUT: case HS_AIN: {
        const char *id = hs == HS_AIN ? h->audio_in : h->audio_out;
        if (!id[0])               { snprintf(out, cap, "(auto)"); return; }
        if (!strcmp(id, "none"))  { snprintf(out, cap, "(none)"); return; }
        host_audio_dev_t ad[16];
        int na = host_audio_devices(hs == HS_AIN, ad, 16);
        for (int k = 0; k < na; k++) if (!strcmp(ad[k].id, id)) { snprintf(out, cap, "%.44s", ad[k].label); return; }
        snprintf(out, cap, "%.30s (not here)", id);
        return;
    }
    case HS_VOL:      host_vol_text(out, cap); return;
    case HS_LOGSPARE: snprintf(out, cap, "%s", h->log_spare_monitors ? "Yes" : "No"); return;
    case HS_GPU:      snprintf(out, cap, "%s", h->gpu_postfx ? "Yes" : "No"); return;
    case HS_CLOCK:    snprintf(out, cap, "%s", chip_label[h->chip]); return;
    case HS_WIN:
        if (h->win_w && h->win_h) snprintf(out, cap, "%u x %u", (unsigned)h->win_w, (unsigned)h->win_h);
        else                      snprintf(out, cap, "(auto (Follow Guest))");
        return;
    default:          out[0] = 0; return;
    }
}

/* PG_HOST_PICK's choices for mg.hrow.  val: -1 (auto) · -2 (none) · ≥ 0 list index / value. */
static INT32 build_host_pick(void)
{
    char a[96];
    const host_cfg_t *h = &mg.hc;
    switch (mg.hrow) {
    case HS_MON1: case HS_MON2: {
        const char *spec = h->mon_host[mg.hrow == HS_MON2];
        display_cand_t cand[8];
        int nc = host_display_outputs(cand, 8);
        add_opt("(auto)", mg.hrow == HS_MON2 ? "the first one Monitor-1 does not use"
                                             : "the first connected monitor", FALSE, -1);
        if (mg.hrow == HS_MON2) add_opt("(none)", NULL, FALSE, -2);
        for (int i = 0; i < nc; i++) {
            if (cand[i].name[0]) snprintf(a, sizeof a, "%s (%s)", cand[i].name, cand[i].conn);
            else                 snprintf(a, sizeof a, "%s", cand[i].conn);
            add_opt(a, NULL, FALSE, i);
        }
        if (!nc) add_opt(remote() ? "(no monitor list here)" : "(no monitor names)", remote() ? "a desktop window" : "no driver for this graphics card", TRUE, -3);
        return !spec[0] ? -1 : !strcmp(spec, "none") ? -2 : display_pref_pick(spec, cand, nc);
    }
    case HS_AOUT: case HS_AIN: {
        BOOLEAN in = mg.hrow == HS_AIN;
        const char *id = in ? h->audio_in : h->audio_out;
        host_audio_dev_t ad[16];
        int na = host_audio_devices(in, ad, 16);
        add_opt("(auto)", in ? NULL : "the desktop's sound, else the first card", FALSE, -1);
        if (in) add_opt("(none)", NULL, FALSE, -2);
        INT32 cur = !id[0] ? -1 : !strcmp(id, "none") ? -2 : -3;
        for (int k = 0; k < na && mg.nopt < OPT_MAX; k++) {
            add_opt(ad[k].label, NULL, FALSE, k);
            if (!strcmp(ad[k].id, id)) cur = k;
        }
        return cur;
    }
    case HS_VOL: {
        BOOLEAN m;
        const int now = host_vol_get(&m);
        for (int v = 100; v >= 0; v -= HOST_VOL_STEP) {       /* tens, and the one in use between them */
            if (v % 10 && v != now) continue;
            snprintf(a, sizeof a, "%d %%", v);
            add_opt(a, NULL, FALSE, v);
        }
        add_opt("Muted", NULL, FALSE, -2);
        return m ? -2 : now;
    }
    case HS_LOGSPARE: case HS_GPU:
        add_opt("No", NULL, FALSE, 0);
        add_opt("Yes", NULL, FALSE, 1);
        return mg.hrow == HS_LOGSPARE ? h->log_spare_monitors : h->gpu_postfx;
    case HS_CLOCK:
        add_opt("(auto)", h->chip_seen == HOST_CHIP_UTC ? "last seen: UTC" : h->chip_seen == HOST_CHIP_LOCAL ? "last seen: local time" : NULL, FALSE, 0);
        add_opt("UTC", "Linux", FALSE, 1);
        add_opt("Local time", "Windows", FALSE, 2);
        return (INT32)h->chip;
    case HS_WIN: {
        UINT32 rw = 0, rh = 0;
        BOOLEAN room = host_window_room(&rw, &rh);
        INT32 cur = -1;
        /* §win-follow (the default — 2026-12-20 user) — a machine's window takes the guest's picture size times the
         * largest integer scale that fits (the Manager has no guest: 4:3 at 90 % of the screen) */
        add_opt("(auto (Follow Guest))", "guest size x whole scale", FALSE, -1);
        for (int k = 0; k < N_WIN_SIZES; k++) {
            BOOLEAN big = room && (win_sizes[k][0] > rw || win_sizes[k][1] > rh);
            BOOLEAN is = h->win_w == win_sizes[k][0] && h->win_h == win_sizes[k][1];
            if (big && !is) continue;                     /* not offered: its title bar would not fit */
            snprintf(a, sizeof a, "%u x %u", win_sizes[k][0], win_sizes[k][1]);
            add_opt(a, big ? "bigger than this screen" : NULL, FALSE, k);
            if (is) cur = k;
        }
        if (h->win_w && cur < 0) {                        /* a size from the file that is not in the list */
            snprintf(a, sizeof a, "%u x %u", (unsigned)h->win_w, (unsigned)h->win_h);
            add_opt(a, "set in the file", FALSE, -2);
            cur = -2;
        }
        return cur;
    }
    default:
        return 0;
    }
}

/* The pick into mg.hc, then saved as this computer's file. */
static void commit_host_pick(INT32 v)
{
    host_cfg_t *h = &mg.hc;
    switch (mg.hrow) {
    case HS_MON1: case HS_MON2: {
        char *spec = h->mon_host[mg.hrow == HS_MON2];
        if (v == -1) spec[0] = 0;
        else if (v == -2) snprintf(spec, sizeof h->mon_host[0], "none");
        else {
            display_cand_t cand[8];
            int nc = host_display_outputs(cand, 8);
            if (v >= nc) return;
            display_pref_make(spec, sizeof h->mon_host[0], &cand[v]);
        }
        break;
    }
    case HS_AOUT: case HS_AIN: {
        BOOLEAN in = mg.hrow == HS_AIN;
        char *id = in ? h->audio_in : h->audio_out;
        if (v == -1) id[0] = 0;
        else if (v == -2) snprintf(id, sizeof h->audio_in, "none");
        else {
            host_audio_dev_t ad[16];
            int na = host_audio_devices(in, ad, 16);
            if (v >= na) return;
            snprintf(id, sizeof h->audio_in, "%s", ad[v].id);
        }
        break;
    }
    case HS_VOL:                                            /* §host-vol — not in host_cfg_t; saved below */
        if (v == -2) host_vol_set(host_vol_get(NULL), TRUE);
        else         host_vol_set((UINT8)v, FALSE);
        break;
    case HS_LOGSPARE: h->log_spare_monitors = v != 0; break;
    case HS_GPU:      h->gpu_postfx = v != 0; break;
    case HS_CLOCK:    h->chip = (host_chip_t)v; break;
    case HS_WIN:
        if (v == -2) return;                              /* the file's own size, kept */
        if (v < 0 || v >= N_WIN_SIZES) h->win_w = h->win_h = 0;
        else { h->win_w = win_sizes[v][0]; h->win_h = win_sizes[v][1]; }
        break;
    default: return;
    }
    EFI_STATUS st = host_cfg_save(h);
    if (EFI_ERROR(st)) {
        mg.status_info = FALSE;
        snprintf(mg.status, sizeof mg.status, st == EFI_NOT_FOUND ? "No install folder to keep it in."
                                                                  : "Could not save (read-only volume?).");
        mg.hc = *host_cfg_get();                     /* back to what is stored */
    } else {
        mg.status_info = TRUE;
        snprintf(mg.status, sizeof mg.status, "%s", mg.hrow == HS_VOL ? "Saved for this computer."
                 : "Saved for this computer.  Machines use it from their next start.");
    }
}

/* ---- Settings (DESIGN-SETUP-LAYOUT.md §4.2) -------------------------------------
 * The user's own values (pref_cfg — one file for the install folder): a machine's
 * (auto) hotkey / video-capture value means the one here.  The last row opens this
 * computer's (§4.1, This Computer Only above). */

/* t word-wrapped to w columns and padded to `lines` lines (the box keeps its height
 * while the selection moves). */
static const char *wrap_note(const char *t, int w, int lines)
{
    static char b[640];
    int n = 0, col = 0, nl = 0;
    const char *p = t ? t : "";
    while (*p && n < (int)sizeof b - 4) {
        if (*p == '\n') { b[n++] = '\n'; col = 0; nl++; p++; continue; }
        if (*p == ' ') { p++; if (col) { if (col < w) { b[n++] = ' '; col++; } } continue; }
        int len = 0;
        while (p[len] && p[len] != ' ' && p[len] != '\n') len++;
        if (col && col + len > w) { if (b[n - 1] == ' ') n--; b[n++] = '\n'; col = 0; nl++; }
        for (int i = 0; i < len && n < (int)sizeof b - 4; i++) b[n++] = p[i];
        col += len; p += len;
    }
    while (nl + 1 < lines && n < (int)sizeof b - 2) { b[n++] = '\n'; nl++; }
    b[n] = 0;
    return b;
}

static BOOLEAN hk_shown(int a)
{
#if DEBUG_MODE < 1
    if (a == HOTKEY_ACTION_POWER_OFF) return FALSE;      /* debug builds only (as in Setup) */
#endif
    return a >= 0 && a < HOTKEY_ACTION_COUNT && hotkey_available((hotkey_action_t)a) && hotkey_action_ini_key((hotkey_action_t)a);
}

/* Video Capture rows in Setup's order (Picture · Encoding · Recording), no Source Monitor
 * (that one is about a machine's own cards).  -1 = a gap. */
static const INT8 vc_order[] = { 0, 1, 2, 3, 9, -1, 4, 5, 8, -1, 7 };

static const char *vc_value(int row)
{
    const vcap_row_t *r = &vcap_rows[row];
    UINT8 v = ((const UINT8 *)&mg.pc.vcap)[r->off];
    for (int i = 0; i < r->n; i++) if (r->val[i] == v) return r->lab[i];
    return r->lab[0];
}

static void save_prefs(const char *what)
{
    EFI_STATUS st = pref_cfg_save(&mg.pc);
    if (EFI_ERROR(st)) {
        mg.status_info = FALSE;
        snprintf(mg.status, sizeof mg.status, st == EFI_NOT_FOUND ? "No install folder to keep it in."
                                                                  : "Could not save (read-only volume?).");
        mg.pc = *pref_cfg_get();                     /* back to what is stored */
    } else {
        mg.status_info = TRUE;
        snprintf(mg.status, sizeof mg.status, "%s", what ? what : "Saved.  Running machines use it from now on, too.");
    }
}

static INT32 build_settings_page(page_t p)
{
    char a[96];
    switch (p) {
    case PG_SETTINGS:
        add_opt("Hotkey Bindings", NULL, FALSE, 1);  mg.opt[mg.nopt - 1].more = TRUE;
        add_opt("Video Capture", NULL, FALSE, 2);    mg.opt[mg.nopt - 1].more = TRUE;
        add_opt("Display", NULL, FALSE, 3);          mg.opt[mg.nopt - 1].more = TRUE;
        if (!remote()) { add_opt("Date & Time", NULL, FALSE, 5); mg.opt[mg.nopt - 1].more = TRUE; }   /* config/host_clock.h */
        add_opt("This Computer Only", NULL, FALSE, 4);
        mg.opt[mg.nopt - 1].more = TRUE; mg.opt[mg.nopt - 1].rule = TRUE;
        add_opt("Back", NULL, FALSE, 0);
        mg.opt[mg.nopt - 1].gap = TRUE;
        return mg.srow ? mg.srow : 1;
    case PG_HK_CATS:
        for (int c = 0; c < HOTKEY_CAT_COUNT; c++) { add_opt(hotkey_cat_labels[c], NULL, FALSE, c + 1); mg.opt[mg.nopt - 1].more = TRUE; }
        add_opt("Back", NULL, FALSE, 0);
        mg.opt[mg.nopt - 1].gap = TRUE;
        return mg.hkcat + 1;
    case PG_HK_LIST: {
        /* Setup's sections and names (hotkey_rows), then the category's others in enum order */
        BOOLEAN placed[HOTKEY_ACTION_COUNT] = { 0 };
        for (UINTN r = 0; r < hotkey_row_count; r++) {
            const hotkey_row_t *h = &hotkey_rows[r];
            if (hotkey_actions[h->a].cat != mg.hkcat) continue;
            placed[h->a] = TRUE;
            if (!hk_shown(h->a)) continue;
            if (h->sec) {
                add_opt(h->sec, NULL, TRUE, -1);
                mg.opt[mg.nopt - 1].heading = TRUE;
                mg.opt[mg.nopt - 1].gap = mg.nopt > 1;
            }
            hotkey_format_display(&mg.pc.hotkeys[h->a], a, sizeof a);
            add_opt(h->label ? h->label : hotkey_actions[h->a].label, a, FALSE, h->a + 1);
        }
        for (int i = 0; i < HOTKEY_ACTION_COUNT; i++) {
            if (placed[i] || !hk_shown(i) || hotkey_actions[i].cat != mg.hkcat) continue;
            hotkey_format_display(&mg.pc.hotkeys[i], a, sizeof a);
            add_opt(hotkey_actions[i].label, a, FALSE, i + 1);
        }
        add_opt("Back", NULL, FALSE, 0);
        mg.opt[mg.nopt - 1].gap = TRUE;
        if (mg.hkact >= 0) return mg.hkact + 1;
        for (int i = 0; i < mg.nopt; i++) if (!mg.opt[i].off) return mg.opt[i].val;   /* first time: the first hotkey */
        return 0;
    }
    case PG_VCAP: {
        BOOLEAN gap = FALSE;
        for (unsigned k = 0; k < sizeof vc_order; k++) {
            int r = vc_order[k];
            if (r < 0) { gap = TRUE; continue; }
            BOOLEAN off = r == 1 && mg.pc.vcap.frame_size != VCAP_FRAME_FIXED;   /* Canvas Size: Fixed Canvas only */
            snprintf(a, sizeof a, "%s%s", r == 1 ? "  " : "", vcap_rows[r].title);
            add_opt(a, vc_value(r), off, r + 1);
            mg.opt[mg.nopt - 1].gap = gap;
            gap = FALSE;
        }
        add_opt("Back", NULL, FALSE, 0);
        mg.opt[mg.nopt - 1].gap = TRUE;
        return mg.prow >= 0 && mg.prow < 10 ? mg.prow + 1 : 1;
    }
    case PG_DISPLAY:
        add_opt("Pause Dimming", dim_label[mg.pc.pause_dim <= CRT_STRENGTH_STRONG ? mg.pc.pause_dim : 0], FALSE, 1);
        add_opt("Back", NULL, FALSE, 0);
        mg.opt[mg.nopt - 1].gap = TRUE;
        return 1;
    case PG_CLOCK:
        add_opt("Time Zone", zone_name(mg.pc.timezone), FALSE, 1);
        add_opt("Internet Time", mg.pc.net_time ? "Yes" : "No", FALSE, 2);
        add_opt("Back", NULL, FALSE, 0);
        mg.opt[mg.nopt - 1].gap = TRUE;
        return mg.prow == PR_NET ? 2 : 1;
    case PG_PREF_PICK:
        if (mg.prow == PR_TZ) {
            for (int i = 0; i < N_ZONES; i++) add_opt(zones[i].label, NULL, FALSE, i);
            if (zone_at(mg.pc.timezone) < 0) { add_opt(zone_name(mg.pc.timezone), "set by the installer", FALSE, -1); return -1; }
            return zone_at(mg.pc.timezone);
        }
        if (mg.prow == PR_NET) {
            add_opt("No", NULL, FALSE, 0);
            add_opt("Yes", NULL, FALSE, 1);
            return mg.pc.net_time;
        }
        if (mg.prow == PR_DIM) {
            for (int i = 0; i < 4; i++) add_opt(dim_label[i], NULL, FALSE, i);
            return (INT32)mg.pc.pause_dim;
        } else {
            const vcap_row_t *r = &vcap_rows[mg.prow];
            for (int i = 0; i < r->n; i++) add_opt(r->lab[i], NULL, FALSE, r->val[i]);
            return ((const UINT8 *)&mg.pc.vcap)[r->off];
        }
    default:
        return 0;
    }
}

static const char *settings_note(page_t p)
{
    const opt_t *o = mg.osel < mg.nopt ? &mg.opt[mg.osel] : NULL;
    switch (p) {
    case PG_SETTINGS:
        return o && o->val == 4 ? "Each computer keeps its own: monitors, sound devices\n"
                                  "and display policies."
                                : "Your own settings, the same for every machine.\n"
                                  "A machine's (auto) hotkey or video setting is the one here.";
    case PG_HK_CATS:
        return wrap_note(o && o->val ? hotkey_cat_help[o->val - 1] : "Back to Settings.", 58, 3);
    case PG_HK_LIST: {
        static char n[700];
        const char *h = o && o->val ? hotkey_actions[o->val - 1].help : "Back to the hotkey groups.";
        snprintf(n, sizeof n, "%s\n\n%s", wrap_note(h, 58, 3), o && o->val && hotkey_app_wide(o->val - 1)
                 ? "The same key in every machine." : "A machine whose hotkey is (auto) uses this one.");
        return n;
    }
    case PG_HK_KEY:
        return hotkey_never_none(mg.hkact) ? "Hold Ctrl or Alt (and Shift, if you like) and press a key.\n"
                                             "Esc = keep the one it has.  This one cannot be turned off."
                                           : "Hold Ctrl or Alt (and Shift, if you like) and press a key.\n"
                                             "Del = no hotkey.  Esc = keep the one it has.";
    case PG_VCAP:
        return wrap_note(o && o->val ? vcap_rows[o->val - 1].help : "Back to Settings.", 58, 3);
    case PG_DISPLAY:
        return "Darken the machine's picture around the menu box while\n"
               "a menu is open, as a sign that the machine is paused.";
    case PG_CLOCK:
        return o && o->val == 2 ? "Ask an internet time server at the start, so the time is\n"
                                  "right whichever system this computer ran last."
                                : "Where you are: a machine's clock shows that local time.\n"
                                  "(not set) = the computer's own clock as it is.";
    case PG_PREF_PICK:
        if (mg.prow == PR_TZ || mg.prow == PR_NET) return "Every machine uses it from its next start.";
        return mg.prow == PR_DIM ? "Every machine uses it, the running ones from now on."
                                 : wrap_note(vcap_rows[mg.prow].help, 58, 3);
    default:
        return "";
    }
}

static const char *settings_title(page_t p)
{
    static char t[128];
    switch (p) {
    case PG_SETTINGS:  return "Settings";
    case PG_HK_CATS:   return "Settings - Hotkey Bindings";
    case PG_HK_LIST:   snprintf(t, sizeof t, "Hotkey Bindings - %s", hotkey_cat_labels[mg.hkcat]); return t;
    case PG_HK_KEY:    snprintf(t, sizeof t, "Hotkey - %s", hotkey_actions[mg.hkact].label); return t;
    case PG_VCAP:      return "Settings - Video Capture";
    case PG_DISPLAY:   return "Settings - Display";
    case PG_CLOCK:     return "Settings - Date & Time";
    case PG_PREF_PICK: if (mg.prow == PR_TZ) return "Date & Time - Time Zone";
                       if (mg.prow == PR_NET) return "Date & Time - Internet Time";
                       snprintf(t, sizeof t, "%s - %s", mg.prow == PR_DIM ? "Display" : "Video Capture",
                                mg.prow == PR_DIM ? "Pause Dimming" : vcap_rows[mg.prow].title); return t;
    default:           return "";
    }
}

static BOOLEAN is_settings_page(page_t p) { return p >= PG_SETTINGS && p <= PG_PREF_PICK; }

/* PG_HK_KEY: what the field shows — the chord being held, else the current one. */
static void hk_field_text(char *out, UINTN cap)
{
    if (mg.mods) {
        snprintf(out, cap, "%s%s%s_", mg.mods & HOTKEY_MOD_CTRL ? "Ctrl+" : "", mg.mods & HOTKEY_MOD_ALT ? "Alt+" : "",
                 mg.mods & HOTKEY_MOD_SHIFT ? "Shift+" : "");
        return;
    }
    hotkey_format_display(&mg.pc.hotkeys[mg.hkact], out, cap);
}

static void track_mods(UINT16 key, BOOLEAN down)
{
#ifndef _WIN32
    static UINT32 seen;                                     /* §multi — Ctrl+Alt were let go of in the switcher */
    const UINT32 n = ui_switcher_closed();
    if (n != seen) { seen = n; mg.mods = 0; }
#endif
    UINT8 m = 0;
    if (key == 0x1D || key == KBD_KEY_E0(0x1D)) m = HOTKEY_MOD_CTRL;
    else if (key == 0x38 || key == KBD_KEY_E0(0x38)) m = HOTKEY_MOD_ALT;
    else if (key == 0x2A || key == 0x36) m = HOTKEY_MOD_SHIFT;
    if (!m) return;
    if (down) mg.mods |= m; else mg.mods &= (UINT8)~m;
}

/* A key on PG_HOTKEY: a chord sets the hotkey (another action that had it gets this
 * one's old key, as in Setup); Del clears it; Esc leaves it. */
static void hk_key(UINT16 key)
{
    if (hotkey_key_is_modifier(key)) return;
    if (!mg.mods && key == 0x01) { go_back(); return; }                      /* Esc */
    hotkey_binding_t nb = { 0, 0 };
    if (!mg.mods && key == KBD_KEY_E0(0x53)) {                              /* Del = (none) */
        if (hotkey_never_none(mg.hkact)) {                                  /* §11.14 — the way back to the host, and to the others */
            mg.status_info = FALSE;
            snprintf(mg.status, sizeof mg.status, "%s cannot be off - press another chord, or Esc.", hotkey_actions[mg.hkact].label);
            return;
        }
        mg.pc.hotkeys[mg.hkact] = nb;
        go_back();
        save_prefs(NULL);
        return;
    }
    if (!(mg.mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT))) {
        mg.status_info = FALSE;
        snprintf(mg.status, sizeof mg.status, "Hold Ctrl or Alt with the key.");
        return;
    }
    if (!hotkey_keyname(key)) {
        mg.status_info = FALSE;
        snprintf(mg.status, sizeof mg.status, "That key cannot be a hotkey.");
        return;
    }
    nb.mods = mg.mods; nb.key = key;
    hotkey_binding_t old = mg.pc.hotkeys[mg.hkact];
    int swapped = -1;
    for (int i = 0; i < HOTKEY_ACTION_COUNT; i++)
        if (i != mg.hkact && mg.pc.hotkeys[i].key && hotkey_same(&mg.pc.hotkeys[i], &nb)) {
            if (hotkey_never_none(i) && !old.key) {                         /* it would be left with none */
                mg.status_info = FALSE;
                snprintf(mg.status, sizeof mg.status, "%s has that key - give it another one first.", hotkey_actions[i].label);
                return;
            }
            mg.pc.hotkeys[i] = old;
            swapped = i;
            break;
        }
    mg.pc.hotkeys[mg.hkact] = nb;
    go_back();
    if (swapped >= 0) {
        char was[HOTKEY_STR_MAX], msg[160];
        hotkey_format_display(&old, was, sizeof was);
        snprintf(msg, sizeof msg, "Saved.  %s had that key - now %s.", hotkey_actions[swapped].label, was);
        save_prefs(msg);
    } else save_prefs(NULL);
}

BOOLEAN ui_manager_hotkey_capturing(void) { return mg.pg == PG_HK_KEY; }

/* §mgr-gpu-list (2026-12-25 user) — This Computer Only lists this computer's monitors, and only the
 * GPU's driver knows them: a Manager still on the firmware's screen (§mgr-no-gpu) brings the drivers up
 * first — the same image swap as starting a machine — and comes back on this page (ui_manager_init). */
static void open_host_page(void)
{
    const char *dg = getenv("OSA_GPU_DEFERRED");
    if (dg && *dg) {
        setenv("OSA_MANAGER_GPU", "1", 1);
        setenv("OSA_MANAGER_PAGE", "host", 1);
        serial_printf("[manager] This Computer Only: GPU drivers first (re-exec)\n");
        host_reset_cold();                               /* does not return */
    }
    mg.hc = *host_cfg_get();
    mg.hrow = 0;
    go(PG_HOST);
}

/* Enter on a Settings page. */
static void settings_commit(const opt_t *o)
{
    switch (mg.pg) {
    case PG_SETTINGS:
        mg.srow = o->val;
        switch (o->val) {
        case 0: go_back(); break;
        case 1: mg.hkcat = 0; go(PG_HK_CATS); break;
        case 2: mg.prow = 0; go(PG_VCAP); break;
        case 3: go(PG_DISPLAY); break;
        case 5: mg.prow = PR_TZ; go(PG_CLOCK); break;
        case 4: open_host_page(); break;
        }
        break;
    case PG_HK_CATS:
        if (!o->val) { go_back(); break; }
        mg.hkcat = o->val - 1;
        mg.hkact = -1;
        go(PG_HK_LIST);
        break;
    case PG_HK_LIST:
        if (!o->val) { go_back(); break; }
        mg.hkact = o->val - 1;
        mg.mods = 0;
        go(PG_HK_KEY);
        break;
    case PG_VCAP:
        if (!o->val) { go_back(); break; }
        mg.prow = o->val - 1;
        go(PG_PREF_PICK);
        break;
    case PG_DISPLAY:
        if (!o->val) { go_back(); break; }
        mg.prow = PR_DIM;
        go(PG_PREF_PICK);
        break;
    case PG_CLOCK:
        if (!o->val) { go_back(); break; }
        mg.prow = o->val == 2 ? PR_NET : PR_TZ;
        go(PG_PREF_PICK);
        break;
    case PG_PREF_PICK: {
        INT32 v = o->val;
        if (mg.prow == PR_TZ) { if (v >= 0) snprintf(mg.pc.timezone, sizeof mg.pc.timezone, "%s", zones[v].tz); }
        else if (mg.prow == PR_NET) mg.pc.net_time = v != 0;
        else if (mg.prow == PR_DIM) mg.pc.pause_dim = (crt_strength_t)v;
        else ((UINT8 *)&mg.pc.vcap)[vcap_rows[mg.prow].off] = (UINT8)v;
        go_back();                                   /* the group page, rebuilt with the new value */
        save_prefs(mg.prow == PR_TZ || mg.prow == PR_NET ? "Saved.  Machines use it from their next start." : NULL);
        break;
    }
    default: break;
    }
}

/* Build the option list of page p, with the current choice selected. */
/* ---- §bm-install — «Install on This Computer» (a Manager started from the boot USB) ---------------- */

static void build_page(page_t p);
#ifdef _WIN32
static const char *ins_tool(void) { const char *t = osa_win_tool("osa-install.exe"); return t ? t : "osa-install.exe"; }
#else
static const char *ins_tool(void) { const char *t = osa_install_path(); return t ? t : "/usr/bin/osa-install"; }
#endif
static int ins_picked(void) { int n = 0; for (int i = 0; i < mi.nmach; i++) n += mi.mach[i].pick; return n; }
static BOOLEAN ins_change(void) { return mi.cur >= 0 && mi.cur < mi.nvol && mi.vol[mi.cur].installed; }   /* §ins-change */
/* §ins-move — what keeps volume `i` from being chosen: for a move, not that the install to be moved is there */
static const char *ins_why(int i) { return mi.move && mi.vol[i].taken ? "" : mi.vol[i].why; }
static BOOLEAN ins_target(int i) { return i != mi.old && !mi.vol[i].installed && mi.vol[i].size >= (2ull << 30) && (!mi.vol[i].why[0] || mi.vol[i].taken); }
static void ins_vol_name(const mi_vol_t *v, char *out, size_t cap)
{
    snprintf(out, cap, "%.36s%s%.28s", v->os[0] ? v->os : v->label[0] ? v->label : "Disk", v->disk[0] ? " - " : "", v->disk);
}

static const char *bar40(unsigned pc)
{
    static char bar[41];
    for (unsigned i = 0; i < 40; i++) bar[i] = i < pc * 40 / 100 ? '#' : '.';
    return bar;
}

static const char *ins_note(page_t p)
{
    static char n[700];
    char a[24], b[24];
    const mi_vol_t *v = mi.cur >= 0 && mi.cur < mi.nvol ? &mi.vol[mi.cur] : NULL;
    switch (p) {
    case PG_INS_VOL:
        if (mi.job == MI_VOLUMES) return "Looking at this computer's disks...";
        if (mi.failed) { snprintf(n, sizeof n, "The disks could not be read: %s", mi.error); return wrap_note(n, 60, 3); }
        if (mi.move) {
            mi_size(mi.vol[mi.old].used, a, sizeof a);
            snprintf(n, sizeof n, "Where to move OS Adapter.  It takes %s there, plus the\nprogram.  Nothing else on that disk is touched.", a);
            return n;
        }
        return mi.nvol ? "Where to put OS Adapter.  It goes into a folder there;\nnothing on the disk is erased or resized."
                       : "This computer has no disk OS Adapter can be installed on.";
    case PG_INS_THERE:
        return "OS Adapter is installed on this computer already.\n\n"
               "Change it?  It is brought to this USB drive's version, and\nyou choose the machines and images to add.  Everything that\nis there stays.";
    case PG_INS_MACH:
        if (mi.job == MI_MACHINES) return "Looking at the machines on this USB drive...";
        if (mi.failed) { snprintf(n, sizeof n, "The machines could not be read: %s", mi.error); return wrap_note(n, 60, 3); }
        if (!mi.nmach) return ins_change() ? "There are no machines on this USB drive yet.\nOS Adapter there is brought to this version."
                                           : "There are no machines on this USB drive yet.\nOS Adapter is installed without one.";
        mi_size(mi_need(FALSE), a, sizeof a); mi_size(v ? v->avail : 0, b, sizeof b);
        snprintf(n, sizeof n, "%s, with their disks and snapshots.\nSelected: %s.  Free there: %s.", ins_change() ? "Machines to add" : "Machines to copy", a, b);
        return n;
    case PG_INS_MEDIA:
        mi_size(mi_need(TRUE), a, sizeof a); mi_size(v ? v->avail : 0, b, sizeof b);
        snprintf(n, sizeof n, "CD and floppy images on this USB drive.  Installed games\nmay ask for them; they go into the disk pool.\n"
                              "Selected with the machines: %s.  Free there: %s.", a, b);
        return n;
    case PG_INS_SUM:
        if (mi.move) return "Everything is copied and compared first: machines, disks,\nsnapshots, and the CD and floppy images they use from the\n"
                            "old disk.  Only then does the boot menu change to the new\nplace.  Until then the installation stays as it is.";
        return ins_change() ? "OS Adapter there is brought to this version, and what you\nchose is added to it."
                                 : "The computer keeps starting as before.  OS Adapter is added\nas the last entry of its boot menu.";
    case PG_INS_RUN: {
        if (mi.stopping) return "Stopping, and taking back what was copied...";
        mi_size(mi.done, a, sizeof a); mi_size(mi.total, b, sizeof b);
        const unsigned s = (unsigned)(mi.ms / 1000);
        if (mi.total <= 1) snprintf(n, sizeof n, "%s...  %u:%02u", mi.total ? mi.move ? "Changing the boot menu" : "Adding OS Adapter to the boot menu" : "Copying OS Adapter", s / 60, s % 60);
        else {
            unsigned pc = (unsigned)(mi.done * 100 / mi.total);
            const char *bar = bar40(pc);
            const BOOLEAN chk = !strncmp(mi.what, "check: ", 7);
            snprintf(n, sizeof n, "%s %.44s\n%s %3u%%\n%s of %s   %u:%02u", chk ? "Checking" : "Copying", mi.what + (chk ? 7 : 0), bar, pc, a, b, s / 60, s % 60);
        }
        return n;
    }
    case PG_INS_END:
        if (mi.move && mi.job == MI_FORGETTING) return "Deleting the old folder...";
        if (mi.move && mi.new_dir[0]) {                    /* (a deletion that failed does not undo the move) */
            char o[80], e[300] = "";
            ins_vol_name(&mi.vol[mi.old], o, sizeof o);
            if (mi.failed)      snprintf(e, sizeof e, "Not deleted: %s.", mi.error);
            else if (mi.forgot) snprintf(e, sizeof e, "The old folder is deleted.");
            else                snprintf(e, sizeof e, "The old folder is still on %s, unused: %.60s.  Keep it until you have seen the new one start, or delete it now.", o, mi.old_dir);
            char w[300]; snprintf(w, sizeof w, "%s", wrap_note(e, 60, 4));
            snprintf(n, sizeof n, "OS Adapter is moved.  Start it as you did before.\n\n%s", w);
            if (mi.note[0]) { snprintf(e, sizeof e, "Note: %s.  Run Installer (OS Adapter) in that Linux once.", mi.note); snprintf(w, sizeof w, "%s", wrap_note(e, 60, 4)); snprintf(n + strlen(n), sizeof n - strlen(n), "\n\n%s", w); }
            return n;
        }
        if (mi.move) { snprintf(n, sizeof n, "OS Adapter was not moved: %s.  The installation is as it was.", mi.error); return wrap_note(n, 60, 6); }
        if (mi.failed) { snprintf(n, sizeof n, "OS Adapter was not installed: %s.", mi.error); return wrap_note(n, 60, 5); }
        if (ins_change()) return "The installation on this computer is changed.\n\n"
                                 "Turn the computer off, take the USB drive out, and start\nOS Adapter as you did before.";
        return "OS Adapter is installed on this computer.\n\n"
               "Turn the computer off, take the USB drive out, and turn it\n"
               "on with its boot menu key (often F8, F11 or F12): choose\n"
               "\"OS Adapter\".  Without the key it starts as before.";
    default: return "";
    }
}

static struct { BOOLEAN out; char file[2700], name[64], armed[2700]; } xp;
static void add_mach_opts(void)                            /* mi.mach, each with its box */
{
    char l[96], a[24], info[48];
    for (int i = 0; mi.job == MI_IDLE && i < mi.nmach; i++) {
        mi_mach_t *m = &mi.mach[i];
        char dk[256], who[64];
        if (is_x_page(mg.pg) && xp.out && !m->why[0] && (machine_runs(m->name) || disk_in_use(m->name, dk, sizeof dk, who, sizeof who))) {
            snprintf(m->why, sizeof m->why, machine_runs(m->name) ? "running" : "its disk is in use");     /* §multi */
            m->pick = FALSE;
        }
        UINT64 sz = m->own;
        for (int k = 0; k < m->ndisks; k++) sz += m->disk_bytes[k];
        snprintf(l, sizeof l, "[%c] %.60s", m->pick ? 'x' : ' ', m->name);
        mi_size(sz, a, sizeof a);
        snprintf(info, sizeof info, "%.46s", m->why[0] ? m->why : a);
        add_opt(l, info, m->why[0] != 0, i);
    }
}
static void add_media_opts(void)
{
    char l[96], a[24], info[48];
    for (int i = 0; i < mi.nmedia; i++) {
        snprintf(l, sizeof l, "[%c] %.60s", mi.media[i].pick ? 'x' : ' ', mi.media[i].name);
        mi_size(mi.media[i].bytes, a, sizeof a);
        snprintf(info, sizeof info, "%d image%s  %s", mi.media[i].images, mi.media[i].images == 1 ? "" : "s", a);
        add_opt(l, info, FALSE, i);
    }
}
static void toggle_pick(BOOLEAN *pk)                       /* the row under the bar, which stays there */
{
    const int at = mg.osel;
    *pk = !*pk;
    build_page(mg.pg);
    mg.osel = at;
}

static INT32 build_ins_page(page_t p)
{
    char l[96], a[24], info[48];
    INT32 cur = 0;
    switch (p) {
    case PG_INS_VOL:
        cur = -1;
        for (int i = 0; mi.job == MI_IDLE && i < mi.nvol && mg.nopt < OPT_MAX - 1; i++) {
            const mi_vol_t *v = &mi.vol[i];
            if (v->size < (2ull << 30)) continue;               /* recovery partitions and the like */
            const char *why = ins_why(i);
            if (mi.move && i == mi.old) continue;
            const BOOLEAN small = !why[0] && v->avail < (mi.move ? mi.vol[mi.old].used + (700ull << 20) : 1ull << 30);
            ins_vol_name(v, l, sizeof l);
            mi_size(why[0] ? v->size : v->avail, a, sizeof a);
            snprintf(info, sizeof info, "%s%s", a, strstr(why, "hibernated") ? "  hibernated" : strstr(why, "encrypted") ? "  encrypted"
                     : strstr(why, "already") ? "  one is installed"
                     : why[0] ? "  not possible" : small ? " free  too full" : v->installed ? " free  OS Adapter" : " free");
            add_opt(l, info, small, i);                         /* (a refused one can be chosen: it says why) */
            if (cur < 0 && !why[0] && !small) cur = i;
        }
        if (mi.cur >= 0 && !(mi.move && mi.cur == mi.old)) cur = mi.cur;
        add_opt("Back", NULL, FALSE, -1);
        mg.opt[mg.nopt - 1].gap = mg.nopt > 1;
        break;
    case PG_INS_THERE: {
        if (mi.move || mi.cur < 0) mi.cur = mi.old;             /* back from the choice of a disk */
        mi.old = mi.cur; mi.move = FALSE;
        int to = 0;
        for (int i = 0; i < mi.nvol; i++) to += ins_target(i);
        int other = 0;                                          /* one install in a computer: elsewhere only when this one is out of the boot menu */
        for (int i = 0; i < mi.nvol; i++) other += i != mi.cur && !mi.vol[i].why[0] && mi.vol[i].size >= (2ull << 30);
        add_opt("Change It", NULL, FALSE, 1);
        add_opt("Move to Another Disk", to ? NULL : "no other disk for it", !to, 3);
        if (other) add_opt("Install on Another Disk", NULL, FALSE, 2);
        add_opt("Back", NULL, FALSE, 0);
        cur = 1;
        break;
    }
    case PG_INS_MACH:
        add_mach_opts();
        if (mi.job == MI_IDLE) { add_opt("Next", NULL, FALSE, 1000); mg.opt[mg.nopt - 1].gap = mg.nopt > 1; }
        cur = 1000;
        break;
    case PG_INS_MEDIA:
        add_media_opts();
        add_opt("Next", NULL, FALSE, 1000);
        mg.opt[mg.nopt - 1].gap = TRUE;
        cur = 1000;
        break;
    case PG_INS_SUM:
        add_opt(mi.move ? "Move" : ins_change() ? "Change" : "Install", NULL, FALSE, 1);
        add_opt("Back", NULL, FALSE, 0);
        cur = 1;
        break;
    case PG_INS_RUN:
        add_opt(mi.stopping ? "Please Wait" : "Cancel", NULL, FALSE, 0);
        break;
    case PG_INS_END:
        if (mi.job == MI_FORGETTING) { add_opt("Please Wait", NULL, TRUE, 0); break; }
        if (!mi.failed || (mi.move && mi.new_dir[0])) add_opt("Turn the Computer Off", NULL, FALSE, 1);
        if (mi.move && mi.new_dir[0] && !mi.forgot) add_opt("Delete the Old Folder", NULL, FALSE, 2);
        add_opt("Back to the Machine List", NULL, FALSE, 0);
        cur = mi.failed && !(mi.move && mi.new_dir[0]) ? 0 : 1;
        break;
    default: break;
    }
    return cur;
}

static void ins_lines(char lines[][96], int *n)
{
    const mi_vol_t *v = &mi.vol[mi.cur];
    char nm[80], a[24], b[24];
    int k = 0;
    *n = 0;
    if (mi.move && mg.pg == PG_INS_SUM) {
        ins_vol_name(&mi.vol[mi.old], nm, sizeof nm);
        snprintf(lines[(*n)++], 96, "From      %s", nm);
        snprintf(lines[(*n)++], 96, "          %.70s", mi.vol[mi.old].dest);
        ins_vol_name(v, nm, sizeof nm);
        snprintf(lines[(*n)++], 96, "To        %s", nm);
        snprintf(lines[(*n)++], 96, "          %.70s", v->dest);
        mi_size(mi.vol[mi.old].used, a, sizeof a); mi_size(v->avail, b, sizeof b);
        snprintf(lines[(*n)++], 96, "Space     %s of %s free", a, b);
        return;
    }
    ins_vol_name(v, nm, sizeof nm);
    snprintf(lines[(*n)++], 96, "Disk      %s", nm);
    snprintf(lines[(*n)++], 96, "Folder    %.70s", v->dest);
    if (mg.pg == PG_INS_THERE) return;
    if (!ins_picked()) snprintf(lines[(*n)++], 96, "Machines  (none)");
    for (int i = 0; i < mi.nmach; i++) {
        if (!mi.mach[i].pick) continue;
        if (k == 5 && ins_picked() > 6) { snprintf(lines[(*n)++], 96, "          and %d more", ins_picked() - k); break; }
        snprintf(lines[(*n)++], 96, "%s%.40s%s%.40s%s", k ? "          " : "Machines  ", mi.mach[i].name,
                 mi.mach[i].note[0] ? " (" : "", mi.mach[i].note, mi.mach[i].note[0] ? ")" : "");
        k++;
    }
    if (mi.nmedia) {
        int im = 0; UINT64 by = 0;                           /* (the paths are on the page before) */
        for (int i = 0; i < mi.nmedia; i++) if (mi.media[i].pick) { im += mi.media[i].images; by += mi.media[i].bytes; }
        mi_size(by, a, sizeof a);
        if (im) snprintf(lines[*n], 96, "Media     %d CD or floppy image%s, %s", im, im == 1 ? "" : "s", a);
        else    snprintf(lines[*n], 96, "Media     (none)");
        (*n)++;
    }
    mi_size(mi_need(TRUE), a, sizeof a); mi_size(v->avail, b, sizeof b);
    snprintf(lines[(*n)++], 96, "Space     %s of %s free", a, b);
}

/* the machines (media) to go onto volume `i`: a new install starts with all of them picked, a change with none (mgr_install.c) */
static void ins_onto(int i)
{
    if (mi.cur != i || (!mi.nmach && !mi.nmedia) || mg.pg == PG_INS_THERE) { mi.cur = i; mi_list(ins_tool(), mg.install); }
    go(PG_INS_MACH);
}

static void ins_commit(const opt_t *o)
{
    switch (mg.pg) {
    case PG_INS_THERE:
        if (!o->val) { go_back(); break; }
        if (o->val == 2) { mi.cur = -1; go(PG_INS_VOL); break; }
        if (mi.vol[mi.cur].why[0]) {
            mg.status_info = FALSE;
            snprintf(mg.status, sizeof mg.status, "Not possible: %s.", mi.vol[mi.cur].why);
            break;
        }
        if (o->val == 3) { mi.old = mi.cur; mi.move = TRUE; go(PG_INS_VOL); break; }     /* §ins-move */
        ins_onto(mi.cur);
        break;
    case PG_INS_VOL:
        if (o->val < 0) { go_back(); break; }
        if (ins_why(o->val)[0]) {
            mg.status_info = FALSE;
            snprintf(mg.status, sizeof mg.status, "Not possible: %s.", mi.vol[o->val].why);
            break;
        }
        if (mi.move) { mi.cur = o->val; go(PG_INS_SUM); break; }
        ins_onto(o->val);
        break;
    case PG_INS_MACH: case PG_INS_MEDIA:
        if (o->val < 1000) {
            toggle_pick(mg.pg == PG_INS_MACH ? &mi.mach[o->val].pick : &mi.media[o->val].pick);
            break;
        }
        if (mg.pg == PG_INS_MACH && mi.nmedia) { go(PG_INS_MEDIA); break; }
        if (mi_need(TRUE) + (700ull << 20) > mi.vol[mi.cur].avail) {       /* + OS Adapter itself (checked again, exactly, before the copy) */
            mg.status_info = FALSE;
            snprintf(mg.status, sizeof mg.status, "That does not fit there.  Leave something out (Enter on a line)%s.", ins_change() ? "" : ", or choose another disk");
            break;
        }
        go(PG_INS_SUM);
        break;
    case PG_INS_SUM:
        if (!o->val) { go_back(); break; }
        if (!(mi.move ? mi_move : mi_install)(ins_tool(), mg.install)) { mg.status_info = FALSE; snprintf(mg.status, sizeof mg.status, "The installer did not start."); break; }
        mg.nback = 0;
        mg.pg = PG_INS_RUN; mg.status[0] = 0;
        build_page(PG_INS_RUN);
        break;
    case PG_INS_RUN: mi_cancel(); build_page(PG_INS_RUN); break;
    case PG_INS_END:
        if (mi.job != MI_IDLE) break;
        if (o->val == 2) {                                  /* the old folder: asked once more */
            static UINT64 armed;
            if (armed != mi.t0_ms) {
                armed = mi.t0_ms;
                mg.status_info = FALSE;
                snprintf(mg.status, sizeof mg.status, "Everything in %.60s on the old disk is deleted.  Press Enter again to delete it.", mi.old_dir);
                break;
            }
            armed = 0; mg.status[0] = 0;
            if (mi_forget(ins_tool(), mg.install)) build_page(PG_INS_END);
            break;
        }
        if (o->val) { mg.act = ACT_POWER; break; }
        mg.pg = PG_LIST; mg.nback = 0; mg.status[0] = 0;
        break;
    default: break;
    }
}

/* ---- §machine-pkg — machines as one file (2026-12-21 user) ------------------------------------------------------
 * Ctrl+E on the list: the chosen machines, with their disks, snapshots and media, into one .osapkg file; Ctrl+I: from such a
 * file into this install.  No row and no hint says so (2026-12-21 user: a feature for who knows it, for now).
 * The work is osa-install's (install/osi_pkg.c), run as for «Install on This Computer»; the file list is mgr_files. */

#define X_EXT ".osapkg"
static void commit(void);
static struct timespec x_over;                             /* when the last one ended */

static int x_picked(void) { int n = ins_picked(); for (int i = 0; i < mi.nmedia; i++) n += mi.media[i].pick; return n; }
static void x_refuse(const char *why) { mg.status_info = FALSE; snprintf(mg.status, sizeof mg.status, "%.390s", why); }

static void x_start(BOOLEAN out)
{
    if (mi.job != MI_IDLE) { x_refuse("One moment, please - then once more."); return; }
    memset(&xp, 0, sizeof xp);
    xp.out = out;
    mi.nmach = mi.nmedia = 0; mi.cur = -1; mi.move = FALSE; mi.failed = FALSE;
    mg.cur[0] = 0;
    if (mg.rows[mg.sel].kind == ROW_MACHINE) snprintf(mg.cur, sizeof mg.cur, "%s", mg.m[mg.rows[mg.sel].machine].name);
    mg.nback = 0;
    if (out) {
        if (!mi_list(ins_tool(), mg.install)) { x_refuse("osa-install is missing - reinstall OS Adapter."); return; }
        go(PG_X_MACH);
    } else {
        mf_open(X_EXT);
        go(PG_X_FILE);
    }
}

static const char *x_note(page_t p)
{
    static char n[900];
    char a[24], b[24];
    BOOLEAN holes;
    switch (p) {
    case PG_X_FILE: {
        const char *w = mf_where();
        const size_t l = strlen(w);
        if (l > 58) for (w += l - 55; (*w & 0xC0) == 0x80; ) w++;
        size_t o = (size_t)snprintf(n, sizeof n, "%s\n%s%s", xp.out ? "Where to put the package." : "Choose an OS Adapter package (" X_EXT ").", w != mf_where() ? "..." : "", w);
        if (xp.out && mf_dir()[0]) {
            mi_size(mi_need(TRUE), a, sizeof a); mi_size(mgr_vol_free_mb(mf_dir(), &holes) << 20, b, sizeof b);
            o += (size_t)snprintf(n + o, sizeof n - o, "\nIt takes up to %s.  Free there: %s.", a, b);
        }
        if (mf_more()) snprintf(n + o, sizeof n - o, "\n(More is in this folder than can be shown.)");
        return n;
    }
    case PG_X_MACH: case PG_X_MEDIA:
        if (mi.job != MI_IDLE) return xp.out ? "Looking at the machines..." : "Reading the package...";
        if (mi.failed) { snprintf(n, sizeof n, "%s: %.300s.", xp.out ? "The machines could not be read" : "It cannot be used", mi.error); return wrap_note(n, 60, 3); }
        mi_size(mi_need(TRUE), a, sizeof a);
        if (p == PG_X_MACH) {
            if (!mi.nmach) return xp.out ? "There are no machines here." : "There are no machines in this package, only images.";
            if (xp.out) snprintf(n, sizeof n, "Machines to put into one file, with their disks, snapshots\nand the images in their drives.  Selected: %s.", a);
        } else if (xp.out) snprintf(n, sizeof n, "Other CD and floppy images to put in.  Installed games may\nask for them.  Selected with the machines: %s.", a);
        if (!xp.out) {
            mi_size(mgr_vol_free_mb(mg.install, &holes) << 20, b, sizeof b);
            snprintf(n, sizeof n, "%s\nSelected: %s.  Free here: %s.", p == PG_X_MACH ? "Machines to take from the package.  One whose name is in\nuse here comes in under another name."
                                                                                 : "CD and floppy images in the package.  They go into the\ndisk pool.", a, b);
        }
        return n;
    case PG_X_NAME: return "The package's file name.  " X_EXT " is added to it.";
    case PG_X_RUN: {
        if (mi.stopping) return "Stopping, and taking back what was written...";
        mi_size(mi.done, a, sizeof a); mi_size(mi.total, b, sizeof b);
        const unsigned s = (unsigned)(mi.ms / 1000), pc = mi.total ? (unsigned)(mi.done * 100 / mi.total) : 0;
        snprintf(n, sizeof n, "%s %.44s\n%s %3u%%\n%s of %s   %u:%02u", mi.total && mi.done >= mi.total ? "Finishing" : xp.out ? "Packing" : "Unpacking", mi.what,
                 bar40(pc > 100 ? 100 : pc), pc > 100 ? 100 : pc, a, b, s / 60, s % 60);
        return n;
    }
    default: return "";
    }
}

#define X_SAVE 5000
static INT32 build_x_page(page_t p)
{
    switch (p) {
    case PG_X_FILE: {
        static const UINT8 icon[] = { [MF_UP] = UI_VMENU_ICON_UP, [MF_FOLDER] = UI_VMENU_ICON_FOLDER, [MF_DRIVE] = UI_VMENU_ICON_DRIVE, [MF_FILE] = UI_VMENU_ICON_FILE };
        INT32 cur = xp.out && mf_dir()[0] ? X_SAVE : 0;
        if (xp.out && mf_dir()[0]) { add_opt("Save in This Folder", NULL, FALSE, X_SAVE); mg.opt[0].icon = UI_VMENU_ICON_INSTALL; }
        for (int i = 0; i < mf_count(); i++) {
            const mf_row_t *f = mf_row(i);
            const BOOLEAN drive1 = f->kind == MF_DRIVE && i && mf_row(i - 1)->kind == MF_FOLDER;
            char l[96];
            size_t cut = strlen(f->name);
            if (cut > 90) for (cut = 90; cut && (f->name[cut] & 0xC0) == 0x80; ) cut--;
            snprintf(l, sizeof l, "%.*s%s", (int)cut, f->name, f->name[cut] ? "..." : "");
            add_opt(f->kind == MF_UP ? "Up One Folder" : l, f->info, xp.out && f->kind == MF_FILE, i);
            opt_t *o = &mg.opt[mg.nopt - 1];
            o->icon = icon[f->kind];
            o->rule = drive1 || (i == 0 && mg.nopt == 2);
            o->more = f->kind == MF_FOLDER || f->kind == MF_DRIVE;
        }
        if (!mg.nopt) add_opt("(no drives found)", NULL, TRUE, -1);
        return cur;
    }
    case PG_X_MACH: case PG_X_MEDIA:
        if (mi.job != MI_IDLE) return -1;
        if (mi.failed) { add_opt("Back", NULL, FALSE, 1001); return 1001; }
        if (p == PG_X_MACH) add_mach_opts(); else add_media_opts();
        add_opt(xp.out || (p == PG_X_MACH && mi.nmedia) ? "Next" : "Import", NULL, FALSE, 1000);
        mg.opt[mg.nopt - 1].gap = mg.nopt > 1;
        return 1000;
    case PG_X_RUN:
        add_opt(mi.stopping ? "Please Wait" : "Cancel", NULL, FALSE, 0);
        return 0;
    default: return -1;
    }
}

static void x_goto_row(int row)                            /* after another folder: its rows, with this one selected */
{
    build_page(mg.pg);                                     /* PG_X_FILE · PG_MEDIA_FILE (§os-preset) */
    if (row < 0) return;
    for (int i = 0; i < mg.nopt; i++) if (mg.opt[i].val == row && !mg.opt[i].off) mg.osel = i;
}

static void x_run(void)
{
    if (!(xp.out ? mi_export : mi_import)(ins_tool(), mg.install, xp.file)) { x_refuse("osa-install did not start."); return; }
    mg.nback = 0;
    mg.pg = PG_X_RUN; mg.status[0] = 0;
    build_page(PG_X_RUN);
}

static void x_commit(const opt_t *o)
{
    switch (mg.pg) {
    case PG_X_FILE: {
        if (o->val == X_SAVE) { go(PG_X_NAME); break; }
        const mf_row_t *f = mf_row(o->val);
        if (!f) break;
        mg.status[0] = 0;
        if (f->kind == MF_FILE) {
            const char *d = mf_dir();
            snprintf(xp.file, sizeof xp.file, "%s%s%s", d, d[strlen(d) - 1] == '/' ? "" : "/", f->name);
            if (!mi_pkg_list(ins_tool(), mg.install, xp.file)) { x_refuse("osa-install did not start."); break; }
            go(PG_X_MACH);
            break;
        }
        const int row = mf_enter(o->val);
        if (row < 0) { x_refuse("It cannot be opened."); break; }
        if (xp.out && mf_dir()[0]) build_page(PG_X_FILE); else x_goto_row(row);
        break;
    }
    case PG_X_MACH: case PG_X_MEDIA: {
        if (o->val == 1001) { go_back(); break; }
        if (o->val < 1000) { toggle_pick(mg.pg == PG_X_MACH ? &mi.mach[o->val].pick : &mi.media[o->val].pick); break; }
        if (mg.pg == PG_X_MACH && mi.nmedia) { go(PG_X_MEDIA); break; }
        if (!x_picked()) { x_refuse("Nothing is selected.  Enter on a line selects it."); break; }
        if (!xp.out) {
            BOOLEAN holes;
            if (mi_need(TRUE) + (256ull << 20) > mgr_vol_free_mb(mg.install, &holes) << 20) { x_refuse("That does not fit here.  Leave something out (Enter on a line)."); break; }
            x_run();
            break;
        }
        if (!xp.name[0]) {                                 /* one machine: its name */
            const char *one = "OS Adapter Machines";
            for (int i = 0; i < mi.nmach && ins_picked() == 1; i++) if (mi.mach[i].pick) one = mi.mach[i].name;
            snprintf(xp.name, sizeof xp.name, "%.*s", MGR_NAME_MAX, one);
        }
        mf_open(X_EXT);
        go(PG_X_FILE);
        break;
    }
    case PG_X_NAME: {
        const size_t e = strlen(X_EXT);
        size_t n = strlen(xp.name);
        if (n > e && !strcasecmp(xp.name + n - e, X_EXT)) xp.name[n -= e] = 0;             /* typed with it */
        if (!n || xp.name[0] == ' ' || xp.name[0] == '.' || xp.name[n - 1] == ' ' || xp.name[n - 1] == '.') {
            x_refuse(n ? "A name cannot start or end with a space or a dot." : "Type a name for the file."); break; }
        const char *d = mf_dir();
        snprintf(xp.file, sizeof xp.file, "%s%s%s" X_EXT, d, d[strlen(d) - 1] == '/' ? "" : "/", xp.name);
        if (!access(xp.file, F_OK) && strcmp(xp.armed, xp.file)) {
            snprintf(xp.armed, sizeof xp.armed, "%s", xp.file);
            x_refuse("That file is there already.  Enter again replaces it.");
            break;
        }
        x_run();
        break;
    }
    case PG_X_RUN: mi_cancel(); build_page(PG_X_RUN); break;
    default: break;
    }
}

static void x_ended(mi_job_t was)                          /* a job of ours is over */
{
    if (was == MI_MACHINES && xp.out && mg.pg == PG_X_MACH) {        /* the machine the bar was on; media only by choice */
        for (int i = 0; i < mi.nmach; i++) mi.mach[i].pick = !mi.mach[i].why[0] && !strcmp(mi.mach[i].name, mg.cur);
        for (int i = 0; i < mi.nmedia; i++) mi.media[i].pick = FALSE;
    }
    if (was != MI_EXPORTING && was != MI_IMPORTING) { if (is_x_page(mg.pg)) build_page(mg.pg); return; }
    mg.pg = PG_LIST; mg.nback = 0;
    clock_gettime(CLOCK_MONOTONIC, &x_over);
    char err[300] = "";
    if (mi.failed && !strcmp(mi.error, "cancelled")) snprintf(err, sizeof err, "%s was stopped.", xp.out ? "The export" : "The import");
    else if (mi.failed) snprintf(err, sizeof err, "Not %s: %.250s.", xp.out ? "exported" : "imported", mi.error);
    if (was == MI_EXPORTING) {
        if (err[0]) { x_refuse(err); return; }
        const char *b = strrchr(xp.file, '/');
        mg.status_info = TRUE;
        snprintf(mg.status, sizeof mg.status, "Exported as %.120s, in %.200s.", b ? b + 1 : xp.file, mf_where());
        return;
    }
    static mgr_machine_t old[MGR_MAX_MACHINES];
    const int nold = mg.n;
    int nnew = 0, first = -1;
    memcpy(old, mg.m, sizeof old);
    scan_machines();
    for (int i = 0; i < mg.n; i++) {
        BOOLEAN was_there = FALSE;
        for (int k = 0; k < nold; k++) was_there |= !strcmp(old[k].name, mg.m[i].name);
        if (was_there) continue;
        if (first < 0) first = i;
        nnew++;
    }
    if (first >= 0) mg.sel = first;                        /* (the machine rows come first, in mg.m's order) */
    if (nnew) mgr_write_machines_cfg(mg.install);
    if (err[0]) { if (nnew) snprintf(err + strlen(err), sizeof err - strlen(err), "  %d machine%s came in before that.", nnew, nnew == 1 ? "" : "s"); x_refuse(err); return; }
    mg.status_info = TRUE;
    if (nnew == 1)  snprintf(mg.status, sizeof mg.status, "Imported \"%s\".  Enter starts it.", mg.m[first].name);
    else if (nnew)  snprintf(mg.status, sizeof mg.status, "Imported %d machines.", nnew);
    else            snprintf(mg.status, sizeof mg.status, "Imported the images into the disk pool.");
}

/* the file list's own keys; the rest is every page's.  TRUE = taken */
static BOOLEAN x_file_key(UINT8 sc)
{
    if (sc == 0x4D && mg.nopt && mg.opt[mg.osel].more) { commit(); return TRUE; }          /* → */
    if (sc == 0x4B || sc == 0x0E) {                                                        /* ← · Backspace */
        const int row = mf_up();
        mg.status[0] = 0;
        if (row >= 0) x_goto_row(row);
        return TRUE;
    }
    int to = sc == 0x47 ? 0 : sc == 0x4F ? mg.nopt - 1 : sc == 0x49 ? mg.osel - 10 : sc == 0x51 ? mg.osel + 10 : -1000;   /* Home · End · PgUp · PgDn */
    if (to == -1000) return FALSE;
    const int by = sc == 0x4F || sc == 0x49 ? -1 : 1;
    if (to < 0) to = 0;
    if (to >= mg.nopt) to = mg.nopt - 1;
    for (int k = 0; k < 2; k++) for (int i = to; i >= 0 && i < mg.nopt; i += k ? -by : by) if (!mg.opt[i].off) { mg.osel = i; return TRUE; }
    return TRUE;
}

static void ins_tick(void)
{
    const mi_job_t was = mi.job;
    if (mg.pg == PG_LIST && mi.job == MI_IDLE) mf_close();         /* the drive looked at is let go */
    if (!mi_poll()) return;
    mg.dirty |= is_ins_page(mg.pg) || is_x_page(mg.pg);
    if (mi.job != MI_IDLE) return;
    if (was == MI_PKG_CLEAN) return;
    if (is_x_page(mg.pg)) { x_ended(was); mg.dirty = TRUE; return; }
    if (was == MI_INSTALLING) { mg.pg = PG_INS_END; mg.nback = 0; build_page(mg.pg); }
    else if (was == MI_FORGETTING) { mi.forgot = !mi.failed; if (mg.pg == PG_INS_END) build_page(mg.pg); }
    else if (was == MI_VOLUMES && mg.pg == PG_INS_VOL) {
        int at = -1, k = 0;                                 /* §ins-change — installed already: say so and ask, no disk to choose */
        for (int i = 0; i < mi.nvol; i++) if (mi.vol[i].installed) { at = i; k++; }
        if (k == 1) { mi.cur = mi.old = at; mg.pg = PG_INS_THERE; }
        build_page(mg.pg);
    }
    else if (was == MI_MACHINES && mg.pg == PG_INS_MACH) build_page(mg.pg);
}

static void build_page(page_t p)
{
    mg.nopt = 0; mg.osel = 0;
    const devspec_machine_t *m = nw_board();
    INT32 cur = -1;
    char a[64];
    switch (p) {
    case PG_SETUPTYPE:
        add_opt("Set It Up for an Operating System", NULL, FALSE, 1);
        add_opt("Choose the Hardware Manually", NULL, FALSE, 0);
        cur = nw_custom ? 0 : 1;
        break;
    case PG_OS:
        for (int i = 0; i < DEVSPEC_OSPRESET_COUNT; i++) {
            const devspec_ospreset_t *o = &devspec_ospresets[i];
            const BOOLEAN gone = o->freedos && !mgr_freedos_bytes();
            add_opt(o->label, gone ? "not in this install" : o->info, gone, i);
        }
        cur = nw_os >= 0 ? nw_os : 0;
        break;
    case PG_MEDIA: {
        const BOOLEAN fl = nw_os >= 0 && devspec_ospresets[nw_os].floppy;
        const char *nm = mg.nw.media_ref[0] ? (strrchr(mg.nw.media_ref, '/') ? strrchr(mg.nw.media_ref, '/') + 1 : mg.nw.media_ref) : NULL;
        add_opt("None", "start from the hard disk", FALSE, MGR_MEDIA_NONE);
        for (int k = 0; k < 2; k++) {
            if ((k == 0) == fl) add_opt("Floppy Image...", mg.nw.media == MGR_MEDIA_FLOPPY && nm ? nm : "a boot floppy - drive A:", FALSE, MGR_MEDIA_FLOPPY);
            else                add_opt("CD Image...", mg.nw.media == MGR_MEDIA_CD && nm ? nm : "an installation CD", FALSE, MGR_MEDIA_CD);
            mg.opt[mg.nopt - 1].more = TRUE;
        }
        cur = mg.nw.media != MGR_MEDIA_NONE ? (INT32)mg.nw.media : fl ? MGR_MEDIA_FLOPPY : MGR_MEDIA_CD;
        break;
    }
    case PG_MEDIA_FILE: {
        static const UINT8 icon[] = { [MF_UP] = UI_VMENU_ICON_UP, [MF_FOLDER] = UI_VMENU_ICON_FOLDER, [MF_DRIVE] = UI_VMENU_ICON_DRIVE, [MF_FILE] = UI_VMENU_ICON_FILE };
        for (int i = 0; i < mf_count(); i++) {
            const mf_row_t *f = mf_row(i);
            const BOOLEAN drive1 = f->kind == MF_DRIVE && i && mf_row(i - 1)->kind == MF_FOLDER;
            size_t cut = strlen(f->name);
            if (cut > 90) for (cut = 90; cut && (f->name[cut] & 0xC0) == 0x80; ) cut--;
            snprintf(a, sizeof a, "%.*s%s", (int)(cut > 60 ? 60 : cut), f->name, f->name[cut] || cut > 60 ? "..." : "");
            add_opt(f->kind == MF_UP ? "Up One Folder" : a, f->info, FALSE, i);
            opt_t *o = &mg.opt[mg.nopt - 1];
            o->icon = icon[f->kind];
            o->rule = drive1 || (i == 0 && mg.nopt == 2);
            o->more = f->kind == MF_FOLDER || f->kind == MF_DRIVE;
        }
        if (!mg.nopt) add_opt("(no drives found)", NULL, TRUE, -1);
        cur = 0;
        break;
    }
    case PG_CLASS:
        for (int c = 0; c < DEVSPEC_CLASS_COUNT; c++) {
            const devspec_mclass_t *mc = &devspec_mclasses[c];
            add_opt(mc->label, mc->board >= 0 ? mc->info : "not yet", mc->board < 0, c);
        }
        cur = mg.nw.mclass;
        break;
    case PG_PARAVIRT:
        add_opt("No", "devices of the period", FALSE, 0);
        add_opt("Yes", "VirtIO on, VM-standard cards", FALSE, 1);
        cur = mg.nw.paravirt ? 1 : 0;
        break;
    case PG_RAM: {
        /* §new-defaults — the class's own size is marked: what a top PC of its year had */
        char top[48];
        snprintf(top, sizeof top, "suggested - a top %s", nw_class()->top);
        for (UINT8 i = 0; i < m->nram; i++) {
            size_text(m->ram_mb[i], a, sizeof a);
            add_opt(a, m->ram_mb[i] == nw_class()->ram_mb ? top : NULL, FALSE, m->ram_mb[i]);
        }
        cur = (INT32)mg.nw.ram_mb;
        break;
    }
    case PG_VIDEO:
        for (UINT8 d = 1; d < DEV_COUNT; d++)
            if (devspec_devs[d].cls == DEVCLS_VIDEO && !devspec_devs[d].hidden && DEVSPEC_DEV_FITS(nw_board(), d)
                && (mg.nw.paravirt || !devspec_devs[d].paravirt))
                add_opt(devspec_devs[d].label,
                        mg.nw.paravirt && d == nw_class()->pv_video ? "suggested - Win9x, XP, Linux"
                        : !(mg.nw.paravirt && nw_class()->pv_video) && d == nw_class()->video_dev ? "suggested - a card of the period"
                        : NULL, FALSE, d);
        cur = mg.nw.video_dev;
        break;
    case PG_SOUND:
        add_opt("None", nw_onboard_audio() ? "the board's own CT5880 sound stays on" : NULL, FALSE, DEV_NONE);
        for (UINT8 d = 1; d < DEV_COUNT; d++)
            if (devspec_devs[d].cls == DEVCLS_SOUND && DEVSPEC_DEV_FITS(nw_board(), d)) add_opt(devspec_devs[d].label, NULL, FALSE, d);
        cur = mg.nw.sound_dev;
        break;
    case PG_YEAR:                                   /* §class-clock (2026-12-27 user) */
        snprintf(a, sizeof a, "Year %u", (unsigned)nw_class()->year);
        add_opt(a, "suggested - today's date in that year", FALSE, nw_class()->year);
        add_opt("Current Time", "for new software and secure sites", FALSE, 0);
        cur = mg.nw.clock_year;
        break;
    case PG_DISK:
        add_opt("New disk image", NULL, FALSE, MGR_DISK_IMAGE);
        add_opt("Physical disk (passthrough)", NULL, FALSE, MGR_DISK_PASS);
        add_opt("No hard disk", NULL, FALSE, MGR_DISK_NONE);
        cur = mg.nw.disk;
        break;
    case PG_SIZE: {
        /* §disk-sizes (2026-12-05 user) — the class's own list (drives of its years, one screen),
         * + a typed size not in it (chosen earlier) · then «Other size...» to type one. */
        mg.size_armed = 0;
        const devspec_mclass_t *k = nw_class();
        UINT32 sizes[DEVSPEC_DISK_SIZES_MAX + 1]; UINTN ns = 0;
        BOOLEAN typed = mg.nw.disk_mb != 0;
        for (UINTN i = 0; i < k->ndisk_sizes; i++) {
            if (typed && mg.nw.disk_mb < k->disk_sizes[i]) { sizes[ns++] = mg.nw.disk_mb; typed = FALSE; }
            if (k->disk_sizes[i] == mg.nw.disk_mb) typed = FALSE;
            sizes[ns++] = k->disk_sizes[i];
        }
        if (typed) sizes[ns++] = mg.nw.disk_mb;
        /* Larger than the volume can hold → shown, not offered.  A sparse image would
         * be made, but the guest filling it would then fill the host volume. */
        BOOLEAN sparse;
        UINT64 room = vol_free_mb(&sparse);
        room = room > VOL_RESERVE_MB ? room - VOL_RESERVE_MB : 0;
        for (UINTN i = 0; i < ns; i++) {
            size_text(sizes[i], a, sizeof a);
            BOOLEAN fits = sizes[i] <= room;
            /* the FAT notes are for DOS / Win9x classes — an XP class formats NTFS */
            const char *why = !nw_class()->fat_notes ? NULL
                            : sizes[i] > 2048 ? "FAT32 or several partitions" : sizes[i] == 2048 ? "the largest FAT16 drive" : NULL;
            char info[48];
            if (fits && sizes[i] == nw_class()->disk_mb)        /* §new-defaults — the class's own size */
                snprintf(info, sizeof info, "suggested%s%s", why ? " - " : "", why ? why : "");
            add_opt(a, !fits ? "not enough free space" : sizes[i] == nw_class()->disk_mb ? info : why,
                    !fits, (INT32)sizes[i]);
        }
        add_opt("Other size...", NULL, FALSE, -1);
        mg.opt[mg.nopt - 1].gap = TRUE;
        cur = (INT32)mg.nw.disk_mb;
        /* the chosen size does not fit this volume: the largest that does and is not bigger */
        if ((UINT64)mg.nw.disk_mb > room)
            for (UINTN i = 0; i < ns; i++)
                if (sizes[i] <= room && sizes[i] <= mg.nw.disk_mb) cur = (INT32)sizes[i];
        break;
    }
    case PG_PASS:
        mg.pass_armed = -1;
        if (!mg.storage_scanned) { vmm_attach_storage_host(); mg.storage_scanned = TRUE; }
        for (UINTN i = 0; i < host_disk_count() && mg.nopt < OPT_MAX; i++) {
            host_disk_t *hd = host_disk_get(i);
            if (!hd || !hd->present || hd->is_host_disk || hd->is_guest_image) continue;
            char why[96] = "", nm[64], sz[24];
            BOOLEAN busy = host_disk_host_in_use(hd, why, sizeof why);
            host_disk_text(hd, nm, sizeof nm);
            size_text((hd->total_sectors * 512) >> 20, sz, sizeof sz);
            char info[64], whyw[320], brief[40];
            /* §pass-warn: a GPT / too-big disk for this class says so (Enter twice to use it) */
            const char *risk = busy ? NULL : pass_warn(nw_class(), hd, FALSE, whyw, sizeof whyw, brief, sizeof brief);
            snprintf(info, sizeof info, "%s%s%s", sz, busy ? "  in use" : risk ? "  " : "", risk ? brief : "");
            add_opt(nm, info, busy, (INT32)i);
        }
        if (!mg.nopt) add_opt("(no other disks on this computer)", NULL, TRUE, -1);
        cur = mg.nw.pass_hd;
        break;
    case PG_FREEDOS: {
        UINT64 fb = mgr_freedos_bytes();
        BOOLEAN fits = fb && fb <= ((UINT64)mg.nw.disk_mb << 20);
        char info[48] = "ready to use";
        if (!fb)        snprintf(info, sizeof info, "not in this install");
        else if (!fits) { size_text(fb >> 20, a, sizeof a); snprintf(info, sizeof info, "needs a %.24s disk", a); }
        add_opt("Install FreeDOS 1.4", info, !fits, 1);
        add_opt("Leave the disk empty", "install an OS from CD or floppy", FALSE, 0);
        cur = fits && mg.nw.freedos ? 1 : 0;
        break;
    }
    case PG_MACHINE: {
        BOOLEAN hid = mgr_machine_hidden(mg.install, mg.cur);
        if (machine_runs(mg.cur)) {                         /* §multi — its folder is in use: the rest after it is off */
            add_opt(remote() ? "Show Its Window" : "Go to It", NULL, FALSE, 7);
            add_opt("Turn It Off", NULL, FALSE, 8);
            add_opt("Change Its Settings (Setup)", "turn it off first", TRUE, 2);
            add_opt("Rename It", "turn it off first", TRUE, 3);
            add_opt("Make a Copy (Clone)", "turn it off first", TRUE, 6);
            add_opt(hid ? "Show in the Boot Menu" : "Hide from the Boot Menu", "turn it off first", TRUE, 4);
            if (remote()) add_opt(SHORTCUT_LABEL, NULL, FALSE, 9);
            add_opt("Remove This Machine", "turn it off first", TRUE, 5);
            add_opt("Back to the Machine List", NULL, FALSE, 0);
            cur = 7;
            break;
        }
        /* §mgr-wording (2026-11-19 user): say what each one does — no «...» */
        add_opt("Start This Machine", NULL, FALSE, 1);
        add_opt("Change Its Settings (Setup)", "board, devices, disks", FALSE, 2);
        add_opt("Rename It", NULL, FALSE, 3);
        add_opt("Make a Copy (Clone)", "shares the hard disks", FALSE, 6);
        add_opt(hid ? "Show in the Boot Menu" : "Hide from the Boot Menu",
                hid ? "hidden from GRUB now" : "shown in GRUB now", FALSE, 4);
        if (remote()) add_opt(SHORTCUT_LABEL, NULL, FALSE, 9);
        add_opt("Remove This Machine", "asks about its disks", FALSE, 5);
        add_opt("Back to the Machine List", NULL, FALSE, 0);
        cur = 1;
        break;
    }
    case PG_TURNOFF:
        mg.off_knows = off_known();
        if (mg.off_knows) add_opt("Shut Down", NULL, FALSE, 2);
        add_opt(mg.off_knows ? "Turn Off Now" : "Turn Off", NULL, FALSE, 1);
        add_opt("Cancel", NULL, FALSE, 0);
        cur = 0;
        break;
    case PG_OFFWAIT:
        add_opt("Back", "it goes on shutting down", FALSE, 0);
        cur = 0;
        break;
    case PG_OFFASK:
        add_opt("Turn Off Now", NULL, FALSE, 1);
        add_opt("Cancel", NULL, FALSE, 0);
        cur = 0;
        break;
    case PG_CORES:
        add_opt("Start Anyway", NULL, FALSE, 1);
        add_opt("Cancel", NULL, FALSE, 0);
        cur = 0;
        break;
    case PG_NOSTART:
        add_opt("Close", NULL, FALSE, 0);
        cur = 0;
        break;
    case PG_REMOVE: {
        /* §pool-refs (DESIGN-INSTALL-LAYOUT.md §지우기) — its disks stay in the pool unless
         * asked; only the ones no other machine names can go with it. */
        mg.nrm = mgr_machine_pool_disks(mg.install, mg.cur, mg.rm, sizeof mg.rm / sizeof mg.rm[0]);
        mg.nrm_own = 0;
        for (UINTN i = 0; i < mg.nrm; i++) if (!mg.rm[i].users) mg.nrm_own++;
        add_opt("Cancel", NULL, FALSE, 0);
        add_opt(mg.nrm_own ? "Remove the machine, keep its disks" : "Remove the machine", NULL, FALSE, 1);
        if (mg.nrm_own) {
            snprintf(a, sizeof a, "Remove the machine and delete %u disk%s",
                     (unsigned)mg.nrm_own, mg.nrm_own == 1 ? "" : "s");
            add_opt(a, NULL, FALSE, 2);
        }
        cur = 0;
        break;
    }
    case PG_INS_VOL: case PG_INS_THERE: case PG_INS_MACH: case PG_INS_MEDIA: case PG_INS_SUM: case PG_INS_RUN: case PG_INS_END:
        cur = build_ins_page(p);
        break;
    case PG_X_FILE: case PG_X_MACH: case PG_X_MEDIA: case PG_X_NAME: case PG_X_RUN:
        cur = build_x_page(p);
        break;
    case PG_SETTINGS: case PG_HK_CATS: case PG_HK_LIST: case PG_HK_KEY:
    case PG_VCAP: case PG_DISPLAY: case PG_CLOCK: case PG_PREF_PICK:
        cur = build_settings_page(p);
        break;
    case PG_HOST:
        for (int hs = HS_MON1; hs <= HS_WIN; hs++) {
            if (hs == HS_VOL && !host_vol_ours()) continue;   /* the desktop's volume */
            if (hs == HS_CLOCK && remote()) continue;     /* a window has this desktop's clock */
            if (hs == HS_WIN && !remote()) continue;      /* §remote-win — bare metal fills the real monitor */
            hs_value(hs, a, sizeof a);
            add_opt(hs_names[hs], a, FALSE, hs);
        }
        add_opt("Back", NULL, FALSE, 0);
        mg.opt[mg.nopt - 1].gap = TRUE;                 /* as on the other Settings pages */
        cur = mg.hrow ? mg.hrow : HS_MON1;
        break;
    case PG_HOST_PICK:
        cur = build_host_pick();
        break;
    case PG_UPDATE:
        switch (su_state()) {
        case SU_AVAILABLE: case SU_FAILED:
            snprintf(a, sizeof a, su_state() == SU_FAILED ? "Try Again" : "Update to %s", su_version());
            add_opt(a, NULL, FALSE, 1);
            add_opt("Not Now", NULL, FALSE, 0);
            cur = 1;
            break;
        default:
            add_opt("Back to the Machine List", NULL, FALSE, 0);
            cur = 0;
        }
        break;
    case PG_SUMMARY:
        add_opt("Create Machine", NULL, FALSE, 1);
        add_opt("Back", NULL, FALSE, 0);
        cur = 1;
        break;
    default:
        break;
    }
    for (int i = 0; i < mg.nopt; i++) if (mg.opt[i].val == cur && !mg.opt[i].off) mg.osel = i;
    while (mg.osel < mg.nopt && mg.opt[mg.osel].off) mg.osel++;
    if (mg.osel >= mg.nopt) mg.osel = 0;
}

static void go(page_t p)
{
    if (mg.pg != PG_LIST && mg.nback < (int)(sizeof mg.back / sizeof mg.back[0])) mg.back[mg.nback++] = mg.pg;
    mg.pg = p;
    mg.status[0] = 0;
    build_page(p);
}

static UINT64 off_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (UINT64)t.tv_sec * 1000 + (UINT64)t.tv_nsec / 1000000;
}
#define MGR_OFF_WAIT_MS 30000                                /* as the switcher's OFF_WAIT_MS */
/* PG_OFFWAIT: the seconds · it does not know the button, or half a minute went by: ask again */
static void off_wait_tick(void)
{
    if (mg.pg == PG_TURNOFF && off_known() != mg.off_knows) { build_page(mg.pg); mg.dirty = TRUE; return; }   /* it started (ended) its OS meanwhile */
    if (mg.pg != PG_OFFWAIT) return;
    char d[700];
    uint32_t pid = 0;
    run_prog_t p[32];
    machine_dir(mg.cur, d, sizeof d);
    if (runreg_state(d, &pid) != RUN_ON) return;            /* (run_poll goes back) */
    BOOLEAN deaf = FALSE;
    for (int i = 0, n = runreg_programs(p, 32); i < n; i++) if (p[i].pid == pid) deaf = p[i].button == 2;
    const UINT64 dt = off_now() - mg.off_ms;
    if (deaf || dt > MGR_OFF_WAIT_MS) { mg.pg = PG_OFFASK; build_page(mg.pg); mg.dirty = TRUE; return; }
    if (dt / 1000 != mg.off_sec) { mg.off_sec = (UINT32)(dt / 1000); mg.dirty = TRUE; }
}

static void go_back(void)
{
    if (mg.launch_only) { mg.act = ACT_POWER; return; }     /* §mgr-start — there is no Manager behind it */
    if (mg.pg == PG_X_RUN) return;
    if (mg.pg == PG_INS_RUN) return;                       /* installing: only its Cancel row stops it */
    if (mg.pg == PG_INS_END) mg.nback = 0;
    mg.status[0] = 0;
    if (!mg.nback) { mg.pg = PG_LIST; return; }
    mg.pg = mg.back[--mg.nback];
    build_page(mg.pg);
}

/* §new-defaults (2026-11-19 user) — most people take the defaults and need not know the
 * period's hardware, so every default after the class comes from the class: memory and
 * disk = a top PC of its year (devspec CLASSES), cards = its board's slot defaults. */
/* The board's default device for the first slot of a class (DEV_NONE: no such slot). */
static UINT8 nw_slot_default(UINT8 cls)
{
    const devspec_machine_t *m = nw_board();
    for (UINT8 i = 0; i < m->nslots; i++)
        if (m->slots[i].cls == cls) return m->slots[i].def_dev;
    return DEV_NONE;
}

static void apply_class_defaults(UINT8 c)
{
    mg.nw.mclass = c;
    const devspec_machine_t *m = nw_board();
    mg.nw.ram_mb    = nw_class()->ram_mb;
    mg.nw.disk_mb   = nw_class()->disk_mb;
    mg.nw.video_dev = DEV_STD;
    mg.nw.sound_dev = DEV_NONE;
    mg.nw.paravirt  = FALSE;
    mg.nw.clock_year = nw_class()->year;
    for (UINT8 i = 0; i < m->nslots; i++) {
        if (m->slots[i].cls == DEVCLS_VIDEO && m->slots[i].def_dev) mg.nw.video_dev = m->slots[i].def_dev;
        if (!strcmp(m->slots[i].name, "sound1"))        mg.nw.sound_dev = m->slots[i].def_dev;
    }
    if (nw_class()->video_dev) mg.nw.video_dev = nw_class()->video_dev;   /* a card of the period, not «std» */
    mg.nw.addon_dev = nw_slot_default(DEVCLS_ADDON3D);
    mg.nw.nic_dev   = nw_slot_default(DEVCLS_NIC);
}

/* §nm-pv (2026-12-05 user) — «Paravirtual Devices»: Yes puts the class's VM-world defaults in place
 * of the period ones (devspec CLASSES pv_*); No puts the period ones back.  Memory and disk stay. */
static void apply_paravirt(BOOLEAN on)
{
    const devspec_mclass_t *c = nw_class();
    mg.nw.paravirt  = on && nw_pv_offered();
    mg.nw.video_dev = c->video_dev ? c->video_dev : nw_slot_default(DEVCLS_VIDEO);
    mg.nw.addon_dev = nw_slot_default(DEVCLS_ADDON3D);
    mg.nw.nic_dev   = nw_slot_default(DEVCLS_NIC);
    if (!mg.nw.paravirt) return;
    if (c->pv_video)   mg.nw.video_dev = c->pv_video;
    if (c->pv_addon3d) mg.nw.addon_dev = c->pv_addon3d;
    if (c->pv_nic)     mg.nw.nic_dev   = c->pv_nic;
}

/* §os-preset — the OS's machine: its class's defaults, then what the preset changes.  C: = a new image
 * (FreeDOS on it for FreeDOS); FALSE + status when its disk does not fit this volume. */
static BOOLEAN apply_os_preset(int i)
{
    const devspec_ospreset_t *o = &devspec_ospresets[i];
    apply_class_defaults(o->mclass);
    if (o->ram_mb)    mg.nw.ram_mb    = o->ram_mb;
    if (o->disk_mb)   mg.nw.disk_mb   = o->disk_mb;
    if (o->video_dev) mg.nw.video_dev = o->video_dev;
    if (o->sound_dev) mg.nw.sound_dev = o->sound_dev;
    if (o->now)       mg.nw.clock_year = 0;
    mg.nw.disk    = MGR_DISK_IMAGE;
    mg.nw.freedos = o->freedos;
    if (o->freedos) { mg.nw.media = MGR_MEDIA_NONE; mg.nw.media_ref[0] = 0; }
    BOOLEAN sparse;
    UINT64 room = vol_free_mb(&sparse);
    room = room > VOL_RESERVE_MB ? room - VOL_RESERVE_MB : 0;
    /* §preset-fit — the class's size (80 GB for the Pentium 4) on a 64 GB USB: the largest of its list within half of
     * the room, not the largest that fits — exFAT has every byte written now (§image-fill), and the volume is for more
     * than this disk.  Hardly any room: the smallest, if it fits.  A size the preset names is what its OS was checked on
     * and stays. */
    if ((UINT64)mg.nw.disk_mb > room && !o->disk_mb) {
        const devspec_mclass_t *k = nw_class();
        UINT32 mb = k->disk_sizes[0];
        for (UINTN n = 0; n < k->ndisk_sizes; n++)
            if (k->disk_sizes[n] <= room / 2) mb = k->disk_sizes[n];
        if (mb <= room && (!o->freedos || mgr_freedos_bytes() <= (UINT64)mb << 20)) mg.nw.disk_mb = mb;
    }
    if ((UINT64)mg.nw.disk_mb > room) {
        char a[24];
        size_text(mg.nw.disk_mb, a, sizeof a);
        mg.status_info = FALSE;
        snprintf(mg.status, sizeof mg.status, "Its %s hard disk does not fit here.  Go back and use \"Choose the Hardware Manually\" for a smaller one.", a);
        return FALSE;
    }
    if (!mg.nw.disk_name[0]) {
        char pool[600];
        snprintf(pool, sizeof pool, "%s/disks", mg.install);
        mgr_default_disk_name(pool, mg.nw.name, 'C', mg.nw.disk_name, sizeof mg.nw.disk_name);
    }
    return TRUE;
}

/* A host path with «/» between its parts and none at the end (its length): Windows' realpath gives «D:\a\b» and «D:\»
 * (host/win/compat.c · _fullpath).  Windows paths match without regard to case. */
static size_t slash_path(char *s)
{
    size_t n;
    for (char *c = s; *c; c++) if (*c == '\\') *c = '/';
    for (n = strlen(s); n && s[n - 1] == '/'; ) s[--n] = 0;
    return n;
}
#ifdef _WIN32
#define PATH_NCMP strncasecmp
#else
#define PATH_NCMP strncmp
#endif

/* §os-preset — a file of this computer as the machine names it (fs/volume_ref.h): «pool:/…» in the disk pool, else the
 * volume it lies on (gpt: · mbr:), found among the volumes the machine sees.  FALSE + why: none of them holds it. */
static BOOLEAN media_ref_of(const char *file, char *out, UINTN cap, char *why, UINTN wcap)
{
    char real[4096], pool[4096], p[600];
    struct stat st;
    if (!realpath(file, real) || stat(real, &st) != 0) { snprintf(why, wcap, "It cannot be read."); return FALSE; }
    slash_path(real);
    snprintf(p, sizeof p, "%s/disks", mg.install);
    if (realpath(p, pool)) {
        const size_t pl = slash_path(pool);
        if (!PATH_NCMP(real, pool, pl) && real[pl] == '/') { snprintf(out, cap, "pool:%s", real + pl); return TRUE; }
    }
    if (!mg.storage_scanned) { vmm_attach_storage_host(); mg.storage_scanned = TRUE; }
    fs_volume_init();
    BOOLEAN held;
    if (media_place_ref_of(real, out, cap, &held)) return TRUE;
    if (!held) serial_printf("[manager] media %a: no volume the machine sees holds it\n", real);
    snprintf(why, wcap, "A machine cannot reach the drive it is on.  Copy it into the OS Adapter folder or onto a USB drive.");
    return FALSE;
}

static void media_goto_row(int row)
{
    build_page(mg.pg);
    if (row < 0) return;
    for (int i = 0; i < mg.nopt; i++) if (mg.opt[i].val == row && !mg.opt[i].off) mg.osel = i;
}

static void wizard_start(void)
{
    memset(&mg.nw, 0, sizeof mg.nw);
    apply_class_defaults(DEVSPEC_CLASS_DEFAULT);        /* devspec DEFAULT_CLASS (a ready one — check) */
    mg.nw.disk = MGR_DISK_IMAGE;
    mg.nw.freedos = TRUE;
    mg.nw.pass_hd = -1;
    nw_os = -1; nw_custom = FALSE;
    mg.nback = 0;
    mg.pg = PG_LIST;
    go(PG_NAME);
}

/* The page's choice into mg.nw, then the next page. */
/* §self-update — the list's status line says where an update stands (not a question: PG_UPDATE asks) */
static void update_status_line(void)
{
    switch (su_state()) {
    case SU_RUNNING:
        mg.status_info = TRUE;
        snprintf(mg.status, sizeof mg.status, "Downloading OS Adapter %s: %u of %u MB.", su_version(), su_progress_mb(), su_size_mb());
        break;
    case SU_READY:
        mg.status_info = TRUE;
        snprintf(mg.status, sizeof mg.status, "OS Adapter %s is ready - it starts from the next start.", su_version());
        break;
    default:
        break;
    }
}

static void commit(void)
{
    const opt_t *o = mg.nopt ? &mg.opt[mg.osel] : NULL;
    if (!is_field_page(mg.pg) && (!o || o->off)) return;
    char err[160] = "";
    switch (mg.pg) {
    case PG_UPDATE:
        if (o->val == 1) {
            if (su_start() != 0) { mg.status_info = FALSE; snprintf(mg.status, sizeof mg.status, "Could not start the download."); }
            build_page(PG_UPDATE);
        } else {
            if (su_state() == SU_AVAILABLE) su_dismiss();          /* «not now»: no more asking this session */
            mg.pg = PG_LIST; mg.nback = 0; mg.status[0] = 0;
            update_status_line();
        }
        return;
    case PG_MACHINE:
        switch (o->val) {
        case 1: mg.act = ACT_START; break;
        case 7: run_show(mg.cur); break;
        case 8: go(PG_TURNOFF); break;
        case 2: mg.act = ACT_SETTINGS; break;
        case 3: snprintf(mg.nw.name, sizeof mg.nw.name, "%.40s", mg.cur); go(PG_RENAME); break;
        case 4:
            if (EFI_ERROR(mgr_set_hidden(mg.install, mg.cur, !mgr_machine_hidden(mg.install, mg.cur))))
                snprintf(mg.status, sizeof mg.status, "Cannot write MACHINE.INI.");
            else {
                mg.status_info = TRUE;
                snprintf(mg.status, sizeof mg.status, mgr_machine_hidden(mg.install, mg.cur)
                         ? "Hidden from the GRUB menu.  Start it from here." : "Shown in the GRUB menu again.");
            }
            snprintf(mg.select_after, sizeof mg.select_after, "%s", mg.cur);
            scan_machines();
            build_page(PG_MACHINE);
            mg.osel = 4;                            /* stays on Hide / Show */
            break;
        case 5: go(PG_REMOVE); break;
        case 9: {                                   /* §shortcut */
            char why[160] = "";
            mg.status_info = shortcut_make(mg.install, mg.cur, why, sizeof why) != 0;
#ifdef _WIN32
            if (mg.status_info) snprintf(mg.status, sizeof mg.status, "A shortcut to \"%.60s\" is on the desktop.", mg.cur);
#else
            if (mg.status_info) snprintf(mg.status, sizeof mg.status, "\"%.60s\" is in the applications list now.", mg.cur);
#endif
            else snprintf(mg.status, sizeof mg.status, "That did not work: %.150s", why);
            break;
        }
        case 6: {                                   /* §clone — "<name> 2", "<name> 3" … */
            char why[96];
            for (int k = 2; k < 100; k++) {
                snprintf(mg.nw.name, sizeof mg.nw.name, "%.36s %d", mg.cur, k);
                if (mgr_name_ok(mg.install, mg.nw.name, why, sizeof why)) break;
            }
            go(PG_CLONE);
            break;
        }
        default: go_back(); break;
        }
        break;
    case PG_TURNOFF: case PG_OFFASK: {
        char d[700];
        uint32_t pid = 0;
        machine_dir(mg.cur, d, sizeof d);
        if (mg.pg == PG_TURNOFF && o->val && off_known() != mg.off_knows) { build_page(mg.pg); break; }   /* the rows were for another state */
        if (o->val == 2 && runreg_state(d, &pid) == RUN_ON && runreg_button(pid)) {
            mg.off_ms = off_now(); mg.off_sec = 0;
            mg.pg = PG_OFFWAIT;                     /* in this page's place: back = the machine's */
            build_page(mg.pg);
            break;
        }
        if (o->val == 1) runreg_request(d, RUN_REQ_OFF);
        go_back();
        break;
    }
    case PG_OFFWAIT: go_back(); break;
    case PG_CORES: {
        const BOOLEAN yes = o->val != 0;
        if (mg.launch_only && yes) { mg.pg = PG_LIST; mg.nback = 0; }
        else go_back();
        if (yes) { mg.cores_ok = TRUE; mg.act = ACT_START; }
        break;
    }
    case PG_NOSTART: go_back(); break;
    case PG_RENAME:
        if (now_runs()) return;
        if (EFI_ERROR(mgr_rename(mg.install, mg.cur, mg.nw.name, err, sizeof err))) {
            snprintf(mg.status, sizeof mg.status, "%s", err[0] ? err : "Could not rename the machine.");
            return;
        }
        if (remote()) shortcut_rename(mg.install, mg.cur, mg.nw.name);
        snprintf(mg.cur, sizeof mg.cur, "%.40s", mg.nw.name);
        snprintf(mg.select_after, sizeof mg.select_after, "%s", mg.cur);
        scan_machines();
        go_back();                                  /* the machine menu, under its new name */
        mg.status_info = TRUE;
        snprintf(mg.status, sizeof mg.status, "Renamed.");
        break;
    case PG_CLONE:
        if (EFI_ERROR(mgr_clone(mg.install, mg.cur, mg.nw.name, err, sizeof err))) {
            snprintf(mg.status, sizeof mg.status, "%s", err[0] ? err : "Could not clone the machine.");
            return;
        }
        snprintf(mg.select_after, sizeof mg.select_after, "%s", mg.nw.name);
        scan_machines();
        mg.pg = PG_LIST; mg.nback = 0;
        mg.status_info = TRUE;
        snprintf(mg.status, sizeof mg.status, "Cloned \"%.30s\" as \"%.30s\" - it shares the hard disks.", mg.cur, mg.nw.name);
        break;
    case PG_REMOVE:
        if (!o->val) { go_back(); break; }
        if (now_runs()) return;
        if (EFI_ERROR(mgr_remove(mg.install, mg.cur, err, sizeof err))) {
            snprintf(mg.status, sizeof mg.status, "%s", err[0] ? err : "Could not remove the machine.");
            return;
        }
        if (remote()) shortcut_drop(mg.install, mg.cur);
        {
            UINTN gone = 0, kept = 0;
            for (UINTN i = 0; o->val == 2 && i < mg.nrm; i++) {
                if (mg.rm[i].users) continue;
                char p[900];
                snprintf(p, sizeof p, "%s/disks/%s", mg.install, mg.rm[i].name);
                /* §pool-lock — a dev-box run may have it open */
                if (disk_image_busy_elsewhere(p) || EFI_ERROR(mgr_delete_pool_disk(mg.install, mg.rm[i].name, err, sizeof err))) kept++;
                else gone++;
            }
            scan_machines();
            mg.pg = PG_LIST; mg.nback = 0;
            mg.status_info = !kept;
            if (kept)      snprintf(mg.status, sizeof mg.status, "Removed \"%.40s\".  %u disk(s) could not be deleted (in use?).", mg.cur, (unsigned)kept);
            else if (gone) snprintf(mg.status, sizeof mg.status, "Removed \"%.40s\" and %u disk(s).", mg.cur, (unsigned)gone);
            else           snprintf(mg.status, sizeof mg.status, "Removed \"%.40s\".", mg.cur);
        }
        break;
    case PG_NAME:
        if (!mgr_name_ok(mg.install, mg.nw.name, mg.status, sizeof mg.status)) return;
        mg.nw.disk_name[0] = 0;                     /* offered again under this name */
        go(PG_SETUPTYPE); break;
    case PG_SETUPTYPE:
        if (o->val) { nw_custom = FALSE; go(PG_OS); break; }
        if (!nw_custom || nw_os >= 0) {             /* from a preset: Custom starts from the defaults, as New Machine does */
            apply_class_defaults(DEVSPEC_CLASS_DEFAULT);
            mg.nw.disk = MGR_DISK_IMAGE; mg.nw.freedos = TRUE;
        }
        nw_custom = TRUE; nw_os = -1;
        go(PG_CLASS);
        break;
    case PG_OS:
        mg.status[0] = 0;
        if (!apply_os_preset(o->val)) break;
        nw_os = (INT8)o->val;
        go(devspec_ospresets[nw_os].freedos ? PG_SUMMARY : PG_MEDIA);
        break;
    case PG_MEDIA:
        if (o->val == MGR_MEDIA_NONE) { mg.nw.media = MGR_MEDIA_NONE; mg.nw.media_ref[0] = 0; go(PG_SUMMARY); break; }
        nw_media_pick = (mgr_media_kind_t)o->val;
        {
            char start[4096];                               /* §media-place */
            if (!mg.storage_scanned) { vmm_attach_storage_host(); mg.storage_scanned = TRUE; }
            fs_volume_init();
            if (!media_place_host(start, sizeof start)) start[0] = 0;
            mf_open_media(nw_media_pick == MGR_MEDIA_FLOPPY ? MEDIA_FLOPPY_EXT : MEDIA_CD_EXT, mg.install, start,
                         nw_media_pick == MGR_MEDIA_FLOPPY ? 4ull << 20 : 0);     /* the largest floppy is 2.88 MB */
        }
        go(PG_MEDIA_FILE);
        break;
    case PG_MEDIA_FILE: {
        const mf_row_t *f = mf_row(o->val);
        if (!f) break;
        mg.status[0] = 0;
        if (f->kind == MF_FILE) {
            char file[2700], ref[sizeof mg.nw.media_ref];
            const char *d = mf_dir();
            snprintf(file, sizeof file, "%s%s%s", d, d[strlen(d) - 1] == '/' ? "" : "/", f->name);
            mg.status_info = FALSE;
            if (!media_ref_of(file, ref, sizeof ref, mg.status, sizeof mg.status)) break;
            media_place_picked(ref);
            mg.nw.media = nw_media_pick;
            snprintf(mg.nw.media_ref, sizeof mg.nw.media_ref, "%s", ref);
            mf_close();
            if (mg.nback) mg.pg = mg.back[--mg.nback];  /* Back from the Summary = the media page, not the folder */
            go(PG_SUMMARY);
            break;
        }
        const int row = mf_enter(o->val);
        if (row < 0) { mg.status_info = FALSE; snprintf(mg.status, sizeof mg.status, "It cannot be opened."); break; }
        media_goto_row(row);
        break;
    }
    case PG_CLASS:                                  /* another class: its defaults (a re-pick keeps the choices) */
        if ((UINT8)o->val != mg.nw.mclass) apply_class_defaults((UINT8)o->val);
        go(nw_pv_offered() ? PG_PARAVIRT : PG_RAM);   /* §nm-pv — PCI classes only (486: no PCI) */
        break;
    case PG_PARAVIRT:                               /* another answer: its defaults (a re-pick keeps the choices) */
        if ((o->val != 0) != mg.nw.paravirt) apply_paravirt(o->val != 0);
        go(PG_RAM);
        break;
    case PG_RAM:     mg.nw.ram_mb = (UINT32)o->val;    go(PG_VIDEO); break;
    case PG_VIDEO:   mg.nw.video_dev = (UINT8)o->val;  go(PG_SOUND); break;
    case PG_SOUND:   mg.nw.sound_dev = (UINT8)o->val;  go(PG_YEAR); break;
    case PG_YEAR:    mg.nw.clock_year = (UINT16)o->val; go(PG_DISK); break;
    case PG_DISK:
        mg.nw.disk = (mgr_disk_kind_t)o->val;
        go(mg.nw.disk == MGR_DISK_IMAGE ? PG_SIZE : mg.nw.disk == MGR_DISK_PASS ? PG_PASS : PG_MEDIA);
        break;
    case PG_SIZETYPE: {
        UINT32 mb;
        mg.status_info = FALSE;
        if (!mgr_parse_size(mg.nw.size_txt, &mb, mg.status, sizeof mg.status)) return;
        BOOLEAN sparse;
        UINT64 room = vol_free_mb(&sparse);
        room = room > VOL_RESERVE_MB ? room - VOL_RESERVE_MB : 0;
        if (mb > room) { snprintf(mg.status, sizeof mg.status, "Not enough free space for that size."); return; }
        mg.status[0] = 0;
        mg.nw.disk_mb = mb;
        goto size_chosen;
    }
    case PG_SIZE:
        if (o->val < 0) { mg.nw.size_txt[0] = 0; mg.size_armed = 0; go(PG_SIZETYPE); break; }
        mg.nw.disk_mb = (UINT32)o->val;
    size_chosen: {
        char whyw[320];                             /* §pass-warn: like a passthrough disk — Enter again takes it */
        if (image_size_warn(nw_class(), mg.nw.disk_mb, FALSE, whyw, sizeof whyw) && mg.size_armed != mg.nw.disk_mb) {
            mg.size_armed = mg.nw.disk_mb;
            mg.status_info = FALSE;
            snprintf(mg.status, sizeof mg.status, "%s  Enter again to use it anyway.", whyw);
            break;
        }
        mg.status[0] = 0;
    }
        if (!mg.nw.disk_name[0]) {                  /* offered once; kept across Esc */
            char pool[600];
            snprintf(pool, sizeof pool, "%s/disks", mg.install);
            mgr_default_disk_name(pool, mg.nw.name, 'C', mg.nw.disk_name, sizeof mg.nw.disk_name);
        }
        go(PG_DISKNAME);
        break;
    case PG_DISKNAME: {
        char nm[256], p[900];
        if (!mgr_disk_name_ok(mg.nw.disk_name, NULL, nm, sizeof nm, mg.status, sizeof mg.status)) return;
        snprintf(p, sizeof p, "%s/disks/%s", mg.install, nm);
        if (!access(p, F_OK)) { snprintf(mg.status, sizeof mg.status, "%.60s is already in the disk pool.", nm); return; }
        snprintf(mg.nw.disk_name, sizeof mg.nw.disk_name, "%.64s", nm);
        go(PG_FREEDOS);
        break;
    }
    case PG_PASS: {
        /* §pass-warn: the first Enter on a risky disk says why (red, under the box); a second
         * Enter on the same disk takes it anyway. */
        char whyw[320], brief[40];
        host_disk_t *hd = o->val >= 0 ? host_disk_get((UINTN)o->val) : NULL;
        const BOOLEAN risky = hd && pass_warn(nw_class(), hd, FALSE, whyw, sizeof whyw, brief, sizeof brief);
        if (hd && (risky || mi_offered()) && mg.pass_armed != o->val) {
            mg.pass_armed = o->val;
            mg.status_info = FALSE;
            /* §bm-install (2026-12-18 user): allowed on a boot USB, with a warning */
            snprintf(mg.status, sizeof mg.status, "%s%sEnter again to use it%s.", risky ? whyw : "",
                     mi_offered() ? (risky ? "  Also, the machine will only work on this computer.  " : PASS_USB_WARN "  ") : "  ", risky ? " anyway" : "");
            break;
        }
        mg.nw.pass_hd = o->val;
        go(PG_MEDIA);
        break;
    }
    case PG_INS_VOL: case PG_INS_THERE: case PG_INS_MACH: case PG_INS_MEDIA: case PG_INS_SUM: case PG_INS_RUN: case PG_INS_END:
        ins_commit(o);
        break;
    case PG_X_FILE: case PG_X_MACH: case PG_X_MEDIA: case PG_X_NAME: case PG_X_RUN:
        x_commit(o);
        break;
    case PG_SETTINGS: case PG_HK_CATS: case PG_HK_LIST: case PG_VCAP: case PG_DISPLAY: case PG_CLOCK: case PG_PREF_PICK:
        settings_commit(o);
        break;
    case PG_HOST:
        if (!o->val) { go_back(); break; }
        mg.hrow = o->val;
        go(PG_HOST_PICK);
        break;
    case PG_HOST_PICK: {
        INT32 v = o->val;
        go_back();                                  /* PG_HOST, rebuilt below with the new value */
        commit_host_pick(v);
        build_page(PG_HOST);
        break;
    }
    case PG_FREEDOS:
        mg.nw.freedos = o->val != 0;
        if (mg.nw.freedos) { mg.nw.media = MGR_MEDIA_NONE; mg.nw.media_ref[0] = 0; }
        go(mg.nw.freedos ? PG_SUMMARY : PG_MEDIA);
        break;
    case PG_SUMMARY:
        if (o->val) { snprintf(mg.status, sizeof mg.status, "Creating the machine..."); mg.status_info = TRUE; mg.act = ACT_CREATE; }
        else go_back();
        break;
    default: break;
    }
}

static void summary_lines(char lines[][96], int *n)
{
    char a[32];
    *n = 0;
    snprintf(lines[(*n)++], 96, "Name           %s", mg.nw.name);
    snprintf(lines[(*n)++], 96, "Machine Class  %s", nw_class()->label);
    size_text(mg.nw.ram_mb, a, sizeof a);
    snprintf(lines[(*n)++], 96, "Memory         %s", a);
    if (nw_pv_offered())
        snprintf(lines[(*n)++], 96, "Paravirtual    %s", mg.nw.paravirt ? "Yes (VirtIO on)" : "No");
    snprintf(lines[(*n)++], 96, "Video Card     %s", devspec_devs[mg.nw.video_dev].label);
    if (mg.nw.addon_dev)
        snprintf(lines[(*n)++], 96, "3D Add-on      %s", devspec_devs[mg.nw.addon_dev].label);
    snprintf(lines[(*n)++], 96, "Sound Card     %s", mg.nw.sound_dev ? devspec_devs[mg.nw.sound_dev].label
                                                     : nw_onboard_audio() ? "None (the board's CT5880)" : "None");
    if (mg.nw.nic_dev)
        snprintf(lines[(*n)++], 96, "Network        %s", devspec_devs[mg.nw.nic_dev].label);
    if (mg.nw.clock_year) snprintf(lines[(*n)++], 96, "Clock          Starts in %u", (unsigned)mg.nw.clock_year);
    else                  snprintf(lines[(*n)++], 96, "Clock          Current time");
    if (mg.nw.disk == MGR_DISK_IMAGE) {
        size_text(mg.nw.disk_mb, a, sizeof a);
        snprintf(lines[(*n)++], 96, "Hard Disk C:   New image, %s%s", a, mg.nw.freedos ? " + FreeDOS 1.4" : " (empty)");
        snprintf(lines[(*n)++], 96, "               %.64s in the disk pool", mg.nw.disk_name);
    } else if (mg.nw.disk == MGR_DISK_PASS) {
        host_disk_t *hd = host_disk_get((UINTN)mg.nw.pass_hd);
        char nm[64] = "?";
        if (hd) host_disk_text(hd, nm, sizeof nm);
        snprintf(lines[(*n)++], 96, "Hard Disk C:   %.40s (passthrough)", nm);
    } else {
        snprintf(lines[(*n)++], 96, "Hard Disk C:   None");
    }
    if (mg.nw.media != MGR_MEDIA_NONE && mg.nw.media_ref[0]) {   /* §os-preset */
        const char *nm = strrchr(mg.nw.media_ref, '/') ? strrchr(mg.nw.media_ref, '/') + 1 : mg.nw.media_ref;
        snprintf(lines[(*n)++], 96, "Install From   %.60s (%s)", nm, mg.nw.media == MGR_MEDIA_CD ? "CD" : "floppy A:");
    }
}

/* PG_REMOVE — the machine's pool disks: which go with it, which stay (other machines use them). */
static void remove_lines(char lines[][96], int *n)
{
    char a[32];
    *n = 0;
    if (!mg.nrm) return;
    snprintf(lines[(*n)++], 96, "Its hard disks in the disk pool:");
    for (UINTN i = 0; i < mg.nrm && *n < 8; i++) {
        size_text(mg.rm[i].bytes >> 20, a, sizeof a);
        if (mg.rm[i].users)
            snprintf(lines[(*n)++], 96, "  %.28s  %s  - stays: also %.36s", mg.rm[i].name, a, mg.rm[i].who);
        else
            snprintf(lines[(*n)++], 96, "  %.28s  %s  - only this machine", mg.rm[i].name, a);
    }
}

static void draw_wizard(surface_t *s)
{
    static char title[128], lines[14][96];
    static const char *lp[14];
    static ui_vmenu_row_t rows[OPT_MAX];
    int nl = 0;
    if (is_settings_page(mg.pg)) snprintf(title, sizeof title, "%s", settings_title(mg.pg));
    else if (mg.pg == PG_MACHINE) snprintf(title, sizeof title, "Machine - %s", mg.cur);
    else if (mg.pg == PG_HOST)   snprintf(title, sizeof title, "Settings - This Computer Only");
    else if (mg.pg == PG_HOST_PICK) snprintf(title, sizeof title, "This Computer Only - %s", hs_names[mg.hrow]);
    else if (mg.pg == PG_UPDATE) snprintf(title, sizeof title, "OS Adapter Update");
    else if (is_ins_page(mg.pg)) snprintf(title, sizeof title, "%s%s", mi.move ? "Move to Another Disk" : ins_change() && mg.pg != PG_INS_VOL && mg.pg != PG_INS_THERE ? "Change the Installation" : "Install on This Computer", mg.pg == PG_INS_VOL ? " - Disk" : mg.pg == PG_INS_MACH ? " - Machines" : mg.pg == PG_INS_MEDIA ? " - Media"
                                          : mg.pg == PG_INS_SUM ? " - Summary" : "");
    else if (is_x_page(mg.pg))   snprintf(title, sizeof title, "%s%s", xp.out ? "Export Machines" : "Import Machines",
                                          mg.pg == PG_X_FILE ? (xp.out ? " - Folder" : " - File") : mg.pg == PG_X_MACH ? " - Machines" : mg.pg == PG_X_MEDIA ? " - Media" : mg.pg == PG_X_NAME ? " - Name" : "");
    else if (mg.pg == PG_RENAME || mg.pg == PG_REMOVE || mg.pg == PG_CLONE ||
             (mg.pg >= PG_TURNOFF && mg.pg <= PG_NOSTART))
                                 snprintf(title, sizeof title, "%s - %s", page_question(mg.pg), mg.cur);
    else                         snprintf(title, sizeof title, "New Machine - %s", page_question(mg.pg));
    if (mg.pg == PG_SUMMARY) summary_lines(lines, &nl);
    if (mg.pg == PG_REMOVE)  remove_lines(lines, &nl);
    if (mg.pg == PG_INS_SUM || mg.pg == PG_INS_THERE) ins_lines(lines, &nl);
    for (int i = 0; i < nl; i++) lp[i] = lines[i];

    BOOLEAN field = is_field_page(mg.pg);
    const char *hint =
        field ? (mg.pg == PG_RENAME ? "Type the new name    Enter = Rename    Esc = Back"
               : mg.pg == PG_CLONE ? "Type the new machine's name    Enter = Clone    Esc = Back"
               : mg.pg == PG_DISKNAME ? "Type a file name    Enter = Next    Esc = Back"
               : mg.pg == PG_SIZETYPE ? "Type a size    Enter = Next    Esc = Back"
               : mg.pg == PG_X_NAME ? "Type a file name    Enter = Export    Esc = Back"
                                      : "Type a name    Enter = Next    Esc = Cancel")
      : mg.pg == PG_X_FILE || mg.pg == PG_MEDIA_FILE ? "Enter = Open    ← = Up One Folder    ↑↓ = Move    Esc = Back"
      : mg.pg == PG_X_RUN ? "Enter = Cancel"
      : mg.pg == PG_X_MACH && (mi.job != MI_IDLE || mi.failed) ? "Esc = Back"
      : mg.pg == PG_X_MACH || mg.pg == PG_X_MEDIA || mg.pg == PG_INS_MACH || mg.pg == PG_INS_MEDIA ? "Enter = Select or Leave Out    ↑↓ = Move    Esc = Back"
      : mg.pg == PG_INS_RUN ? (mi.stopping ? "Keep the USB drive in" : "Keep the USB drive in    Enter = Cancel")
      : mg.pg == PG_INS_END ? "Enter = Select    ↑↓ = Move"
      : mg.pg == PG_INS_VOL || mg.pg == PG_INS_THERE || mg.pg == PG_INS_SUM ? "Enter = Select    ↑↓ = Move    Esc = Back"
      : mg.pg == PG_HK_KEY && hotkey_never_none(mg.hkact) ? "Ctrl/Alt + a key = Set    Esc = Back"
      : mg.pg == PG_HK_KEY ? "Ctrl/Alt + a key = Set    Del = (none)    Esc = Back"
      : mg.pg == PG_HOST || mg.pg == PG_HK_LIST || mg.pg == PG_VCAP || mg.pg == PG_DISPLAY || mg.pg == PG_CLOCK
              ? "Enter = Change    ↑↓ = Move    Esc = Back"
      : mg.pg == PG_NOSTART ? "Enter = Close"
      : mg.pg == PG_SETTINGS || mg.pg == PG_HK_CATS || mg.pg == PG_PREF_PICK
     || mg.pg == PG_SUMMARY || mg.pg == PG_MACHINE || mg.pg == PG_REMOVE || (mg.pg >= PG_TURNOFF && mg.pg <= PG_NOSTART) || mg.pg == PG_HOST_PICK || mg.pg == PG_UPDATE
              ? "Enter = Select    ↑↓ = Move    Esc = Back"
              : "Enter = Next    ↑↓ = Select    Esc = Back";
    ui_vmenu_screen_t sc;
    screen_base(&sc, title, hint);
    const char *note = page_note(mg.pg);
    sc.note = note[0] ? note : NULL;
    sc.lines = lp;
    sc.nlines = nl;
    static char hkf[64];
    if (field) sc.field = field_buf();
    else if (mg.pg == PG_HK_KEY) { hk_field_text(hkf, sizeof hkf); sc.field = hkf; }
    else {
        for (int i = 0; i < mg.nopt; i++)
            rows[i] = (ui_vmenu_row_t){ .label = mg.opt[i].label, .info = mg.opt[i].info, .off = mg.opt[i].off,
                                        .more = mg.opt[i].more, .gap_before = mg.opt[i].gap,
                                        .rule_before = mg.opt[i].rule, .heading = mg.opt[i].heading, .icon = mg.opt[i].icon };
        if (mg.pg == PG_X_FILE || mg.pg == PG_MEDIA_FILE) sc.max_rows = 14;                 /* a long folder scrolls */
        sc.rows = rows;
        sc.nrows = mg.nopt;
        sc.sel = mg.osel;
        /* the pages whose note tells about the row under the bar: what the other rows would say */
        if (mg.pg == PG_MACHINE || mg.pg == PG_TURNOFF || mg.pg == PG_HOST || is_settings_page(mg.pg)) {
            static char all[24][300];
            static const char *ap[24];
            const int at = mg.osel;
            int n = 0;
            for (mg.osel = 0; mg.osel < mg.nopt && n < 24; mg.osel++) {
                if (mg.opt[mg.osel].off) continue;
                snprintf(all[n], sizeof all[n], "%s", page_note(mg.pg));
                ap[n] = all[n]; n++;
            }
            mg.osel = at;
            sc.note = page_note(mg.pg);                 /* (its text may be in a buffer the others used) */
            if (!sc.note[0]) sc.note = NULL;
            sc.notes = ap; sc.nnotes = n;
        }
    }
    ui_vmenu_draw(&mg.th, s, &sc, &mg.lay);
}

static void draw(void)
{
    surface_t *s = &hypervisor_surface;
    if (mg.launch_only && mg.act == ACT_START) {          /* §mgr-start — not the Manager's page: «Starting …» on dark */
        ui_fill_rect(s, 0, 0, mg.w, mg.h, 0x000000u);
        char line[MGR_NAME_MAX + 32];
        snprintf(line, sizeof line, "Starting \"%s\"...",
                 mg.rows[mg.sel].kind == ROW_MACHINE ? mg.m[mg.rows[mg.sel].machine].name : "");
        ui_text_style_t st = { .fg = 0xC0C0C0u, .scale = mg.th.k };
        ui_gfx_text(s, (INT32)(mg.w / 2) - (INT32)ui_gfx_text_width(line, mg.th.k) / 2,
                    (INT32)(mg.h / 2) - 8 * (INT32)mg.th.k, line, &st);
        surface_set_used(s, mg.w, mg.h);
        surface_dirty_mark(s, 0, mg.h);
        return;
    }
    if (mg.pg == PG_LIST) draw_list(s);
    else                  draw_wizard(s);
    ui_term_draw(s, TRUE);
    surface_set_used(s, mg.w, mg.h);
    surface_dirty_mark(s, 0, mg.h);
}

/* ---- keys ---------------------------------------------------------------- */

/* US layout, scan code set 1 → ASCII (0 = not a character key). */
static char key_char(UINT8 sc, BOOLEAN shift)
{
    static const char lo[0x3A] = {
        0, 0, '1','2','3','4','5','6','7','8','9','0','-','=', 0, 0,
        'q','w','e','r','t','y','u','i','o','p','[',']', 0, 0,
        'a','s','d','f','g','h','j','k','l',';','\'','`', 0,'\\',
        'z','x','c','v','b','n','m',',','.','/', 0, 0, 0, ' ' };
    static const char hi[0x3A] = {
        0, 0, '!','@','#','$','%','^','&','*','(',')','_','+', 0, 0,
        'Q','W','E','R','T','Y','U','I','O','P','{','}', 0, 0,
        'A','S','D','F','G','H','J','K','L',':','"','~', 0,'|',
        'Z','X','C','V','B','N','M','<','>','?', 0, 0, 0, ' ' };
    return sc < 0x3A ? (shift ? hi : lo)[sc] : 0;
}

/* The page's text field: the machine name, or (PG_DISKNAME) the C: image's file name. */
static BOOLEAN is_field_page(page_t p) { return p == PG_NAME || p == PG_RENAME || p == PG_DISKNAME || p == PG_CLONE || p == PG_SIZETYPE || p == PG_X_NAME; }
static char   *field_buf(void)         { return mg.pg == PG_DISKNAME ? mg.nw.disk_name : mg.pg == PG_SIZETYPE ? mg.nw.size_txt : mg.pg == PG_X_NAME ? xp.name : mg.nw.name; }
static size_t  field_max(void)         { return mg.pg == PG_DISKNAME ? sizeof mg.nw.disk_name - 1
                                              : mg.pg == PG_SIZETYPE ? sizeof mg.nw.size_txt - 1 : mg.pg == PG_X_NAME ? sizeof xp.name - 1 : MGR_NAME_MAX; }

static void name_key(UINT16 key, UINT8 sc, BOOLEAN shift)
{
    char *buf = field_buf();
    size_t n = strlen(buf);
    if (sc == 0x0E) {                                         /* Backspace */
        if (n) buf[n - 1] = 0;
        mg.status[0] = 0;
        return;
    }
    if (KBD_KEY_IS_E0(key)) return;
    char c = key_char(sc, shift);
    if (!c) return;
    if (strchr(mg.pg == PG_DISKNAME || mg.pg == PG_X_NAME ? "/\\:*?\"<>|" : "/\\:*?\"<>|$`", c)) {
        snprintf(mg.status, sizeof mg.status, mg.pg == PG_DISKNAME || mg.pg == PG_X_NAME ? "A name cannot contain  / \\ : * ? \" < > |"
                                                                   : "A name cannot contain  / \\ : * ? \" < > | $ `");
        return;
    }
    if (n >= field_max()) { snprintf(mg.status, sizeof mg.status, "The name is too long."); return; }
    buf[n] = c; buf[n + 1] = 0;
    mg.status[0] = 0;
}

/* §mach-order (2026-12-21 user) — Shift+Up / Shift+Down: the selected machine trades places with the one above / below
 * (the GRUB menu has the same order).  The list changes at once; the files are written when Shift is let go, half a
 * second after the last move, or before anything else is done — not once per row of a held key. */
static UINT64 mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (UINT64)ts.tv_sec * 1000 + (UINT64)ts.tv_nsec / 1000000;
}

static void order_flush(void)
{
    if (!mg.order_dirty) return;
    mg.order_dirty = FALSE;
    const char *names[MGR_MAX_MACHINES];
    for (int i = 0; i < mg.n; i++) names[i] = mg.m[i].name;
    EFI_STATUS st = mgr_order_save(mg.install, names, (UINTN)mg.n);
    serial_printf("[manager] machine order saved: %s\n", EFI_ERROR(st) ? "★FAILED" : "ok");
    if (!EFI_ERROR(st)) return;
    mg.status_info = FALSE;
    snprintf(mg.status, sizeof mg.status, "Could not save the order of the machines.");
    mg.dirty = TRUE;
}

static void order_move(int by)
{
    if (mg.rows[mg.sel].kind != ROW_MACHINE) return;
    int a = mg.rows[mg.sel].machine, b = a + by;            /* the machine rows come first, in mg.m's order */
    if (b < 0 || b >= mg.n) return;
    mgr_machine_t t = mg.m[a];
    mg.m[a] = mg.m[b];
    mg.m[b] = t;
    mg.sel += by;
    mg.status[0] = 0;
    mg.order_dirty = TRUE;
    mg.order_ms = mono_ms();
}

static void list_key(UINT8 sc)
{
    /* §mgr-actions — N · I · S · P choose that action row and press it, from anywhere */
    int key_row = sc == 0x31 ? ROW_NEW : sc == 0x17 && mi_offered() && !remote() ? ROW_INSTALL : sc == 0x1F ? ROW_SETTINGS
                : sc == 0x19 || (sc == 0x10 && remote()) ? ROW_POWER : -1;     /* P · Q (Quit) */
    if (key_row >= 0) {
        for (int i = 0; i < mg.nrows; i++) if ((int)mg.rows[i].kind == key_row) mg.sel = i;
        sc = 0x1C;
    }
    switch (sc) {
    case 0x48: if (mg.sel > 0) mg.sel--; mg.status[0] = 0; break;             /* Up */
    case 0x50: if (mg.sel + 1 < mg.nrows) mg.sel++; mg.status[0] = 0; break;  /* Down */
    case 0x47: mg.sel = 0; mg.status[0] = 0; break;                           /* Home */
    case 0x4F: mg.sel = mg.nrows - 1; mg.status[0] = 0; break;                /* End */
    case 0x4D:                                                                /* → */
        if (mg.rows[mg.sel].kind == ROW_MACHINE) {
            snprintf(mg.cur, sizeof mg.cur, "%s", mg.m[mg.rows[mg.sel].machine].name);
            mg.nback = 0;
            mg.status[0] = 0;
            mg.pg = PG_MACHINE;
            build_page(PG_MACHINE);
        }
        break;
    case 0x1C:                                                                /* Enter */
        switch (mg.rows[mg.sel].kind) {
        case ROW_INSTALL:                                                     /* §bm-install */
            if (mi.job != MI_IDLE) break;
            mi.nmach = mi.nmedia = 0; mi.move = FALSE;
            mi_scan(ins_tool(), mg.install);
            mg.nback = 0;
            mg.pg = PG_LIST;
            go(PG_INS_VOL);
            break;
        case ROW_MACHINE: mg.act = ACT_START; break;
        case ROW_POWER:   mg.act = ACT_POWER; break;
        case ROW_NEW:     wizard_start(); break;
        case ROW_SETTINGS:                                                    /* §4.2 */
            mg.pc = *pref_cfg_get();
            mg.srow = 0;
            mg.nback = 0;
            mg.pg = PG_LIST;
            go(PG_SETTINGS);
            break;
        }
        break;
    }
}

static void opt_key(UINT8 sc)
{
    int i = mg.osel;
    switch (sc) {
    case 0x48: do i--; while (i >= 0 && mg.opt[i].off);       if (i >= 0) mg.osel = i; break;
    case 0x50: do i++; while (i < mg.nopt && mg.opt[i].off);  if (i < mg.nopt) mg.osel = i; break;
    case 0x1C: commit(); break;
    }
}

/* ---- mouse (§mgr-mouse) -------------------------------------------------------- */

/* §vm-sbar — the scroll bar: press on it (or drag) = the row at that height of the whole list is selected (the
 *   window follows the selection, so the thumb lands under the pointer) */
static BOOLEAN g_sb_drag;
static BOOLEAN in_r(const ui_vmenu_rect_t *r, INT32 x, INT32 y) { return r->w > 0 && x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h; }
static void sb_pick(INT32 y)
{
    const ui_vmenu_rect_t *t = &mg.lay.sbar;
    const int n = mg.pg == PG_LIST ? mg.nrows : mg.nopt;
    if (t->h <= 0 || n <= 0) return;
    INT32 dy = y - t->y; if (dy < 0) dy = 0; if (dy > t->h - 1) dy = t->h - 1;
    int want = (int)(((INT64)dy * n) / t->h); if (want >= n) want = n - 1;
    if (mg.pg == PG_LIST) { if (want != mg.sel) { mg.sel = want; mg.dirty = TRUE; } return; }
    for (int d = 0; d < n; d++) {                          /* nearest row that is not greyed */
        int c[2] = { want + d, want - d };
        for (int j = 0; j < 2; j++)
            if (c[j] >= 0 && c[j] < n && !mg.opt[c[j]].off) { if (c[j] != mg.osel) { mg.osel = c[j]; mg.dirty = TRUE; } return; }
    }
}

/* The pointer moved onto a row: select it (a greyed row stays unselected). */
static void hover(INT32 x, INT32 y)
{
    if (g_sb_drag) { sb_pick(y); return; }
    int hit = ui_vmenu_hit(&mg.lay, x, y, NULL);
    if (hit < 0) return;
    if (mg.pg == PG_LIST) {
        if (hit != mg.sel && hit < mg.nrows) { mg.sel = hit; mg.dirty = TRUE; }
    } else if (!is_field_page(mg.pg)) {
        if (hit != mg.osel && hit < mg.nopt && !mg.opt[hit].off) { mg.osel = hit; mg.dirty = TRUE; }
    }
}

void ui_manager_handle_button(UINT8 button, BOOLEAN down)
{
    if (ui_term_is_open()) {                                   /* §mgr-term — in front of everything */
        INT32 tx, ty;
        input_router_get_cursor(&tx, &ty);
        g_sb_drag = FALSE;
        if (button == 0 && down) ui_term_press(tx, ty);
        else if (button == 0 && ui_term_release(tx, ty)) mg.dirty = TRUE;
        return;
    }
    if (!down) { g_sb_drag = FALSE; return; }
    if (mg.act == ACT_CREATE) return;
    order_flush();
    mg.ptr_on = TRUE;
    /* A key earlier in this same drain may have changed the page: hit-test what is
     * on screen now, not the page before it. */
    if (mg.dirty) { mg.dirty = FALSE; draw(); }
    INT32 x, y;
    input_router_get_cursor(&x, &y);
    if (button == 1) {                                         /* right = Esc */
        if (mg.pg != PG_LIST) { go_back(); mg.dirty = TRUE; }
        return;
    }
    if (button != 0) return;
    if (!is_field_page(mg.pg) && in_r(&mg.lay.sbar, x, y)) { g_sb_drag = TRUE; sb_pick(y); return; }   /* §vm-sbar */
    BOOLEAN more = FALSE;
    int hit = ui_vmenu_hit(&mg.lay, x, y, &more);
    if (hit < 0) return;
    mg.status_info = FALSE;
    if (mg.pg == PG_LIST) {
        if (hit >= mg.nrows) return;
        mg.sel = hit;
        list_key(more && mg.rows[hit].kind == ROW_MACHINE ? 0x4D /* → */ : 0x1C /* Enter */);
    } else if (!is_field_page(mg.pg)) {
        if (hit >= mg.nopt || mg.opt[hit].off) return;
        mg.osel = hit;
        commit();
    }
    mg.dirty = TRUE;
}

void ui_manager_handle_wheel(INT8 delta)
{
    if (ui_term_is_open()) { ui_term_wheel(delta); return; }
    if (!delta || mg.act == ACT_CREATE || is_field_page(mg.pg)) return;
    UINT8 sc = delta > 0 ? 0x48 /* ↑ */ : 0x50 /* ↓ */;
    if (mg.pg == PG_LIST) list_key(sc);
    else                  opt_key(sc);
    mg.dirty = TRUE;
}

rect_t ui_manager_pointer_onto(surface_t *out, INT32 ox, INT32 oy)
{
    rect_t r = {0, 0, 0, 0};
    if (!mg.ptr_on || !out || !out->pixels) return r;
    INT32 x, y;
    input_router_get_cursor(&x, &y);
    ui_vmenu_rect_t d = ui_vmenu_draw_pointer(&mg.th, out, ox + x, oy + y);
    INT32 x1 = d.x + d.w, y1 = d.y + d.h;
    if (d.x < 0) d.x = 0;
    if (d.y < 0) d.y = 0;
    if (x1 > (INT32)out->w) x1 = (INT32)out->w;
    if (y1 > (INT32)out->h) y1 = (INT32)out->h;
    if (x1 <= d.x || y1 <= d.y) return r;
    r.x = (UINT32)d.x; r.y = (UINT32)d.y; r.w = (UINT32)(x1 - d.x); r.h = (UINT32)(y1 - d.y);
    return r;
}

UINT64 ui_manager_pointer_token(void)
{
    if (!mg.ptr_on) return 0;
    INT32 x, y;
    input_router_get_cursor(&x, &y);
    return ((UINT64)(UINT32)x << 32 | (UINT32)y) * 31 + 1;
}

static void handle_key(UINT16 key, BOOLEAN down, BOOLEAN shift);
/* A key's own message is a refusal unless it says otherwise; one that says nothing leaves the line as it was (it turned
 * red under a lone Ctrl). */
void ui_manager_handle_key(UINT16 key, BOOLEAN down, BOOLEAN shift)
{
    static char was[sizeof mg.status];
    const BOOLEAN info = mg.status_info;
    memcpy(was, mg.status, sizeof was);
    handle_key(key, down, shift);
    if (info && !strcmp(was, mg.status)) mg.status_info = TRUE;
}
static void handle_key(UINT16 key, BOOLEAN down, BOOLEAN shift)
{
    track_mods(key, down);
    if (ui_term_is_open() || key == 0x3A) {                         /* §mgr-term (CapsLock: it follows it while closed too) */
        ui_term_key(key, down, KBD_KEY_IS_E0(key) ? 0 : key_char((UINT8)key, shift), mg.mods);
        if (ui_term_is_open()) return;
    }
    if (mg.pg == PG_HK_KEY && hotkey_key_is_modifier(key)) { mg.dirty = TRUE; return; }   /* the live chord */
    UINT8 sc = (UINT8)(key & 0xFF);
    if (down && mg.act == ACT_CREATE && sc == 0x01) mgr_create_cancel();
    if (!down && (sc == 0x2A || sc == 0x36)) order_flush();         /* Shift let go */
    if (!down || mg.act == ACT_CREATE) return;
    if (mg.pg == PG_LIST && shift && mg.act == ACT_NONE && (sc == 0x48 || sc == 0x50)) {   /* §mach-order */
        order_move(sc == 0x48 ? -1 : 1);
        mg.dirty = TRUE;
        return;
    }
    if (sc != 0x2A && sc != 0x36) order_flush();
    mg.status_info = FALSE;
    if (mg.pg == PG_LIST && mg.act == ACT_NONE && mg.mods == HOTKEY_MOD_CTRL && (sc == 0x12 || sc == 0x17)) {   /* §machine-pkg: Ctrl+E · Ctrl+I */
        x_start(sc == 0x12);
        mg.dirty = TRUE;
        return;
    }
    if (mg.pg == PG_LIST && mg.act == ACT_NONE && mg.mods == HOTKEY_MOD_CTRL && sc == 0x14 && ui_term_offered()) {   /* §mgr-term: Ctrl+T */
        if (!ui_term_open(mg.w, mg.h, mg.th.k, mg.status, sizeof mg.status)) serial_printf("[manager] terminal: %s\n", mg.status);
        mg.dirty = TRUE;
        return;
    }
    if (mg.pg == PG_LIST && (sc == 0x1C || sc == 0x01) && x_over.tv_sec) {        /* an Enter meant for «Cancel» as it ended must not start a machine */
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - x_over.tv_sec) * 1000 + (now.tv_nsec - x_over.tv_nsec) / 1000000 < 1500) return;
        x_over.tv_sec = 0;
    }
    if ((mg.pg == PG_X_FILE || mg.pg == PG_MEDIA_FILE) && x_file_key(sc)) { mg.dirty = TRUE; return; }
    if (mg.pg == PG_HK_KEY)              hk_key(key);
    else if (mg.pg == PG_LIST)           list_key(sc);
    else if (sc == 0x01)                 go_back();                 /* Esc */
    else if (is_field_page(mg.pg) && sc != 0x1C) name_key(key, sc, shift);
    else if (is_field_page(mg.pg)) commit();
    else if (mg.pg == PG_MACHINE && sc == 0x4B) go_back();          /* ← = back to the list */
    else                                 opt_key(sc);
    mg.dirty = TRUE;
}

/* ---- public ------------------------------------------------------------- */

void ui_manager_init(const char *install_dir, UINT32 w, UINT32 h)
{
    snprintf(mg.install, sizeof mg.install, "%s", install_dir ? install_dir : "");
    mg.w = w; mg.h = h;
    char wp[600] = "";
    const char *root = meta_asset_root();
    if (root) snprintf(wp, sizeof wp, "%s/ASSETS/MANAGER.PNG", root);
    BOOLEAN wall = ui_vmenu_theme_init(&mg.th, w, h, root ? wp : NULL);
    serial_printf("[manager] wallpaper %s: %s\n", root ? wp : "(no asset root)", wall ? "loaded" : "none (placeholder)");
    mg.pg = PG_LIST;
    if (remote()) box_marks_clear();                       /* §box — back from a machine: its disks are free */
    else          mgr_drop_half_images(mg.install);
    scan_machines();
    mgr_write_machines_cfg(mg.install);                    /* §menu-drift — machine folders put in or taken out by hand */
    if (!mg.launch_only) {                                 /* (beside a Manager that may be importing right now) */
        char st[600];                                       /* §machine-pkg — an import a power cut ended */
        snprintf(st, sizeof st, "%s/.osapkg-import", mg.install);
        if (!access(st, F_OK)) mi_pkg_clean(ins_tool(), mg.install);
    }
    if (remote()) su_boot_place_sync(mg.install);          /* §boot-names — what the service missed (it was not there yet) */
    mg.dirty = TRUE;
    /* §self-update — the background check (appliance-init) noted a newer release: ask (never automatic) */
    {
        su_state_t st = su_state();
        if (mg.launch_only) ;                              /* only the machine */
        else if ((st == SU_AVAILABLE || st == SU_FAILED) && !su_dismissed()) go(PG_UPDATE);
        else update_status_line();
        serial_printf("[manager] self-update: state %d · %s → %s\n", (int)st, su_installed(), su_version());
    }
    if (getenv("OSA_MANAGER_PAGE")) {                      /* §mgr-gpu-list — back where it was asked for */
        unsetenv("OSA_MANAGER_PAGE");
        mg.pg = PG_LIST; mg.nback = 0;
        go(PG_SETTINGS);
        mg.srow = 4;
        open_host_page();
    }
    /* appliance-init has something to tell (OSA_NOTICE — §win-boot-order's BitLocker warning) */
    const char *notice = getenv("OSA_NOTICE");
    if (notice && notice[0]) {
        snprintf(mg.status, sizeof mg.status, "%s", notice);
        mg.status_info = FALSE;
        serial_printf("[manager] notice: %s\n", notice);
        unsetenv("OSA_NOTICE");
    }
    /* §mgr-mouse — the cursor lives in this surface's pixels, starting mid-screen. */
    input_router_set_cursor_bounds(w, h);
    input_router_set_cursor((INT32)w / 2, (INT32)h / 2);
    input_router_get_cursor(&mg.ptr_x, &mg.ptr_y);
    mg.ptr_on = FALSE;
    serial_printf("[manager] screen %ux%u, text scale %u\n", w, h, mg.th.k);
}

/* §machine-env — a diagnostic OSAENV (NAME=VALUE lines) in the machine's own folder reaches the machines the Manager starts too
 * (appliance-init only reads the one of the folder it boots: from the Manager, manager/OSAENV).  What is already set wins.  The names go
 * into OSA_MACHINE_ENV so host_power_off takes them back out before the Manager — the next machine starts clean. */
static void machine_env(const char *dir)
{
    char p[760], line[512], names[1024] = "";
    snprintf(p, sizeof p, "%s/OSAENV", dir);
    FILE *f = fopen(p, "r"); if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq || eq == line) continue;
        *eq = 0;
        if (!strcmp(line, "PATH") || !strcmp(line, "HOME") || !strncmp(line, "LD_", 3) || getenv(line)) continue;
        if (strlen(names) + strlen(line) + 2 > sizeof names) break;
        setenv(line, eq + 1, 1);
        strcat(names, line); strcat(names, " ");
        serial_printf("[manager] machine env: %s=%s\n", line, eq + 1);
    }
    fclose(f);
    if (names[0]) setenv("OSA_MACHINE_ENV", names, 1);
}

static void start_machine(const mgr_machine_t *m, BOOLEAN setup_only)
{
    char dir[700], disks[720];
    snprintf(dir, sizeof dir, "%s/machines/%s", mg.install, m->name);
    snprintf(disks, sizeof disks, "%s/disks", mg.install);     /* the shared pool */
    serial_printf("[manager] start '%s' — re-exec with META_MOUNT=%s\n", m->name, dir);
    /* §manager-return: powering the machine off comes back here (host/reset.c) — except §mgr-start (a VM launcher): the
     * program ends with the machine. */
    if (mg.launch_only && !setup_only) { unsetenv("OSA_FROM_MANAGER"); unsetenv("OSA_MANAGER_META"); }
    else {
        if (getenv("META_MOUNT")) setenv("OSA_MANAGER_META", getenv("META_MOUNT"), 1);
        setenv("OSA_FROM_MANAGER", "1", 1);
    }
    setenv("META_MOUNT", dir, 1);
    setenv("OSA_POOL", disks, 1);
    setenv("OSA_MACHINE", m->name, 1);
    unsetenv("OSA_MANAGER");
    /* Settings…: the machine's Setup, and back here when Setup is left (vmm_main
     * §manager-settings · ui_setup setup_only) — with no VM behind it (§setup-novm,
     * 2026-11-25 user): the settings are files in the machine folder. */
    if (setup_only) { setenv("OSA_SETUP_ONLY", "1", 1); setenv("OSA_SETUP_NOVM", "1", 1); }
    else            { unsetenv("OSA_SETUP_ONLY"); unsetenv("OSA_SETUP_NOVM"); machine_env(dir); }
    host_reset_cold();             /* the same image swap a reboot uses; does not return */
}

/* §multi — the machine in a process of its own.  Its environment is made in ours (as start_machine does) and taken back
 * after: a child of a program with many threads may do nothing but exec. */
#ifndef _WIN32
static long run_fork(char *const *envp)                     /* envp NULL = ours */
{
    int keep[8], nk = 0, pp[2];
    const char *hd = getenv("KVM_HOST_DISKS");              /* the passthrough disks go along (box_prepare) — nothing else we have open */
    for (const char *f = hd ? strstr(hd, ":fd=") : NULL; f && nk < 8; f = strstr(f + 4, ":fd=")) keep[nk++] = atoi(f + 4);
    char *argv[] = { "/proc/self/exe", NULL };
    if (pipe(pp)) return 0;
    pid_t a = fork();
    if (a == 0) {                                           /* twice: the machine is not our child, nothing to wait for */
        pid_t b = fork();
        if (b) { (void)!write(pp[1], &b, sizeof b); _exit(0); }
        setsid();                                           /* the terminal's Ctrl+C ends the Manager, not the machines */
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        for (int fd = 3; fd < 4096; fd++) {
            BOOLEAN mine = FALSE;
            for (int k = 0; k < nk; k++) mine |= keep[k] == fd;
            if (!mine) close(fd);
        }
        if (envp) {                                         /* bare metal: the CPUs and the scheduling a fresh program starts with, and the screen */
            cpu_set_t cs;
            struct sched_param sp = { 0 };
            if (seat_supervisor_pid() > 0 && sched_getaffinity(seat_supervisor_pid(), sizeof cs, &cs) == 0) sched_setaffinity(0, sizeof cs, &cs);
            sched_setscheduler(0, SCHED_OTHER, &sp);
            setpriority(PRIO_PROCESS, 0, 0);
            seat_spawn_child();
            execve(argv[0], argv, envp);
            _exit(127);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    close(pp[1]);
    pid_t pid = 0;
    if (a > 0 && read(pp[0], &pid, sizeof pid) != (ssize_t)sizeof pid) pid = 0;
    close(pp[0]);
    if (a > 0) waitpid(a, NULL, 0);
    return pid > 0 ? (long)pid : 0;
}
#endif
static BOOLEAN run_machine(const mgr_machine_t *m)
{
    static const char *const vars[] = { "META_MOUNT", "OSA_POOL", "OSA_MACHINE", "OSA_MANAGER", "OSA_FROM_MANAGER", "OSA_MANAGER_META",
                                        "OSA_SETUP_ONLY", "OSA_SETUP_NOVM", "OSA_RUN_TAG", "OSA_PIDFILE", "OSA_MACHINE_ENV", "REEXEC" };
    enum { NV = sizeof vars / sizeof vars[0] };
    char *old[NV], dir[700], disks[720], tag[128];
    for (int i = 0; i < NV; i++) { const char *v = getenv(vars[i]); old[i] = v ? strdup(v) : NULL; }
    machine_dir(m->name, dir, sizeof dir);
    snprintf(disks, sizeof disks, "%s/disks", mg.install);
    unsetenv("OSA_FROM_MANAGER"); unsetenv("OSA_MANAGER_META"); unsetenv("OSA_MANAGER");
    unsetenv("OSA_SETUP_ONLY"); unsetenv("OSA_SETUP_NOVM");
    setenv("META_MOUNT", dir, 1);
    setenv("OSA_POOL", disks, 1);
    setenv("OSA_MACHINE", m->name, 1);
    setenv("REEXEC", "1", 1);                               /* no display warm-up in its POST (as when the Manager became the machine) */
    if (getenv("OSA_RUN_TAG")) { snprintf(tag, sizeof tag, "%s-%.60s", getenv("OSA_RUN_TAG"), m->name); setenv("OSA_RUN_TAG", tag, 1); }   /* a harness's events: each its own */
    unsetenv("OSA_PIDFILE");                                /* (the Manager's) */
    unsetenv("OSA_MACHINE_ENV");
    machine_env(dir);
    fflush(NULL);
#ifdef _WIN32
    long pid = (long)osa_win_start_machine();
#else
    long pid = run_fork(NULL);
#endif
    if (pid) { runreg_add(dir, (uint32_t)pid); box_marks_give(pid); }
    {   char v[1024]; const char *e = getenv("OSA_MACHINE_ENV");
        snprintf(v, sizeof v, "%s", e ? e : "");
        for (char *sv, *n = strtok_r(v, " ", &sv); n; n = strtok_r(NULL, " ", &sv)) unsetenv(n); }
    for (int i = 0; i < NV; i++) { if (old[i]) setenv(vars[i], old[i], 1); else unsetenv(vars[i]); free(old[i]); }
    box_marks_clear();                                      /* our copies of its disks: the machine has them now (failed: they go back) */
    serial_printf("[manager] start '%a' in a window of its own — process %u\n", m->name, (UINT64)pid);
    return pid != 0;
}

/* §multi on bare metal — `dir` (a machine's folder, or NULL = the Manager) in a process of its own that has the screen from
 * its first moment.  Its environment is made aside: this may be a machine, with its own settings in the environment. */
#ifndef _WIN32
typedef struct { char **v; int n; } envl_t;
static BOOLEAN env_has(const envl_t *e, const char *name, size_t len)
{
    for (int i = 0; i < e->n; i++) if (!strncmp(e->v[i], name, len) && e->v[i][len] == '=') return TRUE;
    return FALSE;
}
static void env_put(envl_t *e, const char *name, const char *val)
{
    char *t = NULL;
    if (asprintf(&t, "%s=%s", name, val) < 0) return;
    e->v = realloc(e->v, (size_t)(e->n + 2) * sizeof *e->v);
    e->v[e->n++] = t;
    e->v[e->n] = NULL;
}
/* the names (and values) in a machine folder's OSAENV */
static void env_file(const char *dir, envl_t *e)
{
    char p[760], line[512];
    snprintf(p, sizeof p, "%s/OSAENV", dir);
    FILE *f = fopen(p, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq || eq == line) continue;
        *eq = 0;
        if (!strcmp(line, "PATH") || !strcmp(line, "HOME") || !strncmp(line, "LD_", 3) || !strncmp(line, "OSA_SEAT", 8)) continue;
        if (!env_has(e, line, strlen(line))) env_put(e, line, eq + 1);
    }
    fclose(f);
}
static BOOLEAN run_beside(const char *name)
{
    static const char *const drop[] = { "META_MOUNT", "OSA_POOL", "OSA_MACHINE", "OSA_MANAGER", "OSA_FROM_MANAGER", "OSA_MANAGER_META",
                                        "OSA_SETUP_ONLY", "OSA_SETUP_NOVM", "OSA_MACHINE_ENV", "REEXEC", "OSA_NOTICE", "OSA_MANAGER_GPU",
                                        "OSA_MANAGER_PAGE", "OSA_MANAGER_LAST", "OSA_VIDCAP_RESUME" };
    envl_t own = { 0 }, add = { 0 }, e = { 0 };
    char dir[700], pool[720];
    const char *self = getenv("OSA_MANAGER") ? NULL : getenv("OSA_MACHINE");
    if (self) { machine_dir(self, dir, sizeof dir); env_file(dir, &own); }      /* what this machine set for itself */
    if (name) { machine_dir(name, dir, sizeof dir); env_file(dir, &add); }
    else      snprintf(dir, sizeof dir, "%s/manager", mg.install);
    { extern void host_display_carry(void); host_display_carry(); }      /* §screen-keep — on the monitor that is in use */
    for (char **v = environ; *v; v++) {
        const size_t len = strcspn(*v, "=");
        BOOLEAN skip = env_has(&own, *v, len);
        for (unsigned i = 0; i < sizeof drop / sizeof drop[0]; i++) skip |= strlen(drop[i]) == len && !strncmp(*v, drop[i], len);
        if (skip || !(*v)[len]) continue;
        char nm[128];
        snprintf(nm, sizeof nm, "%.*s", (int)(len < sizeof nm ? len : sizeof nm - 1), *v);
        env_put(&e, nm, *v + len + 1);
    }
    for (int i = 0; i < add.n; i++) {                       /* (what the computer's own start set wins, as in machine_env) */
        char *eq = strchr(add.v[i], '=');
        const size_t len = (size_t)(eq - add.v[i]);
        if (env_has(&e, add.v[i], len)) continue;
        *eq = 0;
        env_put(&e, add.v[i], eq + 1);
        serial_printf("[manager] machine env: %a=%a\n", add.v[i], eq + 1);
    }
    env_put(&e, "META_MOUNT", dir);
    if (name) {
        snprintf(pool, sizeof pool, "%s/disks", mg.install);
        env_put(&e, "OSA_POOL", pool);
        env_put(&e, "OSA_MACHINE", name);
        env_put(&e, "REEXEC", "1");                         /* the monitor is lit: no warm-up in its POST */
    } else {
        env_put(&e, "OSA_MANAGER", "1");
        if (self) env_put(&e, "OSA_MANAGER_LAST", self);
    }
    fflush(NULL);
    seat_spawn_before();
    const long pid = run_fork(e.v);
    if (pid) runreg_add(dir, (uint32_t)pid);
    else seat_spawn_failed();
    unsetenv("OSA_GPU_DEFERRED");                           /* (the first machine brings the GPU up; not the next one again) */
    serial_printf("[manager] start '%a' beside the others — process %u\n", name ? name : "OS Adapter Manager", (UINT64)pid);
    for (int k = 0; k < 3; k++) {
        envl_t *x = k == 0 ? &own : k == 1 ? &add : &e;
        for (int i = 0; i < x->n; i++) free(x->v[i]);
        free(x->v);
    }
    return pid != 0;
}
/* the list, in a program that is not the Manager */
static void borrow_list(void)
{
    if (ui_mode() == UI_MODE_MANAGER) { run_poll(); return; }
    const char *i = getenv("OSA_INSTALL");
    snprintf(mg.install, sizeof mg.install, "%s", i ? i : "");
    scan_machines();
}
int ui_manager_off_machines(mgr_off_t *out, int cap)
{
    int n = 0;
    borrow_list();
    for (int i = 0; i < mg.n && n < cap; i++) {
        const mgr_machine_t *m = &mg.m[i];
        if (machine_runs(m->name)) continue;
        snprintf(out[n].name, sizeof out[n].name, "%s", m->name);
        if (m->ram_mb) snprintf(out[n].info, sizeof out[n].info, "%s  %4u MB", machine_class_label(m), (unsigned)m->ram_mb);
        else           snprintf(out[n].info, sizeof out[n].info, "%s", machine_class_label(m));
        n++;
    }
    return n;
}
int ui_manager_start_beside(const char *machine, BOOLEAN anyway, char *why, UINTN cap)
{
    char keep[sizeof mg.status];
    const BOOLEAN info = mg.status_info;
    int ok = MGR_START_NO;
    memcpy(keep, mg.status, sizeof keep);
    snprintf(mg.status, sizeof mg.status, "\"%.60s\" could not be started.", machine);
    for (int i = 0; i < mg.n && !ok; i++)
        if (!strcmp(mg.m[i].name, machine)) {
            if (machine_runs(machine) || !run_fits(&mg.m[i])) break;
            if (!anyway && no_core_left(why, cap)) ok = MGR_START_ASK;
            else if (run_beside(machine)) ok = MGR_START_YES;
            else break;
        }
    if (ok != MGR_START_ASK) snprintf(why, cap, "%s", ok ? "" : mg.status);
    memcpy(mg.status, keep, sizeof keep);
    mg.status_info = info;
    return ok;
}
BOOLEAN ui_manager_open_beside(char *why, UINTN cap)
{
    const char *i = getenv("OSA_INSTALL");
    if (ui_mode() != UI_MODE_MANAGER) snprintf(mg.install, sizeof mg.install, "%s", i ? i : "");
    const BOOLEAN ok = run_beside(NULL);
    snprintf(why, cap, "%s", ok ? "" : "The Manager could not be started.");
    return ok;
}
#else
int     ui_manager_off_machines(mgr_off_t *out, int cap) { (void)out; (void)cap; return 0; }
int     ui_manager_start_beside(const char *machine, BOOLEAN anyway, char *why, UINTN cap) { (void)machine; (void)anyway; (void)why; (void)cap; return MGR_START_NO; }
BOOLEAN ui_manager_open_beside(char *why, UINTN cap) { (void)why; (void)cap; return FALSE; }
#endif
void ui_manager_say(const char *say, BOOLEAN bad)
{
    run_poll();                                             /* (it would say «… is off» itself) */
    if (say[0]) { snprintf(mg.status, sizeof mg.status, "%s", say); mg.status_info = !bad; }
    mg.dirty = TRUE;
}

static void ask_cores(const char *name)
{
    snprintf(mg.cur, sizeof mg.cur, "%s", name);
    go(PG_CORES);
    mg.dirty = TRUE;
}

/* §create-busy — the worker makes it; here the seconds go up until it has ended (keys are refused meanwhile). */
static void create_tick(void)
{
    static UINT64 t0;                                       /* 0 = not started */
    static UINT32 shown;
    char err[160] = "";
    EFI_STATUS st;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (!t0 && !EFI_ERROR(st = mgr_create_start(mg.install, &mg.nw, err, sizeof err))) { t0 = (UINT64)ts.tv_sec; shown = 0; return; }
    if (t0 && !mgr_create_poll(&st, err, sizeof err)) {
        UINT32 sec = (UINT32)((UINT64)ts.tv_sec - t0);
        if (sec != shown) {
            shown = sec;
            char pr[64];
            if (mgr_create_progress(pr, sizeof pr)) snprintf(mg.status, sizeof mg.status, "Writing the disk: %s.  Esc = Cancel", pr);
            else                                    snprintf(mg.status, sizeof mg.status, "Creating the machine... %u s", sec);
            mg.status_info = TRUE;
            mg.dirty = TRUE;
        }
        return;
    }
    t0 = 0;
    mg.act = ACT_NONE;
    mg.dirty = TRUE;
    if (EFI_ERROR(st)) {
        snprintf(mg.status, sizeof mg.status, "%s", err[0] ? err : "Could not create the machine.");
        mg.status_info = FALSE;
        return;                                    /* stay on the summary */
    }
    snprintf(mg.select_after, sizeof mg.select_after, "%s", mg.nw.name);
    scan_machines();
    mg.pg = PG_LIST; mg.nback = 0;
    snprintf(mg.status, sizeof mg.status, "Created \"%s\".  Enter starts it.", mg.nw.name);
    mg.status_info = TRUE;
}

void ui_manager_tick(void)
{
    if (mg.order_dirty && (mg.act != ACT_NONE || mono_ms() - mg.order_ms > 500)) order_flush();
    if (mg.act == ACT_START || mg.act == ACT_SETTINGS) {
        BOOLEAN settings = mg.act == ACT_SETTINGS;
        mg.act = ACT_NONE;
        const mgr_row_t *r = &mg.rows[mg.sel];
        static BOOLEAN box_said;                            /* §box: «Checking…» on screen first, then the check */
        if (!settings && remote() && !box_said) {
            box_said = TRUE;
            mg.act = ACT_START;
            snprintf(mg.status, sizeof mg.status, "Checking its disks... (a physical disk asks for the administrator password)");
            mg.status_info = TRUE;
            mg.dirty = TRUE;
            goto drawn;
        }
        box_said = FALSE;
        if (!settings && remote()) {                        /* §box — the machine in a window on this OS */
            const mgr_machine_t *bm = NULL;
            if (mg.pg == PG_MACHINE) { for (int i = 0; i < mg.n; i++) if (!strcmp(mg.m[i].name, mg.cur)) bm = &mg.m[i]; }
            else if (r->kind == ROW_MACHINE) bm = &mg.m[r->machine];
            if (bm && machine_runs(bm->name)) {             /* §multi — its window instead */
                run_show(bm->name);
                mg.status[0] = 0;
                mg.dirty = TRUE;
                if (mg.launch_only) host_power_off();
                return;
            }
            char cw[200];
            const BOOLEAN anyway = mg.cores_ok, fits = !bm || run_fits(bm);
            mg.cores_ok = FALSE;
            if (bm && fits && !anyway && multi() && no_core_left(cw, sizeof cw)) { ask_cores(bm->name); return; }
            if (bm && (!fits || !box_prepare(bm))) { if (mg.launch_only) launch_failed(); mg.dirty = TRUE; return; }
            if (bm && !mg.launch_only) {
                mg.status_info = run_machine(bm);
                snprintf(mg.status, sizeof mg.status, mg.status_info ? "\"%.60s\" runs in its own window." : "\"%.60s\" could not be started.", bm->name);
                run_poll();
                mg.dirty = TRUE;
                return;
            }
        }
#ifndef _WIN32
        if (!settings && seat_on()) {                       /* §multi — bare metal: beside us, or back to it */
            const char *nm = mg.pg == PG_MACHINE ? mg.cur : r->kind == ROW_MACHINE ? mg.m[r->machine].name : NULL;
            char name[64], why[sizeof mg.status];
            if (!nm) return;
            snprintf(name, sizeof name, "%.63s", nm);
            mg.status[0] = 0;
            mg.dirty = TRUE;
            if (machine_runs(name)) { run_show(name); return; }
            const BOOLEAN anyway = mg.cores_ok;
            mg.cores_ok = FALSE;
            const int st = ui_manager_start_beside(name, anyway, why, sizeof why);
            if (st == MGR_START_ASK) { ask_cores(name); return; }
            if (st == MGR_START_NO) { mg.status_info = FALSE; snprintf(mg.status, sizeof mg.status, "%s", why); }
            run_poll();
            return;
        }
#endif
        if (settings && mg.pg == PG_MACHINE && now_runs()) { mg.dirty = TRUE; return; }
        if (mg.pg == PG_MACHINE) {                          /* from the machine menu: by name */
            for (int i = 0; i < mg.n; i++)
                if (!strcmp(mg.m[i].name, mg.cur)) start_machine(&mg.m[i], settings);
        } else if (r->kind == ROW_MACHINE) start_machine(&mg.m[r->machine], settings);
    } else if (mg.act == ACT_POWER) {
        mg.act = ACT_NONE;
        host_power_off();
    } else if (mg.act == ACT_CREATE && !mg.dirty) {
        create_tick();
    }
    ins_tick();
    {                                                       /* §mgr-mouse — hover */
        INT32 x, y;
        input_router_get_cursor(&x, &y);
        if (x != mg.ptr_x || y != mg.ptr_y) {
            mg.ptr_x = x; mg.ptr_y = y;
            mg.ptr_on = TRUE;
            if (ui_term_is_open()) { if (ui_term_pointer(x, y)) mg.dirty = TRUE; }
            else if (mg.act != ACT_CREATE) hover(x, y);
        }
    }
    {                                                       /* §self-update — progress · done */
        static su_state_t last = SU_NONE;
        static UINT64 next_ms;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        UINT64 now = (UINT64)ts.tv_sec * 1000 + (UINT64)ts.tv_nsec / 1000000;
        if (now >= next_ms) {
            next_ms = now + 500;
            run_poll();                                     /* §multi */
            off_wait_tick();
            runreg_busy(mg.act == ACT_CREATE || mg.pg == PG_X_RUN || mg.pg == PG_INS_RUN);     /* it writes something: not to be closed from the switcher */
            su_state_t st = su_state();
            if (mg.pg == PG_LIST && mg.act == ACT_NONE && !ui_term_is_open() && ui_term_offered()) {   /* §host-drivers — what osa-drivers could not load, once */
                FILE *nf = fopen("/run/osa-drivers.note", "r");
                if (nf) {
                    if (fgets(mg.status, sizeof mg.status, nf)) { mg.status[strcspn(mg.status, "\n")] = 0; mg.status_info = FALSE; mg.dirty = TRUE; }
                    fclose(nf);
                    unlink("/run/osa-drivers.note");
                }
            }
            /* back on the list (Esc clears the status line): say again where the update stands */
            if (mg.pg == PG_LIST && !mg.status[0] && (st == SU_RUNNING || st == SU_READY)) { update_status_line(); mg.dirty = TRUE; }
            if (st == SU_RUNNING || st != last) {
                if (mg.pg == PG_UPDATE) build_page(PG_UPDATE);
                else if (mg.pg == PG_LIST && (st == SU_RUNNING || st == SU_READY)) update_status_line();
                else if (mg.pg == PG_LIST && st == SU_FAILED && last == SU_RUNNING) {
                    mg.status_info = FALSE;
                    snprintf(mg.status, sizeof mg.status, "The update download failed: %s", su_error());
                }
                mg.dirty = TRUE;
            }
            if (st != last) serial_printf("[manager] self-update: state %d -> %d (%s)\n", (int)last, (int)st, su_version());
            last = st;
        }
    }
    if (ui_term_tick()) mg.dirty = TRUE;                    /* closed: the page is whole again */
drawn:
    if (!mg.dirty) {
        if (mg.pg == PG_LIST && !mg.launch_only && !ui_term_is_open()) ui_vmenu_beat(&hypervisor_surface);   /* §vm-beat */
        ui_term_draw(&hypervisor_surface, FALSE);
        return;
    }
    mg.dirty = FALSE;
    draw();
}
