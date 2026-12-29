/*
 * pcspkr.c — this computer's own PC speaker, through Linux's input layer.
 *
 * The kernel's pcspkr driver (and its platform equivalents) registers an input
 * device that accepts EV_SND / SND_TONE: write a frequency, the speaker sounds;
 * write 0, it stops.  That is the Linux API line (CLAUDE.md) — we never touch
 * port 61h or the host 8254 ourselves.
 *
 * Used by the guest PC speaker's «Host PIT» path (guest/sound/pcspk.c): the guest
 * model still runs in full (port 61h, CH2 counting, read-back), only the tone it
 * produces is sent here instead of into the audio mixer.  A tone is all such a
 * speaker can make — the square wave of a mode-3 CH2 — so PWM-style digitised
 * sound through the speaker is not reproduced on this path (the Audio Mixer path
 * does that).  2026-11-18 (DESIGN-SETUP-LAYOUT.md §3.3).
 */

#include "host/pcspkr.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int      g_fd = -2;          /* -2 = not looked yet · -1 = none */
static unsigned g_last_hz = ~0u;

#define BITS_LONG (8 * sizeof(long))
static int test_bit(unsigned bit, const unsigned long *a)
{
    return (a[bit / BITS_LONG] >> (bit % BITS_LONG)) & 1;
}

static void find(void)
{
    if (g_fd != -2) return;
    g_fd = -1;
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "event", 5) != 0) continue;
        char path[64];
        snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long ev[(EV_MAX + BITS_LONG) / BITS_LONG] = { 0 };
        unsigned long snd[(SND_MAX + BITS_LONG) / BITS_LONG] = { 0 };
        if (ioctl(fd, EVIOCGBIT(0, sizeof ev), ev) >= 0 && test_bit(EV_SND, ev) &&
            ioctl(fd, EVIOCGBIT(EV_SND, sizeof snd), snd) >= 0 && test_bit(SND_TONE, snd)) {
            char name[64] = "";
            (void)ioctl(fd, EVIOCGNAME(sizeof name), name);
            fprintf(stderr, "[pcspkr] host speaker: %s (%s)\n", path, name);
            g_fd = fd;
            break;
        }
        close(fd);
    }
    closedir(d);
}

int host_pcspkr_present(void)
{
    find();
    return g_fd >= 0;
}

void host_pcspkr_tone(unsigned hz)
{
    find();
    if (g_fd < 0 || hz == g_last_hz) return;
    g_last_hz = hz;
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type  = EV_SND;
    ev.code  = SND_TONE;
    ev.value = (int)hz;
    if (write(g_fd, &ev, sizeof ev) < 0) { /* best effort — a lost beep is not worth a log line */ }
}
