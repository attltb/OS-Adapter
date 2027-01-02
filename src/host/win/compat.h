/*
 * host/win/compat.h — the POSIX the VMM sources expect, on Windows (mingw-w64 · ucrt).
 * Force-included into every VMM object of the Windows build (tools/win-vmm-build.sh): -include src/host/win/compat.h.
 * DESIGN: docs/platform/DESIGN-WINDOWS-PORT.md.
 *
 * Declarations only — <windows.h> stays out of the VMM's own sources (its macros — IN · OUT · ERROR · near ·
 * far · interface · TRUE/FALSE — fight the UEFI-type shims); compat.c implements these with Win32.
 * Semantics are «enough for the Manager» (OSA_MANAGER · §setup-novm): file I/O, time, memory, env.  What only a
 * RUNNING machine needs (fork/exec, signals, poll on devices) fails cleanly (ENOSYS) — the box runner's work.
 */
#ifndef OSA_WIN_COMPAT_H
#define OSA_WIN_COMPAT_H
#ifdef _WIN32

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <direct.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- open() flags Linux has and Windows does not ---- */
#ifndef O_CLOEXEC
#define O_CLOEXEC   0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW  0
#endif
#ifndef O_DIRECT
#define O_DIRECT    0
#endif
#ifndef O_SYNC
#define O_SYNC      0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK  0
#endif
#ifndef O_NOCTTY
#define O_NOCTTY    0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif
/* binary always: a raw disk image read in text mode would turn \r\n into \n */
#undef  O_RDONLY
#undef  O_WRONLY
#undef  O_RDWR
#define O_RDONLY (_O_RDONLY | _O_BINARY)
#define O_WRONLY (_O_WRONLY | _O_BINARY)
#define O_RDWR   (_O_RDWR | _O_BINARY)

/* ---- files ---- */
ssize_t osa_pread(int fd, void *buf, size_t n, int64_t off);
ssize_t osa_pwrite(int fd, const void *buf, size_t n, int64_t off);
#define pread(fd, b, n, o)  osa_pread((fd), (b), (n), (int64_t)(o))
#define pwrite(fd, b, n, o) osa_pwrite((fd), (b), (n), (int64_t)(o))
int osa_ftruncate(int fd, int64_t len);   /* §win-sparse — growing leaves a hole (Linux's meaning), no zeros written */
#define ftruncate(fd, n) osa_ftruncate((fd), (int64_t)(n))
int osa_fsync(int fd);
#define fsync(fd)     osa_fsync(fd)
/* §win-usleep — mingw's usleep is Sleep(us / 1000): any wait under 1 ms became Sleep(0), a spin.  The Voodoo host timer
 * thread's `usleep(200)` loop took a whole core (12-01 · 0.96 core of 4 — HYBRID audio starved).  A real sleep instead. */
int osa_usleep(unsigned int us);
#define usleep(us) osa_usleep((unsigned int)(us))
#define fdatasync(fd) osa_fsync(fd)
#define mkdir(p, ...) _mkdir(p)
char *osa_realpath(const char *p, char *out);
#define realpath(p, o) osa_realpath((p), (o))
int osa_symlink(const char *t, const char *l);
#define symlink(t, l) osa_symlink((t), (l))
ssize_t osa_readlink(const char *p, char *buf, size_t n);
#define readlink(p, b, n) osa_readlink((p), (b), (n))
#define lstat stat
#define fchmod(fd, m) (0)
#define chown(p, u, g) (0)
#define fchown(fd, u, g) (0)
#ifndef S_ISLNK
#define S_ISLNK(m) 0
#endif
#ifndef S_IFLNK
#define S_IFLNK 0
#endif

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
int osa_flock(int fd, int op);
#define flock(fd, op) osa_flock((fd), (op))
/* rename = POSIX: replaces an existing target (the CRT's fails then — every «write .tmp, rename» save kept the first file) */
int osa_rename(const char *from, const char *to);
#define rename(a, b) osa_rename((a), (b))

char *osa_strcasestr(const char *h, const char *n);
#define strcasestr(h, n) osa_strcasestr((h), (n))
int osa_posix_fallocate(int fd, int64_t off, int64_t len);
#define posix_fallocate(fd, o, l) osa_posix_fallocate((fd), (int64_t)(o), (int64_t)(l))
#define fallocate(fd, m, o, l) osa_posix_fallocate((fd), (int64_t)(o), (int64_t)(l))
/* no sparse-file seeking: lseek(SEEK_DATA) fails → the callers copy every byte */
#define SEEK_DATA 3
#define SEEK_HOLE 4
#define lseek(fd, o, w) _lseeki64((fd), (o), (w))

ssize_t osa_copy_file_range(int in, int64_t *oi, int out, int64_t *oo, size_t n, unsigned fl);
#define copy_file_range(i, oi, o, oo, n, f) (errno = ENOSYS, (ssize_t)-1)   /* the callers fall back to read/write */
#ifndef F_GETFD
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define FD_CLOEXEC 1
#endif
#define fcntl(fd, cmd, ...) (0)

/* ---- time ---- */
struct tm *osa_localtime_r(const time_t *t, struct tm *out);
struct tm *osa_gmtime_r(const time_t *t, struct tm *out);
#define localtime_r(t, o) osa_localtime_r((t), (o))
#define gmtime_r(t, o)    osa_gmtime_r((t), (o))
time_t osa_timegm(struct tm *t);
#define timegm(t) osa_timegm(t)

/* ---- environment · identity ---- */
int osa_setenv(const char *k, const char *v, int over);
int osa_unsetenv(const char *k);
#define setenv(k, v, o) osa_setenv((k), (v), (o))
#define unsetenv(k)     osa_unsetenv(k)
#define getuid()  0
#define geteuid() 0
#define getgid()  0

/* ---- memory ---- */
int osa_posix_memalign(void **p, size_t align, size_t n);
#define posix_memalign(p, a, n) osa_posix_memalign((p), (a), (n))

/* ---- threads ---- */
#ifndef PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP PTHREAD_RECURSIVE_MUTEX_INITIALIZER
#endif

/* ---- processes · signals: a running machine's (the box runner) — not the Manager's ---- */
typedef int sigset_t_osa;
#define sigset_t sigset_t_osa
typedef struct { int si_signo, si_code; void *si_addr; } siginfo_t;
struct sigaction { void (*sa_handler)(int); void (*sa_sigaction)(int, siginfo_t *, void *); sigset_t sa_mask; int sa_flags; };
#define SA_SIGINFO 4
#define SA_RESTART 0x10000000
#define SA_ONSTACK 0x08000000
#define SIGRTMIN 34
#define SIGUSR1 10
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGCHLD 17
#define SIGKILL 9
#define SIGHUP  1
#define SIGQUIT 3
#define SIGBUS  7
#define SIGTRAP 5
#define SIGSYS 31
#define SIGSTOP 19
#define SIGCONT 18
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG 23
#define SIGXCPU 24
#define SIGXFSZ 25
#define SIGVTALRM 26
#define SIGPROF 27
#define SIGWINCH 28
#define SIGIO 29
#define SIGPWR 30
#define SIGSTKFLT 16
#define SIGRTMAX 64
#define NSIG 65
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2
int osa_sigaction(int s, const struct sigaction *a, struct sigaction *o);
#define sigaction(s, a, o) osa_sigaction((s), (a), (o))
#define sigemptyset(s) (*(s) = 0, 0)
#define sigfillset(s)  (*(s) = ~0, 0)
#define sigaddset(s, n) (*(s) |= 1 << ((n) & 31), 0)
#define sigdelset(s, n) (*(s) &= ~(1 << ((n) & 31)), 0)
#define sigismember(s, n) ((*(s) >> ((n) & 31)) & 1)
#define pthread_sigmask(h, s, o) (0)
#define sigprocmask(h, s, o) (0)
int osa_kill(int pid, int sig);
#define kill(p, s) osa_kill((p), (s))
#define pthread_kill(t, s) (ENOSYS)
/* alarm + signal(SIGALRM) = a timer thread that calls the handler (the run-length watchdog · vmm_test.c); the signals the
 * CRT does not know (SIGALRM · SIGUSR1/2 …) are kept here — the others go to the CRT's signal() */
unsigned osa_alarm(unsigned s);
#define alarm(s) osa_alarm(s)
typedef void (*osa_sighandler_t)(int);
osa_sighandler_t osa_signal(int s, osa_sighandler_t h);
#define signal(s, h) osa_signal((s), (h))
int osa_fork(void);
#define fork() osa_fork()
int osa_waitpid(int pid, int *st, int opt);
#define waitpid(p, s, o) osa_waitpid((p), (s), (o))
int osa_pipe(int fd[2]);
#define pipe(f) osa_pipe(f)
int osa_execv(const char *p, char *const a[]);
#define execv(p, a)  osa_execv((p), (a))
#define execvp(p, a) osa_execv((p), (a))
#define execve(p, a, e) osa_execv((p), (a))
#define _SC_NPROCESSORS_ONLN 84
#define _SC_PAGESIZE 30
long osa_sysconf(int name);                       /* the two the VMM asks (tools/vidcap.c · cores) */
#define sysconf(n) osa_sysconf(n)
struct SDL_Window;
int  osa_win_arranged(struct SDL_Window *w);   /* §win-snap — Windows has it snapped (Win+Left … · snap layouts) */
void osa_win_ready(void);   /* the new process's window is up: the one before ends (host/win/compat.c execv) */
void osa_win_signal_event(int sig, const char *name, void (*fn)(int));   /* a «signal» from outside = the named event Local\<name>-<pid> (dev harness: shot · key) */
unsigned osa_win_start_machine(void);                     /* §multi (compat.c) */
int osa_win_true_path(const char *in, char *out, int cap);   /* §one-mgr (runreg_win.c) */
void osa_win_let_front(unsigned pid);                     /* §multi (runreg_win.c) */
unsigned long long osa_win_free_ram_mb(void);
/* §win-box (host/win/box_win.c — the Manager's box runner: ui_manager.c box_prepare) */
const char *osa_win_tool(const char *name);               /* <this exe's folder>\<name>, if it is there · NULL */
/* a helper that runs beside us (ui/mgr_install.c): its output as it comes (r > 0 bytes · 0 = it has ended · -1 = nothing now) ·
 * asked to stop (osa-install listens to an event of its own) · its exit code */
void *osa_win_job_start(char *const argv[]);
int   osa_win_job_read(void *job, char *b, size_t n);
void  osa_win_job_stop(void *job);
int   osa_win_job_end(void *job);
int  osa_win_run_capture(const char *exe, const char *args, char *out, size_t cap);   /* exit code · -1 */
int  osa_win_open_disk(const char *tool, const char *dev, char *ans, size_t cap);    /* 0: ans = «h=… v=…» · -1: ans = why */
void osa_win_close_handle(unsigned long long h);
/* a passthrough disk handed over through KVM_HOST_DISKS «…:h=<hex>» → a CRT fd (host/disk_enum.c) · its size */
int  osa_win_fd_from_handle(unsigned long long h);
unsigned long long osa_win_disk_bytes(int fd);           /* IOCTL_DISK_GET_LENGTH_INFO · 0 = not a disk */
int  osa_win_disk_info(int fd, char *model, size_t cap, int *usb);   /* STORAGE_DEVICE_DESCRIPTOR · 0 = ok */
int  osa_win_disk_query(int n, unsigned long long *bytes, int *gpt, unsigned *sig, unsigned char guid[16],
                        char *model, size_t cap, int *usb, int *system);   /* §win-pick · no read access needed */
/* §win-picker — the volumes Windows has mounted (a drive letter), for the box Picker (fs/volume.c): its root
 * «D:\» · file system · label · size · the partition's identity (GPT partition GUID · MBR disk signature + index)
 * and the disk it is on */
typedef struct {
    char root[64], fs[16], label[64], model[64];
    unsigned long long bytes;
    int gpt, pidx, disk, usb;
    unsigned char pguid[16];
    unsigned sig, serial;
    int whole;                                           /* §whole-vol: no partition table — serial names it */
} osa_win_vol_t;
int  osa_win_volumes(osa_win_vol_t *out, int max);

/* §win-clock — clock_gettime on the TSC (compat.c).  winpthreads' goes through QueryPerformanceCounter, and on a host
 * that runs on Hyper-V (WHPX on) QPC reads the hypervisor's reference-TSC page — which does not work inside our ring-0
 * runtime VM (DESIGN-WINDOWS-PORT §링 0 spike: the VM spun in ntdll's QPC loop).  The TSC does (the VP's TSC is set to
 * the host's at entry).  MONOTONIC = calibrated TSC · REALTIME = the wall clock at start + MONOTONIC · the CPU-time
 * clocks go to winpthreads as before.  OSA_CLOCK=qpc = winpthreads' for everything (comparison). */
int osa_clock_gettime(int clk, struct timespec *ts);
#define clock_gettime(c, ts) osa_clock_gettime((c), (ts))

#ifdef __cplusplus
}
#endif
#endif /* _WIN32 */
#endif
