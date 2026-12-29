/*
 * install/osa_disks_win.c — «OS Adapter Disks», the image mount bundle for Windows (Win32).
 * DESIGN-INSTALL-LAYOUT.md §이미지 마운트 (2026-11-25 user) — the Windows twin of osa_disks_gtk.c.
 *
 * Pick a machine, mount its hard disks INTO WINDOWS: each image is attached as a fixed VHD (Windows' own
 * virtual disk support — a 512-byte footer is appended for the mount and cut off at the unmount, §vhd-tail),
 * its partitions get drive letters and show in Explorer like a USB stick.  A native window, as the installer
 * wizard.  Runs elevated (attaching a virtual disk needs it — the manifest asks).  English + Korean (the
 * user's UI language; the same strings as po/ko.po).
 *
 *   osa-disks.exe [<install folder>]   (default: this computer's — %ProgramData%\OS Adapter\install.ini —
 *                                        then every install found on a volume, a boot USB included)
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "install/osi.h"

/* ---- strings: English, or Korean (po/ko.po's) when the user's UI language is Korean ---------------------- */
static int g_ko;
static const char *const KO[][2] = {
    { OSI_NAME_DISKS, "디스크 연결 (OS Adapter)" },
    { "Mount a machine's hard disks into this computer - they appear in Explorer.",
      "머신의 하드 디스크를 이 컴퓨터에 마운트합니다 - 탐색기에 나타납니다." },
    { "Install folder:", "설치 폴더:" },
    { "Machines", "머신" },
    { "Disk", "디스크" }, { "Image", "이미지" }, { "State", "상태" },
    { "Hard Disk %d", "하드 디스크 %d" },
    { "&Mount", "마운트(&M)" }, { "&Unmount", "마운트 해제(&U)" }, { "Mount &All", "모두 마운트(&A)" },
    { "Unmount &All", "모두 해제(&A)" }, { "&Open", "열기(&O)" },
    { "Mounted at", "마운트 위치:" }, { "Not mounted", "마운트 안 됨" },
    { "Attached, nothing mounted", "연결됨 - 마운트된 파티션 없음" },
    { "Mounting...", "마운트하는 중..." }, { "Unmounting...", "해제하는 중..." },
    { "Mounted - it is in Explorer.", "마운트했습니다 - 탐색기에 있습니다." }, { "Unmounted.", "해제했습니다." },
    { "This machine has no hard disk.", "이 머신에는 하드 디스크가 없습니다." },
    { "No machines in this install folder yet.", "이 설치 폴더에는 아직 머신이 없습니다." },
    { "No OS Adapter install folder was found on this computer.", "이 컴퓨터에서 OS Adapter 설치 폴더를 찾지 못했습니다." },
    { "not in the disk pool", "디스크 풀에 없음" },
    { "its volume is not connected", "그 볼륨이 연결되어 있지 않음" },
    { "its volume has no drive letter", "그 볼륨에 드라이브 문자가 없음" },
    { "not found on its volume", "그 볼륨에서 찾지 못함" },
    { "this physical disk is not connected to this computer", "이 물리 디스크가 이 컴퓨터에 연결되어 있지 않음" },
    { "no disk in this slot", "이 자리에 디스크 없음" },
    { "(physical disk)", "(물리 디스크)" }, { "(none)", "(없음)" },
    { "A disk of this computer - Windows mounts it itself.", "이 컴퓨터의 디스크 - 윈도우가 직접 마운트합니다." },
    { "files on it are in use - close them first", "그 안의 파일이 사용 중입니다 - 먼저 닫으세요" },
    { "the image is in use - turn the machine off first", "이미지가 사용 중입니다 - 먼저 머신을 끄세요" },
    { "the image is read-only (or in use)", "이미지가 읽기 전용이거나 사용 중입니다" },
};
static const char *T(const char *en)
{
    if (g_ko) for (size_t i = 0; i < sizeof KO / sizeof KO[0]; i++) if (!strcmp(KO[i][0], en)) return KO[i][1];
    return en;
}
static wchar_t *W(const char *s)            /* UTF-8 → a rotating static wide buffer (8 deep) */
{
    static wchar_t buf[8][2048];
    static int k;
    wchar_t *w = buf[k++ & 7];
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 2048)) w[0] = 0;
    return w;
}
static void U(const wchar_t *w, char *out, int cap) { if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL)) out[0] = 0; }

/* ---- state ----------------------------------------------------------------------------------------------- */
#define MAX_INST 16
#define MAX_MACH 256
#define MAX_DISK 8
enum { ID_INST = 100, ID_MACH, ID_DISKS, ID_MOUNT, ID_OPEN, ID_ALL, ID_STATUS, ID_HINT, ID_LINST };
#define WM_DONE (WM_APP + 1)

static struct {
    HWND win, inst, mach, disks, mount, open, all, status, hint, linst;
    HFONT font;
    int dpi;
    char inst_dir[MAX_INST][OSI_PATH_CAP]; int ninst, icur;
    char mach_name[MAX_MACH][256];         int nmach, mcur;
    osi_mdisk_t disk[MAX_DISK];            int ndisk;
    osi_mpart_t part[MAX_DISK][16];        int npart[MAX_DISK], att[MAX_DISK];
    char sig[4096];
    int busy;
    HWND focus;
} D;

static int S(int px) { return MulDiv(px, D.dpi, 96); }

/* ---- the disk list ------------------------------------------------------------------------------------------- */
static int sel_disk(void) { return (int)SendMessageW(D.disks, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED); }

static void state_text(int i, char *out, size_t cap)
{
    osi_mdisk_t *d = &D.disk[i];
    if (!d->path[0]) { snprintf(out, cap, "%s", T(d->why)); return; }
    if (d->passthrough && !D.att[i]) { snprintf(out, cap, "%s", T("A disk of this computer - Windows mounts it itself.")); return; }
    out[0] = 0;
    for (int k = 0; k < D.npart[i]; k++) {
        if (!D.part[i][k].mnt[0]) continue;
        size_t o = strlen(out);
        snprintf(out + o, cap - o, "%s%s", o ? ", " : T("Mounted at"), "");
        o = strlen(out);
        snprintf(out + o, cap - o, " %s", D.part[i][k].mnt);
    }
    if (!out[0]) snprintf(out, cap, "%s", D.att[i] ? T("Attached, nothing mounted") : T("Not mounted"));
}

static void buttons(void)
{
    int i = sel_disk(), any = 0, reach = 0;
    for (int k = 0; k < D.ndisk; k++) { if (D.att[k] && !D.disk[k].passthrough) any = 1; if (D.disk[k].path[0] && !D.disk[k].passthrough) reach++; }
    int can = !D.busy && i >= 0 && i < D.ndisk && D.disk[i].path[0] && !D.disk[i].passthrough;
    SetWindowTextW(D.mount, W(can && D.att[i] ? T("&Unmount") : T("&Mount")));
    EnableWindow(D.mount, can);
    int letter = 0;
    if (i >= 0 && i < D.ndisk) for (int k = 0; k < D.npart[i]; k++) if (D.part[i][k].mnt[0]) letter = 1;
    EnableWindow(D.open, !D.busy && letter);
    SetWindowTextW(D.all, W(any ? T("Unmount &All") : T("Mount &All")));
    EnableWindow(D.all, !D.busy && reach > 0);
}

/* re-read the states; the rows' text only when something changed (a 2 s poll — Explorer may eject) */
static void refresh(int force)
{
    char sig[4096] = "";
    for (int i = 0; i < D.ndisk; i++) {
        D.npart[i] = 0; D.att[i] = 0;
        if (D.disk[i].path[0]) D.npart[i] = osi_disk_state(D.disk[i].path, D.part[i], 16, &D.att[i]);
        size_t o = strlen(sig);
        snprintf(sig + o, sizeof sig - o, "%d:%d;", i, D.att[i]);
        for (int k = 0; k < D.npart[i]; k++) { o = strlen(sig); snprintf(sig + o, sizeof sig - o, "%s|", D.part[i][k].mnt); }
    }
    if (force || strcmp(sig, D.sig)) {
        snprintf(D.sig, sizeof D.sig, "%s", sig);
        int keep = sel_disk();
        SendMessageW(D.disks, LVM_DELETEALLITEMS, 0, 0);
        for (int i = 0; i < D.ndisk; i++) {
            char slot[64], st[1024];
            snprintf(slot, sizeof slot, T("Hard Disk %d"), atoi(D.disk[i].slot + 10));
            state_text(i, st, sizeof st);
            LVITEMW it = { .mask = LVIF_TEXT, .iItem = i, .pszText = W(slot) };
            SendMessageW(D.disks, LVM_INSERTITEMW, 0, (LPARAM)&it);
            it.iSubItem = 1; it.pszText = W(T(D.disk[i].name));
            SendMessageW(D.disks, LVM_SETITEMTEXTW, i, (LPARAM)&it);
            it.iSubItem = 2; it.pszText = W(st);
            SendMessageW(D.disks, LVM_SETITEMTEXTW, i, (LPARAM)&it);
        }
        if (D.ndisk) {
            LVITEMW s = { .stateMask = LVIS_SELECTED | LVIS_FOCUSED, .state = LVIS_SELECTED | LVIS_FOCUSED };
            SendMessageW(D.disks, LVM_SETITEMSTATE, keep >= 0 && keep < D.ndisk ? keep : 0, (LPARAM)&s);
        }
    }
    buttons();
}

static void status(const char *s) { SetWindowTextW(D.status, W(s)); }

static void select_machine(int m)
{
    D.mcur = m;
    D.ndisk = m >= 0 && m < D.nmach ? osi_machine_disks(D.inst_dir[D.icur], D.mach_name[m], D.disk, MAX_DISK) : 0;
    status(m >= 0 && m < D.nmach && !D.ndisk ? T("This machine has no hard disk.") : "");
    refresh(1);
}

static void load_install(int i)
{
    D.icur = i;
    D.nmach = D.ninst ? osi_list_machines(D.inst_dir[i], D.mach_name, MAX_MACH) : 0;
    SendMessageW(D.mach, LB_RESETCONTENT, 0, 0);
    for (int k = 0; k < D.nmach; k++) SendMessageW(D.mach, LB_ADDSTRING, 0, (LPARAM)W(D.mach_name[k]));
    if (D.nmach) { SendMessageW(D.mach, LB_SETCURSEL, 0, 0); select_machine(0); }
    else {
        select_machine(-1);
        status(D.ninst ? T("No machines in this install folder yet.") : T("No OS Adapter install folder was found on this computer."));
    }
}

/* ---- mounting (a worker thread: an attach takes a second or more — the window stays alive) --------------- */
typedef struct { int mount, n; char img[MAX_DISK][OSI_PATH_CAP]; char err[512]; } job_t;

static DWORD WINAPI job_run(LPVOID p)
{
    job_t *j = p;
    for (int i = 0; i < j->n; i++) {
        char e[512];
        int rc = j->mount ? osi_disk_mount(j->img[i], e, sizeof e) : osi_disk_unmount(j->img[i], e, sizeof e);
        if (rc != 0 || e[0]) snprintf(j->err, sizeof j->err, "%s", T(e));
    }
    PostMessageW(D.win, WM_DONE, 0, (LPARAM)j);
    return 0;
}

static void start(job_t *j)
{
    if (!j->n) { free(j); return; }
    D.busy = 1;
    status(j->mount ? T("Mounting...") : T("Unmounting..."));
    buttons();
    HANDLE t = CreateThread(NULL, 0, job_run, j, 0, NULL);
    if (t) CloseHandle(t); else { D.busy = 0; free(j); }
}

static void on_mount(void)
{
    int i = sel_disk();
    if (D.busy || i < 0 || i >= D.ndisk || !D.disk[i].path[0] || D.disk[i].passthrough) return;
    job_t *j = calloc(1, sizeof *j);
    if (!j) return;
    j->mount = !D.att[i];
    snprintf(j->img[j->n++], OSI_PATH_CAP, "%s", D.disk[i].path);
    start(j);
}

static void on_all(void)
{
    if (D.busy) return;
    job_t *j = calloc(1, sizeof *j);
    if (!j) return;
    for (int i = 0; i < D.ndisk; i++) if (D.att[i] && !D.disk[i].passthrough) j->mount = -1;
    j->mount = j->mount ? 0 : 1;                         /* any mounted → unmount all, else mount all */
    for (int i = 0; i < D.ndisk; i++)
        if (D.disk[i].path[0] && !D.disk[i].passthrough) snprintf(j->img[j->n++], OSI_PATH_CAP, "%s", D.disk[i].path);
    start(j);
}

static void on_open(void)
{
    int i = sel_disk();
    if (i < 0 || i >= D.ndisk) return;
    for (int k = 0; k < D.npart[i]; k++)
        if (D.part[i][k].mnt[0]) { ShellExecuteW(D.win, L"open", W(D.part[i][k].mnt), NULL, NULL, SW_SHOWNORMAL); return; }
}

/* ---- the window --------------------------------------------------------------------------------------------- */
static HWND ctl(const wchar_t *cls, const char *text, DWORD style, int id)
{
    HWND h = CreateWindowExW(!wcscmp(cls, WC_LISTVIEWW) || !wcscmp(cls, L"LISTBOX") ? WS_EX_CLIENTEDGE : 0, cls, W(text),
                             WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, D.win, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(h, WM_SETFONT, (WPARAM)D.font, TRUE);
    return h;
}

static void layout(void)
{
    RECT r;
    GetClientRect(D.win, &r);
    int W_ = r.right, H = r.bottom, m = S(12), lw = S(200), bh = S(28), bw = S(120), lh = S(22);
    MoveWindow(D.hint, m, m, W_ - 2 * m, lh, TRUE);
    int y = m + lh + S(8);
    MoveWindow(D.linst, m, y + S(4), S(100), lh, TRUE);
    MoveWindow(D.inst, m + S(104), y, W_ - 2 * m - S(104), S(300), TRUE);
    y += bh + S(10);
    int bottom = H - m - lh - S(8);
    MoveWindow(D.mach, m, y, lw, bottom - y, TRUE);
    int x = m + lw + S(10), w = W_ - x - m;
    MoveWindow(D.disks, x, y, w, bottom - y - bh - S(10), TRUE);
    int by = bottom - bh;
    MoveWindow(D.mount, x, by, bw, bh, TRUE);
    MoveWindow(D.open, x + bw + S(8), by, bw, bh, TRUE);
    MoveWindow(D.all, x + w - bw, by, bw, bh, TRUE);
    MoveWindow(D.status, m, H - m - lh, W_ - 2 * m, lh, TRUE);
    int c0 = S(110), c1 = S(190);
    SendMessageW(D.disks, LVM_SETCOLUMNWIDTH, 0, c0);
    SendMessageW(D.disks, LVM_SETCOLUMNWIDTH, 1, c1);
    SendMessageW(D.disks, LVM_SETCOLUMNWIDTH, 2, w - c0 - c1 - S(24));
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE: if (D.disks) layout(); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO *)lp)->ptMinTrackSize.x = S(640); ((MINMAXINFO *)lp)->ptMinTrackSize.y = S(360); return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_INST:  if (HIWORD(wp) == CBN_SELCHANGE) { int i = (int)SendMessageW(D.inst, CB_GETCURSEL, 0, 0); if (i >= 0 && i != D.icur) load_install(i); } return 0;
        case ID_MACH:  if (HIWORD(wp) == LBN_SELCHANGE) select_machine((int)SendMessageW(D.mach, LB_GETCURSEL, 0, 0)); return 0;
        case ID_MOUNT: on_mount(); return 0;
        case ID_OPEN:  on_open(); return 0;
        case ID_ALL:   on_all(); return 0;
        }
        break;
    case WM_NOTIFY: {
        NMHDR *n = (NMHDR *)lp;
        if (n->idFrom == ID_DISKS && n->code == LVN_ITEMCHANGED) buttons();
        if (n->idFrom == ID_DISKS && n->code == NM_DBLCLK) { int i = sel_disk(); if (i >= 0 && i < D.ndisk && D.npart[i]) on_open(); }
        return 0;
    }
    case WM_DONE: {
        job_t *j = (job_t *)lp;
        D.busy = 0;
        status(j->err[0] ? j->err : j->mount ? T("Mounted - it is in Explorer.") : T("Unmounted."));
        free(j);
        refresh(1);
        return 0;
    }
    case WM_TIMER: if (!D.busy) refresh(0); return 0;
    case WM_ACTIVATE:                                      /* keyboard focus back to the control that had it */
        if (LOWORD(wp) == WA_INACTIVE) D.focus = GetFocus();
        else SetFocus(D.focus && IsWindowEnabled(D.focus) ? D.focus : D.mach);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void add_inst(const char *p)
{
    if (!p[0] || D.ninst >= MAX_INST) return;
    for (int i = 0; i < D.ninst; i++) if (!_stricmp(D.inst_dir[i], p)) return;
    snprintf(D.inst_dir[D.ninst++], OSI_PATH_CAP, "%s", p);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE prev, PWSTR cmd, int show)
{
    (void)prev; (void)cmd;
    g_ko = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_KOREAN;
    if (getenv("OSA_DISKS_LANG")) g_ko = !strcmp(getenv("OSA_DISKS_LANG"), "ko");
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    /* the install folders: the argument · this computer's · every one found on a volume */
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    char a[OSI_PATH_CAP];
    if (argv && argc > 1) { U(argv[1], a, sizeof a); add_inst(a); }
    char dest[OSI_PATH_CAP] = "", guid[160] = "";
    if (osi_win_conf_read(dest, sizeof dest, guid, sizeof guid) == 0) add_inst(dest);
    static char found[32][OSI_PATH_CAP];
    int nf = osi_find_installs(found, 32);
    for (int i = 0; i < nf; i++) add_inst(found[i]);

    WNDCLASSW wc = { .lpfnWndProc = wndproc, .hInstance = hi, .hCursor = LoadCursorW(NULL, IDC_ARROW),
                     .hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1), .lpszClassName = L"OsaDisks",
                     .hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1)) };
    RegisterClassW(&wc);
    HDC dc = GetDC(NULL);
    D.dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(NULL, dc);
    NONCLIENTMETRICSW ncm = { .cbSize = sizeof ncm };
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    D.font = CreateFontIndirectW(&ncm.lfMessageFont);
    D.win = CreateWindowExW(WS_EX_CONTROLPARENT, L"OsaDisks", W(T(OSI_NAME_DISKS)), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                            S(820), S(520), NULL, NULL, hi, NULL);
    D.hint   = ctl(L"STATIC", T("Mount a machine's hard disks into this computer - they appear in Explorer."), 0, ID_HINT);
    D.linst  = ctl(L"STATIC", T("Install folder:"), 0, ID_LINST);
    D.inst   = ctl(L"COMBOBOX", "", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, ID_INST);
    D.mach   = ctl(L"LISTBOX", "", LBS_NOTIFY | WS_VSCROLL | WS_TABSTOP, ID_MACH);
    D.disks  = ctl(WC_LISTVIEWW, "", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP, ID_DISKS);
    D.mount  = ctl(L"BUTTON", T("&Mount"), BS_PUSHBUTTON | WS_TABSTOP, ID_MOUNT);
    D.open   = ctl(L"BUTTON", T("&Open"), BS_PUSHBUTTON | WS_TABSTOP, ID_OPEN);
    D.all    = ctl(L"BUTTON", T("Mount &All"), BS_PUSHBUTTON | WS_TABSTOP, ID_ALL);
    D.status = ctl(L"STATIC", "", SS_ENDELLIPSIS, ID_STATUS);
    SendMessageW(D.disks, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    const char *col[3] = { T("Disk"), T("Image"), T("State") };
    for (int i = 0; i < 3; i++) {
        LVCOLUMNW c = { .mask = LVCF_TEXT | LVCF_WIDTH, .cx = S(150), .pszText = W(col[i]) };
        SendMessageW(D.disks, LVM_INSERTCOLUMNW, i, (LPARAM)&c);
    }
    for (int i = 0; i < D.ninst; i++) SendMessageW(D.inst, CB_ADDSTRING, 0, (LPARAM)W(D.inst_dir[i]));
    SendMessageW(D.inst, CB_SETCURSEL, 0, 0);
    layout();
    load_install(0);
    SetTimer(D.win, 1, 2000, NULL);
    ShowWindow(D.win, show);
    UpdateWindow(D.win);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (IsDialogMessageW(D.win, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
