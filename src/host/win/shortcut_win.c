/* host/win/shortcut_win.c — §shortcut on Windows: host/shortcut.h.  Ours on the desktop = a .lnk to osa-manager.exe with the
 * arguments we write for that machine, whatever its file is called by now. */
#define COBJMACROS
#include <initguid.h>
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <knownfolders.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host/shortcut.h"

const char *osa_win_tool(const char *name);          /* box_win.c — next to this program */

#define PC 1024
static void wide(const char *s, wchar_t *w, int cap) { if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, cap)) w[0] = 0; }

static int desktop_dir(wchar_t *out)
{
    PWSTR p = NULL;
    int ok = SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Desktop, 0, NULL, &p)) && wcslen(p) < PC - 300;
    if (ok) wcscpy(out, p);
    CoTaskMemFree(p);
    return ok;
}
/* --start "<machine>" ["<install folder>"] — the folder is left out when it is this computer's (the launcher says so and
 * finds it again under another drive letter) */
static int own_install(void) { const char *o = getenv("OSA_INSTALL_OWN"); return o && *o == '1'; }
static void make_args(const char *install, const char *machine, int own, wchar_t *out)
{
    char a[PC];
    const size_t n = strlen(install);
    if (own) snprintf(a, sizeof a, "--start \"%s\"", machine);
    else snprintf(a, sizeof a, "--start \"%s\" \"%s%s\"", machine, install, n && install[n - 1] == '\\' ? "\\" : "");   /* D:\ : a \ before the " counts twice */
    wide(a, out, PC);
}
typedef struct { IShellLinkW *l; IPersistFile *f; } lnk_t;
static void lnk_close(lnk_t *k)
{
    if (k->f) IPersistFile_Release(k->f);
    if (k->l) IShellLinkW_Release(k->l);
    k->f = NULL; k->l = NULL;
}
static HRESULT lnk_open(lnk_t *k, const wchar_t *path)     /* path NULL = a new one */
{
    k->l = NULL; k->f = NULL;
    HRESULT r = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&k->l);
    if (SUCCEEDED(r)) r = IShellLinkW_QueryInterface(k->l, &IID_IPersistFile, (void **)&k->f);
    if (SUCCEEDED(r) && path) r = IPersistFile_Load(k->f, path, STGM_READWRITE);
    if (FAILED(r)) lnk_close(k);
    return r;
}
/* (this computer's install folder: also one made while the Manager was given that folder by name) */
static int is_ours(const wchar_t *path, const char *install, const char *machine)
{
    wchar_t args[PC];
    lnk_t k;
    wchar_t t[PC] = L"", a[PC] = L"";
    if (FAILED(lnk_open(&k, path))) return 0;
    IShellLinkW_GetPath(k.l, t, PC, NULL, SLGP_RAWPATH);
    IShellLinkW_GetArguments(k.l, a, PC);
    lnk_close(&k);
    const wchar_t *b = wcsrchr(t, L'\\');
    if (!b || _wcsicmp(b + 1, L"osa-manager.exe")) return 0;
    for (int own = own_install(); own >= 0; own--) {
        make_args(install, machine, own, args);
        if (!_wcsicmp(a, args)) return 1;
    }
    return 0;
}
static HRESULT lnk_write(const wchar_t *path, const wchar_t *was, const char *machine, const wchar_t *args)
{
    lnk_t k;
    wchar_t exe[PC], dir[PC], d[PC];
    char desc[200];
    const char *tool = osa_win_tool("osa-manager.exe");
    if (!tool) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    wide(tool, exe, PC);
    wcscpy(dir, exe);
    wchar_t *sl = wcsrchr(dir, L'\\');
    if (sl) *sl = 0;
    snprintf(desc, sizeof desc, "Starts the OS Adapter machine %s", machine);
    wide(desc, d, PC);
    HRESULT r = lnk_open(&k, was);
    if (FAILED(r)) return r;
    if (!was) {                                      /* (a renamed machine's keeps what the user set: its icon, its keys) */
        IShellLinkW_SetPath(k.l, exe);
        IShellLinkW_SetWorkingDirectory(k.l, dir);
        IShellLinkW_SetIconLocation(k.l, exe, 0);
    }
    IShellLinkW_SetArguments(k.l, args);
    IShellLinkW_SetDescription(k.l, d);
    r = IPersistFile_Save(k.f, path, TRUE);
    lnk_close(&k);
    if (SUCCEEDED(r)) SHChangeNotify(was ? SHCNE_UPDATEITEM : SHCNE_CREATE, SHCNF_PATHW, path, NULL);
    return r;
}
/* «<machine>.lnk», or «<machine> (2).lnk» … when something else has that name */
static int free_name(const wchar_t *desk, const char *install, const char *machine, wchar_t *out)
{
    wchar_t n[300];
    wide(machine, n, 300);
    for (int i = 1; i < 100; i++) {
        if (i == 1) _snwprintf(out, PC, L"%ls\\%ls.lnk", desk, n);
        else        _snwprintf(out, PC, L"%ls\\%ls (%d).lnk", desk, n, i);
        if (GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES || (install && is_ours(out, install, machine))) return 1;
    }
    return 0;
}
/* every one of ours for that machine: fn(path) */
static void each(const char *install, const char *machine, void (*fn)(const wchar_t *desk, const wchar_t *path, void *x), void *x)
{
    enum { MAX = 32 };
    static wchar_t hit[MAX][PC];
    wchar_t desk[PC], pat[PC];
    WIN32_FIND_DATAW e;
    int n = 0;
    if (!desktop_dir(desk)) return;
    _snwprintf(pat, PC, L"%ls\\*.lnk", desk);
    HANDLE h = FindFirstFileW(pat, &e);
    if (h == INVALID_HANDLE_VALUE) return;
    do {                                             /* (first all of them: fn changes the folder) */
        if (_snwprintf(hit[n], PC, L"%ls\\%ls", desk, e.cFileName) < PC && is_ours(hit[n], install, machine)) n++;
    } while (n < MAX && FindNextFileW(h, &e));
    FindClose(h);
    for (int i = 0; i < n; i++) fn(desk, hit[i], x);
}
static void drop_one(const wchar_t *desk, const wchar_t *path, void *x)
{
    (void)desk; (void)x;
    if (DeleteFileW(path)) SHChangeNotify(SHCNE_DELETE, SHCNF_PATHW, path, NULL);
}
typedef struct { const char *install, *from, *to; } ren_t;
static void rename_one(const wchar_t *desk, const wchar_t *path, void *x)
{
    const ren_t *r = x;
    wchar_t args[PC], from[300], now[PC];
    make_args(r->install, r->to, own_install(), args);
    if (FAILED(lnk_write(path, path, r->to, args))) { printf("[shortcut] '%s' still starts '%s'\n", r->to, r->from); return; }
    wide(r->from, from, 300);
    const wchar_t *b = wcsrchr(path, L'\\') + 1;
    const size_t n = wcslen(from);
    if (_wcsnicmp(b, from, n) || (_wcsicmp(b + n, L".lnk") && wcsncmp(b + n, L" (", 2))) return;   /* the user named it */
    wchar_t w[300];
    wide(r->to, w, 300);
    _snwprintf(now, PC, L"%ls\\%ls.lnk", desk, w);
    if (_wcsicmp(now, path) && !free_name(desk, NULL, r->to, now)) return;
    if (MoveFileW(path, now)) SHChangeNotify(SHCNE_RENAMEITEM, SHCNF_PATHW, path, now);
}
static int com_on(void) { HRESULT r = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED); return SUCCEEDED(r); }   /* (already on in another way: fine, and not ours to end) */

int shortcut_make(const char *install, const char *machine, char *err, int cap)
{
    wchar_t desk[PC], args[PC], p[PC];
    const int com = com_on();
    HRESULT r = E_FAIL;
    if (!osa_win_tool("osa-manager.exe")) snprintf(err, (size_t)cap, "osa-manager.exe is missing - reinstall OS Adapter.");
    else if (!desktop_dir(desk)) snprintf(err, (size_t)cap, "there is no desktop folder.");
    else {
        make_args(install, machine, own_install(), args);
        if (free_name(desk, install, machine, p)) r = lnk_write(p, NULL, machine, args);
        if (FAILED(r)) snprintf(err, (size_t)cap, "Windows error %08lx.", (unsigned long)r);
        else printf("[shortcut] '%s' on the desktop\n", machine);
    }
    if (com) CoUninitialize();
    return SUCCEEDED(r);
}
void shortcut_drop(const char *install, const char *machine)
{
    const int com = com_on();
    each(install, machine, drop_one, NULL);
    if (com) CoUninitialize();
}
void shortcut_rename(const char *install, const char *from, const char *to)
{
    ren_t r = { install, from, to };
    if (!strcmp(from, to)) return;
    const int com = com_on();
    each(install, from, rename_one, &r);
    if (com) CoUninitialize();
}
