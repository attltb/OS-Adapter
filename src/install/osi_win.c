/*
 * install/osi_win.c — the installer core's Windows side (osi.h) — DESIGN-INSTALL-LAYOUT.md 3 단계.
 *
 * Cross-built (llvm-mingw · tools/win-build.sh).  The file and place parts are exercised under wine
 * (tools/win-place-selftest.sh); the ESP, bcdedit, diskpart, BitLocker need a real Windows (tools/win10-vm.sh).
 *
 * What it does:
 *   volumes   drive letters · fixed / removable (USB bus too — USB hard disks report «fixed») · network
 *             skipped · BitLocker = the partition's own first sector reads «-FVE-FS-» (read through the
 *             physical disk: the volume device would hand back decrypted NTFS) · the GRUB UUID: NTFS =
 *             the 64-bit serial (FSCTL_GET_NTFS_VOLUME_DATA, %016llX — GRUB's ntfs uuid), FAT/exFAT =
 *             «XXXX-XXXX»
 *   disks     \\.\PhysicalDriveN — model, size, USB bus / removable media, the system disk (%SystemDrive%)
 *   folder    the POSIX-shaped osi_plat_* over Win32 wide calls (paths are UTF-8 in, UTF-16 to Windows)
 *   boot      osi_win_boot_install: an ESP gets \EFI\OSAdapter\ — our GRUB (+ the shim) and its grub.cfg, the same
 *             files osi_place.c writes on Linux (§own-grub) · bcdedit makes it a firmware boot entry, LAST in the
 *             order: what the computer starts by itself does not change, and Windows is never started through GRUB.
 *   usb       diskpart (clean · gpt · 64 MB FAT32 «OSA-EFI» · the rest exFAT «OS Adapter») · the
 *             install folder on the exFAT top · \EFI\BOOT\BOOTX64.EFI + grub.cfg on the ESP.
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00   /* Windows 10: SetFirmwareEnvironmentVariableExW (8+) */
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <winioctl.h>
#include <objbase.h>          /* CoCreateGuid — WIN32_LEAN_AND_MEAN leaves it out */
#include <restartmanager.h>
#include <aclapi.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "install/osi.h"

/* ---- UTF-8 ⇄ UTF-16 ---------------------------------------------------------- */

static wchar_t *W8(const char *s)            /* malloc'd; free() it */
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = malloc((size_t)(n > 0 ? n : 1) * sizeof *w);
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n); else w[0] = 0;
    return w;
}
static void U8(const wchar_t *w, char *out, size_t cap)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) && cap) out[0] = 0;
}

/* ---- files -------------------------------------------------------------------- */

int osi_plat_is_abs(const char *p)
{
    return p && ((((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':' && (p[2] == '\\' || p[2] == '/'))
                 || (p[0] == '\\' && p[1] == '\\'));
}

int osi_plat_is_dir(const char *path)
{
    wchar_t *w = W8(path);
    DWORD a = GetFileAttributesW(w);
    free(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

int osi_plat_exists(const char *path)
{
    wchar_t *w = W8(path);
    DWORD a = GetFileAttributesW(w);
    free(w);
    return a != INVALID_FILE_ATTRIBUTES;
}

int osi_plat_mkdirs(const char *path)
{
    char p[OSI_PATH_CAP];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 3; *s; s++) {               /* past «C:\» */
        if (*s != '\\' && *s != '/') continue;
        char c = *s; *s = 0;
        wchar_t *w = W8(p); CreateDirectoryW(w, NULL); free(w);
        *s = c;
    }
    wchar_t *w = W8(p); CreateDirectoryW(w, NULL); free(w);
    return osi_plat_is_dir(p) ? 0 : -1;
}

int osi_plat_rename(const char *from, const char *to)
{
    wchar_t *a = W8(from), *b = W8(to);
    BOOL ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    free(a); free(b);
    return ok ? 0 : -1;
}

int osi_plat_rm_tree(const char *path)
{
    if (!osi_plat_exists(path)) return 0;
    if (!osi_plat_is_dir(path)) {
        wchar_t *w = W8(path);
        SetFileAttributesW(w, FILE_ATTRIBUTE_NORMAL);
        BOOL ok = DeleteFileW(w); free(w);
        return ok ? 0 : -1;
    }
    char pat[OSI_PATH_CAP + 4];
    snprintf(pat, sizeof pat, "%s\\*", path);
    wchar_t *wp = W8(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wp, &fd);
    free(wp);
    int rc = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            char nm[MAX_PATH * 3], q[OSI_PATH_CAP + MAX_PATH * 3];
            U8(fd.cFileName, nm, sizeof nm);
            snprintf(q, sizeof q, "%s\\%s", path, nm);
            if (osi_plat_rm_tree(q) != 0) rc = -1;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    wchar_t *w = W8(path);
    BOOL ok = RemoveDirectoryW(w); free(w);
    return ok ? rc : -1;
}

int osi_plat_copy_tree(const char *src, const char *dst, char *err, size_t errcap)
{
    if (!osi_plat_is_dir(src)) {
        wchar_t *a = W8(src), *b = W8(dst);
        BOOL ok = CopyFileW(a, b, FALSE);
        free(a); free(b);
        if (!ok) { if (err) snprintf(err, errcap, "cannot copy %s (error %lu)", src, GetLastError()); return -1; }
        return 0;
    }
    if (osi_plat_mkdirs(dst) != 0) { if (err) snprintf(err, errcap, "cannot create %s", dst); return -1; }
    char pat[OSI_PATH_CAP + 4];
    snprintf(pat, sizeof pat, "%s\\*", src);
    wchar_t *wp = W8(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wp, &fd);
    free(wp);
    if (h == INVALID_HANDLE_VALUE) { if (err) snprintf(err, errcap, "cannot read %s", src); return -1; }
    int rc = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        char nm[MAX_PATH * 3], s2[OSI_PATH_CAP + MAX_PATH * 3], d2[OSI_PATH_CAP + MAX_PATH * 3];
        U8(fd.cFileName, nm, sizeof nm);
        snprintf(s2, sizeof s2, "%s\\%s", src, nm);
        snprintf(d2, sizeof d2, "%s\\%s", dst, nm);
        rc = osi_plat_copy_tree(s2, d2, err, errcap);
    } while (rc == 0 && FindNextFileW(h, &fd));
    FindClose(h);
    return rc;
}

int osi_plat_write_atomic(const char *path, const char *data, size_t n)
{
    char tmp[OSI_PATH_CAP + 8];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    wchar_t *w = W8(tmp);
    HANDLE h = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return -1;
    DWORD put = 0;
    BOOL ok = WriteFile(h, data, (DWORD)n, &put, NULL) && put == n && FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || osi_plat_rename(tmp, path) != 0) { wchar_t *t = W8(tmp); DeleteFileW(t); free(t); return -1; }
    return 0;
}

int osi_plat_read(const char *path, char *buf, size_t cap, size_t *n)
{
    wchar_t *w = W8(path);
    FILE *f = _wfopen(w, L"rb");
    free(w);
    if (!f) return -1;
    size_t r = fread(buf, 1, cap - 1, f);
    int big = !feof(f) && fgetc(f) != EOF;
    fclose(f);
    if (big) return -1;
    buf[r] = 0;
    if (n) *n = r;
    return 0;
}

int osi_plat_list_dirs(const char *dir, char (*names)[256], int cap)
{
    char pat[OSI_PATH_CAP + 4];
    size_t dl = strlen(dir);
    snprintf(pat, sizeof pat, "%s%s*", dir, dl && (dir[dl - 1] == '\\' || dir[dl - 1] == '/') ? "" : "\\");
    wchar_t *wp = W8(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wp, &fd);
    free(wp);
    int n = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.cFileName[0] == L'.' || !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN)) continue;   /* $RECYCLE.BIN · System Volume Information */
        U8(fd.cFileName, names[n], 256);
        n++;
    } while (n < cap && FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

uint64_t osi_plat_tree_bytes(const char *path)
{
    if (!osi_plat_is_dir(path)) {
        WIN32_FILE_ATTRIBUTE_DATA a;
        wchar_t *w = W8(path);
        BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &a);
        free(w);
        return ok ? ((uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow) : 0;
    }
    char pat[OSI_PATH_CAP + 4];
    snprintf(pat, sizeof pat, "%s\\*", path);
    wchar_t *wp = W8(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wp, &fd);
    free(wp);
    uint64_t sum = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        char nm[MAX_PATH * 3], q[OSI_PATH_CAP + MAX_PATH * 3];
        U8(fd.cFileName, nm, sizeof nm);
        snprintf(q, sizeof q, "%s\\%s", path, nm);
        sum += osi_plat_tree_bytes(q);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return sum;
}

/* §host-clock — Windows' zone as a POSIX TZ string: «<+09>-9» · «<-05>5<-04>,M3.2.0/2,M11.1.0/2» */
static void tz_part(char *o, size_t cap, long bias_min)       /* bias = UTC - local, minutes (POSIX' own sign) */
{
    long e = -bias_min, a = labs(e), b = labs(bias_min);
    char n[16], v[16];
    if (a % 60) snprintf(n, sizeof n, "<%c%02ld%02ld>", e < 0 ? '-' : '+', a / 60, a % 60);
    else        snprintf(n, sizeof n, "<%c%02ld>", e < 0 ? '-' : '+', a / 60);
    if (b % 60) snprintf(v, sizeof v, "%s%ld:%02ld", bias_min < 0 ? "-" : "", b / 60, b % 60);
    else        snprintf(v, sizeof v, "%s%ld", bias_min < 0 ? "-" : "", b / 60);
    snprintf(o, cap, "%s%s", n, v);
}

int osi_plat_timezone(char *out, size_t cap)
{
    TIME_ZONE_INFORMATION z;
    out[0] = 0;
    if (GetTimeZoneInformation(&z) == TIME_ZONE_ID_INVALID) return -1;
    char s[40], d[40];
    tz_part(s, sizeof s, z.Bias + z.StandardBias);
    /* a rule = «month, weekday, its n-th» (wYear 0); none, or daylight time switched off = the standard time alone */
    if (!z.StandardDate.wMonth || !z.DaylightDate.wMonth || z.StandardDate.wYear || z.DaylightDate.wYear) {
        snprintf(out, cap, "%s", s);
        return 0;
    }
    tz_part(d, sizeof d, z.Bias + z.DaylightBias);
    snprintf(out, cap, "%s%s,M%u.%u.%u/%u:%02u,M%u.%u.%u/%u:%02u", s, d,
             z.DaylightDate.wMonth, z.DaylightDate.wDay, z.DaylightDate.wDayOfWeek, z.DaylightDate.wHour, z.DaylightDate.wMinute,
             z.StandardDate.wMonth, z.StandardDate.wDay, z.StandardDate.wDayOfWeek, z.StandardDate.wHour, z.StandardDate.wMinute);
    return 0;
}

void osi_plat_new_id(char *out, size_t cap)
{
    GUID g;
    if (CoCreateGuid(&g) != S_OK) memset(&g, 0, sizeof g);
    snprintf(out, cap, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             (unsigned long)g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
             g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
}

/* ---- disks and volumes --------------------------------------------------------- */

static HANDLE open_dev(const wchar_t *path, DWORD access)
{
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

/* The physical disk a volume («C») lives on and its offset there; -1 if none (network …). */
static int vol_extent(wchar_t letter, LONGLONG *offset)
{
    wchar_t p[8] = L"\\\\.\\X:";
    p[4] = letter;
    HANDLE h = open_dev(p, 0);
    if (h == INVALID_HANDLE_VALUE) return -1;
    BYTE buf[sizeof(VOLUME_DISK_EXTENTS) + 8 * sizeof(DISK_EXTENT)];
    DWORD got;
    int disk = -1;
    if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, buf, sizeof buf, &got, NULL)) {
        VOLUME_DISK_EXTENTS *e = (VOLUME_DISK_EXTENTS *)buf;
        if (e->NumberOfDiskExtents >= 1) {
            disk = (int)e->Extents[0].DiskNumber;
            if (offset) *offset = e->Extents[0].StartingOffset.QuadPart;
        }
    }
    CloseHandle(h);
    return disk;
}

static int disk_is_usb_or_removable(int disk, char *model, size_t mcap, uint64_t *size)
{
    wchar_t p[32];
    swprintf(p, 32, L"\\\\.\\PhysicalDrive%d", disk);
    HANDLE h = open_dev(p, 0);
    if (h == INVALID_HANDLE_VALUE) return -1;
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery, { 0 } };
    BYTE buf[1024] = { 0 };
    DWORD got;
    int rem = 0;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, buf, sizeof buf, &got, NULL)) {
        STORAGE_DEVICE_DESCRIPTOR *d = (STORAGE_DEVICE_DESCRIPTOR *)buf;
        rem = d->RemovableMedia || d->BusType == BusTypeUsb;
        if (model) {
            const char *v = d->VendorIdOffset ? (const char *)buf + d->VendorIdOffset : "";
            const char *m = d->ProductIdOffset ? (const char *)buf + d->ProductIdOffset : "";
            snprintf(model, mcap, "%s%s%s", v, *v && *m ? " " : "", m);
            for (int k = (int)strlen(model) - 1; k >= 0 && model[k] == ' '; k--) model[k] = 0;
        }
    }
    if (size) {
        /* opened with no access: IOCTL_DISK_GET_LENGTH_INFO wants read access and fails, so every disk was size 0 and the
         * list of drives empty on a real Windows (2026-12-27; wine does not check) — the geometry asks for none */
        DISK_GEOMETRY_EX g;
        *size = DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &g, sizeof g, &got, NULL)
              ? (uint64_t)g.DiskSize.QuadPart : 0;
    }
    CloseHandle(h);
    return rem;
}

/* BitLocker: the partition's own first sector, read past the volume (which decrypts). */
static int bitlocker(int disk, LONGLONG off)
{
    wchar_t p[32];
    swprintf(p, 32, L"\\\\.\\PhysicalDrive%d", disk);
    HANDLE h = open_dev(p, GENERIC_READ);
    if (h == INVALID_HANDLE_VALUE) return 0;                     /* not elevated: cannot tell */
    BYTE s[512];
    DWORD got = 0;
    LARGE_INTEGER o; o.QuadPart = off;
    int enc = SetFilePointerEx(h, o, NULL, FILE_BEGIN) && ReadFile(h, s, sizeof s, &got, NULL) && got == sizeof s
              && !memcmp(s + 3, "-FVE-FS-", 8);
    CloseHandle(h);
    return enc;
}

static int system_disk(void)
{
    wchar_t sd[8] = L"C:";
    GetEnvironmentVariableW(L"SystemDrive", sd, 8);
    return vol_extent(sd[0], NULL);
}

int osi_volumes(osi_volume_t *v, int cap, char *err, size_t errcap)
{
    wchar_t drives[256];
    DWORD n = GetLogicalDriveStringsW(255, drives);
    if (!n) { if (err) snprintf(err, errcap, "GetLogicalDriveStrings failed"); return -1; }
    int c = 0;
    for (wchar_t *d = drives; *d && c < cap; d += wcslen(d) + 1) {
        UINT type = GetDriveTypeW(d);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;   /* network · CD · RAM disk */
        osi_volume_t *x = &v[c];
        memset(x, 0, sizeof *x);
        wchar_t label[MAX_PATH + 1] = L"", fs[MAX_PATH + 1] = L"";
        DWORD serial = 0, maxc, flags = 0;
        if (!GetVolumeInformationW(d, label, MAX_PATH, &serial, &maxc, &flags, fs, MAX_PATH)) {
            U8(d, x->mount, sizeof x->mount);
            snprintf(x->dev, sizeof x->dev, "%c:", (char)d[0]);
            x->state = OSI_VOL_NOT_MOUNTED;                     /* no file system Windows reads (or locked) */
            c++;
            continue;
        }
        U8(d, x->mount, sizeof x->mount);                       /* «D:\» */
        snprintf(x->dev, sizeof x->dev, "%c:", (char)d[0]);
        U8(label, x->label, sizeof x->label);
        char f8[32]; U8(fs, f8, sizeof f8);
        snprintf(x->fstype, sizeof x->fstype, "%s", !_stricmp(f8, "NTFS") ? "ntfs" : !_stricmp(f8, "exFAT") ? "exfat"
                                               : !_stricmp(f8, "FAT32") || !_stricmp(f8, "FAT") ? "vfat" : f8);
        ULARGE_INTEGER avail, total;
        if (GetDiskFreeSpaceExW(d, &avail, &total, NULL)) { x->avail = avail.QuadPart; x->size = total.QuadPart; }
        snprintf(x->uuid, sizeof x->uuid, "%04lX-%04lX", (unsigned long)(serial >> 16), (unsigned long)(serial & 0xFFFF));
        if (!strcmp(x->fstype, "ntfs")) {                       /* GRUB's ntfs uuid = the 64-bit serial */
            wchar_t p[8] = L"\\\\.\\X:"; p[4] = d[0];
            HANDLE h = open_dev(p, GENERIC_READ);
            NTFS_VOLUME_DATA_BUFFER nv; DWORD got;
            if (h != INVALID_HANDLE_VALUE) {
                if (DeviceIoControl(h, FSCTL_GET_NTFS_VOLUME_DATA, NULL, 0, &nv, sizeof nv, &got, NULL))
                    snprintf(x->uuid, sizeof x->uuid, "%016llX", (unsigned long long)nv.VolumeSerialNumber.QuadPart);
                CloseHandle(h);
            }
        }
        LONGLONG off = 0;
        int disk = vol_extent(d[0], &off);
        if (disk >= 0) snprintf(x->disk, sizeof x->disk, "\\\\.\\PhysicalDrive%d", disk);
        else x->disk[0] = 0;
        x->removable = type == DRIVE_REMOVABLE || (disk >= 0 && disk_is_usb_or_removable(disk, NULL, 0, NULL) == 1);
        int fs_ok = !strcmp(x->fstype, "ntfs") || !strcmp(x->fstype, "exfat") || !strcmp(x->fstype, "vfat");
        if (disk >= 0 && bitlocker(disk, off))      x->state = OSI_VOL_ENCRYPTED;
        else if (!fs_ok)                            x->state = OSI_VOL_FS_UNSUPPORTED;
        else if (x->removable)                      x->state = OSI_VOL_REMOVABLE;
        else if (flags & FILE_READ_ONLY_VOLUME)     x->state = OSI_VOL_READ_ONLY;
        else if (!strcmp(x->fstype, "vfat"))        x->state = OSI_VOL_FAT32;
        else                                        x->state = OSI_VOL_OK;
        c++;
    }
    return c;
}

int osi_volume_of(const char *path, osi_volume_t *out, char *rel, size_t relcap)
{
    if (!osi_plat_is_abs(path) || path[1] != ':') return -1;
    static osi_volume_t v[32];
    int n = osi_volumes(v, 32, NULL, 0);
    for (int i = 0; i < n; i++)
        if ((v[i].dev[0] | 0x20) == (path[0] | 0x20)) {
            *out = v[i];
            /* GRUB's path on the volume: «\OS Adapter» → «/OS Adapter» */
            size_t o = 0;
            for (const char *s = path + 2; *s && o + 1 < relcap; s++) rel[o++] = *s == '\\' ? '/' : *s;
            while (o > 1 && rel[o - 1] == '/') o--;
            rel[o] = 0;
            if (!strcmp(rel, "/")) rel[0] = 0;
            return 0;
        }
    return -1;
}

int osi_disks(osi_disk_t *d, int cap, char *err, size_t errcap)
{
    (void)err; (void)errcap;
    int sys = system_disk(), n = 0;
    for (int i = 0; i < 32 && n < cap; i++) {
        osi_disk_t *x = &d[n];
        memset(x, 0, sizeof *x);
        int r = disk_is_usb_or_removable(i, x->model, sizeof x->model, &x->size);
        if (r < 0 || !x->size) continue;
        snprintf(x->dev, sizeof x->dev, "\\\\.\\PhysicalDrive%d", i);
        x->removable = r == 1;
        x->system = i == sys;
        n++;
    }
    return n;
}

/* ---- running a Windows tool ------------------------------------------------------ */

/* Run `cmd` (a command line), its output into out (may be NULL).  Returns the exit code, -1. */
static int run_cmd(const char *cmd, char *out, size_t cap)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = { 0 };
    si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = wr; si.hStdError = wr;
    PROCESS_INFORMATION pi;
    wchar_t *w = W8(cmd);
    BOOL ok = CreateProcessW(NULL, w, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(w);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return -1; }
    size_t o = 0;
    char buf[512]; DWORD got;
    while (ReadFile(rd, buf, sizeof buf, &got, NULL) && got)
        if (out && o + got < cap) { memcpy(out + o, buf, got); o += got; }
    if (out && cap) out[o < cap ? o : cap - 1] = 0;
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return (int)code;
}

static char free_letter(char after)
{
    DWORD used = GetLogicalDrives();
    for (char c = after; c <= 'Z'; c++) if (!(used & (1u << (c - 'A')))) return c;
    return 0;
}

/* ---- the boot entry (① on a Windows computer) ------------------------------------- */

#define OSI_WIN_EFI_DIR "\\EFI\\OSAdapter"

/* The ESP mounted at a free letter (mountvol X: /S) — 0 on failure. */
static char esp_mount(void)
{
    char l = free_letter('S');
    if (!l) return 0;
    char cmd[64];
    snprintf(cmd, sizeof cmd, "mountvol %c: /S", l);
    /* mountvol exits 0 even when it fails («Access is denied» without administrator rights · «The parameter is
     * incorrect») — so the letter itself is what counts: a failed mount looked like an empty ESP (§grub-mark: «none»
     * on a computer with Ubuntu's GRUB, 2026-11-27) */
    if (run_cmd(cmd, NULL, 0) != 0 || !(GetLogicalDrives() & (1u << (l - 'A')))) return 0;
    return l;
}
static void esp_unmount(char l)
{
    char cmd[64];
    snprintf(cmd, sizeof cmd, "mountvol %c: /D", l);
    run_cmd(cmd, NULL, 0);
}

#define EFI_GLOBAL_W L"{8BE4DF61-93CA-11D2-AA0D-00E098032B8C}"
#define SHIM_LOCK_W  L"{605DAB50-E046-4300-ABB6-3DD810DD8B23}"

/* Firmware variables need SeSystemEnvironmentPrivilege — an administrator has it, disabled. */
static void fw_priv(void)
{
    static int done;
    if (done) return;
    done = 1;
    HANDLE tok;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
        TOKEN_PRIVILEGES tp = { .PrivilegeCount = 1 };
        if (LookupPrivilegeValueW(NULL, SE_SYSTEM_ENVIRONMENT_NAME, &tp.Privileges[0].Luid)) {
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(tok, FALSE, &tp, sizeof tp, NULL, NULL);
        }
        CloseHandle(tok);
    }
}

/* The EFI system partitions on this computer's FIXED disks, by volume path «\\?\Volume{…}\» (no drive letter needed —
 * an administrator reads them through it) and GPT partition id.  A Linux keeps its own ESP on its own disk as often as
 * it shares Windows' (2026-11-27: Ubuntu on a second SSD — `mountvol /S` sees Windows' only, and said «none»).  A boot
 * USB is not this computer's boot menu. */
typedef struct { wchar_t vol[64]; char part[40]; } esp_vol_t;
static int esp_volumes(esp_vol_t *out, int cap)
{
    static const GUID ESP = { 0xC12A7328, 0xF81F, 0x11D2, { 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B } };
    wchar_t vn[64];
    int n = 0;
    HANDLE f = FindFirstVolumeW(vn, 64);
    if (f == INVALID_HANDLE_VALUE) return 0;
    do {
        size_t L = wcslen(vn);
        if (L < 2 || vn[L - 1] != L'\\') continue;
        vn[L - 1] = 0;                                 /* «\\?\Volume{…}» opens the volume itself */
        HANDLE h = open_dev(vn, 0);
        vn[L - 1] = L'\\';
        if (h == INVALID_HANDLE_VALUE) continue;
        PARTITION_INFORMATION_EX pi;
        STORAGE_DEVICE_NUMBER dn;
        DWORD got;
        int ok = DeviceIoControl(h, IOCTL_DISK_GET_PARTITION_INFO_EX, NULL, 0, &pi, sizeof pi, &got, NULL) &&
                 pi.PartitionStyle == PARTITION_STYLE_GPT && IsEqualGUID(&pi.Gpt.PartitionType, &ESP) &&
                 DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &dn, sizeof dn, &got, NULL);
        CloseHandle(h);
        if (!ok || disk_is_usb_or_removable((int)dn.DeviceNumber, NULL, 0, NULL) != 0) continue;
        const GUID *g = &pi.Gpt.PartitionId;
        snprintf(out[n].part, sizeof out[n].part, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 (unsigned long)g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3],
                 g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
        wcscpy(out[n].vol, vn);
        n++;
    } while (n < cap && FindNextVolumeW(f, vn, 64));
    FindVolumeClose(f);
    return n;
}

/* ---- §ext4-find ------------------------------------------------------------------------- */

typedef struct { HANDLE h; uint64_t base, len; } raw_part_t;

/* a partition of \\.\PhysicalDriveN, read through 4 KiB-aligned reads (a disk handle takes whole sectors only) */
static int raw_read(void *ctx, uint64_t off, void *buf, size_t n)
{
    raw_part_t *p = ctx;
    if (off + n > p->len) return -1;
    uint64_t a = (p->base + off) & ~(uint64_t)4095, end = (p->base + off + n + 4095) & ~(uint64_t)4095;
    size_t span = (size_t)(end - a);
    uint8_t *b = VirtualAlloc(NULL, span, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!b) return -1;
    LARGE_INTEGER li; li.QuadPart = (LONGLONG)a;
    DWORD got = 0;
    int ok = SetFilePointerEx(p->h, li, NULL, FILE_BEGIN) && ReadFile(p->h, b, (DWORD)span, &got, NULL) && got == span;
    if (ok) memcpy(buf, b + (p->base + off - a), n);
    VirtualFree(b, 0, MEM_RELEASE);
    return ok ? 0 : -1;
}

int osi_win_find_linux_installs(osi_win_linux_install_t *out, int cap)
{
    /* GPT «Linux filesystem data» · MBR 0x83 */
    static const GUID LINUX_FS = { 0x0FC63DAF, 0x8483, 0x4772, { 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 } };
    int k = 0;
    for (int d = 0; d < 32 && k < cap; d++) {
        wchar_t p[32];
        swprintf(p, 32, L"\\\\.\\PhysicalDrive%d", d);
        HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;          /* none · not an administrator */
        DWORD lsz = sizeof(DRIVE_LAYOUT_INFORMATION_EX) + 128 * sizeof(PARTITION_INFORMATION_EX), got;
        DRIVE_LAYOUT_INFORMATION_EX *dl = malloc(lsz);
        if (dl && DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, dl, lsz, &got, NULL))
            for (DWORD i = 0; i < dl->PartitionCount && k < cap; i++) {
                PARTITION_INFORMATION_EX *pi = &dl->PartitionEntry[i];
                int lin = (pi->PartitionStyle == PARTITION_STYLE_GPT && IsEqualGUID(&pi->Gpt.PartitionType, &LINUX_FS)) ||
                          (pi->PartitionStyle == PARTITION_STYLE_MBR && pi->Mbr.PartitionType == 0x83);
                if (!lin || pi->PartitionLength.QuadPart <= 0) continue;
                raw_part_t rp = { h, (uint64_t)pi->StartingOffset.QuadPart, (uint64_t)pi->PartitionLength.QuadPart };
                char why[200], os[128];
                osi_ext4_t *e = osi_ext4_open(raw_read, &rp, why, sizeof why);
                if (!e) continue;                          /* LVM · LUKS · btrfs · swap … */
                osi_ext4_install_t in[8];
                int ni = osi_ext4_find_installs(e, in, 8, os, sizeof os);
                for (int j = 0; j < ni && k < cap; j++) {
                    out[k].disk = d;
                    out[k].part = (int)pi->PartitionNumber;
                    out[k].dirty = osi_ext4_dirty(e);
                    snprintf(out[k].os, sizeof out[k].os, "%s", os);
                    snprintf(out[k].label, sizeof out[k].label, "%s", osi_ext4_label(e));
                    out[k].in = in[j];
                    k++;
                }
                osi_ext4_close(e);
            }
        free(dl);
        CloseHandle(h);
    }
    return k;
}

/* Windows' own volume (%SystemDrive%) is BitLocker-encrypted — protection on or not (Windows 11's «device encryption»
 * encrypts first and turns protection on at the first Microsoft-account sign-in). */
int osi_win_system_bitlocker(void)
{
    char sd[8] = "C:";
    const char *e = getenv("SystemDrive");
    if (e && e[0] && e[1] == ':') { sd[0] = e[0]; }
    static osi_volume_t v[64];
    int n = osi_volumes(v, 64, NULL, 0);
    for (int i = 0; i < n; i++) if (!_strnicmp(v[i].mount, sd, 2)) return v[i].state == OSI_VOL_ENCRYPTED;
    return 0;
}

/* ---- §own-grub on Windows: OUR GRUB on an EFI system partition, for one install folder -------------------------------
 * The same files and texts as osi_place.c (Linux) writes, so every installer and the appliance (its boot-place-sync: a new
 * version's GRUB, the machines' names) know the place: \EFI\OSAdapter\ grubx64.efi (+ shimx64.efi · mmx64.efi) · grub.cfg
 * (OSI_FW_MARK · «# install ID» · «# volume UUID») · menu.cfg · next.env, and the folder's manager\BOOTESP.INI.
 * ★The ESP is shared: nothing outside \EFI\OSAdapter is written.  An ESP is reached by its volume path — no drive letter.
 * OSA_WIN_ESP_TEST=DIR[;DIR…] stands in for this computer's ESPs, the first one Windows' own (tools/win-place-selftest.sh). */

typedef struct {
    char top[MAX_PATH], dir[MAX_PATH + 32];            /* «\\?\Volume{…}» · …\EFI\OSAdapter */
    char uuid[16], part[40];                           /* the FAT serial, as GRUB spells it · the GPT partition id */
    int  own;                                          /* Windows' own (what this computer started Windows from) */
    int  form;                                         /* what is in dir: 0 nothing · 1 ours · 2 an install of before 2026-12-18 */
    char id[64], vol[64], rel[OSI_PATH_CAP];           /* the install it is for · its volume · the folder there */
} place_t;

static const char *place_test(void) { const char *t = getenv("OSA_WIN_ESP_TEST"); return t && *t ? t : NULL; }

static void place_look(place_t *p)
{
    static char t[65536];
    char f[MAX_PATH + 64];
    size_t n = 0;
    p->form = 0; p->id[0] = p->vol[0] = p->rel[0] = 0;
    snprintf(f, sizeof f, "%s\\grub.cfg", p->dir);
    if (osi_plat_read(f, t, sizeof t, &n) != 0) return;
    p->form = strncmp(t, OSI_FW_MARK, strlen(OSI_FW_MARK)) ? 2 : 1;
    const char *i = strstr(t, "\n# install ");
    if (i && p->form == 1) snprintf(p->id, sizeof p->id, "%.*s", (int)strcspn(i + 11, "\r\n"), i + 11);
    osi_loader_parse(t, p->vol, sizeof p->vol, p->rel, sizeof p->rel);
}

/* every ESP of the fixed disks.  -1 = none (not an administrator · a computer started without UEFI) */
static int places(place_t *p, int cap)
{
    int n = 0;
    const char *t = place_test();
    if (t) {
        for (; *t && n < cap; n++) {
            const size_t l = strcspn(t, ";");
            memset(&p[n], 0, sizeof p[n]);
            snprintf(p[n].top, sizeof p[n].top, "%.*s", (int)l, t);
            snprintf(p[n].uuid, sizeof p[n].uuid, "7E57-%04d", n + 1);
            p[n].own = n == 0;
            t += l; t += *t == ';';
        }
    } else {
        esp_vol_t ev[16];
        wchar_t own[64] = L"", m[4] = L"X:\\";
        const int ne = esp_volumes(ev, 16);
        const char l = ne ? esp_mount() : 0;
        if (l) {
            m[0] = (wchar_t)l;
            if (!GetVolumeNameForVolumeMountPointW(m, own, 64)) own[0] = 0;
            esp_unmount(l);
        }
        for (int i = 0; i < ne && n < cap; i++) {
            DWORD serial = 0;
            memset(&p[n], 0, sizeof p[n]);
            if (!GetVolumeInformationW(ev[i].vol, NULL, 0, &serial, NULL, NULL, NULL, 0)) continue;
            U8(ev[i].vol, p[n].top, sizeof p[n].top);
            p[n].top[strlen(p[n].top) - 1] = 0;
            snprintf(p[n].uuid, sizeof p[n].uuid, "%04lX-%04lX", (unsigned long)(serial >> 16), (unsigned long)(serial & 0xFFFF));
            snprintf(p[n].part, sizeof p[n].part, "%s", ev[i].part);
            p[n].own = own[0] && !_wcsicmp(own, ev[i].vol);
            n++;
        }
    }
    for (int i = 0; i < n; i++) { snprintf(p[i].dir, sizeof p[i].dir, "%s" OSI_WIN_EFI_DIR, p[i].top); place_look(&p[i]); }
    return n ? n : -1;
}

/* ---- is the volume an install is on in this computer? ---- */

static void ext_uuid(const uint8_t *u, char *o, size_t cap)
{
    snprintf(o, cap, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
             u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}
/* Any partition of any disk, also those Windows gives no letter: its filesystem's UUID as GRUB spells it.  1 = `uuid` is on
 * disk *d, partition *part */
static int raw_uuid(const char *uuid, int *d_out, int *part)
{
    static uint8_t s[0x10100];
    for (int d = 0; d < 32; d++) {
        wchar_t p[32];
        swprintf(p, 32, L"\\\\.\\PhysicalDrive%d", d);
        HANDLE h = open_dev(p, GENERIC_READ);
        if (h == INVALID_HANDLE_VALUE) continue;
        DWORD lsz = sizeof(DRIVE_LAYOUT_INFORMATION_EX) + 128 * sizeof(PARTITION_INFORMATION_EX), got;
        DRIVE_LAYOUT_INFORMATION_EX *dl = malloc(lsz);
        int hit = 0;
        if (dl && DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, dl, lsz, &got, NULL))
            for (DWORD i = 0; i < dl->PartitionCount && !hit; i++) {
                PARTITION_INFORMATION_EX *pi = &dl->PartitionEntry[i];
                if (pi->PartitionLength.QuadPart < (LONGLONG)sizeof s || !pi->PartitionNumber) continue;
                raw_part_t rp = { h, (uint64_t)pi->StartingOffset.QuadPart, (uint64_t)pi->PartitionLength.QuadPart };
                char u[64] = "";
                if (raw_read(&rp, 0, s, sizeof s) != 0) continue;
                if (s[0x438] == 0x53 && s[0x439] == 0xEF) ext_uuid(s + 0x468, u, sizeof u);
                else if (!memcmp(s, "XFSB", 4)) ext_uuid(s + 32, u, sizeof u);
                else if (!memcmp(s + 0x10040, "_BHRfS_M", 8)) ext_uuid(s + 0x10020, u, sizeof u);
                else if (!memcmp(s + 3, "NTFS    ", 8)) {
                    unsigned long long n = 0;
                    memcpy(&n, s + 0x48, 8);
                    snprintf(u, sizeof u, "%016llX", n);
                } else {
                    const int at = !memcmp(s + 3, "EXFAT   ", 8) ? 0x64 : !memcmp(s + 82, "FAT32", 5) ? 0x43 : !memcmp(s + 54, "FAT1", 4) ? 0x27 : 0;
                    if (at) snprintf(u, sizeof u, "%02X%02X-%02X%02X", s[at + 3], s[at + 2], s[at + 1], s[at]);
                }
                if (u[0] && !_stricmp(u, uuid)) { hit = 1; *d_out = d; *part = (int)pi->PartitionNumber; }
            }
        free(dl);
        CloseHandle(h);
        if (hit) return 1;
    }
    return 0;
}

/* where a place's install is.  0 = its volume is not in this computer (any more) · 1 = a volume Windows uses: `path` = the folder ·
 * 2 = one it cannot (a Linux's, or locked): `path` = words that say which */
static struct { char os[128], path[OSI_PATH_CAP]; int disk, part; } g_other = { "", "", -1, -1 };
static int where_is(const place_t *p, char *path, size_t cap)
{
    static osi_volume_t v[64];
    const int n = osi_volumes(v, 64, NULL, 0);
    path[0] = 0;
    if (!p->vol[0]) return 0;
    for (int i = 0; i < n; i++) {
        if (_stricmp(v[i].uuid, p->vol) || v[i].state == OSI_VOL_NOT_MOUNTED) continue;
        snprintf(path, cap, "%.2s%s", v[i].mount, p->rel[0] ? p->rel : "\\");
        for (char *c = path; *c; c++) if (*c == '/') *c = '\\';
        return osi_marker_read(path, NULL, 0, NULL, 0) == 0 ? 1 : 0;      /* the folder was deleted by hand: nothing is there */
    }
    static osi_win_linux_install_t li[16];
    const int nl = osi_win_find_linux_installs(li, 16);
    for (int i = 0; i < nl; i++)
        if (p->id[0] && !strcmp(li[i].in.id, p->id)) {
            snprintf(path, cap, "%s (%s)", li[i].os[0] ? li[i].os : li[i].label[0] ? li[i].label : "Linux", li[i].in.path);
            snprintf(g_other.os, sizeof g_other.os, "%s", li[i].os[0] ? li[i].os : li[i].label);
            snprintf(g_other.path, sizeof g_other.path, "%s", li[i].in.path);
            g_other.disk = li[i].disk; g_other.part = li[i].part;
            return 2;
        }
    int d, part;
    if (!raw_uuid(p->vol, &d, &part)) return 0;
    snprintf(path, cap, "disk %d, partition %d (%s)", d, part, p->rel[0] ? p->rel : "/");
    g_other.os[0] = 0;
    snprintf(g_other.path, sizeof g_other.path, "%s", p->rel[0] ? p->rel : "/");
    g_other.disk = d; g_other.part = part;
    return 2;
}
/* the last place where_is told as «on a volume Windows cannot use» (2), in parts — the wizard words it in its own language */
int osi_win_there_other(char *os, size_t ocap, char *path, size_t pcap, int *disk, int *part)
{
    snprintf(os, ocap, "%s", g_other.os);
    snprintf(path, pcap, "%s", g_other.path);
    *disk = g_other.disk; *part = g_other.part;
    return g_other.disk >= 0 ? 0 : -1;
}

/* is this place `dest`'s? */
static int place_mine(const place_t *p, const char *dest)
{
    char id[64], path[OSI_PATH_CAP * 2], a[OSI_PATH_CAP], b[OSI_PATH_CAP];
    if (osi_marker_read(dest, id, sizeof id, NULL, 0) != 0) return 0;
    if (p->id[0]) return !strcmp(p->id, id);
    if (where_is(p, path, sizeof path) != 1) return 0;          /* (an older one names no install: its folder) */
    wchar_t *w = W8(path), *x = W8(dest), fw[MAX_PATH], fx[MAX_PATH];
    a[0] = 0; b[0] = 1; b[1] = 0;
    if (GetFullPathNameW(w, MAX_PATH, fw, NULL) && GetFullPathNameW(x, MAX_PATH, fx, NULL)) { U8(fw, a, sizeof a); U8(fx, b, sizeof b); }
    free(w); free(x);
    for (size_t l = strlen(a); l > 3 && a[l - 1] == '\\'; ) a[--l] = 0;
    for (size_t l = strlen(b); l > 3 && b[l - 1] == '\\'; ) b[--l] = 0;
    return !_stricmp(a, b);
}

/* §ins-change: the OS Adapter of this computer.  0 = none · 1 = in its boot menu: `path` · 2 = the same, on a volume Windows
 * cannot use (`path` says which) · 3 = a folder that is in no boot menu (uninstalled before), the only one there is */
int osi_win_there(char *path, size_t cap)
{
    place_t p[16];
    const int n = places(p, 16);
    path[0] = 0;
    for (int want = 1; want <= 2; want++)
        for (int i = 0; i < n; i++) if (p[i].form && where_is(&p[i], path, cap) == want) return want;
    static char f[32][OSI_PATH_CAP];
    static osi_volume_t v; char rel[OSI_PATH_CAP];
    const int nf = osi_find_installs(f, 32);
    int at = -1, k = 0;
    for (int i = 0; i < nf; i++)
        if (osi_volume_of(f[i], &v, rel, sizeof rel) == 0 && (v.state == OSI_VOL_OK || v.state == OSI_VOL_FAT32)) { at = i; k++; }
    path[0] = 0;
    if (k != 1) return 0;
    snprintf(path, cap, "%s", f[at]);
    return 3;
}

/* that install starts by our shim: Secure Boot was on when it was put there, its certificate was asked for then */
int osi_win_there_shim(void)
{
    place_t p[16];
    char at[OSI_PATH_CAP * 2], f[MAX_PATH + 64];
    const int n = places(p, 16);
    for (int i = 0; i < n; i++) {
        snprintf(f, sizeof f, "%s\\shimx64.efi", p[i].dir);
        if (p[i].form && where_is(&p[i], at, sizeof at) == 1) return osi_plat_exists(f);
    }
    return 0;
}

/* before anything is copied.  One install per computer (2026-12-18 user): -1 + msg = refused */
int osi_place_check(const char *install, char *msg, size_t mcap)
{
    place_t p[16];
    char at[OSI_PATH_CAP * 2];
    int own = 0;
    const int n = places(p, 16);
    msg[0] = 0;
    for (int i = 0; i < n; i++) own |= p[i].own;
    if (!own) { snprintf(msg, mcap, "this Windows was started without UEFI (or not by an administrator): OS Adapter can only be installed on a removable drive here"); return -1; }
    for (int i = 0; i < n; i++)
        if (p[i].form && !place_mine(&p[i], install) && where_is(&p[i], at, sizeof at)) {
            snprintf(msg, mcap, "OS Adapter is installed on this computer already, on %s - use that one, or remove it first", at);
            return -1;
        }
    return 0;
}

/* ---- the firmware's entries (bcdedit) ---- */

/* the ids of the firmware entries that start \EFI\OSAdapter\… (bcdedit's words are in Windows' language: only the braces and the
 * path are looked at) */
static int fw_ids(char (*id)[48], int cap)
{
    static char o[1 << 17];
    int n = 0;
    if (place_test() || run_cmd("bcdedit /enum firmware", o, sizeof o) != 0) return 0;
    for (char *b = o; *b && n < cap; ) {                /* blocks, an empty line between them */
        char *e = strstr(b, "\r\n\r\n"), *q, *z;
        if (e) *e = 0;
        for (char *c = b; *c; c++) if (!_strnicmp(c, OSI_WIN_EFI_DIR "\\", sizeof OSI_WIN_EFI_DIR)) {
            if ((q = strchr(b, '{')) && (z = strchr(q, '}')) && z - q == 37) snprintf(id[n++], 48, "%.*s", 38, q);
            break;
        }
        if (!e) break;
        b = e + 4;
    }
    return n;
}

/* «OS Adapter» in the firmware's boot menu: the entry that is there, else a copy of Windows' — last in the order */
static int fw_entry(const char *file, char *guid, size_t gcap, char *err, size_t errcap)
{
    char id[16][48], cmd[256], o[1024];
    if (place_test()) { snprintf(guid, gcap, "test"); return 0; }
    const int n = fw_ids(id, 16);
    for (int i = 1; i < n; i++) { snprintf(cmd, sizeof cmd, "bcdedit /delete %s", id[i]); run_cmd(cmd, NULL, 0); }       /* doubles */
    if (n) snprintf(guid, gcap, "%s", id[0]);
    else {
        if (run_cmd("bcdedit /copy {bootmgr} /d \"OS Adapter\"", o, sizeof o) != 0) { snprintf(err, errcap, "bcdedit /copy failed: %.200s", o); return -1; }
        char *b = strchr(o, '{'), *e = b ? strchr(b, '}') : NULL;
        if (!b || !e) { snprintf(err, errcap, "bcdedit gave no entry id: %.200s", o); return -1; }
        snprintf(guid, gcap, "%.*s", (int)(e - b + 1), b);
    }
    snprintf(cmd, sizeof cmd, "bcdedit /set %s path " OSI_WIN_EFI_DIR "\\%s", guid, file);
    if (run_cmd(cmd, o, sizeof o) != 0) { snprintf(err, errcap, "bcdedit /set path failed: %.200s", o); goto undo; }
    snprintf(cmd, sizeof cmd, "bcdedit /set {fwbootmgr} displayorder %s /addlast", guid);
    if (run_cmd(cmd, o, sizeof o) != 0) { snprintf(err, errcap, "bcdedit displayorder failed: %.200s", o); goto undo; }
    return 0;
undo:
    if (!n) { snprintf(cmd, sizeof cmd, "bcdedit /delete %s", guid); run_cmd(cmd, NULL, 0); }
    return -1;
}

/* ---- the files ---- */

static int same_file(const char *a, const char *b)
{
    wchar_t *wa = W8(a), *wb = W8(b);
    FILE *x = _wfopen(wa, L"rb"), *y = _wfopen(wb, L"rb");
    static char p[65536], q[65536];
    int same = x && y;
    free(wa); free(wb);
    while (same) {
        size_t n = fread(p, 1, sizeof p, x), m = fread(q, 1, sizeof q, y);
        if (n != m || memcmp(p, q, n)) same = 0;
        if (n < sizeof p) break;
    }
    if (x) fclose(x);
    if (y) fclose(y);
    return same;
}
/* `from` as <dir>\name, whole or not at all */
static int esp_file(const place_t *p, const char *from, const char *name, char *err, size_t errcap)
{
    char d[MAX_PATH + 64], t[MAX_PATH + 64];
    snprintf(d, sizeof d, "%s\\%s", p->dir, name);
    snprintf(t, sizeof t, "%s\\pair.tmp", p->dir);
    if (!osi_plat_exists(from)) { snprintf(err, errcap, "%s is not there", from); return -1; }
    if (same_file(from, d)) return 0;
    if (osi_plat_copy_tree(from, t, err, errcap) != 0 || !same_file(from, t) || osi_plat_rename(t, d) != 0) {
        osi_plat_rm_tree(t);
        snprintf(err, errcap, "cannot write %s (no room on the EFI system partition?)", d);
        return -1;
    }
    return 0;
}
static int esp_text(const place_t *p, const char *name, const char *txt, size_t n, char *err, size_t errcap)
{
    static char have[81000];
    char d[MAX_PATH + 64]; size_t hn = 0;
    snprintf(d, sizeof d, "%s\\%s", p->dir, name);
    if (osi_plat_read(d, have, sizeof have, &hn) == 0 && hn == n && !memcmp(have, txt, n)) return 0;
    if (osi_plat_write_atomic(d, txt, n) == 0) return 0;
    snprintf(err, errcap, "cannot write %s", d);
    return -1;
}

static void place_clear(const place_t *p)
{
    osi_plat_rm_tree(p->dir);
}

static int old_first(const place_t *p);

/* Everything on the ESP as `dest` wants it, and the firmware's entry → guid.  sb: with the shim.  `note` = what the user should
 * know (BitLocker suspended for one start).  -1 + err */
int osi_win_boot_install(const char *payload, const char *dest, int sb, char *guid, size_t gcap, char *note, size_t ncap, char *err, size_t errcap)
{
    static char cfg[8192], in[65536], menu[80000];
    static const char *const shim[][2] = { { "SHIMX64.EFI", "shimx64.efi" }, { "MMX64.EFI", "mmx64.efi" } };
    place_t p[16], *at = NULL;
    char id[64] = "", rel[OSI_PATH_CAP], s[OSI_PATH_CAP + 64], ids[16][48], env[1025];
    osi_volume_t v;
    size_t k = 0;
    note[0] = 0;
    if (osi_place_check(dest, err, errcap) != 0) return -1;
    if (osi_marker_read(dest, id, sizeof id, NULL, 0) != 0 || osi_volume_of(dest, &v, rel, sizeof rel) != 0) { snprintf(err, errcap, "%s is not an install folder on a local volume", dest); return -1; }
    const int n = places(p, 16), had = fw_ids(ids, 16);
    /* Windows' own ESP (the entry is a copy of Windows') — but a place another installer made for this folder stays where its
     * entry points */
    for (int i = 0; i < n; i++) if (p[i].form == 1 && place_mine(&p[i], dest) && (p[i].own || had || place_test())) { at = &p[i]; break; }
    for (int i = 0; i < n && !at; i++) if (p[i].own) at = &p[i];
    if (!at) { snprintf(err, errcap, "this computer has no EFI system partition Windows started from"); return -1; }

    /* «GRUB first» of before 2026-12-18 becomes the kept order: Windows starts on its own again (§bl-guard) */
    const int first = old_first(at);
    if (first && osi_win_bitlocker_guard(1, note, ncap, err, errcap) < 0) return -1;
    if (osi_plat_mkdirs(at->dir) != 0) { snprintf(err, errcap, "cannot create %s", at->dir); return -1; }
    for (int i = 0; i < 2 && sb; i++) {
        snprintf(s, sizeof s, "%s\\EFI\\%s", payload, shim[i][0]);
        if (esp_file(at, s, shim[i][1], err, errcap) != 0) return -1;
    }
    snprintf(s, sizeof s, "%s\\boot\\GRUBX64.EFI", dest);         /* the folder's own: it updates itself, it may be the newer one */
    if (!osi_plat_exists(s)) snprintf(s, sizeof s, "%s\\GRUBX64.EFI", payload);
    if (esp_file(at, s, "grubx64.efi", err, errcap) != 0) return -1;
    if (osi_own_grub_cfg(at->uuid, v.uuid, rel, id, cfg, sizeof cfg) != 0) { snprintf(err, errcap, "the folder's path is too long"); return -1; }
    memset(env, '#', 1024); env[1024] = 0;                        /* a GRUB environment block: GRUB writes it in place */
    memcpy(env, "# GRUB Environment Block\n", 25);
    if (esp_text(at, "next.env", env, 1024, err, errcap) != 0) return -1;
    snprintf(s, sizeof s, "%s\\boot\\grub\\machines.cfg", dest);
    if (osi_plat_read(s, in, sizeof in, &k) == 0) {                /* (for a Linux's GRUB, should one get the menu later) */
        char b[OSI_PATH_CAP + 64];
        snprintf(b, sizeof b, "%s\\boot.old\\bzImage", dest);
        if (osi_host_menu_text(in, osi_plat_exists(b), id, menu, sizeof menu) == 0 &&
            esp_text(at, "menu.cfg", menu, strlen(menu), err, errcap) != 0) return -1;
    }
    if (esp_text(at, "grub.cfg", cfg, strlen(cfg), err, errcap) != 0) return -1;
    if (!sb) for (int i = 0; i < 2; i++) { snprintf(s, sizeof s, "%s\\%s", at->dir, shim[i][1]); osi_plat_rm_tree(s); }        /* no stale shim left to start */
    char t[512];
    osi_bootesp_text(at->uuid, t, sizeof t);
    snprintf(s, sizeof s, "%s\\manager", dest);
    osi_plat_mkdirs(s);
    snprintf(s, sizeof s, "%s\\manager\\BOOTESP.INI", dest);
    if (osi_plat_write_atomic(s, t, strlen(t)) != 0) { snprintf(err, errcap, "cannot write %s", s); return -1; }
    if (fw_entry(sb ? "shimx64.efi" : "grubx64.efi", guid, gcap, err, errcap) != 0) {
        if (!at->form) { place_clear(at); osi_plat_rm_tree(s); }         /* a first install: nothing half made is left */
        return -1;
    }
    for (int i = 0; i < n; i++) if (&p[i] != at && p[i].form) place_clear(&p[i]);      /* this folder's earlier place · one whose install is gone */
    return 0;
}

/* §bl-guard — before Windows' boot path changes under a sealed BitLocker key.  Only a «GRUB first» install of before 2026-12-18
 * starts Windows THROUGH our files (its grub.cfg has the Windows entry); the key is then sealed to shim + our GRUB (PCR 0·2·4·11 —
 * measured 2026-11-25), so Windows starting on its own again would want the recovery key.  BitLocker is suspended for ONE restart:
 * the next Windows start seals to the new path and resumes by itself (manage-bde -RebootCount 1 — what Windows does for its own
 * boot manager updates).  1 = suspended (msg says so) · 0 = nothing to do · -1 = it could not (err). */
static int old_first(const place_t *p)
{
    static char t[65536];
    char f[MAX_PATH + 64];
    size_t n = 0;
    snprintf(f, sizeof f, "%s\\grub.cfg", p->dir);
    return p->form == 2 && osi_plat_read(f, t, sizeof t, &n) == 0 && strstr(t, "menuentry \"Windows\"") != NULL;
}
int osi_win_bitlocker_guard(int first, char *msg, size_t mcap, char *err, size_t errcap)
{
    if (msg && mcap) msg[0] = 0;
    if (!first || !osi_win_system_bitlocker()) return 0;
    char sd[3] = "C:", cmd[128], o[1024];
    const char *e = getenv("SystemDrive");
    if (e && e[0] && e[1] == ':') sd[0] = e[0];
    snprintf(cmd, sizeof cmd, "manage-bde -protectors -disable %s -RebootCount 1", sd);
    if (run_cmd(cmd, o, sizeof o) != 0) { snprintf(err, errcap, "cannot suspend BitLocker on %s: %.200s", sd, o); return -1; }
    if (msg) snprintf(msg, mcap, "BitLocker on %s suspended until the next Windows start (it resumes by itself, sealed to "
                                 "the new boot path)", sd);
    return 1;
}

/* uninstall: this Windows' OS Adapter out of the computer's boot menu; `dest` (its folder) stays.  `note` as above */
static int remove_places(const char *dest, int other, char *note, size_t ncap)
{
    place_t p[16];
    char ids[16][48], cmd[128], s[OSI_PATH_CAP + 64], at[OSI_PATH_CAP * 2], err[300] = "";
    int others = 0, rc = 0;
    const int n = places(p, 16);
    note[0] = 0;
    for (int i = 0; i < n; i++) {
        if (!p[i].form) continue;
        const int w = dest && place_mine(&p[i], dest) ? 0 : where_is(&p[i], at, sizeof at);
        if (w && !(other && w == 2)) { others = 1; p[i].form = -1; continue; }      /* another install's */
        if (old_first(&p[i]) && osi_win_bitlocker_guard(1, note, ncap, err, sizeof err) < 0) { snprintf(note, ncap, "%s", err); return -1; }
    }
    if (!others) {
        const int k = fw_ids(ids, 16);
        for (int i = 0; i < k; i++) { snprintf(cmd, sizeof cmd, "bcdedit /delete %s", ids[i]); if (run_cmd(cmd, NULL, 0) != 0) rc = -1; }
    }
    for (int i = 0; i < n; i++) if (p[i].form > 0) place_clear(&p[i]);
    if (dest && !others) { snprintf(s, sizeof s, "%s\\manager\\BOOTESP.INI", dest); osi_plat_rm_tree(s); }
    if (rc) snprintf(note, ncap, "OS Adapter could not be taken out of the firmware's boot menu");
    return rc;
}
int osi_place_remove(const char *dest, char *note, size_t ncap) { return remove_places(dest, 0, note, ncap); }
/* §rm-any: the one osi_win_there calls 2 — its folder is where Windows cannot write; everything it needs is still in there */
int osi_win_other_remove(char *note, size_t ncap) { return remove_places(NULL, 1, note, ncap); }

/* ---- §mok on Windows — Secure Boot: the project certificate as a MOK, without mokutil ---------------- */

#include <bcrypt.h>
#include "install/project_sb_cert.h"

int osi_secure_boot_on(void)
{
    fw_priv();
    unsigned char b = 0;
    return GetFirmwareEnvironmentVariableW(L"SecureBoot", EFI_GLOBAL_W, &b, 1) == 1 && b == 1;
}
static int sb_force(void) { return getenv("OSA_MOK_FORCE") != NULL; }      /* tests: act as if Secure Boot were on */

/* the certificate's bytes anywhere in MokListRT (a list of EFI signature lists — the DER is in one of them) */
static int mok_enrolled(void)
{
    fw_priv();
    static unsigned char v[65536];
    DWORD n = GetFirmwareEnvironmentVariableW(L"MokListRT", SHIM_LOCK_W, v, sizeof v);
    for (DWORD i = 0; n >= sizeof osi_sb_cert_der && i <= n - sizeof osi_sb_cert_der; i++)
        if (v[i] == osi_sb_cert_der[0] && !memcmp(v + i, osi_sb_cert_der, sizeof osi_sb_cert_der)) return 1;
    return 0;
}

int osi_win_sb_state(void)
{
    if (!osi_secure_boot_on() && !sb_force()) return OSI_SB_OFF;
    return mok_enrolled() ? OSI_SB_ENROLLED : OSI_SB_ENROLL;
}

/* Does the firmware trust our shim at all?  It is signed by the CA(s) named in `cafile` (EFI\SHIMX64.CA — make-payload
 * reads them off the shim): one of them must be in db.  A Secured-core PC (the Microsoft «third-party» UEFI CA off by
 * default) or one with only the 2023 CAs would refuse the shim at the next start — silently, into Windows.  The CA's
 * certificate carries its name as its subject, so the name in db's bytes = the certificate is there.
 * 1 = trusted (or Secure Boot off) · 0 = not — `ca` names what it wants · -1 = cannot tell (db unreadable: go on). */
int osi_win_shim_trusted(const char *cafile, char *ca, size_t cap)
{
    if (ca && cap) ca[0] = 0;
    if (!osi_secure_boot_on() && !sb_force()) return 1;
    char names[1024];
    size_t n = 0;
    if (osi_plat_read(cafile, names, sizeof names, &n) != 0 || !n) return -1;
    names[n] = 0;
    fw_priv();
    static unsigned char db[256 * 1024];
    DWORD dn = GetFirmwareEnvironmentVariableW(L"db", L"{D719B2CB-3D3A-4596-A3BC-DAD00E67656F}", db, sizeof db);
    if (!dn) return -1;
    for (char *l = names; l && *l; ) {
        char *e = strpbrk(l, "\r\n");
        size_t ll = e ? (size_t)(e - l) : strlen(l);
        if (ll) {
            if (ca && cap && !ca[0]) snprintf(ca, cap, "%.*s", (int)ll, l);
            for (DWORD i = 0; i + ll <= dn; i++) if (!memcmp(db + i, l, ll)) return 1;
        }
        l = e ? e + strspn(e, "\r\n") : NULL;
    }
    return 0;
}

/* a PE file with an Authenticode signature (its security directory is not empty) — the kernel make-release.sh
 * signs.  Which key signed it is not checked here (the firmware does, through shim). */
static int pe_signed(const char *path)
{
    unsigned char h[1024];
    wchar_t *w = W8(path);                         /* the head only (osi_plat_read refuses a file bigger than its buffer) */
    FILE *f = _wfopen(w, L"rb");
    free(w);
    if (!f) return 0;
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n < 0x40) return 0;
    uint32_t pe = h[0x3c] | h[0x3d] << 8 | h[0x3e] << 16 | (uint32_t)h[0x3f] << 24;
    if (pe + 24 + 2 > n || memcmp(h + pe, "PE\0\0", 4)) return 0;
    unsigned magic = h[pe + 24] | h[pe + 25] << 8;
    size_t dd = pe + 24 + (magic == 0x20b ? 112 : 96) + 4 * 8;             /* data directory 4 = security */
    if (dd + 8 > n) return 0;
    uint32_t sz = h[dd + 4] | h[dd + 5] << 8 | h[dd + 6] << 16 | (uint32_t)h[dd + 7] << 24;
    return sz > 0;
}

static int sha256(const void *a, size_t an, const void *b, size_t bn, unsigned char out[32])
{
    BCRYPT_ALG_HANDLE alg; BCRYPT_HASH_HANDLE hh;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) return -1;
    int ok = BCryptCreateHash(alg, &hh, NULL, 0, NULL, 0, 0) == 0;
    if (ok) {
        ok = BCryptHashData(hh, (PUCHAR)a, (ULONG)an, 0) == 0 && BCryptHashData(hh, (PUCHAR)b, (ULONG)bn, 0) == 0 &&
             BCryptFinishHash(hh, out, 32, 0) == 0;
        BCryptDestroyHash(hh);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok ? 0 : -1;
}

#define MOK_ATTR (0x1 | 0x2 | 0x4)       /* NON_VOLATILE · BOOTSERVICE_ACCESS · RUNTIME_ACCESS — as mokutil writes them */
#define MOK_NOTE "manager\\MOKTIMEOUT.TXT"

/* «osa-moktimeout 1» · «prev absent» | «prev N» — the same note the Linux installer leaves (the appliance reads
 * it); kept from the FIRST time, so a second install does not note our own -1 */
static void mok_timeout_note(const char *dest)
{
    char p[OSI_PATH_CAP + 32], t[96];
    if (!dest || !*dest) return;
    snprintf(p, sizeof p, "%s\\" MOK_NOTE, dest);
    if (osi_plat_exists(p)) return;
    unsigned char b[4];
    if (GetFirmwareEnvironmentVariableW(L"MokTimeout", SHIM_LOCK_W, b, sizeof b) == 4)
        snprintf(t, sizeof t, "osa-moktimeout 1\nprev %d\n", (int)(int32_t)(b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24));
    else snprintf(t, sizeof t, "osa-moktimeout 1\nprev absent\n");
    snprintf(p, sizeof p, "%s\\manager", dest);
    osi_plat_mkdirs(p);
    snprintf(p, sizeof p, "%s\\" MOK_NOTE, dest);
    osi_plat_write_atomic(p, t, strlen(t));
}

int osi_win_sb_enroll(const char *kernel, const char *dest, const char *pw, char *msg, size_t msgcap, char *err, size_t errcap)
{
    if (msg && msgcap) msg[0] = 0;
    if (!osi_secure_boot_on() && !sb_force()) return 0;
    if (!pe_signed(kernel)) {
        snprintf(err, errcap, "Secure Boot is on, but this build's kernel is not signed with the OS Adapter project key "
                              "(a development build) — the firmware would refuse it");
        return -1;
    }
    if (mok_enrolled()) {
        if (msg) snprintf(msg, msgcap, "the OS Adapter project certificate is enrolled already");
        return 0;
    }
    if (!pw || !*pw) {
        snprintf(err, errcap, "Secure Boot is on: a one-time password for enrolling the OS Adapter certificate is needed "
                              "(--mok-password-file)");
        return -1;
    }
    /* MokNew = one EFI_SIGNATURE_LIST: EFI_CERT_X509_GUID · list size · header size 0 · signature size ·
     * then one EFI_SIGNATURE_DATA = owner (shim's GUID, as mokutil) + the DER */
    static const unsigned char x509[16] = { 0xa1,0x59,0xc0,0xa5, 0xe4,0x94, 0xa7,0x4a, 0x87,0xb5,0xab,0x15,0x5c,0x2b,0xf0,0x72 };
    static const unsigned char owner[16] = { 0x50,0xab,0x5d,0x60, 0x46,0xe0, 0x00,0x43, 0xab,0xb6,0x3d,0xd8,0x10,0xdd,0x8b,0x23 };
    uint32_t ssz = 16 + (uint32_t)sizeof osi_sb_cert_der, lsz = 28 + ssz;
    unsigned char *nw = malloc(lsz);
    if (!nw) { snprintf(err, errcap, "out of memory"); return -1; }
    memcpy(nw, x509, 16);
    memcpy(nw + 16, &lsz, 4);
    memset(nw + 20, 0, 4);
    memcpy(nw + 24, &ssz, 4);
    memcpy(nw + 28, owner, 16);
    memcpy(nw + 44, osi_sb_cert_der, sizeof osi_sb_cert_der);
    /* MokAuth = SHA-256(MokNew ‖ password as UCS-2, no NUL) — MokManager's compute_pw_hash when MokAuth is 32 bytes */
    wchar_t wpw[128];
    int wl = MultiByteToWideChar(CP_UTF8, 0, pw, -1, wpw, 128);
    unsigned char auth[32];
    int rc = -1;
    if (wl <= 1) { snprintf(err, errcap, "the password is too long"); goto out; }
    if (sha256(nw, lsz, wpw, (size_t)(wl - 1) * sizeof(wchar_t), auth) != 0) { snprintf(err, errcap, "SHA-256 failed (bcrypt)"); goto out; }
    fw_priv();
    if (!SetFirmwareEnvironmentVariableExW(L"MokNew", SHIM_LOCK_W, nw, lsz, MOK_ATTR) ||
        !SetFirmwareEnvironmentVariableExW(L"MokAuth", SHIM_LOCK_W, auth, sizeof auth, MOK_ATTR)) {
        snprintf(err, errcap, "cannot stage the certificate for enrolment (MokNew · MokAuth: error %lu)", GetLastError());
        SetFirmwareEnvironmentVariableExW(L"MokNew", SHIM_LOCK_W, NULL, 0, MOK_ATTR);
        goto out;
    }
    /* MokManager waits 10 s, then boots on and the request is gone — -1 = it waits for the user (as on Linux);
     * the old value goes back once enrolled (the appliance · manager/MOKTIMEOUT.TXT) */
    mok_timeout_note(dest);
    int32_t m1 = -1;
    int to = SetFirmwareEnvironmentVariableExW(L"MokTimeout", SHIM_LOCK_W, &m1, sizeof m1, MOK_ATTR) != 0;
    if (msg) snprintf(msg, msgcap, "at the next start a blue «MOK management» screen appears (it waits for a key): choose "
                                   "Enroll MOK, Continue, Yes, type the password chosen here, then Reboot — once%s",
                      to ? "" : " (MokTimeout not set: press a key within 10 s)");
    rc = 0;
out:
    SecureZeroMemory(wpw, sizeof wpw);
    free(nw);
    return rc;
}

void osi_win_mok_cancel(void)
{
    if (place_test()) return;
    fw_priv();
    SetFirmwareEnvironmentVariableExW(L"MokNew", SHIM_LOCK_W, NULL, 0, MOK_ATTR);
    SetFirmwareEnvironmentVariableExW(L"MokAuth", SHIM_LOCK_W, NULL, 0, MOK_ATTR);
}

/* ---- ② the boot USB on Windows ---------------------------------------------------- */

/* diskpart's last words, in the console's code page → UTF-8 */
static void diskpart_err(int rc, const char *o, char *err, size_t errcap)
{
    static wchar_t w[4096];
    static char u[4096 * 3];
    if (!MultiByteToWideChar(CP_OEMCP, 0, o, -1, w, 4096)) w[0] = 0;
    const size_t n = wcslen(w);
    U8(n > 200 ? w + n - 200 : w, u, sizeof u);
    snprintf(err, errcap, "diskpart failed (%d): %s", rc, u);
}

/* one diskpart script — 0, or -1 with diskpart's own words in err */
static int diskpart_run(const char *text, char *err, size_t errcap)
{
    static char o[16384];
    char dir[MAX_PATH], script[MAX_PATH + 32], cmd[MAX_PATH + 64];
    GetTempPathA(sizeof dir, dir);
    snprintf(script, sizeof script, "%sosa-usb.diskpart", dir);
    FILE *f = fopen(script, "w");
    if (!f) { snprintf(err, errcap, "cannot write %s", script); return -1; }
    fputs(text, f);
    fclose(f);
    snprintf(cmd, sizeof cmd, "diskpart /s \"%s\"", script);
    o[0] = 0;
    int rc = run_cmd(cmd, o, sizeof o);
    DeleteFileA(script);
    if (rc != 0) { diskpart_err(rc, o, err, errcap); return -1; }
    return 0;
}

#define GUID_ESP_S "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"

static int put_at(HANDLE h, uint64_t off, const void *b, DWORD n)
{
    LARGE_INTEGER li; DWORD got = 0;
    li.QuadPart = (LONGLONG)off;
    return SetFilePointerEx(h, li, NULL, FILE_BEGIN) && WriteFile(h, b, n, &got, NULL) && got == n ? 0 : -1;
}

/* §usb-noprompt: an empty FAT32 where a partition is about to be.  A partition that gets its letter while still
 * unformatted makes Explorer ask «You need to format the disk in drive F:» in the middle of the installation, and
 * the box stays after it (2026-12-27, Windows 10) — so there is a file system before there is a letter; the real format
 * comes right after.  32 GB at most, whatever the partition is: it only has to mount.  512-byte sectors only. */
static int blank_fat32(HANDLE h, uint64_t off, uint64_t bytes)
{
    static uint8_t b[65536];
    uint32_t tot = (uint32_t)((bytes < (32ull << 30) ? bytes : (32ull << 30)) / 512);
    uint32_t spc = tot < (1u << 20) ? 1 : 64, rsv = 32;
    uint32_t fat = ((tot - rsv) / spc + 2 + 127) / 128;                     /* sectors in one FAT, a little generous */
    memset(b, 0, sizeof b);
    if (put_at(h, off + (uint64_t)(rsv + 2 * fat) * 512, b, spc * 512) != 0) return -1;      /* the root directory */
    uint32_t *e = (uint32_t *)b;
    e[0] = 0x0FFFFFF8; e[1] = 0x0FFFFFFF; e[2] = 0x0FFFFFFF;
    for (int i = 0; i < 2; i++) if (put_at(h, off + (uint64_t)(rsv + (uint32_t)i * fat) * 512, b, 512) != 0) return -1;
    memset(b, 0, 16384);
    memcpy(b, "\xEB\x58\x90MSDOS5.0", 11);
    b[12] = 2; b[13] = (uint8_t)spc; b[14] = (uint8_t)rsv; b[16] = 2; b[21] = 0xF8; b[24] = 63; b[26] = 255;
    memcpy(b + 32, &tot, 4); memcpy(b + 36, &fat, 4);
    b[44] = 2; b[48] = 1; b[50] = 6; b[64] = 0x80; b[66] = 0x29;
    memcpy(b + 71, "NO NAME    FAT32   ", 19);
    b[510] = 0x55; b[511] = 0xAA;
    memcpy(b + 512, "RRaA", 4); memcpy(b + 512 + 484, "rrAa", 4); memset(b + 512 + 488, 0xFF, 8); b[1022] = 0x55; b[1023] = 0xAA;
    memcpy(b + 6 * 512, b, 1024);
    return put_at(h, off, b, 16384);
}

/* Our two partitions on a disk diskpart has just emptied, in one write of the table, each with a blank file system already
 * there.  Not diskpart's «create partition»: it shows Windows the partition unformatted, with a letter, even when asked
 * for a type that gets none (2026-12-27, Windows 10). */
static int usb_partitions(int disk, char *err, size_t errcap)
{
    static const GUID basic = { 0xebd0a0a2, 0xb9e5, 0x4433, { 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 } };
    static union { DRIVE_LAYOUT_INFORMATION_EX l; char room[24576]; } u;     /* the 128 entries a disk may hold */
    const uint64_t mb = 1ull << 20;
    char dev[40];
    snprintf(dev, sizeof dev, "\\\\.\\PhysicalDrive%d", disk);
    HANDLE h = CreateFileA(dev, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    DWORD got;
    if (h == INVALID_HANDLE_VALUE) { snprintf(err, errcap, "cannot open %s (%lu)", dev, GetLastError()); return -1; }
    DISK_GEOMETRY_EX g;
    if (!DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &g, sizeof g, &got, NULL) ||
        !DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, &u, sizeof u, &got, NULL) || u.l.PartitionStyle != PARTITION_STYLE_GPT) {
        snprintf(err, errcap, "%s: no empty GPT after diskpart (%lu)", dev, GetLastError()); CloseHandle(h); return -1;
    }
    const uint64_t off[2] = { mb, mb + OSI_USB_ESP_MB * mb };
    const uint64_t len[2] = { OSI_USB_ESP_MB * mb, ((uint64_t)g.DiskSize.QuadPart / mb - 1) * mb - off[1] };
    u.l.PartitionCount = 2;
    memset(u.l.PartitionEntry, 0, 2 * sizeof u.l.PartitionEntry[0]);
    for (int k = 0; k < 2; k++) {
        /* a failed blank = Windows may ask, nothing worse */
        if (g.Geometry.BytesPerSector == 512) blank_fat32(h, off[k], len[k]);
        PARTITION_INFORMATION_EX *q = &u.l.PartitionEntry[k];
        q->PartitionStyle = PARTITION_STYLE_GPT;
        q->StartingOffset.QuadPart = (LONGLONG)off[k];
        q->PartitionLength.QuadPart = (LONGLONG)len[k];
        q->PartitionNumber = (DWORD)k + 1;
        q->RewritePartition = TRUE;
        q->Gpt.PartitionType = basic;
        CoCreateGuid(&q->Gpt.PartitionId);
        wcscpy(q->Gpt.Name, L"Basic data partition");
    }
    FlushFileBuffers(h);
    const DWORD n = (DWORD)(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) + 2 * sizeof u.l.PartitionEntry[0]);
    if (!DeviceIoControl(h, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, &u, n, NULL, 0, &got, NULL)) {
        snprintf(err, errcap, "%s: cannot write the partition table (%lu)", dev, GetLastError()); CloseHandle(h); return -1;
    }
    DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &got, NULL);
    CloseHandle(h);
    return 0;
}

/* what was written to the volume is on the medium (an external disk may be cached) */
static void flush_volume(char letter)
{
    wchar_t p[8] = L"\\\\.\\X:";
    p[4] = (wchar_t)letter;
    HANDLE h = CreateFileW(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    FlushFileBuffers(h);
    CloseHandle(h);
}

int osi_usb_write(const osi_usb_req_t *r, char *err, size_t errcap)
{
    int disk = -1;
    if (!r || !r->dev || sscanf(r->dev, "\\\\.\\PhysicalDrive%d", &disk) != 1) {
        snprintf(err, errcap, "not a disk: %s", r && r->dev ? r->dev : "?"); return -1;
    }
    static osi_disk_t d[32];
    int nd = osi_disks(d, 32, err, errcap), found = -1;
    for (int i = 0; i < nd; i++) if (!_stricmp(d[i].dev, r->dev)) found = i;
    if (found < 0) { snprintf(err, errcap, "%s is not a disk here", r->dev); return -1; }
    if (d[found].system) { snprintf(err, errcap, "%s holds this computer's system — refused", r->dev); return -1; }
    if (!d[found].removable && !(r->allow_fixed && !_stricmp(r->allow_fixed, r->dev))) {
        snprintf(err, errcap, "%s is not a removable drive — refused", r->dev); return -1;
    }
    uint64_t need = osi_plat_tree_bytes(r->payload) + ((uint64_t)OSI_USB_ESP_MB << 20) + (64ull << 20);
    if (d[found].size < need) { snprintf(err, errcap, "%s is too small: OS Adapter needs %llu MB", r->dev, (unsigned long long)(need >> 20)); return -1; }

    char esp = free_letter('M'), vol = esp ? free_letter((char)(esp + 1)) : 0;
    if (!esp || !vol) { snprintf(err, errcap, "no free drive letters"); return -1; }
    if (r->progress) r->progress("Partitioning and formatting", r->ctx);
    char t[1024];
    /* noerr: a stick that was GPT (any boot USB of ours) still is after «clean», and «convert gpt» refuses it
     * (2026-12-27, Windows 10).  Not GPT all the same = usb_partitions() says so. */
    snprintf(t, sizeof t, "select disk %d\nclean\nconvert gpt noerr\nexit\n", disk);
    if (diskpart_run(t, err, errcap) != 0 || usb_partitions(disk, err, errcap) != 0) return -1;
    snprintf(t, sizeof t, "rescan\nselect disk %d\n"
             "select partition 1\nformat fs=fat32 quick label=OSA-EFI override\nassign letter=%c\n"
             "select partition 2\nformat fs=exfat quick label=\"OS Adapter\" override\nassign letter=%c\nexit\n",
             disk, esp, vol);
    if (diskpart_run(t, err, errcap) != 0) return -1;
    /* §one-entry (osi_linux.c): the firmware ignores the big partition — one line in its boot menu.  A pass of
     * its own, result ignored: without it the stick still boots, it is only listed twice. */
    char ign[256];
    snprintf(t, sizeof t, "select volume %c\ngpt attributes=0x0000000000000002\nexit\n", vol);
    diskpart_run(t, ign, sizeof ign);

    if (r->progress) r->progress("Copying OS Adapter", r->ctx);
    char dest[8], uuid[16];
    snprintf(dest, sizeof dest, "%c:\\", vol);
    wchar_t root[8] = L"X:\\"; root[0] = (wchar_t)vol;
    DWORD serial = 0;
    GetVolumeInformationW(root, NULL, 0, &serial, NULL, NULL, NULL, 0);
    snprintf(uuid, sizeof uuid, "%04lX-%04lX", (unsigned long)(serial >> 16), (unsigned long)(serial & 0xFFFF));
    osi_folder_req_t fr = { .payload = r->payload, .dest = dest, .bare_metal = !r->test_serial, .vol_uuid = uuid, .vol_rel = "" };
    if (osi_folder_install(&fr, err, errcap) != 0) return -1;

    if (r->progress) r->progress("Installing the boot loader", r->ctx);
    char p[MAX_PATH], src[OSI_PATH_CAP], cfg[4096];
    snprintf(p, sizeof p, "%c:\\EFI\\BOOT", esp);
    if (osi_plat_mkdirs(p) != 0) { snprintf(err, errcap, "cannot create %s", p); return -1; }
    snprintf(src, sizeof src, "%s\\EFI\\BOOTX64.EFI", r->payload);
    snprintf(p, sizeof p, "%c:\\EFI\\BOOT\\BOOTX64.EFI", esp);
    if (osi_plat_copy_tree(src, p, err, errcap) != 0) return -1;
    snprintf(p, sizeof p, "%c:\\EFI\\BOOT\\grub.cfg", esp);
    if (osi_usb_grub_cfg(uuid, r->test_serial, cfg, sizeof cfg) != 0 || osi_plat_write_atomic(p, cfg, strlen(cfg)) != 0) {
        snprintf(err, errcap, "cannot write %s", p); return -1;
    }
    /* Last, the small partition gives its letter back and becomes the EFI system partition.  In this order: once it is
     * one, diskpart does not take the letter away; and right after the format Windows had it open and refused the type
     * («the device is in use» — 2026-12-27, Windows 10), override closes it. */
    flush_volume(esp);
    flush_volume(vol);
    snprintf(p, sizeof p, "%c:\\", esp);
    DeleteVolumeMountPointA(p);
    snprintf(t, sizeof t, "select disk %d\nselect partition 1\nset id=" GUID_ESP_S " override\nexit\n", disk);
    if (diskpart_run(t, err, errcap) != 0) return -1;
    return 0;
}

/* ---- §ins-move: is the folder in use? ------------------------------------------------- */

/* the program that has `w` open */
static void holder(const wchar_t *w, char *who, size_t cap)
{
    DWORD ses, why = 0;
    WCHAR key[CCH_RM_SESSION_KEY + 1] = L"";
    UINT need = 0, n = 1;
    RM_PROCESS_INFO pi[1];
    if (RmStartSession(&ses, 0, key) != ERROR_SUCCESS) return;
    const DWORD r = RmRegisterResources(ses, 1, &w, 0, NULL, 0, NULL) == ERROR_SUCCESS ? RmGetList(ses, &need, &n, pi, &why) : 1;
    if ((r == ERROR_SUCCESS || r == ERROR_MORE_DATA) && n) U8(pi[0].strAppName, who, cap);
    RmEndSession(ses);
}
static int held(const char *dir, char *who, size_t cap)
{
    char pat[OSI_PATH_CAP + 4], nm[MAX_PATH * 3], q[OSI_PATH_CAP + MAX_PATH * 3];
    WIN32_FIND_DATAW fd;
    int hit = 0;
    snprintf(pat, sizeof pat, "%s\\*", dir);
    wchar_t *wp = W8(pat);
    HANDLE h = FindFirstFileW(wp, &fd);
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        U8(fd.cFileName, nm, sizeof nm);
        snprintf(q, sizeof q, "%s\\%s", dir, nm);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { hit = held(q, who, cap); continue; }
        wchar_t *w = W8(q);                                  /* opened by nobody = it can be had alone (nothing is written) */
        HANDLE f = CreateFileW(w, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        else if (GetLastError() == ERROR_SHARING_VIOLATION) { hit = 1; snprintf(who, cap, "%s", nm); holder(w, who, cap); }
        free(w);
    } while (!hit && FindNextFileW(h, &fd));
    FindClose(h);
    return hit;
}
/* the Manager or a machine runs (it may have no file open this moment) · any program, or a mounted image, holds a file of the folder */
int osi_folder_in_use(const char *dir, char *who, size_t cap)
{
    static const char *const subs[] = { "machines", "disks", "manager" };
    char p[OSI_PATH_CAP + 16];
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e = { .dwSize = sizeof e };
    int hit = 0;
    for (BOOL ok = s != INVALID_HANDLE_VALUE && Process32FirstW(s, &e); ok && !hit; ok = Process32NextW(s, &e)) hit = !_wcsicmp(e.szExeFile, L"osa-vmm.exe");
    if (s != INVALID_HANDLE_VALUE) CloseHandle(s);
    if (hit) { snprintf(who, cap, "%s", OSI_NAME_MANAGER); return 1; }
    for (int i = 0; i < 3; i++) { snprintf(p, sizeof p, "%s\\%s", dir, subs[i]); if (held(p, who, cap)) return 1; }
    return 0;
}

int osi_disk_in_use(const char *src, const char *dev, char *who, size_t cap)
{
    static unsigned char b[8192];
    wchar_t p[32];
    DWORD got = 0;
    const int d = vol_extent((wchar_t)dev[0], NULL);
    if (d < 0) return 0;
    swprintf(p, 32, L"\\\\.\\PhysicalDrive%d", d);
    HANDLE h = open_dev(p, GENERIC_READ);
    if (h == INVALID_HANDLE_VALUE) return 0;
    const int ok = ReadFile(h, b, sizeof b, &got, NULL) && got == sizeof b;
    CloseHandle(h);
    return ok && osi_head_in_use(src, b, who, cap);
}

/* ---- this computer's installation (%ProgramData%\OS Adapter\install.ini) ------------- */

static void conf_path(char *out, size_t cap)
{
    wchar_t pd[MAX_PATH] = L"C:\\ProgramData";
    GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    char p8[MAX_PATH * 3];
    U8(pd, p8, sizeof p8);
    snprintf(out, cap, "%s\\OS Adapter\\install.ini", p8);
}

/* §nt-acl (2026-12-26, a real PC): Linux' ntfs3 gives what it makes the security descriptor of the folder above WORD FOR WORD — a folder
 * at the top of C: got C:\\'s own, where a user may make folders and no file, and so did all in it: «Permission denied» in this Windows'
 * Manager.  Such items (their DACL = the volume's top's) get what one made here has: the rights inherited from above. */
static int dacl_of(const wchar_t *p, PACL *acl, PSECURITY_DESCRIPTOR *sd)
{
    *acl = NULL; *sd = NULL;
    return GetNamedSecurityInfoW(p, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, acl, NULL, sd) == ERROR_SUCCESS && *acl ? 0 : -1;
}
static void acl_walk(const wchar_t *p, PACL top, int *n, int *bad)
{
    /* what is inside first: setting a folder's rights rewrites its children's, which would no longer look like the top's */
    const DWORD at = GetFileAttributesW(p);
    const size_t l = wcslen(p);
    wchar_t *q;
    if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY) && !(at & FILE_ATTRIBUTE_REPARSE_POINT) && (q = malloc((l + 262) * sizeof *q))) {
        WIN32_FIND_DATAW f;
        swprintf(q, l + 262, L"%ls\\*", p);
        HANDLE h = FindFirstFileW(q, &f);
        if (h != INVALID_HANDLE_VALUE) {
            do if (wcscmp(f.cFileName, L".") && wcscmp(f.cFileName, L"..")) { swprintf(q, l + 262, L"%ls\\%ls", p, f.cFileName); acl_walk(q, top, n, bad); }
            while (FindNextFileW(h, &f));
            FindClose(h);
        }
        free(q);
    }
    PACL a; PSECURITY_DESCRIPTOR sd;
    if (dacl_of(p, &a, &sd) == 0 && a->AclSize == top->AclSize && !memcmp(a, top, top->AclSize)) {
        ACL none, lab;
        InitializeAcl(&none, sizeof none, ACL_REVISION); InitializeAcl(&lab, sizeof lab, ACL_REVISION);
        if (SetNamedSecurityInfoW((wchar_t *)p, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION |
                                  LABEL_SECURITY_INFORMATION, NULL, NULL, &none, &lab) == ERROR_SUCCESS) (*n)++; else (*bad)++;
    }
    if (sd) LocalFree(sd);
}
int osi_win_open_to_users(const char *dest)
{
    wchar_t *w = W8(dest), root[4] = L"C:\\";
    PACL top; PSECURITY_DESCRIPTOR sd;
    int n = 0, bad = 0;
    for (wchar_t *c = w; *c; c++) if (*c == L'/') *c = L'\\';
    root[0] = w[0];
    if (w[0] && w[1] == L':' && wcslen(w) > 3 && dacl_of(root, &top, &sd) == 0) { acl_walk(w, top, &n, &bad); LocalFree(sd); }
    free(w);
    if (bad) printf("[osa-install] warning: the rights of %d items in %s could not be set\n", bad, dest);
    return n;
}

int osi_win_conf_write(const char *dest, const char *guid)
{
    char p[MAX_PATH * 3 + 32];
    conf_path(p, sizeof p);
    if (!dest) { wchar_t *w = W8(p); DeleteFileW(w); free(w); return 0; }
    char dir[sizeof p];
    snprintf(dir, sizeof dir, "%s", p);
    char *s = strrchr(dir, '\\'); if (s) *s = 0;
    osi_plat_mkdirs(dir);
    char txt[OSI_PATH_CAP + 200];
    int n = snprintf(txt, sizeof txt, "; OS Adapter on this computer (OS Adapter Setup)\r\n[install]\r\ndest = %s\r\nbcd_entry = %s\r\n",
                     dest, guid ? guid : "");
    return osi_plat_write_atomic(p, txt, (size_t)n);
}

int osi_win_conf_read(char *dest, size_t dcap, char *guid, size_t gcap)
{
    char p[MAX_PATH * 3 + 32], buf[4096];
    size_t n;
    conf_path(p, sizeof p);
    if (osi_plat_read(p, buf, sizeof buf, &n) != 0) return -1;
    for (char *l = buf; l && *l; ) {
        char *e = strpbrk(l, "\r\n");
        size_t ll = e ? (size_t)(e - l) : strlen(l);
        if (!strncmp(l, "dest = ", 7))      snprintf(dest, dcap, "%.*s", (int)(ll - 7), l + 7);
        if (!strncmp(l, "bcd_entry = ", 12)) snprintf(guid, gcap, "%.*s", (int)(ll - 12), l + 12);
        l = e ? e + strspn(e, "\r\n") : NULL;
    }
    return 0;
}

#endif /* _WIN32 */
