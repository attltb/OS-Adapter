/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
#include <time.h>
#define SYS_futex 202
#define SYS_gettid 186
long osa_syscall_futex(volatile void *addr, int op, unsigned val, const struct timespec *ts);
#define syscall(n, ...) osa_syscall_##n(__VA_ARGS__)
#define osa_syscall_SYS_futex(a, op, v, ts, ...) osa_syscall_futex((a), (op), (v), (ts))
__declspec(dllimport) unsigned long __stdcall GetCurrentThreadId(void);
#define osa_syscall_SYS_gettid() ((long)GetCurrentThreadId())
#define SYS_tgkill 234
void whpx_kick(void);                              /* host/win/whpx.c — the signal to the vCPU thread = WHvCancelRunVirtualProcessor */
#define osa_syscall_SYS_tgkill(...) (whpx_kick(), 0L)
