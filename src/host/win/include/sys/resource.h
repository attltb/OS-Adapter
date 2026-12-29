/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
#include <sys/time.h>
struct rusage { struct timeval ru_utime, ru_stime; long ru_maxrss, ru_minflt, ru_majflt, ru_nvcsw, ru_nivcsw; };
#define RUSAGE_SELF 0
#define RUSAGE_THREAD 1
#define PRIO_PROCESS 0
int osa_getrusage(int who, struct rusage *u);
#define getrusage(w, u) osa_getrusage((w), (u))
#define setpriority(w, i, p) (0)
#define getpriority(w, i) (0)
struct rlimit { unsigned long long rlim_cur, rlim_max; };
#define RLIMIT_NOFILE 7
#define RLIMIT_MEMLOCK 8
#define getrlimit(r, l) ((l)->rlim_cur = (l)->rlim_max = 1024, 0)
#define setrlimit(r, l) (0)
