/*
 * host/win/compat.c — host/win/compat.h + host/win/include/*.h implemented with Win32 (the Windows build only).
 * DESIGN: docs/platform/DESIGN-WINDOWS-PORT.md.  Paths are UTF-8 in the VMM; the ANSI calls here (and in the
 * ucrt's own open/stat) take UTF-8 because the program's manifest sets activeCodePage = UTF-8 (Windows 10 1903+).
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <malloc.h>
#include <SDL2/SDL_syswm.h>   /* §win-snap */

/* this file sees the real names: the macros are for everyone else */
#include "host/win/compat.h"
#include "host/win/include/sys/mman.h"
#include "host/win/include/poll.h"
#include "host/win/include/sys/statvfs.h"
#include "host/win/include/dlfcn.h"

static HANDLE fh(int fd) { return (HANDLE)_get_osfhandle(fd); }

ssize_t osa_pread(int fd, void *buf, size_t n, int64_t off)
{
    OVERLAPPED o = { 0 };
    o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    if (!ReadFile(fh(fd), buf, (DWORD)(n > 0x7fffffff ? 0x7fffffff : n), &got, &o)) {
        if (GetLastError() == ERROR_HANDLE_EOF) return 0;
        errno = EIO; return -1;
    }
    return (ssize_t)got;
}

ssize_t osa_pwrite(int fd, const void *buf, size_t n, int64_t off)
{
    OVERLAPPED o = { 0 };
    o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32);
    DWORD put = 0;
    if (!WriteFile(fh(fd), buf, (DWORD)(n > 0x7fffffff ? 0x7fffffff : n), &put, &o)) { errno = EIO; return -1; }
    return (ssize_t)put;
}

/* §win-sparse — ftruncate with Linux's meaning: growing a file leaves a hole.  The CRT's (chsize) writes the zeros:
 * a fresh library-disk overlay (disk_blockdev.c cow_open — winkit.img.cow.data, 8 GB) wrote 9 GB at ~145 MB/s before
 * the machine could start, on every run (11-27, wnew).  Growing marks the file sparse first — a plain NTFS file would
 * zero-fill up to each later write past its valid data instead — then moves the end. */
int osa_ftruncate(int fd, int64_t len)
{
    HANDLE h = fh(fd);
    LARGE_INTEGER cur;
    if (h == INVALID_HANDLE_VALUE || len < 0) { errno = EINVAL; return -1; }
    if (!GetFileSizeEx(h, &cur)) { errno = EIO; return -1; }
    if (len > cur.QuadPart) {
        DWORD r;
        DeviceIoControl(h, 0x000900C4 /* FSCTL_SET_SPARSE */, NULL, 0, NULL, 0, &r, NULL);   /* not NTFS: the plain way */
    }
    FILE_END_OF_FILE_INFO e;
    e.EndOfFile.QuadPart = len;
    if (!SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e)) {
        errno = GetLastError() == ERROR_DISK_FULL ? ENOSPC : EIO;
        return -1;
    }
    return 0;
}

int osa_fsync(int fd) { return FlushFileBuffers(fh(fd)) ? 0 : (errno = EIO, -1); }
/* §win-usleep (compat.h) — a per-thread high-resolution waitable timer: the thread really sleeps (Windows wakes it ~0.5–3 ms
 * late for a sub-ms wait — the callers that need µs edges spin on purpose: §win-timer-spin).  usleep(0) = a yield. */
int osa_usleep(unsigned int us)
{
    static __thread HANDLE t;
    if (!us) { SwitchToThread(); return 0; }
    if (!t) {
        t = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!t) t = CreateWaitableTimerW(NULL, FALSE, NULL);          /* (before Windows 10 1803) */
        if (!t) { Sleep(us < 1000 ? 1 : us / 1000); return 0; }
    }
    LARGE_INTEGER due; due.QuadPart = -(LONGLONG)us * 10;           /* relative, 100 ns */
    if (!SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE)) { Sleep(us < 1000 ? 1 : us / 1000); return 0; }
    WaitForSingleObject(t, INFINITE);
    return 0;
}

char *osa_realpath(const char *p, char *out)
{
    char *r = _fullpath(out, p, out ? 4096 : 0);
    if (!r) { errno = ENOENT; return NULL; }
    if (GetFileAttributesA(r) == INVALID_FILE_ATTRIBUTES) { if (!out) free(r); errno = ENOENT; return NULL; }
    return r;
}

int osa_symlink(const char *t, const char *l) { (void)t; (void)l; errno = ENOSYS; return -1; }
ssize_t osa_readlink(const char *p, char *buf, size_t n) { (void)p; (void)buf; (void)n; errno = EINVAL; return -1; }

#undef rename
int osa_rename(const char *from, const char *to)
{
    if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) return 0;
    DWORD e = GetLastError();
    errno = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? ENOENT : e == ERROR_ACCESS_DENIED ? EACCES : EIO;
    return -1;
}

/* flock is advisory; LockFileEx is MANDATORY for the bytes it covers — locking the whole file made every other handle's
 * read fail (§pool-lock on a disk image, then the disk's own fd: «could not read the boot disk», 박스 러너 0b).  So the
 * lock is one byte far past any data (LockFileEx allows beyond EOF): lockers still exclude each other, readers don't care. */
#define OSA_FLOCK_OFF_HI 0x7FFFFFFFu
int osa_flock(int fd, int op)
{
    HANDLE h = fh(fd);
    OVERLAPPED o = { 0 };
    o.OffsetHigh = OSA_FLOCK_OFF_HI;
    if (op & LOCK_UN) return UnlockFileEx(h, 0, 1, 0, &o) ? 0 : -1;
    DWORD fl = (op & LOCK_EX ? LOCKFILE_EXCLUSIVE_LOCK : 0) | (op & LOCK_NB ? LOCKFILE_FAIL_IMMEDIATELY : 0);
    if (LockFileEx(h, fl, 0, 1, 0, &o)) return 0;
    errno = GetLastError() == ERROR_LOCK_VIOLATION ? EWOULDBLOCK : EIO;
    return -1;
}

struct tm *osa_localtime_r(const time_t *t, struct tm *out) { return localtime_s(out, t) ? NULL : out; }
struct tm *osa_gmtime_r(const time_t *t, struct tm *out)    { return gmtime_s(out, t) ? NULL : out; }
time_t osa_timegm(struct tm *t) { return _mkgmtime(t); }

int osa_setenv(const char *k, const char *v, int over)
{
    if (!over && getenv(k)) return 0;
    return _putenv_s(k, v) ? -1 : 0;
}
int osa_unsetenv(const char *k) { return _putenv_s(k, "") ? -1 : 0; }

int osa_posix_memalign(void **p, size_t align, size_t n)
{
    /* ★freed with free() by the callers: over-allocate and keep the block's own pointer is not possible with
     * free(); _aligned_malloc needs _aligned_free.  The callers here free with free() → use plain malloc when
     * the alignment malloc gives anyway (16), else a leaky-but-correct VirtualAlloc for page alignment. */
    if (align <= 16) { *p = malloc(n); return *p ? 0 : ENOMEM; }
    *p = _aligned_malloc(n, align);
    return *p ? 0 : ENOMEM;
}

char *osa_strcasestr(const char *h, const char *n)
{
    size_t l = strlen(n);
    for (; *h; h++) if (!_strnicmp(h, n, l)) return (char *)h;
    return l ? NULL : (char *)h;
}

int osa_posix_fallocate(int fd, int64_t off, int64_t len)
{
    int64_t end = off + len, cur = _filelengthi64(fd);
    if (cur < 0) return EIO;
    return end > cur && _chsize_s(fd, end) ? ENOSPC : 0;
}

/* ---- fake fds: eventfd · timerfd (host/win/fdemu.h) ---------------------------------------------------------
 * Numbered from FAKE_BASE (never a CRT fd).  eventfd = 64-bit counter + manual-reset event (set while > 0);
 * timerfd = a high-resolution waitable timer (auto-reset) + the expirations a wait has already consumed. */
#include "host/win/fdemu.h"
#undef read
#undef write
#undef close
#undef poll
#undef ppoll
#undef timerfd_create
#undef timerfd_settime
#define FAKE_BASE 0x40000000
#define FAKE_MAX  64
enum { FK_FREE, FK_EVENT, FK_TIMER };
static struct { int kind, nonblock, precise; HANDLE h; uint64_t count; int64_t due_ns; } g_fk[FAKE_MAX];
/* ★§win-timer-spin (2026-11-27) — a Windows thread waiting on a waitable timer, «high resolution» or not, timeBeginPeriod(1)
 *   or not, wakes ~1–3 ms after its due time (measured: 2.6 ms mean, ~1000 wakes/s at most).  The timer wheel's deadlines
 *   then came in batches — raise→raise < 40 µs for 8,500 of ~10,400 PIT edges per 2 s at 5.6 kHz on the HV engine — the
 *   edges merged and Super Tetris's per-IRQ0 sample DAC lost 5 of 6 samples (the sound smeared).  Linux's timerfd is an
 *   hrtimer.  So a timer armed «precise» (the wheel's next entry has a period ≤ 2 ms — a fast guest timer: timer.c) is not
 *   slept on: the wait spins on the clock to the deadline.  Costs a host core while the guest runs such a timer — not
 *   otherwise.  OSA_TIMER_SPIN=0 turns it off. */
static int g_spin_on = -1;
static int g_wv_fd = -1;                /* §wheel-vcpu — the wheel's timer (index) */
static int64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec; }
/* the timer wheel's thread (host/timer_timerfd.c — SCHED_FIFO there; refused here): it now spins to fast deadlines, and
 * a preemption by the render · audio · ring-0 threads it shares cores with is a late guest timer edge */
void osa_thread_time_critical(void) { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL); }
/* §pt-prio (2026-12-20) — the 3D pass-through's drawing threads: the guest waits for every call, and they run on the cores the
 * vCPU and the wheel leave over (two of four here).  At normal priority any other program waking there took the core for its
 * quantum: Quake 2 on XP (2200G) with only a shell starting a few processes a second lost 5-17 frames in 5 s (> 33 ms); one
 * step up, as the vCPU (§pin-prio): none.  PT_PRIO=<n> (SetThreadPriority value) · 0 = as before. */
void osa_thread_drawing(void)
{
    const char *e = getenv("PT_PRIO");
    const int q = e && *e ? atoi(e) : THREAD_PRIORITY_ABOVE_NORMAL;
    if (q) SetThreadPriority(GetCurrentThread(), q);
}
/* §late-tick — the sound tick: a fraction of a millisecond of work every 4 ms, on the cores the 3D card's three drawing threads fill.
 * At their priority it waited up to 65 ms for a quantum to end.  The top one, as the timer wheel: two steps up was enough for
 *   one machine, but with a 3D game in the front machine the music of the one in the back still had 12-41 holes in 65 s (15: none, twice).
 *   Its locks are all sleeping ones (pthread) — it never spins on what a lower thread holds.  SOUND_PRIO=<n> (SetThreadPriority) · 0 = as before. */
void osa_thread_sound(void)
{
    const char *e = getenv("SOUND_PRIO");
    const int q = e && *e ? atoi(e) : THREAD_PRIORITY_TIME_CRITICAL;
    if (q) SetThreadPriority(GetCurrentThread(), q);
}
void osa_timerfd_precise(int fd, int on)
{
    if (g_spin_on < 0) { const char *e = getenv("OSA_TIMER_SPIN"); g_spin_on = !(e && e[0] == '0'); }
    int i = fd - FAKE_BASE;
    if (i >= 0 && i < FAKE_MAX) { g_fk[i].precise = g_spin_on ? on : 0; if (g_fk[i].precise) g_wv_fd = i; }
}
/* ★§wheel-vcpu (2027-01-01) — the spin above costs a core the drawing threads want.  HYBRID while its engine is the JIT: the vCPU
 *   is running flat out anyway and comes back to C whenever its cycle budget ends (jit_plan_run.inc jit_pace_wait_g), so IT looks
 *   at the clock and wakes the wheel at the deadline; the wheel sleeps.  (JIT_ONLY never spun: the vCPU holds the guest's
 *   deadlines there — §gtime-vcpu.)  Four cores, Win98 Quake II on Voodoo2 with its 1 ms PIT: docs/platform/DESIGN-WINDOWS-PORT.md.
 *     g_wv_due    the precise deadline in TSC ticks · 0 = the wheel is not on a fast timer
 *     g_wv_on     the vCPU watches it — said after 3 ms of unbroken JIT, taken back at HLT and at a move to HV (osa_wheel_unwatch)
 *     g_wv_parked the wheel sleeps on g_wv_ev
 *   Nobody can lose the edge: each side writes its own flag, then reads the other's (seq_cst), and the sleep ends after 1 ms by
 *   itself — a vCPU held up somewhere else costs the 1-3 ms a plain sleep costs.  A timer faster than 0.5 ms (a DOS game's
 *   sample DAC on IRQ0) is still spun to: ~3 % of the edges come > 50 us late this way (TIMER_LAT=1), nothing for a 1 ms clock,
 *   audible there.  WHEEL_VCPU=0 = always spin. */
static int64_t g_wv_due, g_wv_since;
static int     g_wv_on, g_wv_parked, g_wv_knob = -1;
static HANDLE  g_wv_ev;
extern int      r0_win_inside(void);
extern uint64_t r0_hostcall(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
static int64_t wv_tsc_us(void) { extern uint64_t tsc_per_us; return (int64_t)(tsc_per_us ? tsc_per_us : 1); }
static void wv_arm(int64_t ns)          /* the wheel's deadline: ns from now · 0 = not a fast one */
{
    if (g_wv_knob < 0) {
        const char *e = getenv("WHEEL_VCPU");
        g_wv_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_wv_knob = g_wv_ev && !(e && e[0] == '0');
    }
    __atomic_store_n(&g_wv_due, ns && g_wv_knob ? (int64_t)__rdtsc() + ns * wv_tsc_us() / 1000 : 0, __ATOMIC_SEQ_CST);
}
static void wv_kick(void)
{
    if (!__atomic_exchange_n(&g_wv_parked, 0, __ATOMIC_SEQ_CST)) return;
    if (r0_win_inside()) (void)r0_hostcall((uint64_t)(uintptr_t)SetEvent, (uint64_t)(uintptr_t)g_wv_ev, 0, 0, 0, 0, 0);
    else SetEvent(g_wv_ev);
}
/* the vCPU, in JIT: TSC ticks until it should look again · 0 = nothing to watch */
int64_t osa_wheel_watch(void)
{
    const int64_t due = __atomic_load_n(&g_wv_due, __ATOMIC_SEQ_CST), now = (int64_t)__rdtsc();
    if (!due) return 0;
    if (!g_wv_on) {
        if (!g_wv_since) g_wv_since = now;
        if (now - g_wv_since > 3000 * wv_tsc_us()) __atomic_store_n(&g_wv_on, 1, __ATOMIC_SEQ_CST);
    }
    if (now < due) return due - now;
    wv_kick();                               /* what the wheel then hands over rings the doorbell — no need to look again soon */
    return 250 * wv_tsc_us();
}
void osa_wheel_unwatch(void)            /* the vCPU: it is about to wait, or to run on the hypervisor */
{
    g_wv_since = 0;
    if (!g_wv_on) return;
    __atomic_store_n(&g_wv_on, 0, __ATOMIC_SEQ_CST);
    wv_kick();
}
/* the wheel, before a deadline it would spin to: sleep while the vCPU watches */
static void wv_park(HANDLE timer, const int64_t *due_ns, int64_t due)
{
    if (!__atomic_load_n(&g_wv_due, __ATOMIC_RELAXED) || !__atomic_load_n(&g_wv_on, __ATOMIC_SEQ_CST) || due - mono_ns() < 30000) return;
    __atomic_store_n(&g_wv_parked, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_wv_on, __ATOMIC_SEQ_CST) && __atomic_load_n(due_ns, __ATOMIC_ACQUIRE) == due && mono_ns() < due) {
        HANDLE hs[2] = { g_wv_ev, timer };        /* timer = armed again from another thread */
        WaitForMultipleObjects(2, hs, FALSE, 1);
    }
    __atomic_store_n(&g_wv_parked, 0, __ATOMIC_SEQ_CST);
}
static SRWLOCK g_fk_lock = SRWLOCK_INIT;

static int fake_new(int kind, HANDLE h, int nonblock)
{
    AcquireSRWLockExclusive(&g_fk_lock);
    int i = 0;
    while (i < FAKE_MAX && g_fk[i].kind != FK_FREE) i++;
    if (i < FAKE_MAX) { g_fk[i].kind = kind; g_fk[i].h = h; g_fk[i].count = 0; g_fk[i].nonblock = nonblock; }
    ReleaseSRWLockExclusive(&g_fk_lock);
    return i < FAKE_MAX ? FAKE_BASE + i : (CloseHandle(h), errno = EMFILE, -1);
}
static int fake_ix(int fd) { int i = fd - FAKE_BASE; return i >= 0 && i < FAKE_MAX && g_fk[i].kind != FK_FREE ? i : -1; }

int osa_eventfd(unsigned v, int fl)
{
    HANDLE e = CreateEventW(NULL, TRUE, v > 0, NULL);
    if (!e) return -1;
    int fd = fake_new(FK_EVENT, e, fl & 1 /* EFD_NONBLOCK */);
    if (fd >= 0) g_fk[fd - FAKE_BASE].count = v;
    return fd;
}

int osa_timerfd_create(int clk, int fl)
{
    (void)clk;
    HANDLE t = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!t) t = CreateWaitableTimerW(NULL, FALSE, NULL);           /* (before Windows 10 1803) */
    return t ? fake_new(FK_TIMER, t, fl & TFD_NONBLOCK) : -1;
}

int osa_timerfd_settime(int fd, int fl, const struct itimerspec *n, struct itimerspec *o)
{
    int i = fake_ix(fd);
    if (i < 0 || g_fk[i].kind != FK_TIMER) { errno = EBADF; return -1; }
    if (o) memset(o, 0, sizeof *o);
    int64_t ns = (int64_t)n->it_value.tv_sec * 1000000000LL + n->it_value.tv_nsec;
    if (ns == 0) { CancelWaitableTimer(g_fk[i].h); g_fk[i].due_ns = 0; return 0; }
    if (fl & TFD_TIMER_ABSTIME) {                      /* CLOCK_MONOTONIC absolute → relative */
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        ns -= (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
        if (ns < 100) ns = 100;
    }
    if (g_fk[i].precise && n->it_interval.tv_sec == 0 && n->it_interval.tv_nsec == 0) {   /* §win-timer-spin — spun, not slept */
        AcquireSRWLockExclusive(&g_fk_lock);
        g_fk[i].count = 0; __atomic_store_n(&g_fk[i].due_ns, mono_ns() + ns, __ATOMIC_RELEASE);
        ReleaseSRWLockExclusive(&g_fk_lock);
        wv_arm(g_fk[i].precise == 1 ? ns : 0);         /* §wheel-vcpu */
        /* ★wake a wait that is already parked on this timer (armed from another thread — timer.c arm_if_sooner): it comes
         *   back through osa_ppoll, which spins to the deadline.  Cancelling instead left the wheel asleep for good. */
        LARGE_INTEGER now1; now1.QuadPart = -1;
        SetWaitableTimer(g_fk[i].h, &now1, 0, NULL, NULL, FALSE);
        return 0;
    }
    if (g_fk[i].due_ns || (fd - FAKE_BASE) == g_wv_fd) wv_arm(0);   /* §wheel-vcpu — the wheel left its fast timer */
    g_fk[i].due_ns = 0;
    LARGE_INTEGER due; due.QuadPart = -(ns / 100 ? ns / 100 : 1);   /* relative, 100 ns units */
    LONG period = (LONG)(((int64_t)n->it_interval.tv_sec * 1000000000LL + n->it_interval.tv_nsec) / 1000000);
    AcquireSRWLockExclusive(&g_fk_lock);
    g_fk[i].count = 0;
    ReleaseSRWLockExclusive(&g_fk_lock);
    return SetWaitableTimer(g_fk[i].h, &due, period, NULL, NULL, FALSE) ? 0 : (errno = EINVAL, -1);
}

ssize_t osa_fd_read(int fd, void *b, size_t n)
{
    int i = fake_ix(fd);
    if (i < 0) return _read(fd, b, (unsigned)n);
    if (n < 8) { errno = EINVAL; return -1; }
    for (;;) {
        AcquireSRWLockExclusive(&g_fk_lock);
        uint64_t c = g_fk[i].count;
        if (c) { g_fk[i].count = 0; if (g_fk[i].kind == FK_EVENT) ResetEvent(g_fk[i].h); }
        ReleaseSRWLockExclusive(&g_fk_lock);
        if (c) { memcpy(b, &c, 8); return 8; }
        if (g_fk[i].kind == FK_TIMER && WaitForSingleObject(g_fk[i].h, g_fk[i].nonblock ? 0 : INFINITE) == WAIT_OBJECT_0) {
            uint64_t one = 1; memcpy(b, &one, 8); return 8;
        }
        if (g_fk[i].nonblock) { errno = EAGAIN; return -1; }
        if (g_fk[i].kind == FK_EVENT) WaitForSingleObject(g_fk[i].h, INFINITE);
    }
}

ssize_t osa_fd_write(int fd, const void *b, size_t n)
{
    int i = fake_ix(fd);
    if (i < 0) return _write(fd, b, (unsigned)n);
    if (n < 8 || g_fk[i].kind != FK_EVENT) { errno = EINVAL; return -1; }
    uint64_t v;
    memcpy(&v, b, 8);
    AcquireSRWLockExclusive(&g_fk_lock);
    g_fk[i].count += v;
    SetEvent(g_fk[i].h);
    ReleaseSRWLockExclusive(&g_fk_lock);
    return 8;
}

int osa_fd_close(int fd)
{
    int i = fake_ix(fd);
    if (i < 0) return _close(fd);
    AcquireSRWLockExclusive(&g_fk_lock);
    CloseHandle(g_fk[i].h);
    g_fk[i].kind = FK_FREE;
    ReleaseSRWLockExclusive(&g_fk_lock);
    return 0;
}

/* ready = an eventfd with a count · a timerfd that fired (its auto-reset signal consumed here → counted) */
int osa_ppoll(struct pollfd *f, nfds_t n, const struct timespec *ts, const void *mask)
{
    (void)mask;
    HANDLE hs[FAKE_MAX];
    int map[FAKE_MAX], nh = 0, ready = 0;
    DWORD ms = ts ? (DWORD)(ts->tv_sec * 1000 + (ts->tv_nsec + 999999) / 1000000) : INFINITE;
    for (nfds_t k = 0; k < n; k++) {
        f[k].revents = 0;
        int i = fake_ix(f[k].fd);
        if (i < 0 || !(f[k].events & POLLIN)) continue;
        if (g_fk[i].kind == FK_TIMER && __atomic_load_n(&g_fk[i].due_ns, __ATOMIC_ACQUIRE) && n == 1) {   /* §win-timer-spin */
            int64_t due = __atomic_load_n(&g_fk[i].due_ns, __ATOMIC_ACQUIRE);
            while (mono_ns() < due && __atomic_load_n(&g_fk[i].due_ns, __ATOMIC_ACQUIRE) == due) { wv_park(g_fk[i].h, &g_fk[i].due_ns, due); _mm_pause(); }
            if (__atomic_load_n(&g_fk[i].due_ns, __ATOMIC_ACQUIRE) != due) return 0;   /* re-armed meanwhile — the caller waits again */
            AcquireSRWLockExclusive(&g_fk_lock);
            g_fk[i].due_ns = 0; g_fk[i].count++;
            ReleaseSRWLockExclusive(&g_fk_lock);
        }
        if (g_fk[i].count) { f[k].revents = POLLIN; ready++; }
        else if (nh < MAXIMUM_WAIT_OBJECTS) { hs[nh] = g_fk[i].h; map[nh++] = (int)k; }
    }
    if (ready || !nh) { if (!ready && !nh && ms && ms != INFINITE) Sleep(ms); return ready; }
    DWORD r = WaitForMultipleObjects((DWORD)nh, hs, FALSE, ms);
    if (r >= WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + (DWORD)nh) {
        for (int j = (int)(r - WAIT_OBJECT_0); j < nh; j++) {     /* the first, and any others already signalled */
            if (j != (int)(r - WAIT_OBJECT_0) && WaitForSingleObject(hs[j], 0) != WAIT_OBJECT_0) continue;
            int k = map[j], i = fake_ix(f[k].fd);
            if (g_fk[i].kind == FK_TIMER) {
                AcquireSRWLockExclusive(&g_fk_lock);
                g_fk[i].count++;
                ReleaseSRWLockExclusive(&g_fk_lock);
            }
            f[k].revents = POLLIN;
            ready++;
        }
    }
    return ready;
}

#include "host/win/include/sys/resource.h"
int osa_getrusage(int who, struct rusage *u)
{
    FILETIME c, e, k, us;
    memset(u, 0, sizeof *u);
    BOOL ok = who == RUSAGE_THREAD ? GetThreadTimes(GetCurrentThread(), &c, &e, &k, &us)
                                   : GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &us);
    if (!ok) return -1;
    ULARGE_INTEGER a = { .LowPart = us.dwLowDateTime, .HighPart = us.dwHighDateTime }, b = { .LowPart = k.dwLowDateTime, .HighPart = k.dwHighDateTime };
    u->ru_utime.tv_sec = (long)(a.QuadPart / 10000000); u->ru_utime.tv_usec = (long)(a.QuadPart % 10000000 / 10);
    u->ru_stime.tv_sec = (long)(b.QuadPart / 10000000); u->ru_stime.tv_usec = (long)(b.QuadPart % 10000000 / 10);
    return 0;
}

#include "host/win/include/linux/futex.h"
long osa_syscall_futex(volatile void *addr, int op, unsigned val, const struct timespec *ts)
{
    if ((op & ~FUTEX_PRIVATE_FLAG) == FUTEX_WAKE) { WakeByAddressSingle((PVOID)addr); return 0; }
    DWORD ms = ts ? (DWORD)(ts->tv_sec * 1000 + ts->tv_nsec / 1000000) : INFINITE;
    return WaitOnAddress(addr, &val, 4, ms) ? 0 : (errno = ETIMEDOUT, -1);
}

/* ---- sigaction for the fault signals = one vectored exception handler (박스 러너 0b · DESIGN-WINDOWS-PORT 장벽 ②) ----
 * SIGFPE (x87 #MF · §x87-silicon-trap) · SIGILL (§x87-reg-ud 안전망) · SIGSEGV/SIGBUS (§vram-prot · 크래시 처리기).  The VEH
 * turns the exception into the Linux handler's view: a ucontext whose gregs are the CONTEXT's and whose fpregs points AT the
 * CONTEXT's FltSave (FXSAVE layout = struct _libc_fpstate), calls it, writes the gregs back and continues — so a handler that
 * moves RIP or clears the x87 status word acts exactly as on Linux.  A signal nobody registered: the next handler (SEH). */
#include "host/win/include/ucontext.h"
static struct sigaction g_osa_sa[NSIG];
static PVOID g_osa_veh;
static int veh_sig(DWORD code)
{
    switch (code) {
    case EXCEPTION_FLT_DENORMAL_OPERAND: case EXCEPTION_FLT_DIVIDE_BY_ZERO: case EXCEPTION_FLT_INEXACT_RESULT:
    case EXCEPTION_FLT_INVALID_OPERATION: case EXCEPTION_FLT_OVERFLOW: case EXCEPTION_FLT_STACK_CHECK:
    case EXCEPTION_FLT_UNDERFLOW: case 0xC00002B4u /* MULTIPLE_FAULTS */: case 0xC00002B5u /* MULTIPLE_TRAPS */:
    case EXCEPTION_INT_DIVIDE_BY_ZERO: case EXCEPTION_INT_OVERFLOW:
        return SIGFPE;
    case EXCEPTION_ILLEGAL_INSTRUCTION: case EXCEPTION_PRIV_INSTRUCTION:
        return SIGILL;
    case EXCEPTION_ACCESS_VIOLATION: case EXCEPTION_IN_PAGE_ERROR: case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        return SIGSEGV;
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        return SIGBUS;
    }
    return 0;
}
/* A stack overflow ends the process without a word (no signal maps to it): name it, with the return addresses into
 * this exe found on the stack and how often each repeats (a recursion shows as a few repeating ones) — symbolise with
 * llvm-symbolizer --obj=osa-vmm-debug.exe.  Little stack is left here: no printf, one static buffer. */
static void veh_stack_overflow(const CONTEXT *x)
{
    static char b[4096];
    static uint64_t addr[48]; static unsigned cnt[48];
    unsigned n = 0, k = 0;
    HMODULE self = GetModuleHandleA(NULL);
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const char *)self + ((const IMAGE_DOS_HEADER *)self)->e_lfanew);
    uint64_t lo = (uint64_t)(uintptr_t)self, hi = lo + nt->OptionalHeader.SizeOfImage;
    MEMORY_BASIC_INFORMATION mbi;
    const uint64_t *s = (const uint64_t *)(uintptr_t)(x->Rsp & ~7ull), *e = s + 65536;
    if (VirtualQuery(s, &mbi, sizeof mbi)) {
        const uint64_t *top = (const uint64_t *)((const char *)mbi.BaseAddress + mbi.RegionSize);
        if (e > top) e = top;
    }
    for (; s < e; s++) {
        uint64_t v = *s;
        if (v < lo || v >= hi) continue;
        unsigned i = 0;
        while (i < n && addr[i] != v) i++;
        if (i < n) cnt[i]++;
        else if (n < 48) { addr[n] = v; cnt[n++] = 1; }
    }
    static const char hx[] = "0123456789abcdef";
#define PUT(c) do { if (k < sizeof b - 1) b[k++] = (c); } while (0)
#define PUTS(t) do { for (const char *q_ = (t); *q_; q_++) PUT(*q_); } while (0)
#define PUTX(v) do { uint64_t v_ = (v); for (int sh_ = 60; sh_ >= 0; sh_ -= 4) if ((v_ >> sh_) || !sh_) PUT(hx[(v_ >> sh_) & 15]); } while (0)
    PUTS("[crash] ★stack overflow · rip 0x"); PUTX(x->Rip); PUTS(" rsp 0x"); PUTX(x->Rsp); PUTS(" · return addresses (×count):");
    for (unsigned i = 0; i < n; i++) { PUTS(" 0x"); PUTX(addr[i]); PUT('x'); PUTX(cnt[i]); }
    PUT('\n');
    DWORD w;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), b, k, &w, NULL);
#undef PUT
#undef PUTS
#undef PUTX
}

static LONG CALLBACK osa_veh(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW) { veh_stack_overflow(ep->ContextRecord); return EXCEPTION_CONTINUE_SEARCH; }
    int sig = veh_sig(ep->ExceptionRecord->ExceptionCode);
    if (!sig) return EXCEPTION_CONTINUE_SEARCH;
    struct sigaction sa = g_osa_sa[sig];
    if (!(sa.sa_flags & SA_SIGINFO) ? (!sa.sa_handler || sa.sa_handler == SIG_DFL || sa.sa_handler == SIG_IGN) : !sa.sa_sigaction)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *x = ep->ContextRecord;
    ucontext_t uc; siginfo_t si;
    memset(&uc, 0, sizeof uc); memset(&si, 0, sizeof si);
    si.si_signo = sig;
    si.si_addr = (sig == SIGSEGV && ep->ExceptionRecord->NumberParameters >= 2)
               ? (void *)ep->ExceptionRecord->ExceptionInformation[1] : ep->ExceptionRecord->ExceptionAddress;
    greg_t *g = uc.uc_mcontext.gregs;
#define OSA_GREGS(X) X(R8, R8) X(R9, R9) X(R10, R10) X(R11, R11) X(R12, R12) X(R13, R13) X(R14, R14) X(R15, R15) \
                     X(RDI, Rdi) X(RSI, Rsi) X(RBP, Rbp) X(RBX, Rbx) X(RDX, Rdx) X(RAX, Rax) X(RCX, Rcx) X(RSP, Rsp) X(RIP, Rip)
#define OSA_IN(r, w)  g[REG_##r] = (greg_t)x->w;
#define OSA_OUT(r, w) x->w = (DWORD64)g[REG_##r];
    OSA_GREGS(OSA_IN)
    g[REG_EFL] = (greg_t)x->EFlags;
    g[REG_ERR] = sig == SIGSEGV && ep->ExceptionRecord->NumberParameters >= 1
               ? (greg_t)(ep->ExceptionRecord->ExceptionInformation[0] ? 2 : 0) : 0;   /* write bit, like the #PF code */
    g[REG_CR2] = (greg_t)(UINT_PTR)si.si_addr;
    uc.uc_mcontext.fpregs = (struct _libc_fpstate *)&x->FltSave;    /* the same FXSAVE bytes — edits go straight back */
    if (sa.sa_flags & SA_SIGINFO) sa.sa_sigaction(sig, &si, &uc);
    else sa.sa_handler(sig);
    /* the handler gave up — `signal(sig, SIG_DFL); raise(sig)` (the crash paths): Linux would re-fault into the default
     * action; here the CRT's raise may just return (it has no SIGBUS) — so hand the exception on instead of resuming */
    if (!g_osa_sa[sig].sa_sigaction && (!g_osa_sa[sig].sa_handler || g_osa_sa[sig].sa_handler == SIG_DFL))
        return EXCEPTION_CONTINUE_SEARCH;
    OSA_GREGS(OSA_OUT)
    x->EFlags = (DWORD)g[REG_EFL];
#undef OSA_IN
#undef OSA_OUT
#undef OSA_GREGS
    return EXCEPTION_CONTINUE_EXECUTION;
}
int osa_sigaction(int s, const struct sigaction *a, struct sigaction *o)
{
    if (s <= 0 || s >= NSIG) { errno = EINVAL; return -1; }
    if (o) *o = g_osa_sa[s];
    if (!a) return 0;
    g_osa_sa[s] = *a;
    if ((s == SIGFPE || s == SIGILL || s == SIGSEGV || s == SIGBUS) && !g_osa_veh)
        g_osa_veh = AddVectoredExceptionHandler(1, osa_veh);
    return 0;
}
int osa_kill(int pid, int sig) { (void)pid; (void)sig; errno = ENOSYS; return -1; }
int osa_fork(void) { errno = ENOSYS; return -1; }
int osa_waitpid(int pid, int *st, int opt) { (void)pid; (void)opt; if (st) *st = 0; errno = ECHILD; return -1; }
int osa_pipe(int fd[2]) { return _pipe(fd, 65536, _O_BINARY); }
/* execv on Windows (the VMM's image swap: a reset · Manager → machine Setup → Manager, host/reset.c): there is no
 * exec — the same program starts again as a NEW process with this one's environment (_putenv_s keeps the Win32
 * block in step) and standard handles, and this one ends.  ★Order: this process ends only once the new one's
 * window is up (it signals «Local\osa-ready-<our pid>» — osa_win_ready, host/sdl_fb.c) or 10 s passed.  The
 * foreground moves with it: a window made after its starter is gone cannot take the foreground (Windows' focus
 * rules — the keys went to the desktop).  What must not overlap is closed before execv already (host/reset.c:
 * CMOS · disk pools · copies · the log). */
extern int r0_win_inside(void);
extern uint64_t r0_hostcall(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
/* the same program again, with this one's environment · standard handles · the disks of KVM_HOST_DISKS */
static BOOL start_again(const char *p, char *const a[], PROCESS_INFORMATION *pi)
{
    wchar_t self[MAX_PATH], cmd[MAX_PATH + 64];
    if (!strcmp(p, "/proc/self/exe") || !*p) GetModuleFileNameW(NULL, self, MAX_PATH);
    else MultiByteToWideChar(CP_UTF8, 0, p, -1, self, MAX_PATH);
    _snwprintf(cmd, MAX_PATH + 64, L"\"%ls\"", self);
    for (int i = 1; a && a[i]; i++) {                   /* (the VMM passes none today) */
        size_t l = wcslen(cmd);
        _snwprintf(cmd + l, MAX_PATH + 64 - l, L" %hs", a[i]);
    }
    STARTUPINFOEXW si = { .StartupInfo = { .cb = sizeof si.StartupInfo, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = GetStdHandle(STD_INPUT_HANDLE),
                        .hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE), .hStdError = GetStdHandle(STD_ERROR_HANDLE) } };
    /* §win-inherit (12-26, a real PC): only the standard handles go along.  The CRT opens every file inheritable, so the
     * Manager after a machine kept that machine's disk images open — «OS Adapter Disks» could not mount them (error 32). */
    HANDLE keep[3 + 32], std[3] = { si.StartupInfo.hStdInput, si.StartupInfo.hStdOutput, si.StartupInfo.hStdError };
    int nkeep = 0;
    for (int i = 0; i < 3; i++) {
        DWORD hf;
        int dup = 0;
        for (int k = 0; k < nkeep; k++) dup |= keep[k] == std[i];
        if (!dup && std[i] && std[i] != INVALID_HANDLE_VALUE && GetHandleInformation(std[i], &hf) && (hf & HANDLE_FLAG_INHERIT)) keep[nkeep++] = std[i];
    }
    /* §win-box — and the machine's passthrough disks: «:h=» the disk, «:v=» its volumes' locks (box_win.c) */
    for (const char *f = getenv("KVM_HOST_DISKS"); f && (f = strchr(f, ':')) && nkeep < 35; f++) {
        if ((f[1] != 'h' && f[1] != 'v') || f[2] != '=') continue;
        HANDLE h = (HANDLE)(uintptr_t)strtoull(f + 3, NULL, 16);
        DWORD hf;
        int dup = 0;
        for (int k = 0; k < nkeep; k++) dup |= keep[k] == h;
        if (!dup && h && GetHandleInformation(h, &hf) && (hf & HANDLE_FLAG_INHERIT)) keep[nkeep++] = h;
    }
    union { LPPROC_THREAD_ATTRIBUTE_LIST l; unsigned char b[256]; void *al; } at;
    SIZE_T atn = sizeof at;
    LPPROC_THREAD_ATTRIBUTE_LIST al = (LPPROC_THREAD_ATTRIBUTE_LIST)at.b;
    const int listed = nkeep && InitializeProcThreadAttributeList(al, 1, 0, &atn)
                    && UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, keep, nkeep * sizeof *keep, NULL, NULL);
    if (listed) { si.StartupInfo.cb = sizeof si; si.lpAttributeList = al; }
    fflush(NULL);
    /* started without a console (the launcher, osa-manager.exe): the next one stays without one too */
    DWORD fl = GetConsoleWindow() ? 0 : CREATE_NO_WINDOW;
    if (listed) fl |= EXTENDED_STARTUPINFO_PRESENT;
    /* no standard handle to pass: nothing is inherited at all */
    BOOL ok = CreateProcessW(self, cmd, NULL, NULL, listed || nkeep, fl, NULL, NULL, &si.StartupInfo, pi);
    if (listed) DeleteProcThreadAttributeList(al);
    return ok;
}
/* §multi — the Manager starts a machine and stays: its process id, 0 = failed */
unsigned osa_win_start_machine(void)
{
    PROCESS_INFORMATION pi;
    SetEnvironmentVariableA("OSA_WIN_PARENT", NULL);
    _putenv_s("OSA_WIN_PARENT", "");
    if (!start_again("", NULL, &pi)) return 0;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return pi.dwProcessId;
}
int osa_execv(const char *p, char *const a[])
{
    PROCESS_INFORMATION pi;
    char pid[16], ev[48];
    snprintf(pid, sizeof pid, "%lu", GetCurrentProcessId());
    snprintf(ev, sizeof ev, "Local\\osa-ready-%s", pid);
    HANDLE ready = CreateEventA(NULL, TRUE, FALSE, ev);
    SetEnvironmentVariableA("OSA_WIN_PARENT", pid);
    if (!start_again(p, a, &pi)) {
        if (ready) CloseHandle(ready);
        errno = ENOEXEC; return -1;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    HANDLE w[2] = { ready, pi.hProcess };
    if (ready) WaitForMultipleObjects(2, w, FALSE, 10000);   /* its window up · it ended · 10 s */
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    /* §r0-exit (12-21 · 26H2) — on the JIT the guest's power-off reaches here on the vCPU thread INSIDE the ring-0 VM: _exit from
     *   there left the process «exited» with one thread spinning a core for good (no taskkill — a reboot clears it) and the
     *   harness's next run refused («osa-vmm runs»).  The end is done outside instead: the exit loop calls TerminateProcess on
     *   the host side of this thread (r0_hostcall). */
    if (r0_win_inside())
        r0_hostcall((uint64_t)(uintptr_t)TerminateProcess, (uint64_t)(uintptr_t)GetCurrentProcess(), 0, 0, 0, 0, 0);
    _exit(0);                                           /* «does not return on success» */
}

/* signal() for the signals the CRT lacks: remembered here (SIGALRM is called by osa_alarm's thread) */
static osa_sighandler_t g_osa_sig[NSIG];
osa_sighandler_t osa_signal(int s, osa_sighandler_t h)
{
    if (s > 0 && s < NSIG && h == SIG_DFL) memset(&g_osa_sa[s], 0, sizeof g_osa_sa[s]);   /* the VEH's view too */
    if (s == SIGINT || s == SIGILL || s == SIGFPE || s == SIGSEGV || s == SIGTERM || s == SIGABRT)
        return (signal)(s, h);                            /* the CRT's own (not the macro) */
    if (s <= 0 || s >= NSIG) { errno = EINVAL; return SIG_ERR; }
    osa_sighandler_t o = g_osa_sig[s];
    g_osa_sig[s] = h;
    return o;
}
static volatile LONG g_alarm_gen;
static DWORD WINAPI osa_alarm_thread(LPVOID p)
{
    LONG gen = (LONG)(INT_PTR)p;
    DWORD ms = (DWORD)((UINT_PTR)p >> 32) * 1000u;
    Sleep(ms);
    osa_sighandler_t h = g_osa_sig[SIGALRM];
    if (gen == g_alarm_gen && h && h != SIG_IGN && h != SIG_DFL) h(SIGALRM);
    else if (gen == g_alarm_gen && h == SIG_DFL) _exit(128 + SIGALRM);
    return 0;
}
unsigned osa_alarm(unsigned s)
{
    LONG gen = InterlockedIncrement(&g_alarm_gen);         /* a new alarm cancels the one before */
    if (s) {
        HANDLE t = CreateThread(NULL, 0, osa_alarm_thread, (LPVOID)(((UINT_PTR)s << 32) | (UINT32)gen), 0, NULL);
        if (t) CloseHandle(t);
    }
    return 0;
}

/* Dev harness «signals» (prun's SIGUSR1 shot · SIGUSR2 key): Windows has none, so each is an auto-reset named event
 * Local\<name>-<pid>; a waiter thread calls the handler when someone sets it (tools: ~/opt/bin/osa-winsig.ps1). */
typedef struct { HANDLE ev; int sig; void (*fn)(int); } osa_sigev_t;
static DWORD WINAPI osa_sigev_thread(LPVOID p)
{
    osa_sigev_t *s = p;
    for (;;) if (WaitForSingleObject(s->ev, INFINITE) == WAIT_OBJECT_0) s->fn(s->sig);
    return 0;
}
void osa_win_signal_event(int sig, const char *name, void (*fn)(int))
{
    char n[96];
    /* §wbox — OSA_RUN_TAG names the events after the run, not the process: the harness keeps its handle across the
     * re-execs (Manager → machine · a reset), each of which is a new process here */
    const char *tag = getenv("OSA_RUN_TAG");
    if (tag && *tag) snprintf(n, sizeof n, "Local\\%s-%s", name, tag);
    else snprintf(n, sizeof n, "Local\\%s-%lu", name, (unsigned long)GetCurrentProcessId());
    osa_sigev_t *s = calloc(1, sizeof *s);
    if (!s || !(s->ev = CreateEventA(NULL, FALSE, FALSE, n))) { free(s); return; }
    s->sig = sig; s->fn = fn;
    HANDLE t = CreateThread(NULL, 0, osa_sigev_thread, s, 0, NULL);
    if (t) CloseHandle(t);
    fprintf(stderr, "[win] %s = event %s\n", sig == SIGUSR1 ? "SIGUSR1" : sig == SIGUSR2 ? "SIGUSR2" : "signal", n);
}

/* §wbox — OSA_PIDFILE: every process of the run (each re-exec is a new one) writes its pid there at start */
__attribute__((constructor)) static void osa_pidfile(void)
{
    char f[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("OSA_PIDFILE", f, sizeof f);
    if (!n || n >= sizeof f) return;
    HANDLE h = CreateFileA(f, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    char b[24]; DWORD w; int l = snprintf(b, sizeof b, "%lu\n", (unsigned long)GetCurrentProcessId());
    WriteFile(h, b, (DWORD)l, &w, NULL);
    CloseHandle(h);
}

/* the new process (host/sdl_fb.c, once its window is shown): the one that started it may end now */
void osa_win_ready(void)
{
    char v[16], ev[48];
    if (!GetEnvironmentVariableA("OSA_WIN_PARENT", v, sizeof v) || !*v) return;
    SetEnvironmentVariableA("OSA_WIN_PARENT", NULL);
    _putenv_s("OSA_WIN_PARENT", "");
    snprintf(ev, sizeof ev, "Local\\osa-ready-%s", v);
    HANDLE h = OpenEventA(EVENT_MODIFY_STATE, FALSE, ev);
    if (h) { SetEvent(h); CloseHandle(h); }
}

/* §win-snap — a snapped window is an ordinary one to SDL (no flag); IsWindowArranged (Windows 10 1903+) tells */
int osa_win_arranged(struct SDL_Window *w)
{
    static BOOL (WINAPI *arr)(HWND);
    static int looked;
    if (!looked) { looked = 1; arr = (BOOL (WINAPI *)(HWND))(void *)GetProcAddress(GetModuleHandleA("user32.dll"), "IsWindowArranged"); }
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    return arr && SDL_GetWindowWMInfo(w, &wm) && arr(wm.info.win.window);
}

/* ---- memory: anonymous mappings = VirtualAlloc; a file mapping = CreateFileMapping (whole-file views) ---- */
static DWORD prot_of(int prot)
{
    if (prot & PROT_EXEC) return prot & PROT_WRITE ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    if (prot & PROT_WRITE) return PAGE_READWRITE;
    if (prot & PROT_READ) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

/* Anonymous mappings keep Linux's meaning (박스 러너 0b · §arena-va 가 처음 밟았다):
 *   PROT_NONE           = address space only (MEM_RESERVE) — Linux reserves a 2 GB+ JIT arena this way; committing it
 *                         charged the pagefile for all of it.
 *   MAP_FIXED inside a reservation of ours = commit that range as fresh zero pages (decommit first if it was committed —
 *                         Linux MAP_FIXED replaces the old pages).  Elsewhere MAP_FIXED = a new allocation at exactly `a`.
 *   mprotect / munmap   = below: commit on first non-NONE protection · a part of an allocation is decommitted. */
static int in_private_alloc(void *a, size_t n)
{
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(a, &mi, sizeof mi) || mi.State == MEM_FREE || mi.Type != MEM_PRIVATE) return 0;
    MEMORY_BASIC_INFORMATION me;
    if (!VirtualQuery((char *)a + n - 1, &me, sizeof me)) return 0;
    return me.State != MEM_FREE && me.AllocationBase == mi.AllocationBase;   /* the whole range in one allocation */
}

/* §win-huge — MAP_HUGETLB = large pages (MEM_LARGE_PAGES), which need «Lock pages in memory» (SeLockMemoryPrivilege) in
 * the token.  Without it the answer is Linux's empty hugetlb pool: ENOMEM (§tab-huge then keeps 4 KB pages). */
static int huge_ok(void)
{
    static int ok = -1;
    if (ok >= 0) return ok;
    ok = 0;
    HANDLE t; TOKEN_PRIVILEGES tp = { .PrivilegeCount = 1 };
    if (GetLargePageMinimum() && OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) {
        if (LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid)) {
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            ok = AdjustTokenPrivileges(t, FALSE, &tp, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
        }
        CloseHandle(t);
    }
    return ok;
}

/* §win-low2g — Linux MAP_32BIT: somewhere in the low 2 GB (the JIT's abs32 tables · DESIGN-CHAIN §8).  Windows has no such
 * flag, so walk the free regions below 2 GB (64 KB allocation granularity) and take the first that fits. */
static void *low2g_alloc(size_t n, DWORD how, DWORD prot)
{
    const uintptr_t lim = 0x80000000u, gran = 0x10000u;
    MEMORY_BASIC_INFORMATION mi;
    for (uintptr_t q = gran; q < lim && VirtualQuery((void *)q, &mi, sizeof mi); q = (uintptr_t)mi.BaseAddress + mi.RegionSize) {
        if (mi.State != MEM_FREE) continue;
        uintptr_t b = ((uintptr_t)mi.BaseAddress + gran - 1) & ~(gran - 1), e = (uintptr_t)mi.BaseAddress + mi.RegionSize;
        if (e > lim) e = lim;
        if (b + n > e || b + n < b) continue;
        void *p = VirtualAlloc((void *)b, n, how, prot);
        if (p) return p;
    }
    return NULL;
}

void *osa_mmap(void *a, size_t n, int prot, int fl, int fd, long long off)
{
    if (fl & MAP_ANONYMOUS) {
        void *p;
        if (fl & MAP_HUGETLB) {                                                 /* §win-huge */
            const size_t lp = GetLargePageMinimum();
            if (!huge_ok() || !lp || (n % lp) || ((uintptr_t)a % lp)) { errno = ENOMEM; return MAP_FAILED; }
            p = VirtualAlloc((fl & (MAP_FIXED | MAP_FIXED_NOREPLACE)) ? a : NULL, n, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, prot_of(prot));
            if (!p) { errno = GetLastError() == ERROR_INVALID_ADDRESS ? EEXIST : ENOMEM; return MAP_FAILED; }
            return p;
        }
        if (fl & MAP_FIXED_NOREPLACE) {                                         /* exactly at `a`, never over what is there */
            p = VirtualAlloc(a, n, prot == PROT_NONE ? MEM_RESERVE : MEM_RESERVE | MEM_COMMIT, prot_of(prot));
            if (!p) { errno = EEXIST; return MAP_FAILED; }
            return p;
        }
        if ((fl & MAP_FIXED) && in_private_alloc(a, n)) {
            VirtualFree(a, n, MEM_DECOMMIT);                                    /* MAP_FIXED = fresh zero pages */
            p = prot == PROT_NONE ? a : VirtualAlloc(a, n, MEM_COMMIT, prot_of(prot));
            if (p != a) { errno = ENOMEM; return MAP_FAILED; }
            return p;
        }
        DWORD how = prot == PROT_NONE ? MEM_RESERVE : MEM_RESERVE | MEM_COMMIT;
        if ((fl & MAP_32BIT) && !(fl & MAP_FIXED)) {                            /* §win-low2g */
            p = low2g_alloc(n, how, prot_of(prot));
            if (!p) { errno = ENOMEM; return MAP_FAILED; }
            return p;
        }
        /* §win-low2g — everything else top-down, as Linux places mmap high: VirtualAlloc(NULL) fills from the bottom, so
         * guest RAM · BAR backings took the low 2 GB and the MAP_32BIT tables (§abs32) found no room there (XP 512 MB +
         * Glide PT 256 MB: the JIT block table landed at 0x84000000 → the native driver stayed off). */
        p = (fl & MAP_FIXED) ? VirtualAlloc(a, n, how, prot_of(prot))
                             : VirtualAlloc(NULL, n, how | MEM_TOP_DOWN, prot_of(prot));   /* a hint is not kept (as before) */
        if (!p) { errno = ENOMEM; return MAP_FAILED; }
        return p;
    }
    HANDLE m = CreateFileMappingA(fh(fd), NULL, (prot & PROT_WRITE) ? PAGE_READWRITE : PAGE_READONLY, 0, 0, NULL);
    if (!m) { errno = EACCES; return MAP_FAILED; }
    void *p = MapViewOfFile(m, (prot & PROT_WRITE) ? (fl & MAP_PRIVATE ? FILE_MAP_COPY : FILE_MAP_WRITE) : FILE_MAP_READ,
                            (DWORD)(off >> 32), (DWORD)off, n);
    CloseHandle(m);
    if (!p) { errno = ENOMEM; return MAP_FAILED; }
    return p;
}

int osa_munmap(void *a, size_t n)
{
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(a, &mi, sizeof mi)) { errno = EINVAL; return -1; }
    if (mi.Type == MEM_MAPPED) return UnmapViewOfFile(a) ? 0 : -1;
    if (a == mi.AllocationBase) {                       /* the whole allocation → release; less of it → decommit only */
        size_t whole = 0;
        for (char *q = a; VirtualQuery(q, &mi, sizeof mi) && mi.AllocationBase == a; q += mi.RegionSize) whole += mi.RegionSize;
        if (n >= whole) return VirtualFree(a, 0, MEM_RELEASE) ? 0 : -1;
    }
    return VirtualFree(a, n, MEM_DECOMMIT) ? 0 : -1;    /* a part: the address space stays reserved (Linux would free it) */
}

int osa_mprotect(void *a, size_t n, int prot)
{
    DWORD old;
    if (VirtualProtect(a, n, prot_of(prot), &old)) return 0;
    /* reserved-only pages (a PROT_NONE mapping): the first real protection commits them */
    if (in_private_alloc(a, n)) {
        if (prot == PROT_NONE) return 0;                /* reserved-only is already «no access» */
        if (VirtualAlloc(a, n, MEM_COMMIT, prot_of(prot)) == a) return 0;
    }
    errno = EACCES; return -1;
}

/* poll: the Manager waits on nothing but time (the box runner's device fds are its own business) */
int osa_poll(struct pollfd *f, nfds_t n, int ms)
{
    for (nfds_t i = 0; i < n; i++) f[i].revents = 0;
    if (ms > 0) Sleep((DWORD)ms);
    return 0;
}

int osa_statvfs(const char *p, struct statvfs *s)
{
    ULARGE_INTEGER avail, total, freeb;
    char root[MAX_PATH];
    memset(s, 0, sizeof *s);
    if (!GetVolumePathNameA(p, root, MAX_PATH) || !GetDiskFreeSpaceExA(root, &avail, &total, &freeb)) { errno = ENOENT; return -1; }
    s->f_bsize = s->f_frsize = 4096;
    s->f_blocks = total.QuadPart / 4096;
    s->f_bfree = freeb.QuadPart / 4096;
    s->f_bavail = avail.QuadPart / 4096;
    s->f_namemax = 255;
    /* §image-fill — f_type as Linux's statfs gives it, for the one question asked of it (manager_create.c): can a file on
     * this volume have holes?  NTFS · ReFS can (osa_ftruncate marks it sparse): 0, as before.  FAT · exFAT cannot — a first
     * write far past the written part fills everything up to it — so they get Linux's magic numbers (FAT 4d44h · exFAT
     * 2011BAB0h), and any other volume without sparse files is told exFAT's (= «no holes, not FAT»). */
    DWORD fl = 0;
    char fs[MAX_PATH + 1] = "";
    if (GetVolumeInformationA(root, NULL, 0, NULL, NULL, &fl, fs, sizeof fs) && !(fl & 0x00000040 /* FILE_SUPPORTS_SPARSE_FILES */))
        s->f_type = !_strnicmp(fs, "FAT", 3) ? 0x4d44UL : 0x2011BAB0UL;
    return 0;
}

static char g_dlerr[128];
void *osa_dlopen(const char *f, int fl)
{
    (void)fl;
    HMODULE h = f ? LoadLibraryA(f) : GetModuleHandleA(NULL);
    if (!h) snprintf(g_dlerr, sizeof g_dlerr, "%s: cannot load (error %lu)", f ? f : "(self)", GetLastError());
    return h;
}
void *osa_dlsym(void *h, const char *s)
{
    void *p = (void *)GetProcAddress(h ? (HMODULE)h : GetModuleHandleA(NULL), s);
    if (!p) snprintf(g_dlerr, sizeof g_dlerr, "%s: not found", s);
    return p;
}
int osa_dlclose(void *h) { return h && FreeLibrary((HMODULE)h) ? 0 : -1; }
const char *osa_dlerror(void) { return g_dlerr[0] ? g_dlerr : NULL; }
#endif

long osa_sysconf(int name)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (name == _SC_NPROCESSORS_ONLN) return (long)si.dwNumberOfProcessors;
    if (name == _SC_PAGESIZE) return (long)si.dwPageSize;
    errno = EINVAL;
    return -1;
}

/* ---- §win-clock (compat.h) — clock_gettime on the TSC ----------------------------------------------------------------
 * Calibrated once, before main (a constructor), against QPC over 50 ms of spinning: ~2 ppm against QPC (its 100 ns tick
 * over 50 ms).  Assumes an invariant TSC that agrees across cores (every CPU this runs on has one; Windows itself relies
 * on it for QPC on such hosts).  ns = mono0 + (tsc − tsc0) · mul >> 32, 128-bit product (no overflow for centuries). */
#undef clock_gettime
static uint64_t g_ck_tsc0, g_ck_mono0, g_ck_real0, g_ck_mul;
static int      g_ck_on;
static inline uint64_t ck_rdtsc(void) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
__attribute__((constructor)) static void osa_clock_init(void)
{
    const char *e = getenv("OSA_CLOCK");
    if (e && !strcmp(e, "qpc")) return;
    LARGE_INTEGER f, q0, q1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0);
    uint64_t t0 = ck_rdtsc();
    do QueryPerformanceCounter(&q1); while ((q1.QuadPart - q0.QuadPart) * 1000 < f.QuadPart * 50);   /* 50 ms */
    uint64_t t1 = ck_rdtsc();
    double ns = (double)(q1.QuadPart - q0.QuadPart) * 1e9 / (double)f.QuadPart;
    if (t1 <= t0 || ns <= 0) return;                     /* no usable TSC: winpthreads' stays */
    g_ck_mul = (uint64_t)(ns / (double)(t1 - t0) * 4294967296.0);
    struct timespec m, r;
    clock_gettime(CLOCK_MONOTONIC, &m);                  /* winpthreads' — the epochs stay theirs */
    clock_gettime(CLOCK_REALTIME, &r);
    g_ck_tsc0 = ck_rdtsc();
    g_ck_mono0 = (uint64_t)m.tv_sec * 1000000000ull + (uint64_t)m.tv_nsec;
    g_ck_real0 = (uint64_t)r.tv_sec * 1000000000ull + (uint64_t)r.tv_nsec;
    g_ck_on = 1;
}
int osa_clock_gettime(int clk, struct timespec *ts)
{
    if (!g_ck_on || (clk != CLOCK_MONOTONIC && clk != CLOCK_REALTIME)) return clock_gettime((clockid_t)clk, ts);
    uint64_t d = (uint64_t)(((unsigned __int128)(ck_rdtsc() - g_ck_tsc0) * g_ck_mul) >> 32);
    uint64_t ns = (clk == CLOCK_MONOTONIC ? g_ck_mono0 : g_ck_real0) + d;
    ts->tv_sec = (time_t)(ns / 1000000000ull);
    ts->tv_nsec = (long)(ns % 1000000000ull);
    return 0;
}

/* §hyb-sum — PC 전체 CPU 시간 (바쁨 · 전체, 100 ns · 모든 코어의 합).  커널 시간에는 쉼이 들어 있다. */
int osa_host_cpu_times(unsigned long long *busy, unsigned long long *all)
{
    FILETIME i, k, u;
    if (!GetSystemTimes(&i, &k, &u)) return -1;
#define FT64(f) (((unsigned long long)(f).dwHighDateTime << 32) | (f).dwLowDateTime)
    *all = FT64(k) + FT64(u); *busy = *all - FT64(i);
#undef FT64
    return 0;
}
