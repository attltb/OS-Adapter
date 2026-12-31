/*
 * host/cpu_share.c — §multi-cores: several machines on one computer — who gives way (both systems · cpu_pin.c · win/cpu_pin_win.c).
 *
 * Every machine's virtual CPU has a core of its own; all their other threads share what is left.  With four cores that is two
 * cores for two machines, and a 3D card alone has three busy threads: Quake II on Voodoo2 fell from 142 to 57 fps when a second
 * machine did the same (12-31 · six cores 145 → 90 · eight 145 → 136).
 *
 * So a machine in the back moves its other threads onto its own core while the front one needs the rest: 95 fps with four cores ·
 * 142 with six.  It still runs (its virtual CPU had a third of its core in that test), and as soon as the front one is light, or
 * there are enough cores for all, it has the shared ones again.  Two kinds of threads never move: the timer wheel, and the sound —
 * on bare metal the machine that has the sound card also mixes the others' sound (audio_mix.c).
 * Bare metal goes one step further (cpu_pin.c): a 3D machine in the back draws at a low priority there and lends its core, and the
 * front one puts a thread it has no free core for on it.  The scheduler alone does not: to it the core is busy.  SCHED_IDLE makes
 * it look free, but a thread that becomes idle may get nothing for a few hundred ms, and the sound of the machines in the back
 * had holes of 60-220 ms at three switches in four.  Its virtual CPU keeps its priority: the sound thread waits for locks it holds
 * (niced too, 60 ms of sound were skipped at one switch in five).  A light machine in the back lends nothing.
 * Not on a desktop: its user may lower a thread's priority but never raise it again.
 * MULTI_CORES=0 = as before.
 */
#include <stdlib.h>
#include <string.h>
#include "host/cpu_pin.h"
#include "host/runreg.h"
void serial_printf(const char *fmt, ...);

#define PER_MACHINE 3        /* cores for the other threads of one 3D machine */
#define HEAVY      30u       /* % of a core: a DOS or 2D machine's other threads stay below, a 3D card's are at 80 and more */
#define LIGHT_FOR   4        /* seconds */

int host_pin_share(int cores, unsigned load)
{
    static int is, light, off = -1;
    if (off < 0) { const char *e = getenv("MULTI_CORES"); off = e && !strcmp(e, "0"); }
    const int role = off ? RUN_ROLE_EQUAL : runreg_role(), n = role != RUN_ROLE_EQUAL ? runreg_machines() : 0;
    const unsigned front = role == RUN_ROLE_FRONT ? load : runreg_front_load();
    int want = role == RUN_ROLE_EQUAL || cores >= PER_MACHINE * n ? PIN_EQUAL : role == RUN_ROLE_FRONT ? PIN_FRONT : PIN_BACK;
    if (want) {
        if (front >= HEAVY) light = 0;
        else if (is != want || ++light >= LIGHT_FOR) want = PIN_EQUAL;
    }
    if (want != is) {
        if (want == PIN_BACK || is == PIN_BACK)
            serial_printf("[pin] §multi-cores: %a (%d machines · %d free cores · the front one's other threads use %u%%)\n",
                          want == PIN_BACK ? "in the back: keeping to our own core" : "the shared cores again", (long long)n,
                          (long long)cores, (unsigned long long)front);
        is = want;
        light = 0;
    }
    return is;
}
