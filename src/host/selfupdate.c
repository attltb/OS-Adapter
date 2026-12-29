/* selfupdate.c — see selfupdate.h (docs/platform/DESIGN-SELF-UPDATE.md §5). */
#define _GNU_SOURCE
#include "host/selfupdate.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/wait.h>
#endif

static char g_ver[64], g_inst[64], g_err[200];
static unsigned g_size_mb, g_prog_mb;
static int g_dismissed;

static const char *install(void) { const char *i = getenv("OSA_INSTALL"); return i && *i ? i : NULL; }
/* the helper: the appliance's /usr/bin/osa-install · OSA_INSTALL_TOOL (a dev box's build/osa-install) · Windows:
 * osa-install.exe beside this exe (the bundle's folder — §win-selfupdate) */
static const char *tool(void)
{
    const char *t = getenv("OSA_INSTALL_TOOL");
    if (t && *t) return t;
#ifdef _WIN32
    static char w8[MAX_PATH * 3];
    wchar_t w[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, w, MAX_PATH);
    if (!n || n >= MAX_PATH) return NULL;
    wchar_t *sl = wcsrchr(w, L'\\');
    if (!sl || (size_t)(sl - w) + 18 >= MAX_PATH) return NULL;
    wcscpy(sl + 1, L"osa-install.exe");
    if (GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, w8, sizeof w8, NULL, NULL);
    return w8;
#else
    return access("/usr/bin/osa-install", X_OK) == 0 ? "/usr/bin/osa-install" : NULL;
#endif
}

static int read_text(const char *p, char *buf, size_t cap)
{
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    return 0;
}
static void ini_val(const char *t, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    size_t kl = strlen(key);
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        if (strncmp(l, key, kl)) continue;
        const char *v = l + kl;
        while (*v == ' ' || *v == '\t') v++;
        if (*v != '=') continue;
        v++;
        while (*v == ' ' || *v == '\t') v++;
        size_t n = strcspn(v, "\r\n");
        snprintf(out, cap, "%.*s", (int)n, v);
        return;
    }
}
/* dotted numbers, number by number (osi_version_cmp's twin — the VMM does not link the installer core) */
static int ver_cmp(const char *a, const char *b)
{
    while ((a && *a) || (b && *b)) {
        unsigned long x = 0, y = 0;
        if (a && *a >= '0' && *a <= '9') x = strtoul(a, (char **)&a, 10);
        if (b && *b >= '0' && *b <= '9') y = strtoul(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (a && *a == '.') a++; else a = NULL;
        if (b && *b == '.') b++; else b = NULL;
    }
    return 0;
}

#ifdef _WIN32
static wchar_t *su_w(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = malloc(sizeof *w * (size_t)(n > 0 ? n : 1));
    if (w) { w[0] = 0; if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n); }
    return w;
}
/* alive and still osa-install (a pid Windows gave to another program since is not ours) */
static DWORD fetch_pid(const char *in)
{
    char p[700], b[32];
    snprintf(p, sizeof p, "%s/.update/fetch.pid", in);
    if (read_text(p, b, sizeof b) != 0) return 0;
    DWORD pid = (DWORD)strtoul(b, NULL, 10);
    if (!pid) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    DWORD code = 0, n = MAX_PATH;
    wchar_t img[MAX_PATH];
    int ours = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE && QueryFullProcessImageNameW(h, 0, img, &n) &&
               wcsstr(img, L"osa-install") != NULL;
    CloseHandle(h);
    return ours ? pid : 0;
}
#else
static pid_t fetch_pid(const char *in)
{
    char p[700], b[32];
    snprintf(p, sizeof p, "%s/.update/fetch.pid", in);
    if (read_text(p, b, sizeof b) != 0) return 0;
    pid_t pid = (pid_t)atoi(b);
    if (pid <= 0 || (kill(pid, 0) != 0 && errno == ESRCH)) return 0;
    /* a reused pid: only ours if it is still osa-install */
    snprintf(p, sizeof p, "/proc/%d/cmdline", (int)pid);
    if (read_text(p, b, sizeof b) != 0 || !strstr(b, "osa-install")) return 0;
    return pid;
}
#endif

static su_state_t su_read(void);
/* Setup draws often and asks several times a frame: read the files at most every 250 ms */
static unsigned long long g_last_ms;
static su_state_t g_last = SU_NONE;
su_state_t su_state(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long long now = (unsigned long long)ts.tv_sec * 1000 + (unsigned long long)ts.tv_nsec / 1000000;
    if (g_last_ms && now - g_last_ms < 250) return g_last;
    g_last_ms = now;
    return g_last = su_read();
}

static su_state_t su_read(void)
{
    const char *in = install();
    char p[700], t[2048], size[32];
    g_ver[0] = g_err[0] = 0;
    g_inst[0] = 0;
    if (!in || !tool()) return SU_NONE;
    snprintf(p, sizeof p, "%s/boot/VERSION", in);
    if (read_text(p, g_inst, sizeof g_inst) == 0) g_inst[strcspn(g_inst, "\r\n \t")] = 0;
    snprintf(p, sizeof p, "%s/manager/UPDATE.INI", in);
    if (read_text(p, t, sizeof t) == 0) {
        ini_val(t, "available", g_ver, sizeof g_ver);
        ini_val(t, "size", size, sizeof size);
        g_size_mb = (unsigned)((strtoull(size, NULL, 10) + (1u << 20) - 1) >> 20);
    }
    /* staged → ready (whatever UPDATE.INI says) */
    snprintf(p, sizeof p, "%s/boot.new/.staged", in);
    char st[64];
    if (read_text(p, st, sizeof st) == 0) {
        st[strcspn(st, "\r\n")] = 0;
        snprintf(g_ver, sizeof g_ver, "%s", st);
        return SU_READY;
    }
    if (!g_ver[0] || ver_cmp(g_ver, g_inst) <= 0) { g_ver[0] = 0; return SU_NONE; }
    if (fetch_pid(in)) {
        /* received so far = the release files in .update (a piece each, or the whole bundle of an older
         * release) — the fetch clears them before it starts and once it is done (§나눠 받기) */
        unsigned long long got = 0;
        snprintf(p, sizeof p, "%s/.update", in);
        DIR *d = opendir(p);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (strncmp(e->d_name, "osa-", 4) || l < 5 || strcmp(e->d_name + l - 4, ".tar")) continue;
            char f[800];
            struct stat sb;
            snprintf(f, sizeof f, "%s/%s", p, e->d_name);
            if (stat(f, &sb) == 0) got += (unsigned long long)sb.st_size;
        }
        if (d) closedir(d);
        g_prog_mb = (unsigned)(got >> 20);
        return SU_RUNNING;
    }
    snprintf(p, sizeof p, "%s/.update/fetch.log", in);
    if (read_text(p, t, sizeof t) == 0 && t[0]) {
        /* the last non-empty line */
        char *e = t + strlen(t);
        while (e > t && (e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
        char *l = strrchr(t, '\n');
        l = l ? l + 1 : t;
        if (!strncmp(l, "osa-install: ", 13)) l += 13;
        if (strncmp(l, "staged ", 7)) { snprintf(g_err, sizeof g_err, "%s", l); return SU_FAILED; }
    }
    return SU_AVAILABLE;
}

const char *su_version(void)   { return g_ver; }
const char *su_installed(void) { return g_inst; }
unsigned    su_size_mb(void)   { return g_size_mb; }
unsigned    su_progress_mb(void) { return g_prog_mb; }
const char *su_error(void)     { return g_err; }
void        su_dismiss(void)   { g_dismissed = 1; }
int         su_dismissed(void) { return g_dismissed; }

int su_start(void)
{
    const char *in = install(), *t = tool();
    if (!in || !t || fetch_pid(in)) return -1;
    char d[700], log[760], pidf[760];
    snprintf(d, sizeof d, "%s/.update", in);
    mkdir(d, 0755);
    snprintf(log, sizeof log, "%s/fetch.log", d);
    snprintf(pidf, sizeof pidf, "%s/fetch.pid", d);
    unlink(log);
#ifdef _WIN32
    /* a process of its own (no console · not ended with this one — the Manager may be closed meanwhile), its output
     * into fetch.log; the pid file is written here, before su_state next looks */
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    wchar_t *wl = su_w(log);
    HANDLE lf = wl ? CreateFileW(wl, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
    free(wl);
    if (lf == INVALID_HANDLE_VALUE) return -1;
    char cl[2200];
    snprintf(cl, sizeof cl, "\"%s\" update-fetch --dir \"%s\"", t, in);
    wchar_t *wt = su_w(t), *wc = su_w(cl);
    STARTUPINFOW si = { 0 };
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = lf;
    si.hStdInput = NULL;
    PROCESS_INFORMATION pi;
    BOOL ok = wt && wc && (CreateProcessW(wt, wc, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB, NULL, NULL, &si, &pi) ||
                           CreateProcessW(wt, wc, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi));   /* a job that forbids breaking away */
    free(wt); free(wc);
    CloseHandle(lf);
    if (!ok) return -1;
    FILE *pf = fopen(pidf, "w");
    if (pf) { fprintf(pf, "%lu\n", (unsigned long)pi.dwProcessId); fclose(pf); }
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    g_last_ms = 0;
    return 0;
#else
    /* double fork: the fetcher is nobody's child once we re-exec (it outlives a machine start) */
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        setsid();
        pid_t q = fork();
        if (q != 0) _exit(q < 0);
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        FILE *pf = fopen(pidf, "w");
        if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
        /* PATH: busybox (wget · tar) lives in /bin in the appliance */
        setenv("PATH", "/bin:/usr/bin:/sbin:/usr/sbin", 0);
        execl(t, "osa-install", "update-fetch", "--dir", in, (char *)NULL);
        _exit(127);
    }
    int st;
    waitpid(p, &st, 0);
    g_last_ms = 0;                                  /* the next su_state reads afresh */
    /* wait for the pid file, so the next su_state sees RUNNING */
    for (int i = 0; i < 50 && !fetch_pid(in); i++) usleep(10000);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
#endif
}

/* §own-grub: a Linux's GRUB takes the machines' names from the EFI system partition.  On the appliance (root) they are
 * renewed at once, by a process of its own; on a Linux desktop (§boot-names) the package's root service does it when a
 * byte goes into its FIFO — which folder and which partition it knows itself.  No service there (no systemd · Windows):
 * the appliance does it at its next start. */
void su_boot_place_sync(const char *inst)
{
#ifndef _WIN32
    char rec[1100];
    const char *t = tool();
    snprintf(rec, sizeof rec, "%s/manager/BOOTESP.INI", inst);
    if (access(rec, F_OK) != 0) return;
    if (geteuid() != 0) {
        int fd = open("/run/os-adapter/boot-names", O_WRONLY | O_NONBLOCK | O_CLOEXEC);   /* OSI_NAMES_FIFO · no reader = fails */
        struct stat fst;
        int ok = fd >= 0 && fstat(fd, &fst) == 0 && S_ISFIFO(fst.st_mode) && write(fd, "\n", 1) == 1;
        if (fd >= 0) close(fd);
        printf("[manager] boot-names: %s\n", ok ? "asked the service" : "no service - the Linux GRUB menu follows at OS Adapter's next start");
        return;
    }
    if (!t) return;
    pid_t p = fork();
    if (p < 0) return;
    if (p == 0) {
        setsid();
        if (fork() != 0) _exit(0);
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        execl(t, "osa-install", "boot-place-sync", "--dir", inst, (char *)NULL);
        _exit(127);
    }
    int st;
    waitpid(p, &st, 0);
#else
    (void)inst;
#endif
}
