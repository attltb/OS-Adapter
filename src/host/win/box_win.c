/*
 * host/win/box_win.c — §win-box: the Win32 side of the Manager's box runner (ui_manager.c box_prepare) and of a
 * passthrough disk in the machine (host/disk_enum.c · host/disk_blockdev.c).  DESIGN-WINDOWS-PORT.md 3 단계.
 *
 * The Linux runner asks pkexec to run «osa-install open-disk», which sends the opened disk back over a unix socket
 * (SCM_RIGHTS).  Here: UAC runs «osa-install open-disk --pipe … --pid …» elevated (ShellExecuteEx «runas» — the
 * consent window, every Start: UAC does not remember), it locks and dismounts the disk's volumes, opens the disk and
 * DUPLICATES the handles into this process as inheritable ones, then says their values on our named pipe.  They go
 * along every execv (host/win/compat.c: CreateProcess inherits) — Manager → machine → Manager — with the same
 * values; back in the Manager, box_marks_clear closes them, which lets the volumes go back to Windows.
 * (Kept out of ui_manager.c: <windows.h> and efi.h both define BOOLEAN.)
 */
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <io.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

const char *osa_win_tool(const char *name)
{
    static char p[MAX_PATH + 64];
    char self[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, self, MAX_PATH);
    if (!n || n >= MAX_PATH) return NULL;
    char *sl = strrchr(self, '\\');
    if (!sl) return NULL;
    *sl = 0;
    snprintf(p, sizeof p, "%s\\%s", self, name);
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES ? p : NULL;
}

/* run exe with args (no console window), its standard output into out */
int osa_win_run_capture(const char *exe, const char *args, char *out, size_t cap)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    out[0] = 0;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    char cmd[2048];
    snprintf(cmd, sizeof cmd, "\"%s\" %s", exe, args);
    STARTUPINFOA si = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdOutput = wr, .hStdError = wr,
                        .hStdInput = GetStdHandle(STD_INPUT_HANDLE) };
    PROCESS_INFORMATION pi;
    /* (inherits this process's other inheritable handles too — harmless: the child only reads its arguments) */
    if (!CreateProcessA(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    size_t o = 0;
    DWORD got;
    while (o + 1 < cap && ReadFile(rd, out + o, (DWORD)(cap - o - 1), &got, NULL) && got) o += got;
    out[o] = 0;
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD rc = (DWORD)-1;
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    for (char *c = out; *c; c++) if (*c == '\r') *c = ' ';
    return (int)rc;
}

typedef struct { HANDLE p, rd; DWORD pid; } job_t;

/* one argument as CommandLineToArgvW reads it back */
static size_t quote(wchar_t *o, size_t cap, const char *a8)
{
    wchar_t a[4096]; size_t n = 0, bs = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, a8, -1, a, 4096)) return cap;
    #define PUT(c) do { if (n + 1 < cap) o[n] = (c); n++; } while (0)
    PUT(L'"');
    for (const wchar_t *c = a; *c; c++) {
        if (*c == L'\\') { bs++; PUT(*c); continue; }
        if (*c == L'"') for (bs++; bs; bs--) PUT(L'\\');       /* the ones before it doubled, and its own */
        bs = 0; PUT(*c);
    }
    for (; bs; bs--) PUT(L'\\');
    PUT(L'"'); PUT(L' ');
    #undef PUT
    return n;
}
void *osa_win_job_start(char *const argv[])
{
    static wchar_t cmd[32768];
    size_t n = 0;
    for (int i = 0; argv[i]; i++) { n += quote(cmd + n, 32768 - n, argv[i]); if (n >= 32768) return NULL; }
    cmd[n] = 0;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return NULL;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdOutput = wr, .hStdError = GetStdHandle(STD_ERROR_HANDLE),
                        .hStdInput = GetStdHandle(STD_INPUT_HANDLE) };
    PROCESS_INFORMATION pi;
    const BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(wr);
    job_t *j = ok ? calloc(1, sizeof *j) : NULL;
    if (ok) CloseHandle(pi.hThread);
    if (!j) { CloseHandle(rd); if (ok) CloseHandle(pi.hProcess); return NULL; }
    j->p = pi.hProcess; j->rd = rd; j->pid = pi.dwProcessId;
    return j;
}
int osa_win_job_read(void *job, char *b, size_t n)
{
    job_t *j = job;
    DWORD have = 0, got = 0;
    if (!PeekNamedPipe(j->rd, NULL, 0, NULL, &have, NULL)) return 0;       /* the other end is closed: it has ended */
    if (!have) return -1;
    return ReadFile(j->rd, b, (DWORD)(have < n ? have : n), &got, NULL) && got ? (int)got : 0;
}
void osa_win_job_stop(void *job)
{
    wchar_t n[64];
    swprintf(n, 64, L"Local\\osa-install-stop-%lu", ((job_t *)job)->pid);
    HANDLE e = CreateEventW(NULL, TRUE, FALSE, n);         /* (made here when the helper has not come that far: it then finds it set) */
    if (e) { SetEvent(e); WaitForSingleObject(((job_t *)job)->p, 300); CloseHandle(e); }
}
int osa_win_job_end(void *job)
{
    job_t *j = job; DWORD rc = 1;
    WaitForSingleObject(j->p, INFINITE);
    GetExitCodeProcess(j->p, &rc);
    CloseHandle(j->p); CloseHandle(j->rd); free(j);
    return (int)rc;
}

int osa_win_open_disk(const char *tool, const char *dev, char *ans, size_t cap)
{
    static int seq;
    char pipe[96];
    snprintf(pipe, sizeof pipe, "\\\\.\\pipe\\osa-open-%lu-%d", GetCurrentProcessId(), ++seq);
    HANDLE p = CreateNamedPipeA(pipe, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 0, 1024, 0, NULL);
    if (p == INVALID_HANDLE_VALUE) { snprintf(ans, cap, "cannot make the pipe for %s", dev); return -1; }
    OVERLAPPED ov = { 0 };
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    BOOL conn = ConnectNamedPipe(p, &ov);
    DWORD e = conn ? ERROR_PIPE_CONNECTED : GetLastError();
    char params[512];
    snprintf(params, sizeof params, "open-disk --dev %s --pipe %s --pid %lu", dev, pipe, GetCurrentProcessId());
    SHELLEXECUTEINFOA se = { .cbSize = sizeof se, .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI,
                             .lpVerb = "runas", .lpFile = tool, .lpParameters = params, .nShow = SW_HIDE };
    int rc = -1;
    ans[0] = 0;
    if (!ShellExecuteExA(&se)) {
        snprintf(ans, cap, GetLastError() == ERROR_CANCELLED ? "the administrator permission was not given"
                                                              : "%s could not be opened (osa-install did not start)", dev);
        goto out;
    }
    if (e == ERROR_IO_PENDING) {                           /* the helper connects · or ends without a word */
        HANDLE w[2] = { ov.hEvent, se.hProcess };
        DWORD r = WaitForMultipleObjects(2, w, FALSE, 300000);
        if (r != WAIT_OBJECT_0) { snprintf(ans, cap, "no answer for %s", dev); CancelIo(p); goto out; }
    } else if (e != ERROR_PIPE_CONNECTED) { snprintf(ans, cap, "the pipe for %s failed", dev); goto out; }
    {
        char m[600] = "";
        DWORD got = 0, o = 0;
        OVERLAPPED rv = { 0 };
        rv.hEvent = ov.hEvent;
        for (;;) {
            ResetEvent(rv.hEvent);
            if (!ReadFile(p, m + o, sizeof m - 1 - o, NULL, &rv) && GetLastError() != ERROR_IO_PENDING) break;
            if (!GetOverlappedResult(p, &rv, &got, TRUE) || !got) break;
            o += got;
            if (memchr(m, 0, o) || o >= sizeof m - 1) break;
        }
        m[o < sizeof m ? o : sizeof m - 1] = 0;
        if (!strncmp(m, "ok ", 3)) { snprintf(ans, cap, "%s", m + 3); rc = 0; }
        else snprintf(ans, cap, "%s", !strncmp(m, "err ", 4) ? m + 4 : "no answer");
    }
out:
    if (se.hProcess) { WaitForSingleObject(se.hProcess, 5000); CloseHandle(se.hProcess); }
    CloseHandle(ov.hEvent);
    CloseHandle(p);
    return rc;
}

void osa_win_close_handle(unsigned long long h) { if (h) CloseHandle((HANDLE)(uintptr_t)h); }

int osa_win_fd_from_handle(unsigned long long h)
{
    /* a copy: the CRT fd owns (and closes) it; the inherited original stays for box_marks_clear */
    HANDLE d;
    if (!h || !DuplicateHandle(GetCurrentProcess(), (HANDLE)(uintptr_t)h, GetCurrentProcess(), &d, 0, FALSE,
                               DUPLICATE_SAME_ACCESS)) return -1;
    int fd = _open_osfhandle((intptr_t)d, _O_RDWR | _O_BINARY);
    if (fd < 0) CloseHandle(d);
    return fd;
}

unsigned long long osa_win_disk_bytes(int fd)
{
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    GET_LENGTH_INFORMATION li;
    DWORD got;
    if (h == INVALID_HANDLE_VALUE || !DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &li, sizeof li, &got, NULL))
        return 0;
    return (unsigned long long)li.Length.QuadPart;
}

static int handle_disk_info(HANDLE h, char *model, size_t cap, int *usb);
int osa_win_disk_info(int fd, char *model, size_t cap, int *usb)
{
    return handle_disk_info((HANDLE)_get_osfhandle(fd), model, cap, usb);
}

/* §win-pick — «\\.\PhysicalDrive<n>» by what Windows says without read access (no administrator): size · partition
 * style + MBR signature / GPT disk GUID (on-disk byte order — a GUID's memory layout is) · model · USB · whether the
 * Windows folder's volume is on it.  0 = the disk exists. */
int osa_win_disk_query(int n, unsigned long long *bytes, int *gpt, unsigned *sig, unsigned char guid[16],
                       char *model, size_t cap, int *usb, int *system)
{
    wchar_t dp[40];
    _snwprintf(dp, 40, L"\\\\.\\PhysicalDrive%d", n);
    HANDLE h = CreateFileW(dp, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    union { DRIVE_LAYOUT_INFORMATION_EX l; unsigned char b[sizeof(DRIVE_LAYOUT_INFORMATION_EX) + 128 * sizeof(PARTITION_INFORMATION_EX)]; } L;
    DISK_GEOMETRY_EX geo = { 0 };
    DWORD got;
    int ok = DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &geo, sizeof geo, &got, NULL);
    *gpt = 0; *sig = 0; memset(guid, 0, 16);
    if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &L, sizeof L, &got, NULL)) {
        if (L.l.PartitionStyle == PARTITION_STYLE_GPT) { *gpt = 1; memcpy(guid, &L.l.Gpt.DiskId, 16); }
        else if (L.l.PartitionStyle == PARTITION_STYLE_MBR) *sig = L.l.Mbr.Signature;
    }
    handle_disk_info(h, model, cap, usb);
    CloseHandle(h);
    if (!ok) return -1;
    *bytes = (unsigned long long)geo.DiskSize.QuadPart;
    /* the Windows folder's volume: on this disk? */
    *system = 0;
    wchar_t win[MAX_PATH], mp[MAX_PATH], vn[MAX_PATH];
    if (GetSystemWindowsDirectoryW(win, MAX_PATH) && GetVolumePathNameW(win, mp, MAX_PATH) &&
        GetVolumeNameForVolumeMountPointW(mp, vn, MAX_PATH)) {
        size_t l = wcslen(vn);
        if (l && vn[l - 1] == L'\\') vn[l - 1] = 0;
        HANDLE v = CreateFileW(vn, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        union { VOLUME_DISK_EXTENTS e; unsigned char b[sizeof(VOLUME_DISK_EXTENTS) + 8 * sizeof(DISK_EXTENT)]; } x;
        if (v != INVALID_HANDLE_VALUE) {
            if (DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &got, NULL))
                for (DWORD i = 0; i < x.e.NumberOfDiskExtents; i++) if ((int)x.e.Extents[i].DiskNumber == n) *system = 1;
            CloseHandle(v);
        }
    }
    return 0;
}

static int handle_disk_info(HANDLE h, char *model, size_t cap, int *usb)
{
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery, { 0 } };
    union { STORAGE_DEVICE_DESCRIPTOR d; unsigned char b[1024]; } r;
    DWORD got;
    model[0] = 0; *usb = 0;
    if (h == INVALID_HANDLE_VALUE || !DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &r, sizeof r, &got, NULL))
        return -1;
    char v[64] = "", pr[64] = "";
    if (r.d.VendorIdOffset && r.d.VendorIdOffset < got)   snprintf(v, sizeof v, "%s", (char *)r.b + r.d.VendorIdOffset);
    if (r.d.ProductIdOffset && r.d.ProductIdOffset < got) snprintf(pr, sizeof pr, "%s", (char *)r.b + r.d.ProductIdOffset);
    for (char *s = v + strlen(v); s > v && s[-1] == ' '; ) *--s = 0;
    for (char *s = pr + strlen(pr); s > pr && s[-1] == ' '; ) *--s = 0;
    snprintf(model, cap, "%s%s%s", v, v[0] && pr[0] ? " " : "", pr);
    *usb = r.d.BusType == BusTypeUsb;
    return 0;
}

/* §win-picker — every volume with a drive letter (host/win/compat.h osa_win_vol_t) */
int osa_win_volumes(osa_win_vol_t *out, int max)
{
    wchar_t vn[MAX_PATH];
    HANDLE fv = FindFirstVolumeW(vn, MAX_PATH);
    int n = 0;
    if (fv == INVALID_HANDLE_VALUE) return 0;
    do {
        wchar_t paths[1024];
        DWORD pl = 0;
        if (!GetVolumePathNamesForVolumeNameW(vn, paths, 1024, &pl) || !paths[0]) continue;   /* no letter: not browsable */
        osa_win_vol_t *v = &out[n];
        memset(v, 0, sizeof *v);
        v->disk = -1;
        WideCharToMultiByte(CP_UTF8, 0, paths, -1, v->root, sizeof v->root, NULL, NULL);
        DWORD serial = 0;
        wchar_t lbl[MAX_PATH + 1] = L"", fs[MAX_PATH + 1] = L"";
        if (!GetVolumeInformationW(vn, lbl, MAX_PATH + 1, &serial, NULL, NULL, fs, MAX_PATH + 1)) continue;   /* no medium */
        v->serial = serial;
        WideCharToMultiByte(CP_UTF8, 0, lbl, -1, v->label, sizeof v->label, NULL, NULL);
        WideCharToMultiByte(CP_UTF8, 0, fs, -1, v->fs, sizeof v->fs, NULL, NULL);
        ULARGE_INTEGER tot;
        if (GetDiskFreeSpaceExW(vn, NULL, &tot, NULL)) v->bytes = tot.QuadPart;
        size_t l = wcslen(vn);
        vn[l - 1] = 0;                                     /* «\\?\Volume{…}» without its «\» to open it */
        HANDLE h = CreateFileW(vn, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        vn[l - 1] = L'\\';
        if (h != INVALID_HANDLE_VALUE) {
            PARTITION_INFORMATION_EX pi;
            union { VOLUME_DISK_EXTENTS e; unsigned char b[sizeof(VOLUME_DISK_EXTENTS) + 8 * sizeof(DISK_EXTENT)]; } x;
            DWORD got;
            x.e.NumberOfDiskExtents = 0;
            if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &got, NULL) &&
                x.e.NumberOfDiskExtents == 1) v->disk = (int)x.e.Extents[0].DiskNumber;
            if (DeviceIoControl(h, IOCTL_DISK_GET_PARTITION_INFO_EX, NULL, 0, &pi, sizeof pi, &got, NULL)) {
                v->pidx = pi.PartitionNumber ? (int)pi.PartitionNumber - 1 : 0;
                if (pi.PartitionStyle == PARTITION_STYLE_GPT) { v->gpt = 1; memcpy(v->pguid, &pi.Gpt.PartitionId, 16); }
                else v->whole = pi.StartingOffset.QuadPart == 0 && x.e.NumberOfDiskExtents == 1;
            }
            CloseHandle(h);
        }
        if (v->disk >= 0) {
            unsigned long long b; int gpt, sys; unsigned char g[16];
            osa_win_disk_query(v->disk, &b, &gpt, &v->sig, g, v->model, sizeof v->model, &v->usb, &sys);
            if (gpt) v->sig = 0;
        }
        n++;
    } while (n < max && FindNextVolumeW(fv, vn, MAX_PATH));
    FindVolumeClose(fv);
    return n;
}
