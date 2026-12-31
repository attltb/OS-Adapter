/*
 * host/kmsg.c — the Linux kernel's own messages in the Host Log (bare metal).
 *
 * The kernel finds the monitors, the disks and the USB devices, and it is the one that says when one of them fails; there is
 * no console to read that on, so a thread copies /dev/kmsg into the log (LOG_SRC_KERNEL: its own colour).
 *
 * What is copied, for the whole life of the program and in the order it happens:
 *   - every warning and error of the kernel, whatever it is about.  A line does not say which machine caused it, so every
 *     program that runs has it;
 *   - what the kernel says of the display, at any level: a second monitor that goes dark is explained by nothing else;
 *   - DBG_CLASSES=KMSG: everything, without a limit (a silent gap in the filtered lines may be the kernel at work).
 * From where: the messages of the computer's start are one long list that has nothing to do with a machine started an hour
 * later, so only ONE log has them — that of the first program, which writes its folder's name to KMSG_HOME.  The others say
 * whose log it is and begin with the start of their own process.  That time stays the same over a machine's reset (execv), so
 * the new log still has all of this run; and a program of the same folder starts HOSTLOG.TXT anew, so it copies the list again.
 * A flood (a dying disk says the same thing for ever): KIND_MAX lines a minute that differ only in their numbers, and
 * ALL_MAX lines a minute altogether; how many were left out is said.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "host/kmsg.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"

#define KMSG_HOME "/run/os-adapter/kernel-log"
#define WINDOW_MS 60000
#define KIND_MAX  5
#define ALL_MAX   400
#define KINDS     64

static struct { UINT32 hash; int seen; char text[100]; } g_kind[KINDS];
static int  g_nkind, g_lines, g_left_out;
static long g_window;                                /* when this minute began (the kernel's clock) */

static void say(const char *line)                    /* one line, not mixed with another thread's */
{
    serial_log_lock();
    serial_print_src(LOG_SRC_KERNEL, "[kernel] ");
    serial_print_src(LOG_SRC_KERNEL, line);
    serial_print_src(LOG_SRC_KERNEL, "\n");
    serial_log_unlock();
}

static int about_display(const char *m)
{
    static const char *const w[] = { "drm", "amdgpu", "efifb", "simple", "fb0", "i915", "nouveau", "EDID", "Console", "HDMI",
                                     "DP-", "eDP", "radeon", "bochs", "osa-init" /* appliance-init's boot times */ };
    for (size_t i = 0; i < sizeof w / sizeof *w; i++) if (strstr(m, w[i])) return 1;
    return 0;
}

static void window_end(void)
{
    char b[200];
    for (int i = 0; i < g_nkind; i++)
        if (g_kind[i].seen > KIND_MAX) {
            snprintf(b, sizeof b, "(%d more like \"%s\")", g_kind[i].seen - KIND_MAX, g_kind[i].text);
            say(b);
        }
    if (g_left_out) { snprintf(b, sizeof b, "(%d more lines left out)", g_left_out); say(b); }
    g_nkind = g_lines = g_left_out = 0;
}

static int same_kind_too_often(const char *m)
{
    UINT32 h = 2166136261u;
    for (const char *p = m; *p; p++) if (*p < '0' || *p > '9') h = (h ^ (UINT8)*p) * 16777619u;
    int i = 0;
    while (i < g_nkind && g_kind[i].hash != h) i++;
    if (i == g_nkind) {
        if (g_nkind == KINDS) return 0;              /* (ALL_MAX still holds) */
        g_kind[g_nkind].hash = h;
        g_kind[g_nkind].seen = 0;
        snprintf(g_kind[g_nkind++].text, sizeof g_kind[0].text, "%.99s", m);
    }
    return ++g_kind[i].seen > KIND_MAX;
}

/* The kernel writes a byte that is not printable ASCII (a line end inside a message, UTF-8) as \\xNN. */
static void unescape(char *m)
{
    char *o = m;
    for (unsigned v; *m; ) {
        if (m[0] == '\\' && m[1] == 'x' && isxdigit((unsigned char)m[2]) && isxdigit((unsigned char)m[3]) && sscanf(m + 2, "%2x", &v) == 1) {
            *o++ = v < 32 ? ' ' : (char)v;
            m += 4;
        } else *o++ = *m++;
    }
    *o = 0;
}

/* A record = "priority,number,microseconds,flags;text\n…" */
static void record(char *r, long from_ms)
{
    char *m = strchr(r, ';');
    unsigned pri;
    unsigned long long us;
    if (!m || sscanf(r, "%u,%*u,%llu", &pri, &us) != 2) return;
    const long ms = (long)(us / 1000);
    if (ms < from_ms) return;
    m++;
    m[strcspn(m, "\n")] = 0;
    unescape(m);
    const int all = debug_class_is_on(DBG_CLS_KMSG), level = (int)(pri & 7);
    const int problem = pri >> 3 == 0 && level <= 4; /* (facility 0 = the kernel itself, not a program that writes there) */
    if (!all && !problem && !about_display(m)) return;
    if (ms - g_window >= WINDOW_MS) { window_end(); g_window = ms; }
    if (!all) {
        if (problem && same_kind_too_often(m)) return;
        if (g_lines >= ALL_MAX) { g_left_out++; return; }
    }
    g_lines++;
    char b[1100];
    snprintf(b, sizeof b, "k=%ld ms%s | %.1000s", ms, !problem ? "" : level <= 3 ? " ERROR" : " warning", m);
    say(b);
}

static long own_start_ms(void)                       /* on the kernel's clock */
{
    char b[1024];
    unsigned long long t = 0;
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return 0;
    const size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    const char *c = strrchr(b, ')');
    if (!c || sscanf(c + 1, " %*c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu", &t) != 1) return 0;
    const long ms = (long)(t * 1000 / (unsigned long long)sysconf(_SC_CLK_TCK));
    return ms > 500 ? ms - 500 : 0;                  /* (the two clocks may be a little apart) */
}

/* 1 = this program's log has the messages of the computer's start · 0 = `who`'s */
static int home(char *who, size_t cap)
{
    const char *m = getenv("OSA_MACHINE");
    char me[300];
    if (!getenv("OSA_APPLIANCE")) return 1;
    if (getenv("OSA_MANAGER")) snprintf(me, sizeof me, "manager");
    else                       snprintf(me, sizeof me, "machines/%.280s", m ? m : "");
    int fd = open(KMSG_HOME, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd >= 0) {
        if (write(fd, me, strlen(me)) < 0) { /* the next program finds no name: it copies the list too */ }
        close(fd);
        return 1;
    }
    fd = open(KMSG_HOME, O_RDONLY | O_CLOEXEC);
    const ssize_t n = fd >= 0 ? read(fd, who, cap - 1) : 0;
    if (fd >= 0) close(fd);
    if (n <= 0) return 1;
    who[n] = 0;
    return !strcmp(who, me);
}

static void *kmsg_main(void *arg)
{
    const int fd = (int)(intptr_t)arg;
    char r[8192], who[300] = "", b[500];
    const int first = home(who, sizeof who);
    const long from = first ? 0 : own_start_ms();
    if (!first) {
        snprintf(b, sizeof b, "the messages of this computer's start are in %s/HOSTLOG.TXT; here: what the kernel says from now on (any machine may be the cause)", who);
        say(b);
    }
    g_window = from;
    for (;;) {
        const ssize_t n = read(fd, r, sizeof r - 1);
        if (n > 0) { r[n] = 0; record(r, from); continue; }
        if (n < 0 && (errno == EINTR || errno == EPIPE)) continue;       /* EPIPE: we were too slow, the oldest ones are gone */
        if (n == 0 || errno != EAGAIN) break;
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int pending = g_left_out;
        for (int i = 0; i < g_nkind; i++) pending |= g_kind[i].seen > KIND_MAX;
        if (poll(&p, 1, pending ? WINDOW_MS : -1) == 0) window_end();    /* it has gone quiet: say what was left out */
    }
    snprintf(b, sizeof b, "no more kernel messages: %s", strerror(errno));
    say(b);
    close(fd);
    return NULL;
}

void kmsg_start(void)
{
    static int once;
    pthread_t th;
    if (once) return;
    once = 1;
    const int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { say("(no /dev/kmsg)"); return; }
    if (pthread_create(&th, NULL, kmsg_main, (void *)(intptr_t)fd) != 0) { close(fd); say("(no thread to read it)"); return; }
    pthread_setname_np(th, "osa-kmsg");
    pthread_detach(th);
}
