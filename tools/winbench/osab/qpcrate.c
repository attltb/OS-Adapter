/*
 * qpcrate.c — QPCRATE.EXE: what one QueryPerformanceCounter costs in a Windows guest (BENCH-COMPARISON §exit-cost).
 *
 * On an ACPI HAL the performance counter is the PM timer port, so one call = one system call + PM timer read(s),
 * and each read is a VM exit to the VMM.  GetProcessTimes is a system call that touches no device — the difference
 * is what the port reads cost.  Each loop runs ~5 s of GetTickCount; prints calls and ns per call.
 * Build: i686-w64-mingw32-gcc -O2 -s -o scen/xp-extra/QPCRATE.EXE qpcrate.c (copied to the scenario disk with every XP scenario)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void loop(const char *name, int which, DWORD ms)
{
    LARGE_INTEGER q; FILETIME a, b, c, d;
    DWORD t0 = GetTickCount(), t;
    unsigned long n = 0;
    HANDLE p = GetCurrentProcess();
    while (GetTickCount() == t0) ;
    t0 = GetTickCount();
    do {
        int k;
        for (k = 0; k < 1000; k++) {
            if (which) QueryPerformanceCounter(&q); else GetProcessTimes(p, &a, &b, &c, &d);
        }
        n += 1000;
        t = GetTickCount() - t0;
    } while (t < ms);
    printf("%s calls=%lu ms=%lu ns=%.0f\n", name, n, (unsigned long)t, t * 1e6 / (double)n);
    fflush(stdout);
}

/* QPCRATE            = syscall · qpc · syscall · qpc, 5 s each
 * QPCRATE qpc <s>    = qpc only for <s> seconds (for sampling the VMM from the host) */
int main(int argc, char **argv)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    printf("qpf=%lu\n", (unsigned long)f.QuadPart);
    if (argc > 2 && !strcmp(argv[1], "qpc")) { loop("qpc", 1, (DWORD)atoi(argv[2]) * 1000u); return 0; }
    loop("syscall", 0, 5000);
    loop("qpc", 1, 5000);
    loop("syscall", 0, 5000);
    loop("qpc", 1, 5000);
    return 0;
}
