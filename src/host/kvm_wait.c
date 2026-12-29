/*
 * host/kvm_wait.c — Linux host-event wait backend (DESIGN-LINUX-KVM-PIVOT §5.4).
 *
 * The Linux/KVM implementation of host/event.h: the run loop's KVM HLT park
 * (§2.3) blocks here until one of the registered host event fds becomes
 * readable, then invokes that source's callback (which drains the fd and pushes
 * an edge into the guest device model — e.g. raises the guest PIC's IRQ line).
 *
 * Source-agnostic by construction: any registered fd wakes the park; the run
 * loop re-checks pic_has_pending() after we return.  Device host-backends
 * register their source once (PIT -> timerfd, input -> evdev, disk -> eventfd).
 *
 * Hosted/glibc only (poll(2)) — NOT part of the freestanding EFI build, which
 * uses the bare-metal stub in host.c (SVM/VMX do not intercept HLT, so the park
 * is never reached there).  Built today by the KVM dev-box; folded into the
 * Linux VMM target when the entry point becomes a Linux main() (§5.3).
 */
#define _GNU_SOURCE
#include "event.h"
#include "tools/tsc.h"

#include <poll.h>
#include <time.h>

#define MAX_EVENT_FDS 16

static struct {
    int           fd;
    host_event_cb cb;
    void         *ctx;
} g_src[MAX_EVENT_FDS];
static int g_src_n;

void host_event_register(int fd, host_event_cb cb, void *ctx)
{
    if (g_src_n >= MAX_EVENT_FDS) return;     /* table full — registration dropped */
    g_src[g_src_n].fd  = fd;
    g_src[g_src_n].cb  = cb;
    g_src[g_src_n].ctx = ctx;
    g_src_n++;
}

/* Poll the source set with `timeout_ms` and invoke the callback of every ready
 * source.  timeout_ms = -1 blocks (HLT park); 0 returns immediately after
 * servicing whatever is already ready (the between-vmexit drain). */
static void service_ts(const struct timespec *ts);
static void service(int timeout_ms)
{
    struct timespec ts = { timeout_ms / 1000, (long)(timeout_ms % 1000) * 1000000L };
    service_ts(timeout_ms < 0 ? NULL : &ts);
}
static void service_ts(const struct timespec *ts)
{
    struct pollfd pfds[MAX_EVENT_FDS];
    for (int i = 0; i < g_src_n; i++) {
        pfds[i].fd      = g_src[i].fd;
        pfds[i].events  = POLLIN;
        pfds[i].revents = 0;
    }

    /* A signal interrupt is a spurious wake the caller absorbs by re-checking
     * pic_has_pending(); a 0/-1 return means nothing ready. */
    if (ppoll(pfds, g_src_n, ts, NULL) <= 0)
        return;

    for (int i = 0; i < g_src_n; i++)
        if (pfds[i].revents & POLLIN)
            g_src[i].cb(g_src[i].ctx);        /* drain fd + raise the guest edge */
}

/* ★유한 대기인 이유 — 「파킹된 스레드를 남의 트래픽에 기대게 두지 않는다」
 * (DESIGN-GUEST-TIMER §2.1 P3b 「소음에 얹혀 있던 기전」).
 *
 * 이 poll 집합에는 예전에 **타이머 fd** 가 있었다.  그래서 여기 파킹한 스레드는
 * 휠 주기마다(초당 ~2800 번) 저절로 깨어나 자기 루프 조건을 다시 봤고, 여러
 * 기능이 그 «소음» 에 얹혀 동작했다 — 설계된 깨우기가 아니라 부작용이었다.
 * P3 가 휠을 자기 스레드로 옮기면서 그 소음이 사라지자 곁다리들이 같이 떨어졌다
 * (UI 스냅샷 지연 op TIMED OUT, 사전 VM Setup 나가기 등).
 *
 * 답은 소음 복원이 아니라 **의도된 심박**이다: 아래 두 경로는 «게스트가 멈춰
 * 있거나(pause) 자고 있을 때(HLT park)» 만 도는 곳이므로, 유한 대기로 두어도
 * 게스트 실행 지터에는 **영향이 0** 이다 (P3b 가 줄인 것은 «게스트가 도는 동안의
 * 방해» 이고 이건 그 반대편이다).  진짜 사건은 여전히 fd/신호로 즉시 온다 —
 * 이 타임아웃은 그 위의 그물이다.
 *
 * ★그물이지 기전이 아니다.  새 기능을 이 타임아웃 위에 올리지 마라 — 남의
 * 트래픽에 얹는 그 실수를 주기만 바꿔 반복하는 것이 된다. */
#define HOST_PARK_TIMEOUT_MS   100   /* HLT 파크 — 자는 게스트, 지연은 안 보인다 */
#define HOST_PAUSE_TIMEOUT_MS   50   /* 정지 게이트 — UI 가 조건을 바꾼다 */

void host_wait_for_event(void) { service(HOST_PARK_TIMEOUT_MS); }

/* §pacer 2 안 — HLT 파크가 «다음 게스트 마감» 까지만 잔다 (그 마감은 휠이 아니라 vCPU 가 쥔다, DESIGN-PACER §9.5). */
void host_wait_for_event_ns(unsigned long long ns)
{
    struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    service_ts(&ts);
}

void host_poll_events(void)    { service(0); }     /* drain ready sources, no block */

volatile int g_host_ev_pending = 1;
/* §host-ev-pending (event.h) — 표식을 먼저 지우고 poll 한다: 그 사이 새로 서면 다음 경계가 다시 본다. */
void host_poll_events_if_pending(void)
{
    if (!__atomic_load_n(&g_host_ev_pending, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_host_ev_pending, 0, __ATOMIC_RELAXED);
    service(0);
}

void host_pause_idle(void)     { service(HOST_PAUSE_TIMEOUT_MS); }
