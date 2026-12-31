/* host/win/runreg_win.c — §multi: runreg.c's Windows part.  The table is a named section «Local\osa-running» (this
 * session): it lives while one of our programs holds it, which is as long as there is anything to know. */
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>

void *runreg_plat_map(size_t size)
{
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)size, "Local\\osa-running");
    if (!h) return NULL;
    void *p = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
    if (!p) CloseHandle(h);                          /* (kept open otherwise) */
    return p;
}
uint32_t runreg_plat_pid(void) { return GetCurrentProcessId(); }
uint32_t runreg_plat_replaces(void)                  /* compat.c osa_execv: we are the image it swaps to */
{
    char v[16];
    return GetEnvironmentVariableA("OSA_WIN_PARENT", v, sizeof v) ? (uint32_t)strtoul(v, NULL, 10) : 0;
}
uint64_t runreg_plat_start(uint32_t pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!h) return 0;
    FILETIME c, e, k, u;
    uint64_t t = 0;
    if (WaitForSingleObject(h, 0) == WAIT_TIMEOUT && GetProcessTimes(h, &c, &e, &k, &u))
        t = ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
    CloseHandle(h);
    return t;
}

/* a machine asked to the front (host/sdl_fb.c) may only come when the one in front lets it */
void osa_win_let_front(unsigned pid) { AllowSetForegroundWindow(pid); }

unsigned long long osa_win_free_ram_mb(void)
{
    MEMORYSTATUSEX m = { .dwLength = sizeof m };
    return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys >> 20 : 0;
}
