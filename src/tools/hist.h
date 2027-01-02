#pragma once
#include <efi.h>
/*
 * hist.h — what is worth knowing afterwards and too much (or too early) for the log (§hist · 2027-01-02 user).
 *
 * Always on.  A ring per kind, so a flood of one never pushes the others out; the same thing again within 2 s is counted
 * in the same entry (times · the worst value).  Only rare things come here: never a guest's ordinary port access or block.
 * Any thread, no syscall, no wait: two threads at one ring at once → one entry is dropped and counted.
 * Read: the console's `hist` · HIST-*.TXT · FZnn_HIST.TXT · the log at the end of a run.  The engine switches and the load
 * record are tools/hyb_meter.c's, on the same clock.
 */
typedef enum {
    HIST_VIDEO,     /* a width · b height */
    HIST_SOUND,     /* a = 0 the host's sound ran dry · 1 a new SB stream: b = rate | bits << 20 | stereo << 26 | recording << 27 */
    HIST_TIMER,     /* a = IRQ0 per second, as the guest set it */
    HIST_DISK,      /* slow or failed: a = BIOS drive (0x100 = CD) | write << 12 | failed << 13 · b LBA · c ms · d sectors */
    HIST_LATE,      /* a = 0 the timer thread · 1 the virtual CPU came late · c ms */
    HIST_STATE,     /* a = HIST_ST_* */
    HIST_FAULT,     /* a = vector | mode << 8 (0 real · 1 protected, ring 3) · b EIP · c CS · d error code, #PF: the address */
    HIST_KINDS
} hist_kind_t;
enum { HIST_ST_PAUSE = 0 /* c ms */, HIST_ST_SAVE /* b KB · c ms */, HIST_ST_LOAD, HIST_ST_FLOPPY /* b slot << 1 | in */, HIST_ST_CD, HIST_ST_SPEED /* b MHz */, HIST_ST_FF /* b × */ };
#define HIST_LATE_MS 20u
#define HIST_DISK_MS 50u

void   hist_start(void);                       /* the clock starts (the TSC is calibrated) */
UINT64 hist_us(void);                          /* since then, paused time left out */
void   hist_ev(hist_kind_t k, UINT32 a, UINT32 b, UINT32 c, UINT32 d);
void   hist_timer_rate(UINT64 per_sec);        /* HIST_TIMER, only when it really changed */

/* put = one line, ASCII, no newline.  kind = −1: all, merged by time. */
void hist_events(void (*put)(const char *), int kind, UINT32 max);
void hist_events_sum(void (*put)(const char *));
int  hist_kind_by_name(const char *name);      /* −1 = none */
