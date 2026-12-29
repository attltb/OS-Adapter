/* mesapt_trace.h — the OpenGL pass-through's swap trace, the same in the VMM (glidept.c) and beside another VMM
 * (tools/glided/osa-glided.c) so that the two are measured alike.  Included by the file that has the OpenGL thread. */
#ifndef MESAPT_TRACE_H
#define MESAPT_TRACE_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "guest/glidept/mesapt_exec.h"

/* MESAPT_TRACE=<file> — one line per swap: when · since the last one · the host's share of it (this thread at work — the
 * guest waits for every call) · calls · the read-out (glReadPixels · all of it) · the longest single call and its FEnum. */
static FILE *g_mtrace;
static struct { uint64_t busy, maxns, last, t0; uint32_t calls, maxfn; } mt;
static uint64_t mtrace_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
static void mtrace_open(void)
{
    const char *tf = getenv("MESAPT_TRACE");
    if (!tf || !*tf || !(g_mtrace = fopen(tf, "w"))) return;
    setvbuf(g_mtrace, NULL, _IOFBF, 1 << 16);
    fprintf(g_mtrace, "# t_ms frame_ms host_ms calls readpixels_ms readout_ms maxcall_ms maxcall_fenum | fills: n KB ms × invalidate · unsync · the rest\n");
}
/* after a job: its time · its FEnum · the swaps so far */
static void mtrace_job(uint64_t ns, uint32_t fn, uint64_t now_swaps)
{
    mt.busy += ns; mt.calls++;
    if (ns > mt.maxns) { mt.maxns = ns; mt.maxfn = fn; }
    static uint64_t swaps;
    if (now_swaps == swaps) return;
    swaps = now_swaps;
    uint64_t t = mtrace_ns();
    if (!mt.t0) { mt.t0 = mt.last = t; }
    fprintf(g_mtrace, "%.3f %.3f %.3f %u %.3f %.3f %.3f %u", (double)(t - mt.t0) / 1e6, (double)(t - mt.last) / 1e6, (double)mt.busy / 1e6,
            mt.calls, (double)mesapt_read_ns / 1e6, (double)mesapt_out_ns / 1e6, (double)mt.maxns / 1e6, mt.maxfn);
    static bufo_stat_t b0[3];
    for (int k = 0; k < 3; k++) {
        const bufo_stat_t b = g_bufo_stat[k], a = b0[k];
        b0[k] = b;
        fprintf(g_mtrace, " %u %.0f %.3f", (unsigned)(b.n - a.n), (double)(b.bytes - a.bytes) / 1024, (double)(b.wait_ns - a.wait_ns + b.copy_ns - a.copy_ns) / 1e6);
    }
    fputc('\n', g_mtrace);
    mt.last = t; mt.busy = mt.maxns = 0; mt.calls = mt.maxfn = 0; mesapt_read_ns = mesapt_out_ns = 0;
}

#endif
