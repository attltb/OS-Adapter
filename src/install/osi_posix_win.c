/* osi_posix_win.c — see osi_posix_win.h (Windows only). */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <winioctl.h>
#include <stdarg.h>
#include <wchar.h>
#include "install/osi.h"
#include "install/osi_posix_win.h"

#define EPOCH 116444736000000000ll       /* 1601 → 1970, 100 ns */

/* UTF-8 → UTF-16 with backslashes; a path of 248 characters or more gets «\\?\» (no MAX_PATH).  free() it */
static wchar_t *wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = malloc(((size_t)(n > 0 ? n : 1) + 8) * sizeof *w), *p = w;
    if (!w) abort();
    if (n >= 248 && s[0] && s[1] == ':') { wcscpy(w, L"\\\\?\\"); p += 4; }
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, p, n); else p[0] = 0;
    for (wchar_t *c = w; *c; c++) if (*c == L'/') *c = L'\\';
    return w;
}
static int fail(void)
{
    const DWORD e = GetLastError();
    errno = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME ? ENOENT
          : e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS ? EEXIST
          : e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL ? ENOSPC
          : e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ? EACCES
          : e == ERROR_DIR_NOT_EMPTY ? ENOTEMPTY : EIO;
    return -1;
}
static struct timespec when(FILETIME f)
{
    const int64_t t = (int64_t)((uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) - EPOCH;
    struct timespec s = { (time_t)(t / 10000000), (long)(t % 10000000 * 100) };
    return s;
}
static void fill(struct osi_stat *st, DWORD attr, DWORD hi, DWORD lo, FILETIME mt)
{
    memset(st, 0, sizeof *st);
    st->st_size = (uint64_t)hi << 32 | lo;
    st->st_blocks = (st->st_size + 511) / 512;
    st->st_mode = attr & FILE_ATTRIBUTE_REPARSE_POINT ? S_IFLNK : attr & FILE_ATTRIBUTE_DIRECTORY ? S_IFDIR : S_IFREG;
    st->st_mtim = when(mt);
}
int osi_stat(const char *path, struct osi_stat *st)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    wchar_t *w = wide(path);
    const BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &a);
    const int r = ok ? 0 : fail();
    free(w);
    if (ok) fill(st, a.dwFileAttributes, a.nFileSizeHigh, a.nFileSizeLow, a.ftLastWriteTime);
    return r;
}
static HANDLE fh(int fd) { return (HANDLE)_get_osfhandle(fd); }
int osi_fstat(int fd, struct osi_stat *st)
{
    BY_HANDLE_FILE_INFORMATION a;
    if (!GetFileInformationByHandle(fh(fd), &a)) return fail();
    fill(st, a.dwFileAttributes, a.nFileSizeHigh, a.nFileSizeLow, a.ftLastWriteTime);
    return 0;
}

struct osi_dir { HANDLE h; WIN32_FIND_DATAW fd; int first; wchar_t *pat; struct osi_dirent e; };
osi_dir_t *osi_opendir(const char *path)
{
    char p[OSI_PATH_CAP * 2 + 8];
    osi_dir_t *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    snprintf(p, sizeof p, "%s/*", path);
    d->pat = wide(p);
    d->h = FindFirstFileW(d->pat, &d->fd);
    d->first = 1;
    if (d->h == INVALID_HANDLE_VALUE) { fail(); free(d->pat); free(d); return NULL; }
    return d;
}
struct osi_dirent *osi_readdir(osi_dir_t *d)
{
    if (d->h == INVALID_HANDLE_VALUE || (!d->first && !FindNextFileW(d->h, &d->fd))) return NULL;
    d->first = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, d->fd.cFileName, -1, d->e.d_name, sizeof d->e.d_name, NULL, NULL)) d->e.d_name[0] = 0;
    return &d->e;
}
void osi_rewinddir(osi_dir_t *d)
{
    if (d->h != INVALID_HANDLE_VALUE) FindClose(d->h);
    d->h = FindFirstFileW(d->pat, &d->fd);
    d->first = 1;
}
int osi_closedir(osi_dir_t *d) { if (d->h != INVALID_HANDLE_VALUE) FindClose(d->h); free(d->pat); free(d); return 0; }

static int give_fd(HANDLE h, int flags)
{
    if (h == INVALID_HANDLE_VALUE) return fail();
    const int fd = _open_osfhandle((intptr_t)h, flags | _O_BINARY);
    if (fd < 0) CloseHandle(h);
    return fd;
}
int osi_open(const char *path, int flags, ...)
{
    const int rw = flags & (O_WRONLY | O_RDWR);
    wchar_t *w = wide(path);
    HANDLE h = CreateFileW(w, rw ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ, rw ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           flags & O_CREAT ? (flags & O_TRUNC ? CREATE_ALWAYS : OPEN_ALWAYS) : OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    const int fd = give_fd(h, rw ? O_RDWR : O_RDONLY);
    free(w);
    return fd;
}
int osi_open_uncached(const char *path)
{
    wchar_t *w = wide(path);
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    const int fd = give_fd(h, O_RDONLY);
    free(w);
    return fd;
}
FILE *osi_fopen(const char *path, const char *mode)
{
    wchar_t *w = wide(path), m[16];
    size_t i = 0;
    for (; mode[i] && i < 14; i++) m[i] = (wchar_t)mode[i];
    if (!strchr(mode, 'b')) m[i++] = L'b';
    m[i] = 0;
    FILE *f = _wfopen(w, m);
    free(w);
    return f;
}
ssize_t osi_pread(int fd, void *b, size_t n, int64_t at)
{
    OVERLAPPED o = { .Offset = (DWORD)at, .OffsetHigh = (DWORD)(at >> 32) };
    DWORD got = 0;
    if (ReadFile(fh(fd), b, (DWORD)n, &got, &o)) return (ssize_t)got;
    return GetLastError() == ERROR_HANDLE_EOF ? 0 : fail();
}
ssize_t osi_pwrite(int fd, const void *b, size_t n, int64_t at)
{
    OVERLAPPED o = { .Offset = (DWORD)at, .OffsetHigh = (DWORD)(at >> 32) };
    DWORD put = 0;
    return WriteFile(fh(fd), b, (DWORD)n, &put, &o) ? (ssize_t)put : fail();
}
int osi_fsync(int fd) { return FlushFileBuffers(fh(fd)) ? 0 : fail(); }
int osi_ftruncate(int fd, int64_t n)
{
    LARGE_INTEGER l = { .QuadPart = n };
    return SetFilePointerEx(fh(fd), l, NULL, FILE_BEGIN) && SetEndOfFile(fh(fd)) ? 0 : fail();
}
int osi_mkdir(const char *path) { wchar_t *w = wide(path); const int r = CreateDirectoryW(w, NULL) ? 0 : fail(); free(w); return r; }
int osi_rmdir(const char *path) { wchar_t *w = wide(path); const int r = RemoveDirectoryW(w) ? 0 : fail(); free(w); return r; }
int osi_unlink(const char *path) { wchar_t *w = wide(path); const int r = DeleteFileW(w) ? 0 : fail(); free(w); return r; }
int osi_utimens(const char *path, const struct timespec ts[2])
{
    const uint64_t t = (uint64_t)((int64_t)ts[1].tv_sec * 10000000 + ts[1].tv_nsec / 100 + EPOCH);
    FILETIME f = { (DWORD)t, (DWORD)(t >> 32) };
    wchar_t *w = wide(path);
    HANDLE h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return fail();
    const int r = SetFileTime(h, NULL, NULL, &f) ? 0 : fail();
    CloseHandle(h);
    return r;
}
char *osi_strcasestr(const char *h, const char *n)
{
    const size_t l = strlen(n);
    for (; *h; h++) if (!strncasecmp(h, n, l)) return (char *)h;
    return l ? NULL : (char *)h;
}

/* «D:/x/y» → «D:\» */
static int top_of(const char *path, wchar_t out[4])
{
    if (!path[0] || path[1] != ':') { errno = ENOENT; return -1; }
    out[0] = (wchar_t)path[0]; out[1] = L':'; out[2] = L'\\'; out[3] = 0;
    return 0;
}
int osi_statvfs(const char *path, struct osi_statvfs *v)
{
    wchar_t t[4]; ULARGE_INTEGER a;
    if (top_of(path, t) != 0) return -1;
    if (!GetDiskFreeSpaceExW(t, &a, NULL, NULL)) return fail();
    v->f_bavail = a.QuadPart; v->f_frsize = 1;
    return 0;
}
int osi_statfs(const char *path, struct osi_statfs *f)
{
    wchar_t t[4], fs[32] = L"";
    f->f_type = 0;
    if (!strcmp(path, "/")) return 0;                    /* «nowhere»: a source that is only read */
    if (top_of(path, t) != 0) return -1;
    if (!GetVolumeInformationW(t, NULL, 0, NULL, NULL, NULL, fs, 32)) return fail();
    f->f_type = !_wcsnicmp(fs, L"FAT", 3) ? 0x4d44 : !_wcsicmp(fs, L"exFAT") ? 0x2011BAB0 : 0x7366746e;
    return 0;
}
int osi_win_holes(const char *path)
{
    wchar_t t[4]; DWORD fl = 0;
    return top_of(path, t) == 0 && GetVolumeInformationW(t, NULL, 0, NULL, NULL, &fl, NULL, 0) && (fl & FILE_SUPPORTS_SPARSE_FILES);
}
void osi_win_sparse(int fd)
{
    DWORD r;
    DeviceIoControl(fh(fd), FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &r, NULL);
}
int osi_win_partuuid(const char *path, char *out, size_t cap)
{
    wchar_t t[4], dev[8] = L"\\\\.\\X:";
    PARTITION_INFORMATION_EX pi; DWORD got;
    out[0] = 0;
    if (top_of(path, t) != 0) return -1;
    dev[4] = t[0];
    HANDLE h = CreateFileW(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    const BOOL ok = DeviceIoControl(h, IOCTL_DISK_GET_PARTITION_INFO_EX, NULL, 0, &pi, sizeof pi, &got, NULL);
    if (ok && pi.PartitionStyle == PARTITION_STYLE_GPT) {
        const GUID *g = &pi.Gpt.PartitionId;
        snprintf(out, cap, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)g->Data1, g->Data2, g->Data3, g->Data4[0],
                 g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    } else if (ok && pi.PartitionStyle == PARTITION_STYLE_MBR) {
        STORAGE_DEVICE_NUMBER dn; wchar_t p[40];
        unsigned char s[512];
        if (DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &dn, sizeof dn, &got, NULL)) {
            swprintf(p, 40, L"\\\\.\\PhysicalDrive%lu", dn.DeviceNumber);
            HANDLE d = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (d != INVALID_HANDLE_VALUE) {
                if (ReadFile(d, s, 512, &got, NULL) && got == 512)
                    snprintf(out, cap, "%02x%02x%02x%02x-%02lx", s[443], s[442], s[441], s[440], (unsigned long)pi.PartitionNumber);
                CloseHandle(d);
            }
        }
    }
    CloseHandle(h);
    return out[0] ? 0 : -1;
}
#endif
