/*
 * osasetup.c — OSASETUP.EXE on the Glide pass-through CD (X2 G6): installs OSAPT.INF on the NT family.
 *
 * XP binds the IVSHMEM function by itself before anyone asks — machine.inf's NO_DRV entry for a PCI memory
 * controller (class 05 00, «표준 시스템 장치») — so its Found New Hardware wizard never opens for it.  This does what
 * Device Manager's «Update Driver» (or devcon update) does: UpdateDriverForPlugAndPlayDevices with OSAPT.INF from
 * the folder this program sits in.  Windows still asks about the unsigned driver («Continue Anyway»).
 * Win9x needs none of this (its wizard opens for the device — SPEC-GLIDE-PT §6).
 */
#include <windows.h>
#include <stdio.h>

#define HWID "PCI\\VEN_1AF4&DEV_1110&SUBSYS_47501AF4"   /* ours — OS Adapter's device */
#define HWID_ANY "PCI\\VEN_1AF4&DEV_1110"              /* any IVSHMEM — another VMM (QEMU: subsystem 1AF4:1100 · G5) */
#define INSTALLFLAG_FORCE 1
#define ERROR_NO_SUCH_DEVINST 0xE000020BUL      /* setupapi.h: APPLICATION_ERROR_MASK | ERROR_SEVERITY_ERROR | 0x20B */

typedef BOOL (WINAPI *UPDATE_FN)(HWND, LPCSTR, LPCSTR, DWORD, PBOOL);

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cl, int show)
{
    char inf[MAX_PATH], msg[512], *s;
    const char *title = "OS Adapter Glide Pass-through";
    BOOL reboot = FALSE;
    (void)hi; (void)hp; (void)show;
    if (GetVersion() & 0x80000000UL) {
        MessageBox(NULL, "Windows 95/98/Me: Windows finds this device by itself - use the Found New Hardware wizard "
                         "with this CD (search the CD-ROM drive).", title, MB_OK | MB_ICONINFORMATION);
        return 1;
    }
    GetModuleFileName(NULL, inf, sizeof inf);
    if ((s = strrchr(inf, '\\'))) strcpy(s + 1, "OSAPT.INF");
    HMODULE nd = LoadLibrary("newdev.dll");
    UPDATE_FN upd = nd ? (UPDATE_FN)GetProcAddress(nd, "UpdateDriverForPlugAndPlayDevicesA") : NULL;
    if (!upd) {
        MessageBox(NULL, "newdev.dll has no UpdateDriverForPlugAndPlayDevices (Windows 2000 or later is needed).",
                   title, MB_OK | MB_ICONERROR);
        return 2;
    }
    int quiet = cl && strstr(cl, "/q");
    BOOL ok = upd(NULL, HWID, inf, INSTALLFLAG_FORCE, &reboot);
    DWORD e = ok ? 0 : GetLastError();
    if (!ok && e == ERROR_NO_SUCH_DEVINST) {           /* not ours: another VMM's IVSHMEM (the INF's «OtherVM» line) */
        ok = upd(NULL, HWID_ANY, inf, INSTALLFLAG_FORCE, &reboot);
        e = ok ? 0 : GetLastError();
    }
    if (!ok) {
        if (e == ERROR_NO_SUCH_DEVINST)
            snprintf(msg, sizeof msg, "This machine has no Glide pass-through device.\n\n"
                     "Setup > Devices > Display Configuration > 3D Add-on = Glide pass-through.");
        else
            snprintf(msg, sizeof msg, "Installing %s failed (error %lu).", inf, e);
        MessageBox(NULL, msg, title, MB_OK | MB_ICONERROR);
        return 3;
    }
    if (!quiet || reboot)
        MessageBox(NULL, reboot ? "Installed. Restart Windows to finish." : "Installed. Glide 2.x programs can use it now.",
                   title, MB_OK | MB_ICONINFORMATION);
    return 0;
}
