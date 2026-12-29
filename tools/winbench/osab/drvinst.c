/*
 * drvinst.c — DRVINST.EXE <hardware id> <inf path>: install a PnP driver for a present device without the wizard
 * (newdev.dll UpdateDriverForPlugAndPlayDevicesA · XP).  Used once while preparing the XP bench master (Bochs VBE).
 * Prints the result; exit code 0 = installed.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
typedef BOOL (WINAPI *upd_t)(HWND, LPCSTR, LPCSTR, DWORD, PBOOL);

/* XP asks «this driver has not passed Windows Logo testing» for an unsigned driver (our Bochs VBE driver is unsigned).
 * The dialog belongs to this process: a watcher presses its «Continue Anyway» button (control id 5303). */
static BOOL CALLBACK click_cb(HWND h, LPARAM l)
{
    DWORD pid = 0; char c[16]; HWND b;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h)) return TRUE;
    c[0] = 0; GetClassNameA(h, c, sizeof c);
    if (strcmp(c, "#32770")) return TRUE;
    b = GetDlgItem(h, 5303);
    if (b) { PostMessageA(b, BM_CLICK, 0, 0); (*(int *)l)++; }
    return TRUE;
}
static int clicks;
static DWORD WINAPI watcher(LPVOID p)
{
    (void)p;
    for (;;) { EnumWindows(click_cb, (LPARAM)&clicks); Sleep(200); }
    return 0;
}
int main(int argc, char **argv)
{
    HMODULE m; upd_t f; BOOL reboot = FALSE, ok;
    if (argc < 3) { printf("usage: drvinst <hwid> <inf>\n"); return 2; }
    m = LoadLibraryA("newdev.dll");
    f = m ? (upd_t)GetProcAddress(m, "UpdateDriverForPlugAndPlayDevicesA") : NULL;
    if (!f) { printf("no newdev\n"); return 3; }
    CreateThread(NULL, 0, watcher, NULL, 0, NULL);
    ok = f(NULL, argv[1], argv[2], 1 /* INSTALLFLAG_FORCE */, &reboot);
    printf("drvinst %s %s ok=%d err=%lu reboot=%d clicks=%d\n", argv[1], argv[2], ok, ok ? 0 : GetLastError(), reboot, clicks);
    return ok ? 0 : 1;
}
