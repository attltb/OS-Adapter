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

/* the folder under its one true name (the letters' case, \\ for /): the table compares text.  0 = keep the one given */
int osa_win_true_path(const char *in, char *out, int cap)
{
    wchar_t w[1024], r[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, in, -1, w, 1024)) return 0;
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD n = GetFinalPathNameByHandleW(h, r, 1024, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (!n || n >= 1024 || wcsncmp(r, L"\\\\?\\", 4) || r[5] != L':') return 0;      /* (a network folder keeps its drive letter) */
    return WideCharToMultiByte(CP_UTF8, 0, r + 4, -1, out, cap, NULL, NULL) > 0;
}

/* a machine asked to the front (host/sdl_fb.c) may only come when the one in front lets it */
void osa_win_let_front(unsigned pid) { AllowSetForegroundWindow(pid); }

unsigned long long osa_win_free_ram_mb(void)
{
    MEMORYSTATUSEX m = { .dwLength = sizeof m };
    return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys >> 20 : 0;
}
