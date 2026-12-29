/*
 * cmdprobe.c — CMDPROBE.EXE <out.txt>: why is the XP «cmd first open» (osab launch cmd) slower on one axis (12-13).
 * osab times a console program by polling for its window with Sleep(5) (WaitForInputIdle fails at once for a console
 * process), so the number carries the guest's Sleep granularity.  This probe, run at the same place in the scenario:
 *   1. the guest timer resolution (NtQueryTimerResolution: min · max · current, 100 ns units)
 *   2. 20 × Sleep(5) measured with QueryPerformanceCounter (min · median · max ms)
 *   3. cmd.exe started exactly as osab starts it, its window found by a busy poll (no Sleep) — the first-open time
 *      without the polling granularity; then the same with osab's Sleep(5) poll for a second open
 * GUI subsystem (-mwindows) like osab, so cmd.exe gets its own console window as it does under osab.
 * Build: i686-w64-mingw32-gcc -O2 -mwindows -o cmdprobe.exe cmdprobe.c
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static double qpf;
static double now_ms(void) { LARGE_INTEGER c; QueryPerformanceCounter(&c); return (double)c.QuadPart * 1000.0 / qpf; }

struct find { const char *title; HWND hit; };
static BOOL CALLBACK find_cb(HWND h, LPARAM l)
{
    struct find *f = (struct find *)l; char t[256]; RECT r;
    if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
    GetWindowRect(h, &r);
    if (r.right - r.left < 50 || r.bottom - r.top < 50) return TRUE;
    t[0] = 0; GetWindowTextA(h, t, sizeof t);
    if (!t[0] || !strstr(t, f->title)) return TRUE;
    f->hit = h; return FALSE;
}
static HWND find_win(const char *title) { struct find f; f.title = title; f.hit = NULL; EnumWindows(find_cb, (LPARAM)&f); return f.hit; }

static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

static void res(FILE *o, const char *when)
{
    typedef LONG (WINAPI *qtr_t)(PULONG, PULONG, PULONG);
    qtr_t q = (qtr_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryTimerResolution");
    ULONG mn = 0, mx = 0, cur = 0;
    if (q && q(&mn, &mx, &cur) == 0) fprintf(o, "timer-res %s: coarsest %lu fine %lu current %lu (100ns)\n", when, mn, mx, cur);
    else fprintf(o, "timer-res %s: n/a\n", when);
}

static double open_cmd(int busy, int *polls)
{
    STARTUPINFOA si; PROCESS_INFORMATION pi; char buf[64] = "cmd.exe"; double t0, tw = -1; HWND h = NULL;
    memset(&si, 0, sizeof si); si.cb = sizeof si; *polls = 0;
    t0 = now_ms();
    if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return -2;
    WaitForInputIdle(pi.hProcess, 60000);                 /* as osab — fails at once for a console process */
    while (now_ms() - t0 < 60000) {
        (*polls)++;
        h = find_win("cmd.exe");
        if (h) { tw = now_ms() - t0; break; }
        if (busy) Sleep(0); else Sleep(5);
    }
    Sleep(500);
    if (h) PostMessageA(h, WM_CLOSE, 0, 0);
    if (WaitForSingleObject(pi.hProcess, 8000) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    Sleep(500);
    return tw;
}

int main(int argc, char **argv)
{
    LARGE_INTEGER f; FILE *o; double d[20]; int i, p1, p2; double t1, t2;
    QueryPerformanceFrequency(&f); qpf = (double)f.QuadPart;
    o = fopen(argc > 1 ? argv[1] : "CMDPROBE.TXT", "w");
    if (!o) return 1;
    res(o, "start");
    for (i = 0; i < 20; i++) { double t = now_ms(); Sleep(5); d[i] = now_ms() - t; }
    qsort(d, 20, sizeof d[0], cmpd);
    fprintf(o, "sleep5 ms: min %.2f median %.2f max %.2f\n", d[0], d[10], d[19]);
    t1 = open_cmd(1, &p1);
    fprintf(o, "cmd first busy-poll win=%.1f polls=%d\n", t1, p1);
    res(o, "after-first");
    t2 = open_cmd(0, &p2);
    fprintf(o, "cmd second sleep5-poll win=%.1f polls=%d\n", t2, p2);
    for (i = 0; i < 20; i++) { double t = now_ms(); Sleep(5); d[i] = now_ms() - t; }
    qsort(d, 20, sizeof d[0], cmpd);
    fprintf(o, "sleep5 ms (end): min %.2f median %.2f max %.2f\n", d[0], d[10], d[19]);
    res(o, "end");
    fclose(o);
    return 0;
}
