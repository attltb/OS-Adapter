#ifndef HOST_MONO_WAIT_H
#define HOST_MONO_WAIT_H

/*
 * mono_wait.h — a bounded wait is an amount of time, not a time of day.  pthread_cond_timedwait / sem_timedwait take
 * a CLOCK_REALTIME deadline: the clock set back nine hours makes a 50 ms wait nine hours long.  The appliance sets
 * its clock while running (config/host_clock.h), a desktop's may step too.  These wait on the monotonic clock.
 */

#include <pthread.h>
#include <semaphore.h>
#include <time.h>

#ifdef __linux__
#define MONO_WAIT_CLOCK CLOCK_MONOTONIC
/* glibc 2.30 — declared here too: not every file that waits is built with _GNU_SOURCE */
extern int pthread_cond_clockwait(pthread_cond_t *, pthread_mutex_t *, clockid_t, const struct timespec *);
extern int sem_clockwait(sem_t *, clockid_t, const struct timespec *);
#else
#define MONO_WAIT_CLOCK CLOCK_REALTIME          /* winpthreads has no other */
#define pthread_cond_clockwait(c, m, k, t) pthread_cond_timedwait((c), (m), (t))
#define sem_clockwait(s, k, t)             sem_timedwait((s), (t))
#endif

static inline struct timespec mono_deadline(long ms)
{
    struct timespec t;
    clock_gettime(MONO_WAIT_CLOCK, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    return t;
}

static inline int cond_wait_until(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *t)
{
    return pthread_cond_clockwait(c, m, MONO_WAIT_CLOCK, t);
}

static inline int sem_wait_until(sem_t *s, const struct timespec *t) { return sem_clockwait(s, MONO_WAIT_CLOCK, t); }

#endif /* HOST_MONO_WAIT_H */
