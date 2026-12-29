/*
 * osab.c — OSAB.EXE: the guest half of the cross-emulator Windows comparison (ours · QEMU-KVM · QEMU-TCG).
 *
 * One binary for Windows 95 · 98 · XP (ANSI API, msvcrt only).  It is started at every logon (HKLM\...\Run) and
 * looks for a scenario file \OSAB\SCEN.TXT on the drives D: … Z:.  No scenario → it exits at once, so the master
 * behaves like a plain installation.  With one, it runs the lines in order, appends one result line per step to
 * \OSAB\OUT.TXT on the same drive (flushed per line — the host reads the disk after the guest powers off) and
 * powers off at the end.
 *
 * Build (12-14): i686-w64-mingw32-gcc -O2 -march=pentium-mmx -mwindows -s -o osab.exe osab.c -luser32 -lgdi32
 *   -mwindows: a console-subsystem build blocks Win98 shutdown (it sits in Sleep after ExitWindowsEx).
 *   -march=pentium-mmx: no FCOMI/FUCOMI/FCMOV in our code — DOSBox-X's dynamic cores mis-execute them.
 *   The w98 · w98v · xp masters of 12-09 carry the earlier i686 build (same timing code; numbers printed by printf).
 *
 * Times come from the guest clock (QueryPerformanceCounter).  Whether that clock is the wall clock is checked from
 * the host: `marker` fills the screen with one colour and the host, sampling the screen, notes the wall time it
 * first saw it — two markers give a guest interval and a host interval for the same stretch (tools/winbench/osab-run.sh).
 *
 * Scenario lines (fields split on spaces; the command line is the rest of the line):
 *   marker <rrggbb> <ms>                       full-screen colour, topmost, for <ms>
 *   sleep <ms>
 *   log <text>
 *   launch <name> <timeout_ms> <title|-> <cmd> start a program and time it until its window is visible (title substring,
 *                                              or «-» = any titled visible top-level window of that process) and until
 *                                              WaitForInputIdle returns; then WM_CLOSE it
 *   folder <name> <timeout_ms> <title> <min> <cmd>
 *                                              like launch, then wait until the window's list view holds >= <min> items
 *                                              and has stopped growing for 250 ms (that quiet time is not counted)
 *   run <name> <timeout_ms> <cmd>              start and wait for the process to exit (console programs: hidden)
 *   bg <cmd>                                   start in the background (typeperf); killed at `bgstop` / the end
 *   bgstop
 *   mode <w> <h> <bpp>                         set and save the display mode (CDS_UPDATEREGISTRY | CDS_GLOBAL) — the same
 *                                              desktop size on every axis (the EDID-preferred size differs between them)
 *   poweroff
 * «%D%» anywhere in a line is replaced by the scenario disk's drive (e.g. «E:»).
 *
 * Result lines:  <step> <name> <key>=<ms> ... rc=<exit code> — and a header with the QPC frequency and GetTickCount.
 */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <io.h>
#include <stdlib.h>
#include <string.h>

#ifndef LVM_GETITEMCOUNT
#define LVM_GETITEMCOUNT 0x1004
#endif

static FILE *out;
static LARGE_INTEGER qf, q0;
static char drive[4];
static HANDLE bgp[8];
static int nbg;

static double now_ms(void)
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (double)(q.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
}

/* F1(x) = x with one decimal, formatted with integer arithmetic (same text as printf "%.1f" for |x| < 2^31/10).
 * Not printf: the runtime's float-to-text (gdtoa) uses FCOMI/FUCOMI, which DOSBox-X's dynamic cores mis-emulate
 * (garbled digits ':;<=>?@' and nan in OUT.TXT, 12-14) — the measured values themselves were fine.  Rotating buffers:
 * up to 4 F1() per emit. */
static const char *F1(double x)
{
    static char buf[4][24]; static int k;
    char *b = buf[k++ & 3];
    unsigned long long u; memcpy(&u, &x, 8);              /* sign · nan from the bits — no x87 compare */
    if ((u & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) return "nan";
    int neg = (int)(u >> 63);
    long h = (long)(x * 100.0);                           /* truncation (FISTP under the CRT's control word) */
    long a = h < 0 ? -h : h; a = (a + 5) / 10;            /* round half away from zero, like printf */
    sprintf(b, "%s%ld.%ld", neg ? "-" : "", a / 10, a % 10);
    return b;
}

static void emit(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
    FlushFileBuffers((HANDLE)_get_osfhandle(_fileno(out)));
}

/* ---- marker: a topmost popup the size of the screen, one colour ---- */
static COLORREF mcol;
static LRESULT CALLBACK mproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; HBRUSH b = CreateSolidBrush(mcol);
        GetClientRect(h, &r); FillRect(dc, &r, b); DeleteObject(b); EndPaint(h, &ps); return 0;
    }
    if (m == WM_SETCURSOR) { SetCursor(NULL); return TRUE; }
    return DefWindowProcA(h, m, w, l);
}

static void pump_for(double ms)
{
    double end = now_ms() + ms;
    MSG msg;
    while (now_ms() < end) {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
        Sleep(5);
    }
}

static void do_marker(unsigned rgb, unsigned ms)
{
    static int reg;
    HWND h;
    double t;
    if (!reg) {
        WNDCLASSA wc; memset(&wc, 0, sizeof wc);
        wc.lpfnWndProc = mproc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "OSABMARK";
        RegisterClassA(&wc); reg = 1;
    }
    mcol = RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
    h = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, "OSABMARK", "", WS_POPUP | WS_VISIBLE, 0, 0,
                        GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), NULL, NULL, GetModuleHandleA(NULL), NULL);
    UpdateWindow(h);
    GdiFlush();
    t = now_ms();
    emit("marker %06x shown=%s", rgb, F1(t));
    pump_for(ms);
    DestroyWindow(h);
    pump_for(200);
}

/* ---- window search ---- */
struct find { DWORD pid; const char *title; HWND hit; };
static BOOL CALLBACK find_cb(HWND h, LPARAM l)
{
    struct find *f = (struct find *)l;
    char t[256]; RECT r; DWORD pid = 0;
    if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
    GetWindowRect(h, &r);
    if (r.right - r.left < 50 || r.bottom - r.top < 50) return TRUE;
    t[0] = 0; GetWindowTextA(h, t, sizeof t);
    if (!t[0]) return TRUE;
    if (f->title) { if (!strstr(t, f->title)) return TRUE; }
    else { GetWindowThreadProcessId(h, &pid); if (pid != f->pid) return TRUE; }
    f->hit = h; return FALSE;
}
static HWND find_win(DWORD pid, const char *title)
{
    struct find f; f.pid = pid; f.title = title; f.hit = NULL;
    EnumWindows(find_cb, (LPARAM)&f);
    return f.hit;
}
static BOOL CALLBACK lv_cb(HWND h, LPARAM l)
{
    char c[64]; c[0] = 0; GetClassNameA(h, c, sizeof c);
    if (!strcmp(c, "SysListView32") && IsWindowVisible(h)) { *(HWND *)l = h; return FALSE; }
    return TRUE;
}

static int start(const char *cmd, int hidden, PROCESS_INFORMATION *pi)
{
    STARTUPINFOA si; char buf[1024];
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    if (hidden) { si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE; }
    lstrcpynA(buf, cmd, sizeof buf);
    return CreateProcessA(NULL, buf, NULL, NULL, FALSE, hidden ? CREATE_NEW_CONSOLE : 0, NULL, NULL, &si, pi);
}

static void close_win(HWND h, PROCESS_INFORMATION *pi)
{
    if (h) PostMessageA(h, WM_CLOSE, 0, 0);
    if (pi->hProcess && WaitForSingleObject(pi->hProcess, 8000) == WAIT_TIMEOUT) TerminateProcess(pi->hProcess, 1);
}

static void do_launch(int step, const char *name, unsigned tmo, const char *title, int min_items, const char *cmd)
{
    PROCESS_INFORMATION pi; double t0, tw = -1, ti = -1, tl = -1; HWND h = NULL; DWORD w;
    memset(&pi, 0, sizeof pi);
    t0 = now_ms();
    if (!start(cmd, 0, &pi)) { emit("%d %s FAIL start err=%lu", step, name, GetLastError()); return; }
    w = WaitForInputIdle(pi.hProcess, tmo);
    if (w == 0) ti = now_ms() - t0;
    while (now_ms() - t0 < tmo) {
        h = find_win(pi.dwProcessId, title);
        if (h) { tw = now_ms() - t0; break; }
        Sleep(5);
    }
    if (h && min_items > 0) {
        HWND lv = NULL; int last = -1; double tchg = now_ms();
        while (now_ms() - t0 < tmo) {
            int n;
            if (!lv) EnumChildWindows(h, lv_cb, (LPARAM)&lv);
            n = lv ? (int)SendMessageA(lv, LVM_GETITEMCOUNT, 0, 0) : -1;
            if (n != last) { last = n; tchg = now_ms(); }
            else if (n >= min_items && now_ms() - tchg >= 250) { tl = tchg - t0; break; }
            Sleep(5);
        }
        emit("%d %s win=%s idle=%s list=%s items=%d", step, name, F1(tw), F1(ti), F1(tl), last);
    } else {
        emit("%d %s win=%s idle=%s", step, name, F1(tw), F1(ti));
    }
    pump_for(500);
    close_win(h, &pi);
    if (pi.hProcess) { CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
    pump_for(500);
}

static void do_run(int step, const char *name, unsigned tmo, const char *cmd)
{
    PROCESS_INFORMATION pi; double t0, t; DWORD rc = 0xFFFFFFFF;
    t0 = now_ms();
    if (!start(cmd, 1, &pi)) { emit("%d %s FAIL start err=%lu", step, name, GetLastError()); return; }
    if (WaitForSingleObject(pi.hProcess, tmo) == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        emit("%d %s TIMEOUT %u", step, name, tmo);
    } else {
        t = now_ms() - t0;
        GetExitCodeProcess(pi.hProcess, &rc);
        emit("%d %s time=%s rc=%lu", step, name, F1(t), rc);
    }
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
}

/* rununtil — start <cmd> in <dir> (window shown), poll <file> every 250 ms until it contains <text>, then end the
 * process.  For programs that have no «quit when done» (the Quake 2 demo build ignores exec of a cfg) on 9x, which
 * lacks findstr / taskkill.  time = start → text seen. */
static void do_rununtil(int step, const char *name, unsigned tmo, const char *dir, const char *file, const char *text,
                        const char *cmd)
{
    STARTUPINFOA si; PROCESS_INFORMATION pi; char buf[1024], fb[65536]; double t0; int hit = 0;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    lstrcpynA(buf, cmd, sizeof buf);
    DeleteFileA(file);
    t0 = now_ms();
    if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        emit("%d %s FAIL start err=%lu", step, name, GetLastError()); return;
    }
    while (now_ms() - t0 < tmo) {
        HANDLE h = CreateFileA(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD n = 0; ReadFile(h, fb, sizeof fb - 1, &n, NULL); CloseHandle(h); fb[n] = 0;
            if (strstr(fb, text)) { hit = 1; break; }
        }
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
        pump_for(250);
    }
    if (hit) emit("%d %s time=%s rc=0", step, name, F1(now_ms() - t0));
    else emit("%d %s TIMEOUT %u", step, name, tmo);
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
}

static void poweroff(void)
{
    HANDLE tok; TOKEN_PRIVILEGES tp;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {   /* NT; fails harmlessly on 9x */
        LookupPrivilegeValueA(NULL, "SeShutdownPrivilege", &tp.Privileges[0].Luid);
        tp.PrivilegeCount = 1; tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
        CloseHandle(tok);
    }
    ExitWindowsEx(EWX_POWEROFF | EWX_SHUTDOWN | EWX_FORCE, 0);
}

static char *field(char **p)
{
    char *s = *p, *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s;
    while (*e && *e != ' ' && *e != '\t') e++;
    if (*e) *e++ = 0;
    *p = e;
    return s;
}

int main(void)
{
    char path[64], line[1024];
    FILE *sc = NULL;
    int step = 0, d;
    OSVERSIONINFOA ov;

    for (d = 'D'; d <= 'Z' && !sc; d++) {
        char root[4] = { (char)d, ':', '\\', 0 };
        UINT t = GetDriveTypeA(root);
        if (t != DRIVE_FIXED && t != DRIVE_REMOVABLE) continue;
        sprintf(path, "%c:\\OSAB\\SCEN.TXT", d);
        sc = fopen(path, "r");
        if (sc) { drive[0] = (char)d; drive[1] = ':'; }
    }
    if (!sc) return 0;
    sprintf(path, "%s\\OSAB\\OUT.TXT", drive);
    out = fopen(path, "a");
    if (!out) return 1;
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&q0);
    ov.dwOSVersionInfoSize = sizeof ov; GetVersionExA(&ov);
    emit("osab start qpf=%I64d tick=%lu os=%lu.%lu.%lu", qf.QuadPart, GetTickCount(), ov.dwMajorVersion, ov.dwMinorVersion, ov.dwBuildNumber & 0xFFFF);

    while (fgets(line, sizeof line, sc)) {
        char *p = line, *cmd;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        {   char *m;
            while ((m = strstr(line, "%D%")) != NULL) { m[0] = drive[0]; m[1] = ':'; memmove(m + 2, m + 3, strlen(m + 3) + 1); }
        }
        cmd = field(&p);
        if (!*cmd || *cmd == '#') continue;
        step++;
        if (!strcmp(cmd, "marker")) { unsigned rgb = strtoul(field(&p), NULL, 16); do_marker(rgb, atoi(field(&p))); }
        else if (!strcmp(cmd, "sleep")) pump_for(atoi(field(&p)));
        else if (!strcmp(cmd, "log")) emit("%d log %s t=%s", step, p, F1(now_ms()));
        else if (!strcmp(cmd, "launch")) {
            char *name = field(&p); unsigned tmo = atoi(field(&p)); char *title = field(&p);
            do_launch(step, name, tmo, strcmp(title, "-") ? title : NULL, 0, p);
        } else if (!strcmp(cmd, "folder")) {
            char *name = field(&p); unsigned tmo = atoi(field(&p)); char *title = field(&p); int mi = atoi(field(&p));
            do_launch(step, name, tmo, title, mi, p);
        } else if (!strcmp(cmd, "run")) {
            char *name = field(&p); unsigned tmo = atoi(field(&p));
            do_run(step, name, tmo, p);
        } else if (!strcmp(cmd, "bg")) {
            PROCESS_INFORMATION pi;
            if (nbg < 8 && start(p, 1, &pi)) { bgp[nbg++] = pi.hProcess; CloseHandle(pi.hThread); emit("%d bg t=%s", step, F1(now_ms())); }
            else emit("%d bg FAIL err=%lu", step, GetLastError());
        } else if (!strcmp(cmd, "bgstop")) {
            while (nbg) { TerminateProcess(bgp[--nbg], 0); CloseHandle(bgp[nbg]); }
            emit("%d bgstop t=%s", step, F1(now_ms()));
        } else if (!strcmp(cmd, "mode")) {
            DEVMODEA dm; LONG r;
            memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
            dm.dmPelsWidth = atoi(field(&p)); dm.dmPelsHeight = atoi(field(&p)); dm.dmBitsPerPel = atoi(field(&p));
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
            r = ChangeDisplaySettingsA(&dm, CDS_UPDATEREGISTRY | CDS_GLOBAL);
            emit("%d mode %lux%lux%lu rc=%ld now=%dx%d", step, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel, r,
                 GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
        } else if (!strcmp(cmd, "rununtil")) {   /* rununtil <name> <tmo> <dir> <file> <text> <cmd> */
            char *name = field(&p); unsigned tmo = atoi(field(&p)); char *dir = field(&p); char *file = field(&p);
            char *text = field(&p);
            do_rununtil(step, name, tmo, dir, file, text, p);
        } else if (!strcmp(cmd, "regdel")) {   /* regdel HKLM|HKCU <subkey> <value> — 9x regedit 의 .reg 는 값을 못 지운다 */
            char *root = field(&p); char *sub = field(&p); HKEY k; LONG r;
            r = RegOpenKeyExA(!strcmp(root, "HKCU") ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE, sub, 0, KEY_SET_VALUE, &k);
            if (r == ERROR_SUCCESS) { r = RegDeleteValueA(k, field(&p)); RegCloseKey(k); }
            emit("%d regdel rc=%ld", step, r);
        } else if (!strcmp(cmd, "poweroff")) {
            emit("%d poweroff t=%s", step, F1(now_ms()));
            fclose(out); out = NULL;
            poweroff();
            Sleep(INFINITE);
        } else emit("%d ?? %s", step, cmd);
    }
    while (nbg) { TerminateProcess(bgp[--nbg], 0); CloseHandle(bgp[nbg]); }
    emit("osab end t=%s", F1(now_ms()));
    return 0;
}
