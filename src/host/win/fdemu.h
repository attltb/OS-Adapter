/*
 * host/win/fdemu.h — eventfd · timerfd as «fds» on Windows, for the few files that wait on them (force-included into
 * host/timer_timerfd.c · host/kvm_wait.c · host/sdl_input.c only — a global read/write macro would also rewrite the
 * device tables' r->read(…) calls).  The fake fds live in compat.c: an eventfd = a counter + a manual-reset event,
 * a timerfd = a high-resolution waitable timer; poll/ppoll wait on their handles (WaitForMultipleObjects).
 * Ordinary CRT fds pass straight through.  DESIGN: docs/platform/DESIGN-WINDOWS-PORT.md.
 */
#ifndef OSA_WIN_FDEMU_H
#define OSA_WIN_FDEMU_H
#include <poll.h>
#include <time.h>
#include <signal.h>

ssize_t osa_fd_read(int fd, void *b, size_t n);
ssize_t osa_fd_write(int fd, const void *b, size_t n);
int     osa_fd_close(int fd);
int     osa_ppoll(struct pollfd *f, nfds_t n, const struct timespec *ts, const void *mask);
#define read(fd, b, n)  osa_fd_read((fd), (b), (n))
#define write(fd, b, n) osa_fd_write((fd), (b), (n))
#define close(fd)       osa_fd_close(fd)
#undef poll
#define poll(f, n, ms)  osa_ppoll((f), (n), (ms) < 0 ? NULL : &(struct timespec){ (ms) / 1000, ((ms) % 1000) * 1000000L }, NULL)
#define ppoll(f, n, ts, m) osa_ppoll((f), (n), (ts), (m))

/* timerfd */
#define TFD_NONBLOCK 1
#define TFD_CLOEXEC 2
#define TFD_TIMER_ABSTIME 1
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
/* struct itimerspec: winpthreads' <time.h> has it */
int osa_timerfd_create(int clk, int fl);
int osa_timerfd_settime(int fd, int fl, const struct itimerspec *n, struct itimerspec *o);
#define timerfd_create(c, f) osa_timerfd_create((c), (f))
#define timerfd_settime(fd, f, n, o) osa_timerfd_settime((fd), (f), (n), (o))
void osa_timerfd_precise(int fd, int on);   /* §win-timer-spin (compat.c) */
void osa_thread_time_critical(void);

/* POSIX per-thread timers + signal waits: KVM_RUN preemption — no KVM here (timer_create fails → no preempt timer) */
typedef void *timer_t_osa;
#define timer_t timer_t_osa
struct sigevent { int sigev_notify, sigev_signo; union { int sival_int; void *sival_ptr; } sigev_value; struct { int _tid; } _sigev_un; };
#define SIGEV_SIGNAL 0
#define SIGEV_THREAD_ID 4
#define timer_create(c, e, t) (-1)
#define timer_settime(t, f, n, o) (-1)
#define sigtimedwait(s, i, t) (-1)
#define prctl(...) (0)
#define PR_SET_NAME 15
#define sched_setscheduler(p, pol, prm) (-1)
#ifndef SCHED_FIFO
#define SCHED_FIFO 1
#endif
#endif
