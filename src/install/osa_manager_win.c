/*
 * install/osa_manager_win.c — «OS Adapter Manager» on Windows: the launcher (the Windows twin of
 * tools/pkg/os-adapter-manager).  DESIGN-INSTALL-LAYOUT.md §번들 · DESIGN-WINDOWS-PORT.md.
 *
 * The remote Manager IS the VMM (osa-vmm.exe, next to this program) started as the Manager: this finds the install
 * folder, sets the Manager's environment and starts it without a console window, its log going to
 * %LOCALAPPDATA%\OS Adapter\manager.log.  Then it is done (the VMM swaps itself between Manager · a machine's Setup
 * on its own — host/win/compat.c execv).
 *
 *   osa-manager.exe [<install folder>]   default: this computer's (%ProgramData%\OS Adapter\install.ini — ① or ③),
 *                                         else the first install found on a volume (a boot USB included)
 *   osa-manager.exe --start <machine> [<install folder>]
 *                                         a VM launcher (2026-11-27 user): that machine starts at once (the Manager's own
 *                                         Start — disk checks · a passthrough's admin prompt), and powering it off ends
 *                                         the program instead of coming back to the Manager (ui_manager.c §mgr-start)
 */
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#include "install/osi.h"

static int g_ko;
static void say(const char *en, const char *ko, const char *arg)
{
    char m[1024];
    snprintf(m, sizeof m, g_ko ? ko : en, arg ? arg : "");
    wchar_t w[1024];
    MultiByteToWideChar(CP_UTF8, 0, m, -1, w, 1024);
    MessageBoxW(NULL, w, g_ko ? L"\xBA38\xC2E0 \xAD00\xB9AC (OS Adapter)" : L"Machine Manager (OS Adapter)", MB_OK | MB_ICONERROR);
}

static void setenv8(const char *k, const char *v)
{
    wchar_t wk[64], wv[1024];
    MultiByteToWideChar(CP_UTF8, 0, k, -1, wk, 64);
    MultiByteToWideChar(CP_UTF8, 0, v, -1, wv, 1024);
    SetEnvironmentVariableW(wk, wv);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE prev, PWSTR cmdline, int show)
{
    (void)hi; (void)prev; (void)cmdline; (void)show;
    g_ko = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_KOREAN;

    char dest[OSI_PATH_CAP] = "", guid[160] = "", start[256] = "";
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int a = 1; argv && a < argc; a++) {
        if (!wcscmp(argv[a], L"--start") && a + 1 < argc)
            WideCharToMultiByte(CP_UTF8, 0, argv[++a], -1, start, sizeof start, NULL, NULL);
        else if (!dest[0])
            WideCharToMultiByte(CP_UTF8, 0, argv[a], -1, dest, sizeof dest, NULL, NULL);
    }
    if (start[0]) setenv8("OSA_MANAGER_START", start);   /* §mgr-start — the Manager starts it at once */
    if (!dest[0]) {
        osi_win_conf_read(dest, sizeof dest, guid, sizeof guid);
        if (dest[0]) setenv8("OSA_INSTALL_OWN", "1");      /* §shortcut: it needs no folder (host/win/shortcut_win.c) */
    }
    if (!dest[0]) {
        static char found[8][OSI_PATH_CAP];
        if (osi_find_installs(found, 8) > 0) snprintf(dest, sizeof dest, "%s", found[0]);
    }
    if (!dest[0]) {
        say("OS Adapter is not set up on this computer yet - run OS Adapter Setup first.",
            "이 컴퓨터에는 아직 OS Adapter가 설정되지 않았습니다 - 먼저 OS Adapter 설치를 실행하세요.", NULL);
        return 1;
    }
    char p[OSI_PATH_CAP + 32];
    snprintf(p, sizeof p, "%s\\machines", dest);
    if (!osi_plat_is_dir(p)) {
        say("No OS Adapter install folder at %s (is its drive connected?)",
            "%s 에 OS Adapter 설치 폴더가 없습니다 (그 드라이브가 연결되어 있나요?)", dest);
        return 1;
    }

    wchar_t vmm[MAX_PATH];
    GetModuleFileNameW(NULL, vmm, MAX_PATH);
    wchar_t *sl = wcsrchr(vmm, L'\\');
    if (sl) wcscpy(sl + 1, L"osa-vmm.exe");
    if (GetFileAttributesW(vmm) == INVALID_FILE_ATTRIBUTES) {
        say("The Manager program is missing (osa-vmm.exe) - reinstall OS Adapter.",
            "관리자 프로그램(osa-vmm.exe)이 없습니다 - OS Adapter를 다시 설치하세요.", NULL);
        return 1;
    }

    setenv8("OSA_MANAGER", "1");
    setenv8("OSA_REMOTE", "1");
    setenv8("OSA_INSTALL", dest);
    snprintf(p, sizeof p, "%s\\manager", dest);  setenv8("META_MOUNT", p);
    snprintf(p, sizeof p, "%s\\boot", dest);     setenv8("OSA_ASSETS", p);
    setenv8("KVM_RUN_SECS", "0");

    /* the log: %LOCALAPPDATA%\OS Adapter\manager.log (the last run's — added to while another of our programs runs: they
     * share it, and the table of what runs is there · host/win/runreg_win.c) */
    wchar_t logp[MAX_PATH] = L"";
    HANDLE log = INVALID_HANDLE_VALUE;
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", logp, MAX_PATH);
    if (n && n < MAX_PATH - 32) {
        wcscat(logp, L"\\OS Adapter");
        CreateDirectoryW(logp, NULL);
        wcscat(logp, L"\\manager.log");
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
        HANDLE runs = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\osa-running");
        log = CreateFileW(logp, FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, runs ? OPEN_ALWAYS : CREATE_ALWAYS, 0, NULL);
        if (runs) CloseHandle(runs);
    }
    STARTUPINFOW si = { .cb = sizeof si };
    if (log != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = NULL; si.hStdOutput = log; si.hStdError = log;
    }
    PROCESS_INFORMATION pi;
    wchar_t cmd[MAX_PATH + 4];
    _snwprintf(cmd, MAX_PATH + 4, L"\"%ls\"", vmm);
    if (!CreateProcessW(vmm, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        say("Cannot start the Manager (osa-vmm.exe).", "관리자(osa-vmm.exe)를 시작하지 못했습니다.", NULL);
        return 1;
    }
    AllowSetForegroundWindow(pi.dwProcessId);          /* the Manager's window comes to the front */
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    return 0;
}
