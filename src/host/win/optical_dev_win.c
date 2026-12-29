/*
 * host/win/optical_dev_win.c — a CD/DVD drive on Windows (SCSI pass-through) — host/optical_dev.h.
 *
 * One Windows handle a drive, shared by all of ours: locking the volume (what a burning program does, so that nobody else
 * reads or mounts the disc meanwhile) is refused while any other handle is open on it — our own included.
 * Was the disc changed: Windows asks the drive once a second itself, so the drive's «unit attention» never gets to us.  It
 * counts the changes (CHECK_VERIFY), about a second late.
 */
#include <windows.h>
#include <winioctl.h>
#include <ntddscsi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#undef VOID                  /* winnt.h has it as a macro, efi.h as a type */
#include "host/optical_dev.h"

void serial_printf(const char *fmt, ...);   /* tools/serial.h — not included: efi.h types clash with <windows.h> */

#define NDEV 4
#define NHAN 24
typedef struct {
    char   path[16];         /* \\.\D: */
    HANDLE h;
    HANDLE q;                /* opened for no access: asking about the disc never waits for a command under way */
    int    refs;
    BOOLEAN locked;
} dev_t_;
static struct { dev_t_ *d; BOOLEAN used, excl, away; DWORD count; ULONGLONG back; } g_h[NHAN];
static dev_t_           g_d[NDEV];
static CRITICAL_SECTION g_cs;       /* the tables — never held over a command */
static INIT_ONCE        g_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK once(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)p; (void)c; InitializeCriticalSection(&g_cs); return TRUE; }
static void lock(void) { InitOnceExecuteOnce(&g_once, once, NULL, NULL); EnterCriticalSection(&g_cs); }
static void unlock(void) { LeaveCriticalSection(&g_cs); }

static BOOL ioc(HANDLE h, DWORD code, void *in, DWORD nin, void *out, DWORD nout, DWORD *got)
{
    DWORD n = 0;
    const BOOL ok = DeviceIoControl(h, code, in, nin, out, nout, &n, NULL);
    if (got) *got = n;
    return ok;
}

static HANDLE dev_open(const char *path, DWORD access)
{
    return CreateFileA(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static BOOLEAN is_gone(DWORD e)
{
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_DEV_NOT_EXIST || e == ERROR_NO_SUCH_DEVICE || e == ERROR_DEVICE_NOT_CONNECTED ||
           e == ERROR_DEVICE_REMOVED || e == ERROR_BAD_COMMAND || e == ERROR_INVALID_HANDLE;
}

/* The volume to ourselves.  Explorer and the virus scanner look into a new disc for a moment: tried for two seconds. */
static BOOLEAN vol_lock(dev_t_ *d, BOOLEAN dismount)
{
    for (int i = 0; i < 20; i++) {
        if (ioc(d->h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, NULL)) {
            if (dismount) ioc(d->h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, NULL);
            return d->locked = TRUE;
        }
        const DWORD e = GetLastError();                         /* NOT_READY: being mounted again just now */
        if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION && e != ERROR_LOCK_VIOLATION && e != ERROR_NOT_READY) break;
        Sleep(100);
    }
    serial_printf("[optical] %a: not to be locked: error %u\n", d->path, (UINT64)GetLastError());
    return FALSE;
}

/* A handle that dismounted the volume stays on the dismounted one: a new handle mounts it again. */
static void vol_unlock(dev_t_ *d)
{
    ioc(d->h, FSCTL_UNLOCK_VOLUME, NULL, 0, NULL, 0, NULL);
    d->locked = FALSE;
    CloseHandle(d->h);
    d->h = dev_open(d->path, GENERIC_READ | GENERIC_WRITE);     /* fails: every command answers «gone» · looked for anew */
}

int odev_open(const char *path, int how)
{
    if (osim_path(path)) return osim_open(path);
    int at = -1;
    dev_t_ *d = NULL;
    lock();
    for (int i = 0; i < NHAN && at < 0; i++) if (!g_h[i].used) at = i;
    for (int i = 0; i < NDEV && !d; i++) if (g_d[i].refs && !strcmp(g_d[i].path, path)) d = &g_d[i];
    if (at < 0) { unlock(); errno = EMFILE; return -1; }
    if (!d) {
        for (int i = 0; i < NDEV && !d; i++) if (!g_d[i].refs) d = &g_d[i];
        if (!d) { unlock(); errno = EMFILE; return -1; }
        memset(d, 0, sizeof *d);
        snprintf(d->path, sizeof d->path, "%s", path);
        d->h = dev_open(path, GENERIC_READ | GENERIC_WRITE);    /* pass-through wants both, for reading too */
        if (d->h == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            unlock();
            static DWORD said;
            if (said != e) { said = e; serial_printf("[optical] %a: error %u\n", path, (UINT64)e); }
            errno = e == ERROR_SHARING_VIOLATION ? EBUSY : e == ERROR_ACCESS_DENIED ? EACCES : ENODEV;
            return -1;
        }
        d->q = dev_open(path, 0);
    }
    if (how == ODEV_WRITE_EXCL && (d->locked || !vol_lock(d, TRUE))) {
        if (!d->refs) { CloseHandle(d->h); CloseHandle(d->q); }
        unlock();
        errno = EBUSY;
        return -1;
    }
    d->refs++;
    g_h[at].d = d; g_h[at].used = TRUE; g_h[at].excl = how == ODEV_WRITE_EXCL; g_h[at].away = FALSE; g_h[at].back = 0;
    unlock();
    (void)odev_changed(at);
    return at;
}

static dev_t_ *dev_of(int h) { return h >= 0 && h < NHAN && g_h[h].used ? g_h[h].d : NULL; }

void odev_close(int h)
{
    if (h < 0 || osim_handle(h)) return;
    lock();
    dev_t_ *d = dev_of(h);
    if (d) {
        g_h[h].used = FALSE;
        if (--d->refs == 0) {
            if (d->locked) ioc(d->h, FSCTL_UNLOCK_VOLUME, NULL, 0, NULL, 0, NULL);
            CloseHandle(d->h); CloseHandle(d->q);
        } else if (g_h[h].excl) vol_unlock(d);
    }
    unlock();
}

static UINT32 refused(odev_res_t *r)                            /* Windows did not let it through: the drive never saw it */
{
    if (r) { r->sense[0] = 0x70; r->sense[2] = 5; r->sense[7] = 10; r->sense[12] = 0x20; r->nsense = 18; }
    return 0x0520;
}

UINT32 odev_cmd(int h, const UINT8 *cdb, UINT8 ncdb, int dir, void *buf, UINT32 len, int ms, odev_res_t *res)
{
    struct { SCSI_PASS_THROUGH_DIRECT p; ULONG pad; UCHAR sense[32]; } s;
    if (res) memset(res, 0, sizeof *res);
    if (osim_handle(h)) return osim_cmd(cdb, dir, buf, len, res);
    dev_t_ *d = dev_of(h);
    if (!d) return 0xFF00;
    if (dir == ODEV_NONE) len = 0;
    void *b = len && ((uintptr_t)buf & 63) ? _aligned_malloc(len, 64) : buf;     /* the adapter's alignment */
    if (len && !b) return 0x0400;
    if (b != buf && dir == ODEV_OUT) memcpy(b, buf, len);
    memset(&s, 0, sizeof s);
    s.p.Length = sizeof s.p;
    s.p.CdbLength = ncdb;
    s.p.SenseInfoLength = sizeof s.sense;
    s.p.SenseInfoOffset = (ULONG)((UCHAR *)s.sense - (UCHAR *)&s);
    s.p.DataIn = !len ? SCSI_IOCTL_DATA_UNSPECIFIED : dir == ODEV_OUT ? SCSI_IOCTL_DATA_OUT : SCSI_IOCTL_DATA_IN;
    s.p.DataTransferLength = len;
    s.p.DataBuffer = len ? b : NULL;
    s.p.TimeOutValue = (ULONG)(ms + 999) / 1000;
    memcpy(s.p.Cdb, cdb, ncdb < 16 ? ncdb : 16);
    const BOOL ok = ioc(d->h, IOCTL_SCSI_PASS_THROUGH_DIRECT, &s, sizeof s, &s, sizeof s, NULL);
    const DWORD err = ok ? 0 : GetLastError();
    const UINT32 got = ok ? (s.p.DataTransferLength < len ? s.p.DataTransferLength : len) : 0;
    if (b != buf) {
        if (dir == ODEV_IN && got) memcpy(buf, b, got);
        _aligned_free(b);
    }
    if (!ok) {
        if (is_gone(err)) return 0xFF00;
        serial_printf("[optical] %a: command %02x: Windows error %u\n", d->path, (UINT64)cdb[0], (UINT64)err);
        return err == ERROR_ACCESS_DENIED || err == ERROR_INVALID_PARAMETER || err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED
             ? refused(res) : 0x0400;
    }
    if (res) { res->got = s.p.ScsiStatus ? 0 : got; res->nsense = s.p.ScsiStatus == 2 ? s.p.SenseInfoLength : 0; memcpy(res->sense, s.sense, sizeof res->sense); }
    if (!s.p.ScsiStatus) return 0;
    if (s.p.ScsiStatus == 2 && (s.sense[0] & 0x7E) == 0x70) {
        const UINT32 key = s.sense[2] & 15u;
        return key <= 1 ? 0 : key << 8 | s.sense[12];           /* 1 = it managed after all */
    }
    return 0x0400;
}

/* A disc is in */
static BOOLEAN verify(dev_t_ *d, DWORD *err)
{
    const HANDLE h = d->q != INVALID_HANDLE_VALUE ? d->q : d->h;
    BOOL ok = FALSE;
    for (int i = 0; i < 2 && !ok; i++) {
        ok = ioc(h, IOCTL_STORAGE_CHECK_VERIFY2, NULL, 0, NULL, 0, NULL);
        *err = ok ? 0 : GetLastError();
        if (*err != ERROR_MEDIA_CHANGED) break;                 /* said once */
    }
    return ok != 0;
}

BOOLEAN odev_here(int h)
{
    DWORD e;
    dev_t_ *d = dev_of(h);
    return osim_handle(h) || (d && (verify(d, &e) || !is_gone(e)));
}

BOOLEAN odev_has_disc(int h)
{
    DWORD e;
    if (osim_handle(h)) return osim_has_disc();
    dev_t_ *d = dev_of(h);
    if (d && verify(d, &e)) return TRUE;
    if (d) g_h[h].away = TRUE;
    return FALSE;
}

BOOLEAN odev_changed(int h)
{
    DWORD n = 0, got = 0;
    if (osim_handle(h)) return osim_changed();
    dev_t_ *d = dev_of(h);
    if (!d || !odev_has_disc(h)) return FALSE;
    const ULONGLONG now = GetTickCount64();
    if (!ioc(d->h, IOCTL_STORAGE_CHECK_VERIFY, NULL, 0, &n, sizeof n, &got) || got != sizeof n) n = g_h[h].count;
    BOOLEAN is = g_h[h].count != n;
    g_h[h].count = n;
    if (g_h[h].away) { is = TRUE; g_h[h].back = now; g_h[h].away = FALSE; }
    else if (is && g_h[h].back && now - g_h[h].back < 5000) { is = FALSE; g_h[h].back = 0; }      /* the count of that one */
    return is;
}

int odev_scan(char (*path)[280], int max)
{
    int n = 0;
    const DWORD m = GetLogicalDrives();
    for (int i = 0; i < 26 && n < max; i++) {
        const char root[4] = { (char)('A' + i), ':', '\\', 0 };
        if ((m >> i & 1) && GetDriveTypeA(root) == DRIVE_CDROM) snprintf(path[n++], sizeof path[0], "\\\\.\\%c:", 'A' + i);
    }
    return n;
}

int odev_eject(int h, BOOLEAN open_it, char *why, UINT32 cap)
{
    dev_t_ *d = osim_handle(h) ? NULL : dev_of(h);
    if (!d) return -1;
    if (open_it) {
        PREVENT_MEDIA_REMOVAL p = { 0 };
        ioc(d->h, IOCTL_STORAGE_MEDIA_REMOVAL, &p, sizeof p, NULL, 0, NULL);
    }
    if (ioc(d->h, open_it ? IOCTL_STORAGE_EJECT_MEDIA : IOCTL_STORAGE_LOAD_MEDIA, NULL, 0, NULL, 0, NULL)) return 0;
    snprintf(why, cap, "Windows error %lu", GetLastError());
    return -1;
}

BOOLEAN odev_release(const char *path, char *who, UINT32 cap)
{
    if (cap) who[0] = 0;                                        /* Windows does not say which program */
    if (osim_path(path)) return TRUE;
    const int h = odev_open(path, ODEV_READ);
    dev_t_ *d = dev_of(h);
    if (!d) return TRUE;                                        /* not a matter of who uses it: the caller finds out */
    lock();
    const BOOLEAN ok = d->locked || vol_lock(d, FALSE);
    if (ok) { ioc(d->h, FSCTL_UNLOCK_VOLUME, NULL, 0, NULL, 0, NULL); d->locked = FALSE; }
    unlock();
    odev_close(h);
    return ok;
}
