/*
 * timer_timerfd.c — Linux/KVM timer backend (DESIGN-LINUX-KVM-PIVOT §2.4).
 *
 * The timerfd driver behind timer.c's timer_hw_* seam.  Replaces the bare-metal
 * LAPIC one-shot (timer_apic.c, §5.1 REMOVE): a single CLOCK_MONOTONIC timerfd
 * owned by a dedicated timer thread (P3 below); when it expires that thread runs
 * the wheel (timer_tick), which re-arms it to the next-shortest deadline.
 * The wheel's GUEST/HOST clock-domain + pause logic
 * (timer.c, tsc.c) is untouched — this layer only translates the TSC-tick delta
 * the wheel computes into a real-time timerfd arm, preserving the guest-virtual
 * vs real TSC split that guest pause depends on.
 *
 * Dispatch (timer_hw_dispatch) offloads AP-eligible (bsp_only=FALSE) callbacks
 * to per-(func,arg) worker threads (§2.4); bsp_only callbacks are queued for the
 * vCPU thread, which drains them at its poll point.
 *
 * KVM_RUN preemption (§2.4 step 2): while the guest runs inside KVM_RUN the vCPU
 * thread is blocked in that ioctl and cannot drain the queue.  A per-(vCPU-thread)
 * POSIX timer raises a signal that makes KVM_RUN return -EINTR (kvm.c maps that
 * to a benign INTR exit).  It is armed once as a coarse 10 Hz safety net
 * (timer_hw_start_thread); the normal path is bsp_kick when something is queued.
 *
 * The signal is BLOCKED in the thread's normal mask and made deliverable only
 * during KVM_RUN (kvm.c's empty KVM_SET_SIGNAL_MASK).  Blocking it closes the
 * arm→enter race: a signal raised just before KVM_RUN stays pending and forces
 * the very next entry to -EINTR (not lost).  But KVM returns -EINTR on a pending
 * signal WITHOUT delivering it (the handler never runs and KVM restores the
 * blocking mask), so the pending signal must be DEQUEUED after each interrupted
 * run — timer_hw_consume_preempt(), called by kvm.c — or it stays permanently
 * pending and every subsequent KVM_RUN instantly re-EINTRs (total starvation).
 *
 * Hosted/glibc only (<sys/timerfd.h>) — NOT part of the freestanding EFI build
 * (filtered out, like host/kvm_wait.c); bare metal links timer_apic.c instead.
 */
#define _GNU_SOURCE
#include "guest/command.h"    /* bsp_kick */
#include "tools/timer.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "event.h"
#ifdef _WIN32   /* §disp-wake — kernelbase (synchronization.lib); declared here, <windows.h> clashes with our base types */
__declspec(dllimport) int __stdcall WaitOnAddress(volatile void *addr, void *cmp, size_t n, unsigned long ms);
__declspec(dllimport) void __stdcall WakeByAddressSingle(void *addr);
#endif

#include <string.h>
#include <stdio.h>   /* snprintf — §kstat-dump */
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <sys/timerfd.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>

#define KVM_PREEMPT_SIG  (SIGRTMIN + 4)   /* free of glibc NPTL's SIGRTMIN..+2 */

static int     g_tfd = -1;
static void  (*g_tick)(void);
static timer_t g_preempt_timer;
static int     g_preempt_ok;
static int     g_vcpu_tid;        /* the run-loop (vCPU) thread — target of bsp_kick */
/* §kick-once (12-10) — 사용자 공간 exit 줄이기 (대조 벤치 H1 · docs/cpu/BENCH-COMPARISON.md §8).
 *   ① t_is_vcpu: vCPU 스레드가 «자기에게» 차는 신호는 버린다 — 그 스레드는 KVM_RUN 직전에 PIC dirty 를 다시 보고
 *      (vcpu.c «Re-evaluate pending-IRQ injection») HLT 파크 전에 intc_has_pending 을 보므로 신호가 할 일이 없다.
 *      신호는 다음 KVM_RUN 을 곧장 -EINTR 로 돌려 헛 왕복 하나를 만들 뿐이었다 (실측 XP 7-Zip: EOI · TPR 쓰기의
 *      doorbell 등 초당 ~300 회).  eventfd 쓰기는 그대로 (파크 의미론 불변).
 *   ② g_kick_pending: 보낸 신호가 아직 안 비워졌으면 또 보내지 않는다 (IRQ 하나에 gsi_spark · lapic_accept 가 둘 다
 *      깨우던 것).  비우는 자리 (timer_hw_consume_preempt · JIT 배달 처리기) 가 «비운 뒤» 지운다 — 그 사이에 건너뛴
 *      생산자의 상태는 vCPU 가 KVM_RUN 전에 본다. */
static __thread int t_is_vcpu;
static volatile int g_kick_pending;
/* §kick-once ① 의 짝 — 버린 «자기 깨우기» 를 남긴다.  vCPU 스레드는 이 exit 를 처리한 뒤 루프 머리로 가니 신호가 필요 없지만,
 *   §vm-quick (vcpu.c) 은 루프 머리를 건너뛸 수 있어 이 표식을 보고 머리로 간다. */
volatile int g_vcpu_self_kick;

/* Set by preempt_handler when the signal is DELIVERED (jit mode only — the VM
 * path keeps it blocked-and-drained, so the handler never runs there).  The
 * JIT polls the host event set at its next boundary when it sees this.
 * volatile int: a flag written only by the handler, async-signal-safe. */
volatile int g_jit_exit;

/* In the VM path the signal is consumed by sigtimedwait (timer_hw_consume_preempt),
 * never delivered, so this normally does not run.  In jit mode the signal is
 * made deliverable (timer_hw_jit_signal) and this runs: it only sets a flag —
 * no guest-state mutation — so it is safe to fire at ANY point, even mid-
 * instruction (unlike a bare-metal host ISR, which is why jit needs no
 * masking/window dance on the pivot). */
static void preempt_handler(int s) { (void)s; g_jit_exit = 1; __atomic_store_n(&g_kick_pending, 0, __ATOMIC_RELEASE); }

/* ══ §notify — vCPU 를 부르는 수단은 엔진마다 다르다 (2026-10-05) ══════════════
 *
 * 수단 둘: ①초인종 — `g_jit_exit` 을 세운다.  JIT 은 블록 경계마다 이것을 읽으므로
 * 창이 돌고 있으면 이것으로 충분하다.  ②깨우기 — 신호(`KVM_RUN` 을 -EINTR)와 eventfd
 * (poll 에 잠든 vCPU).  HV 는 게스트가 하드웨어에서 돌아 경계가 없으니 이것이 필수다.
 * 어느 쪽이 필요한지는 vCPU 층이 정한다: JIT 창이 열리고 닫힐 때, 그리고 창 안에서
 * 막히는 대기(HLT 파크)에 들어가고 나올 때 `bsp_doorbell_live()` 로 알린다.
 *
 * JIT 창 안에서 ②를 쓰지 않는 이유: 링 0 VM 안에서는 신호 하나가 VM exit 왕복이고,
 * 그 처리기가 하는 일은 결국 ①이다.
 *
 * ★락 없이 경합을 닫는 규약 — 다른 코어가 알리는 도중 vCPU 가 창을 닫을 수 있다.
 *   알리는 쪽: 사건을 놓는다 → 초인종 → 장벽 → live 를 읽어 0 이면 ②.
 *   vCPU 쪽:   live 를 쓴다   → 장벽 → (닫을 때) 남은 사건을 스스로 처리한다.
 *   양쪽이 «자기 것을 쓰고, 장벽, 상대 것을 읽는» 짝이라 둘 중 하나는 반드시 상대를
 *   본다 — 사건을 잃지 않는다.  어긋나면 헛 깨우기 한 번일 뿐이다 (KVM 의
 *   kvm_vcpu_kick · vcpu->mode 와 같은 모양).  JIT 경계의 검사는 그대로 플래그 하나다. */
static volatile int g_doorbell_live;
void bsp_doorbell_live(BOOLEAN on)
{
    __atomic_store_n(&g_doorbell_live, on ? 1 : 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
/* 초인종을 세우고, 그것으로 충분하면 TRUE (JIT 창이 경계에서 볼 것이다). */
static BOOLEAN ring_doorbell(void)
{
    __atomic_store_n(&g_jit_exit, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return __atomic_load_n(&g_doorbell_live, __ATOMIC_RELAXED) != 0;
}
static void bsp_wake(void);
void timer_hw_ring_doorbell(void) { __atomic_store_n(&g_jit_exit, 1, __ATOMIC_RELAXED); }
/* §hostw — is the caller the vCPU (run-loop) thread?  Before that thread is known (machine init) there is one thread: yes. */
BOOLEAN host_on_vcpu_thread(void) { return t_is_vcpu || !g_vcpu_tid; }

/* Convert a TSC-tick delta to a positive CLOCK_MONOTONIC timerfd arm.  An arm of
 * 0 would DISARM the timerfd, so clamp to 1 ns — the wheel never wants "never". */
static void arm_ns(UINT64 delta_tsc)
{
    UINT64 per_us = tsc_per_us ? tsc_per_us : 1;
    UINT64 ns = delta_tsc * 1000ULL / per_us;
    if (ns == 0) ns = 1;

    struct itimerspec its = {
        .it_interval = { 0, 0 },                                  /* one-shot */
        .it_value    = { (long)(ns / 1000000000ULL),
                         (long)(ns % 1000000000ULL) },
    };
    timerfd_settime(g_tfd, 0, &its, NULL);

    /* ★KVM_RUN 선점 타이머는 이 기한을 따라가지 않는다.  휠이 자기 스레드에 있으니
     * 기한마다 게스트를 끌어낼 이유가 없고, 끌어내면 «할 일이 없는데도» 초당
     * ~2800 번 게스트를 흔든다 (실측: 귀선→스크롤 쓰기 스프레드 372 → 819 µs, SR
     * CREDITS 가 가로로 떨었다).  vCPU 를 부르는 통로는 «큐에 일이 들어갔을 때의
     * 신호» 하나이고(timer_hw_notify_bsp), 안전망은 start_thread 가 거는 성긴 주기
     * 선점이다. */
}

/* KVM_RUN preemption timer → the thread that runs the run loop (the caller:
 * timer_init is called on the vCPU/main thread).  SIGEV_THREAD_ID directs the
 * signal to exactly that thread, so it interrupts its KVM_RUN; worker threads
 * (and, since P3, the timer thread) are unaffected. */
static void preempt_timer_init(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = preempt_handler;
    sigaction(KVM_PREEMPT_SIG, &sa, NULL);
    /* Block in the normal mask: kvm.c's empty KVM_SET_SIGNAL_MASK makes it
     * deliverable only during KVM_RUN, closing the arm→enter race (header). */
    sigset_t blk; sigemptyset(&blk); sigaddset(&blk, KVM_PREEMPT_SIG);
    pthread_sigmask(SIG_BLOCK, &blk, NULL);

    struct sigevent sev;
    memset(&sev, 0, sizeof sev);
    sev.sigev_notify    = SIGEV_THREAD_ID;
    sev.sigev_signo     = KVM_PREEMPT_SIG;
    g_vcpu_tid          = (int)syscall(SYS_gettid);  /* this = the run-loop thread */
    t_is_vcpu           = 1;                         /* §kick-once ① */
    sev._sigev_un._tid  = g_vcpu_tid;                /* glibc field (no POSIX macro) */
    if (timer_create(CLOCK_MONOTONIC, &sev, &g_preempt_timer) == 0)
        g_preempt_ok = 1;
}

void timer_hw_arm(UINT64 delta_tsc)
{
#ifdef _WIN32
    {   extern int g_timer_arm_precise;                  /* §win-timer-spin — a fast guest timer is spun to, not slept on */
        if (g_tfd >= 0) osa_timerfd_precise(g_tfd, g_timer_arm_precise); }
#endif
    if (g_tfd >= 0)
        arm_ns(delta_tsc);
}

/* ================================================================== */
/* P3 — 타이밍 평면을 자기 스레드로 (DESIGN-GUEST-TIMER §1.0 / §2.1 P3) */
/*                                                                     */
/* 타이머 fd 를 **전용 스레드**가 소유한다.  휠이 vCPU 의 poll 집합에     */
/* 있으면 게스트가 REP 문자열 명령 한복판일 때 시각 자체가 멈춘다(실측    */
/* 구멍 39/s × 3.4 ms).  이 스레드는 게스트를 안 돌리므로 기한이 제때     */
/* 온다.  대신 vCPU 를 깨울 통로가 필요하고(eventfd), 그것이 poll 집합에   */
/* 들어간다 — HLT 파크 깨우기·호스트 입력 배수가 그 위에 얹혀 있다.       */
/*                                                                     */
/* KVM_RUN 선점(preempt POSIX 타이머)은 sigevent 가 vCPU tid 를 겨냥하므로 */
/* 어느 스레드가 timer_settime 을 부르든 같다.                           */
/* ================================================================== */
static int       g_bspq_efd = -1;
static pthread_t g_timer_thread;

static void bspq_efd_drained(void *ctx)
{
    (void)ctx;
    UINT64 v;
    (void)!read(g_bspq_efd, &v, sizeof v);
    timer_bsp_drain();          /* 큐에 쌓인 bsp_only 발화를 vCPU 에서 실행 */
}

void timer_hw_notify_bsp(void)
{
    if (g_bspq_efd < 0) return;
    if (ring_doorbell()) return;      /* §notify — JIT 경계가 큐를 직접 비운다 (jit_service_exit_request) */
    host_ev_note();                                /* §host-ev-pending — fd 를 쓰기 «전» */
    UINT64 one = 1;
    (void)!write(g_bspq_efd, &one, sizeof one);   /* 논블록·비카운팅: 깨우기일 뿐 */
    /* ★eventfd 는 vCPU 가 poll 에 있을 때만 보인다.  게스트가 KVM_RUN 안에서
     * 돌고 있으면(그리고 스스로 exit 하지 않으면) 큐는 영원히 안 빠진다 —
     * 그래서 신호도 같이 보낸다.  이것이 P3 평면에서 vCPU 를 부르는 **유일한**
     * 통로이고, 주기적 선점 타이머를 걷어낼 수 있는 근거다. */
    bsp_wake();
}

static void worker_spawn_pending(void);
void timer_hw_mark_wheel_thread(void);
#ifdef _WIN32
/* §exec-quiet — Windows has no exec: this process lives on until the next one's window is up (compat.c osa_execv).  The wheel
 * thread, time-critical and spinning to a fast guest timer on its own core, kept a graphics driver's start in the new process
 * waiting for all of those 10 s (2026-12-29, AMD: a machine turned off → its last picture stood still → the Manager came at
 * 1024x768).  From here on it only sleeps. */
static volatile int g_exec_quiet;
void timer_hw_exec_quiet(void) { __atomic_store_n(&g_exec_quiet, 1, __ATOMIC_RELEASE); }
#endif
static void *timer_thread_main(void *p)
{
    (void)p;
    /* ★스케줄 선언은 설계의 일부다 (§0.4-4).  타이머 슬랙 1 ns — 이 개발
     * 박스 실측으로 one-shot 중앙값 64 → 14 us. */
    prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);

    /* §1.7-5 실시간 우선순위.
     *
     * ★근거는 측정이다 (2026-08-19).  맨 timerfd 를 독립 프로세스에서 재면
     * CPU 4코어를 전부 포화시켜도 중앙값 3~8 us / p99 10~43 us 로 정확하다 —
     * 커널의 one-shot 은 문제가 아니다.  나쁜 것은 꼬리뿐이고, 그 꼬리는 우리
     * 휠의 `wake_late`(무장한 기한 대비 실제 깨어난 시각) max 2.9~8.7 ms 로
     * 나타난다.  스캔 자체는 공짜다(`tick_body` avg 0 us).  즉 남은 지연은
     * **호스트 스케줄러가 포화된 vCPU 에게서 CPU 를 떼어 주기까지**의 몫이고,
     * 그것을 직접 겨냥하는 기구가 이것이다.
     *
     * 이 스레드는 `poll()` 에서 잠들어 있고 한 패스가 수 us 다(스캔 + 무장;
     * 콜백은 전부 락 밖·다른 스레드).  그래서 FIFO 로 올려도 CPU 를 독점할 수
     * 없다.  커널의 RT 스로틀(`sched_rt_runtime_us`)이 추가 그물이다.
     *
     * ★**기본 켬**.  효과를 qrun 축에서 쟀다 (같은 환경 6창 ↔ 5창):
     *
     *     late>1ms   끔 10231·9358·8920·7745·7737·7480
     *                켬   249· 487· 329· 277· 264
     *     구멍>1ms   끔  3495·3733·3615·3422·3572·3509
     *                켬   109· 162· 448· 509· 469
     *
     * 25~30배이고 두 분포가 겹치지 않는다.  발화 수는 같다(≈168k).
     * `TIMER_RT=0` 으로 끄고, `TIMER_RT=<prio>` 로 값을 바꾼다.
     * 권한이 없으면(개발 박스 `ulimit -r` = 0) 한 줄 남기고 SCHED_OTHER 로
     * 진행한다 — 어플라이언스는 PID 1(root)이라 걸린다. */
    {
        const char *rt = getenv("TIMER_RT");
        int prio = (rt && *rt) ? atoi(rt) : 10;
        if (prio > 0) {
            struct sched_param sp = { .sched_priority = prio };
            if (sched_setscheduler(0, SCHED_FIFO, &sp) == 0) {
                serial_print("[timer] RT: SCHED_FIFO prio=");
                serial_print_dec((UINT32)prio);
                serial_print("\n");
            } else {
                serial_print("[timer] RT: SCHED_FIFO 거부됨 — SCHED_OTHER 로 진행"
                             " (ulimit -r / CAP_SYS_NICE 필요)\n");
            }
        }
    }

    timer_hw_mark_wheel_thread();
    { extern void host_pin_keep_wide(void); host_pin_keep_wide(); }                    /* §multi-cores */
#ifdef _WIN32
    osa_thread_time_critical();                  /* §win-timer-spin — SCHED_FIFO's stand-in */
    { extern void host_wheel_thread_register(void); host_wheel_thread_register(); }   /* §wheel-core — its own core */
#endif
    for (;;) {
        struct pollfd pfd = { .fd = g_tfd, .events = POLLIN, .revents = 0 };
        const int pr = poll(&pfd, 1, -1);
#ifdef _WIN32
        while (__atomic_load_n(&g_exec_quiet, __ATOMIC_ACQUIRE)) usleep(1000000);   /* §exec-quiet */
#endif
        if (pr <= 0) continue;                     /* EINTR 등 — 그냥 다시 */
        if (!(pfd.revents & POLLIN)) continue;
        UINT64 expirations;
        (void)!read(g_tfd, &expirations, sizeof expirations);
        if (g_tick)
            g_tick();                              /* 휠 한 패스 + 다음 기한 무장 */
        worker_spawn_pending();
    }
    return NULL;
}

void timer_hw_start_thread(void (*tick)(void), UINT64 first_delta_tsc)
{
    g_tick = tick;
    if (g_tfd < 0) {
        /* ★타이머 fd 는 poll 집합에 **등록하지 않는다** — 전용 스레드가 유일한
         * 독자여야 한다.  둘이 읽으면 만료가 한쪽으로 새고, 그 한쪽은 휠을
         * 안 돌린다. */
        g_tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (g_tfd < 0) return;

        g_bspq_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (g_bspq_efd >= 0)
            host_event_register(g_bspq_efd, bspq_efd_drained, NULL);

        preempt_timer_init();     /* 호출 스레드 = vCPU (timer_init 의 계약) */

        /* 안전망 — **성긴 주기 선점** (10 Hz, 한 번만 무장).  정상 경로는
         * timer_hw_notify_bsp 의 신호이고 이건 그물이다: 큐에 아무것도 안 들어간
         * 채 게스트가 KVM_RUN 안에서 스스로 exit 하지 않는 구간(CR4.VME 아래의
         * INT 폴링 루프처럼)이 있어도 100 ms 안에는 반드시 밖으로 나온다.
         * 매 기한마다 찌르던 ~2800/s 를 10/s 로 줄이는 것이 요점이다. */
        if (g_preempt_ok) {
            struct itimerspec net = { .it_interval = { 0, 100 * 1000 * 1000 },
                                      .it_value    = { 0, 100 * 1000 * 1000 } };
            timer_settime(g_preempt_timer, 0, &net, NULL);
        }
    }
    arm_ns(first_delta_tsc);
    pthread_create(&g_timer_thread, NULL, timer_thread_main, NULL);
}

/* §exec-safe — 이 프로세스를 execve 로 갈아끼우기 직전에 부른다 (host/reset.c).
 *
 * execve 는 시그널 **마스크와 pending 집합은 보존**하고 **disposition 만 SIG_DFL 로
 * 되돌린다**.  KVM_PREEMPT_SIG 의 기본 동작은 «프로세스 종료» 이므로, 새 이미지가
 * preempt_timer_init 에서 핸들러를 걸기 전 창에 이 신호가 하나라도 배달되면 그대로
 * 죽는다 — 로그 한 줄 없이, 게스트 재부팅 순간에.
 *
 * 실측 (2026-08-17, `make new` Win95 설치 중 파티션 생성 후 재부팅에서 사용자가 밟음,
 * 그 뒤 헤드리스로 결정적 재현): execve 시점의 마스크는 이 신호가 **UNBLOCK** 이었다
 * (jit 창이 배달 가능하게 열어 둔 채로 게스트가 0xCF9 를 쓴다 — jit_enter/leave 의
 * 브래킷 안이 바로 리셋이 나오는 자리다).  그 상태로 execve 창(스레드 철거·fd 상속)
 * 안에서 vCPU-타깃 POSIX 타이머나 bsp_kick 이 한 번만 신호를 걸면 죽는다.  주기를
 * 100 ms → 100 µs 로 좁혀 그 경합을 결정적으로 만들자 7 번째 re-exec 에서
 * `exit=166`(= 128 + SIGRTMIN+4) 로, 사용자가 본 것과 **바이트까지 같은 실패**가 났다.
 *
 * 처방 둘.  ①**소스를 끈다**: 타이머를 지운다 (execve 도 POSIX 타이머를 지우지만
 * 그건 창 «안» 이라 늦다).  ②**마스크로 창을 닫는다**: 신호를 블록한 채 exec 한다.
 * 블록은 새 이미지로 그대로 넘어가고, preempt_timer_init 이 **핸들러를 먼저 걸고**
 * 그 다음에 블록하므로(위) 넘어온 pending 은 나중에 핸들러로 안전하게 배달된다.
 * ②만으로도 충분하지만 ①이 있어야 «pending 이 쌓인 채 넘어가는» 양이 0 에 수렴한다.
 *
 * ★일반 규칙: **disposition 을 바꾼 신호는 execve 를 넘길 때 반드시 블록한다.**
 * 받는 쪽은 핸들러를 건 뒤에 언블록한다.  이 프로세스가 그렇게 다루는 신호는
 * 여기(KVM_PREEMPT_SIG)와 host/vmm_test.c(SIGUSR1/SIGUSR2/SIGALRM) 둘이다. */
void timer_hw_prepare_exec(void)
{
    if (g_preempt_ok) {
        timer_delete(g_preempt_timer);
        g_preempt_ok = 0;
    }

    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, KVM_PREEMPT_SIG);
    pthread_sigmask(SIG_BLOCK, &s, NULL);

    struct timespec zero = { 0, 0 };
    while (sigtimedwait(&s, NULL, &zero) > 0) { }   /* 이미 큐에 있는 것 비우기 */
}

/* Dequeue the preemption signal after a -EINTR'd KVM_RUN.  It is blocked in the
 * normal mask, so KVM never delivered it (the handler did not run) and it is
 * still pending; sigtimedwait with a zero timeout removes it without invoking
 * the handler.  Without this the pending signal re-triggers -EINTR on every
 * subsequent KVM_RUN and the guest never executes (header). */
void timer_hw_consume_preempt(void)
{
    if (!g_preempt_ok) return;
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, KVM_PREEMPT_SIG);
    struct timespec zero = { 0, 0 };
    while (sigtimedwait(&s, NULL, &zero) > 0) { }   /* drain (RT signals queue) */
    __atomic_store_n(&g_kick_pending, 0, __ATOMIC_RELEASE);   /* §kick-once ② — 비운 «뒤» */
}

/* jit mode: unblock/re-block KVM_PREEMPT_SIG on this thread so the handler
 * (preempt_handler -> g_jit_exit) is DELIVERED during jit_run.  The VM
 * path keeps it blocked in the normal mask; bracketing jit_run with this
 * (enter TRUE / leave FALSE) restores that discipline for the fallback VM step.
 * Clear g_jit_exit on entry so a stale flag from a prior window doesn't force
 * an immediate spurious poll. */
void timer_hw_jit_signal(BOOLEAN deliverable)
{
    if (!g_preempt_ok) return;
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, KVM_PREEMPT_SIG);
    /* ★창을 열 때 초인종을 지우지 않는다 (§notify) — 창이 열리기 직전에 초인종만 세운
     * 생산자의 사건이 사라진다.  묵은 초인종은 경계 서비스 한 번으로 끝난다. */
    pthread_sigmask(deliverable ? SIG_UNBLOCK : SIG_BLOCK, &s, NULL);
}

/* Event-driven vCPU kick — QEMU cpus_kick_thread parity (pthread_kill SIG_IPI).
 * A device/worker thread that raises an async guest IRQ (pic_spark_irq) calls
 * this to pull the vCPU out of KVM_RUN AT ONCE, so the run loop services and
 * injects the IRQ immediately — instead of waiting for the next periodic timer
 * preempt (which added up to a full wheel period of latency, and on bare metal
 * was an APIC IPI; the dev-box had stubbed it to a no-op).  Reuses
 * KVM_PREEMPT_SIG: blocked in the normal mask, deliverable only inside KVM_RUN
 * (kvm.c's empty KVM_SET_SIGNAL_MASK) so it -EINTRs the run, and drained by
 * timer_hw_consume_preempt.  Safe to call from any thread (incl. the vCPU itself
 * — a self-kick just -EINTRs the next entry once). */
/* TRUE when the caller IS the run-loop (vCPU) thread.  Snapshot work has to be
 * performed BY that thread — the KVM vcpu ioctls that load/save CPU state are
 * only valid from the thread that owns the vCPU fd — so the deferral path needs
 * to tell "queue it for the vCPU" from "I already am the vCPU, run it inline"
 * (queueing on the vCPU thread would wait for itself forever). */
BOOLEAN bsp_is_vcpu_thread(void)
{
    return g_vcpu_tid != 0 && (int)syscall(SYS_gettid) == g_vcpu_tid;
}

/* §kstat-dump (12-10 · 진단) — bsp_kick 을 부른 자리별 횟수 (KSTAT_PERIOD).  주소 → addr2line. */
extern volatile int g_kstat_on;
static void *g_kick_ra[24]; static UINT32 g_kick_n[24];
int timer_kick_dump(char *buf, int cap)
{
    int n = 0;
    for (int i = 0; i < 24 && g_kick_ra[i] && n < cap - 40; i++)
        n += snprintf(buf + n, (size_t)(cap - n), "%lx:%u,", (unsigned long)(UINTN)g_kick_ra[i], g_kick_n[i]);
    return n;
}
__attribute__((noinline)) static void kick_note(void *ra)
{
    for (int i = 0; i < 24; i++) {
        if (g_kick_ra[i] == ra) { __atomic_fetch_add(&g_kick_n[i], 1, __ATOMIC_RELAXED); return; }
        if (!g_kick_ra[i]) { void *z = NULL; if (__atomic_compare_exchange_n(&g_kick_ra[i], &z, ra, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) || g_kick_ra[i] == ra) { __atomic_fetch_add(&g_kick_n[i], 1, __ATOMIC_RELAXED); return; } }
    }
}
void bsp_kick(void)
{
    if (g_kstat_on) kick_note(__builtin_return_address(0));
    if (ring_doorbell()) return;      /* §notify — JIT 창이 돌고 있다: 경계가 본다 */
    bsp_wake();
}
static void bsp_wake(void)
{
    host_ev_note();                                /* §host-ev-pending */
    if (t_is_vcpu) __atomic_store_n(&g_vcpu_self_kick, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    /* §kick-once ② is Linux's: its «drained» marks are the signal drain (timer_hw_consume_preempt · preempt_handler), which
     *   WHPX never runs — the first kick left g_kick_pending set and every later one was dropped (12-15 measured: Debian
     *   HV_ONLY stuck in SeaBIOS on its first BM DMA, only the 100 ms net reaching the VP).  whpx_kick is its own one-bit
     *   dedup (g_kick · the cancel only while the VP runs). */
    else if (g_vcpu_tid)
#else
    else if (g_vcpu_tid && !__atomic_exchange_n(&g_kick_pending, 1, __ATOMIC_ACQ_REL))   /* §kick-once */
#endif
        syscall(SYS_tgkill, getpid(), g_vcpu_tid, KVM_PREEMPT_SIG);

    /* ★신호만으로는 «게스트가 멈춰 있을 때» 의 vCPU 를 못 깨운다.
     *
     * KVM_PREEMPT_SIG 는 평상시 마스크에서 **블록**돼 있고 KVM_RUN 안에서만
     * 배달된다(파일 머리말).  그런데 UI 가 게스트를 정지시키면 vCPU 는
     * `while (ui_is_guest_paused()) { snapshot_service_deferred(); host_pause_idle(); }`
     * 에서 **poll(-1) 로 파킹**한다 — 블록된 신호는 poll 을 깨우지 못하므로
     * 그 루프는 poll 집합의 fd 하나가 울려야만 한 바퀴 돈다.
     *
     * 옛 평면에서는 타이머 fd 가 그 집합에 있어 휠 주기마다 저절로 깨어났고,
     * 스냅샷 지연 op 는 그 «소음» 에 얹혀 서비스됐다.  P3b 가 소음을 없애자
     * (게스트 정지 = GUEST 타이머 침묵 = 큐잉 0 = eventfd 쓰기 0) 파킹된 vCPU
     * 를 부를 방법이 사라져 **UI 스냅샷 저장이 20 초 뒤 TIMED OUT** 으로 떴다.
     * 실측 2026-08-17, 사용자 보고.
     *
     * 그러므로 「vCPU 를 부른다」는 **파킹 위치와 무관하게** 통해야 한다:
     * KVM_RUN 안이면 신호가, poll 안이면 이 eventfd 가 깨운다.  둘 다 보낸다.
     * 비용은 실제 부를 일이 있을 때만 드는 write 하나이고(엣지·명시 요청),
     * 게스트가 도는 동안의 방해 횟수는 늘지 않는다 — P3b 가 줄인 것은
     * 「할 일 없는 주기적 깨우기」이지 이 통로가 아니다. */
    if (g_bspq_efd >= 0) {
        UINT64 one = 1;
        (void)!write(g_bspq_efd, &one, sizeof one);
    }
}

/* ================================================================== */
/* Worker-thread dispatch (§2.4)                                       */
/*                                                                     */
/* Non-bsp_only callbacks are AP-eligible = proven safe to run off the */
/* wheel thread (they ran on APs on bare metal).  Each distinct        */
/* (func,arg) gets ONE dedicated worker thread, so a callback never    */
/* runs concurrently with ITSELF (self-serialization), while distinct  */
/* callbacks (present / audio / vga_render) run in parallel.  A new     */
/* dispatch while the worker is mid-run COALESCES into a single rerun   */
/* (periodic frame-drop semantics — no unbounded backlog).             */
/* ================================================================== */
#define MAX_WORKERS 16

typedef struct {
    BOOLEAN         in_use;
    BOOLEAN         running;     /* §worker-spawn — the thread exists */
    timer_func_t    func;
    void           *arg;
    pthread_t       thread;
    pthread_mutex_t mtx;
    pthread_cond_t  cond;
    int             pending;     /* a run has been requested */
    int             waiting;     /* §disp-wake — the worker sits in cond_wait (under mtx) */
    UINT64          sched;       /* this firing's deadline (see timer_func_t) */
} worker_t;

static worker_t        g_workers[MAX_WORKERS];
static pthread_mutex_t g_workers_lock = PTHREAD_MUTEX_INITIALIZER;

/* ★§worker-spawn — a worker inherits its creator's scheduling, and only the wheel thread may create
 * one: under JIT_PACE=4 a late-registered callback (RTC periodic: the guest sets PIE) first fires on
 * the vCPU, which runs inside the ring 0 VM where clone3 cannot be made (`ring0_call` stops the
 * machine).  So off the wheel the slot is reserved and the wheel creates the thread on its next pass;
 * until then the firing runs inline, as for any declined dispatch. */
static __thread BOOLEAN t_on_wheel;
static volatile int g_worker_spawn_req;

void timer_hw_mark_wheel_thread(void) { t_on_wheel = TRUE; }

static void *worker_main(void *p)
{
    worker_t *w = p;
    pthread_mutex_lock(&w->mtx);
    for (;;) {
        while (!w->pending) {
            w->waiting = 1;
#ifdef _WIN32
            /* §disp-wake — Windows: winpthreads' cond_signal is two system calls with a waiter (semaphore + its inner
             * mutex), so the sleep is WaitOnAddress on `pending` (one wake call — none if nobody sleeps).  The compare
             * against 0 closes the gap between the unlock and the wait: a dispatch in between returns at once. */
            pthread_mutex_unlock(&w->mtx);
            {   int zero = 0; WaitOnAddress((volatile void *)&w->pending, &zero, sizeof zero, 0xFFFFFFFFu /* INFINITE */); }
            pthread_mutex_lock(&w->mtx);
#else
            pthread_cond_wait(&w->cond, &w->mtx);
#endif
            w->waiting = 0;
        }
        w->pending = 0;
        UINT64 wsched = w->sched;
        pthread_mutex_unlock(&w->mtx);
        w->func(w->arg, wsched);          /* run OUTSIDE the lock */
        pthread_mutex_lock(&w->mtx);
        /* a dispatch that arrived during the run left pending=1 -> rerun once */
    }
    return NULL;   /* unreachable (for(;;) never breaks) — silences -Wreturn-type */
}

/* §worker-sched — a worker is created by the wheel thread (§worker-spawn) and pthread's default would hand it the wheel's
 * SCHED_FIFO.  That FIFO is justified only for the wheel (a pass is a few µs, everything else runs elsewhere); a worker
 * runs whole callbacks — a frame render is milliseconds — and some take spin locks the vCPU (SCHED_OTHER) also takes
 * (virtio_gpu `lock`).  On one core that is a priority inversion: the FIFO worker spins on the lock the preempted vCPU
 * holds until the kernel's RT throttle cuts in (~950 ms) — the guest stalls and a key release arrives a second late,
 * so the guest keyboard auto-repeats (12-03 · `greep`).  So workers are created explicitly as SCHED_OTHER. */
static int worker_create(worker_t *w)
{
#ifndef _WIN32
    pthread_attr_t at;
    struct sched_param sp = { .sched_priority = 0 };
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_OTHER);
    pthread_attr_setschedparam(&at, &sp);
    int rc = pthread_create(&w->thread, &at, worker_main, w);
    pthread_attr_destroy(&at);
    return rc;
#else
    return pthread_create(&w->thread, NULL, worker_main, w);
#endif
}

/* Declined dispatches.
 *
 * A decline is not an error and not a no-op: timer.c's wheel loop responds by
 * running the callback INLINE, and the wheel thread is the vCPU thread (see the
 * file header — the timerfd is serviced at the run loop's top, and KVM_RUN is
 * cut short by a signal to get there).  So a decline silently moves that
 * callback's whole cost onto the guest's core.
 *
 * For vga_render that is 10+ ms per frame landing on the guest, and the only
 * visible symptom is "the guest got slower" — which is indistinguishable from
 * host CPU contention, and cost a long detour down exactly that wrong path on
 * 2026-07-31.  The condition was silent by construction: this function just
 * returned 1.  Count it, and say the first one out loud. */
static UINT32 g_declines;        /* slots exhausted */
static UINT32 g_spawn_fails;     /* pthread_create refused */

UINT32 timer_hw_dispatch_declines(void) { return g_declines + g_spawn_fails; }

/* §worker-spawn — wheel thread only. */
static void worker_spawn_pending(void)
{
    if (!__atomic_exchange_n(&g_worker_spawn_req, 0, __ATOMIC_ACQ_REL)) return;
    pthread_mutex_lock(&g_workers_lock);
    for (int i = 0; i < MAX_WORKERS; i++) {
        worker_t *w = &g_workers[i];
        if (!w->in_use || w->running) continue;
        if (worker_create(w) == 0)
            w->running = TRUE;
        else {
            w->in_use = FALSE;
            g_spawn_fails++;
        }
    }
    pthread_mutex_unlock(&g_workers_lock);
}

int timer_hw_dispatch(timer_func_t func, void *arg, UINT64 sched)
{
    BOOLEAN spawn_failed = FALSE;
    UINT32  report = 0;

    pthread_mutex_lock(&g_workers_lock);
    worker_t *w = NULL;
    for (int i = 0; i < MAX_WORKERS; i++)
        if (g_workers[i].in_use && g_workers[i].func == func && g_workers[i].arg == arg) {
            w = &g_workers[i];
            break;
        }
    if (!w) {
        for (int i = 0; i < MAX_WORKERS; i++)
            if (!g_workers[i].in_use) { w = &g_workers[i]; break; }
        if (w) {
            w->in_use = TRUE; w->func = func; w->arg = arg; w->pending = 0;
            pthread_mutex_init(&w->mtx, NULL);
            pthread_cond_init(&w->cond, NULL);
            if (t_on_wheel) {
                if (worker_create(w) != 0) {
                    w->in_use = FALSE;        /* spawn failed — fall back to inline */
                    w = NULL;
                    spawn_failed = TRUE;
                } else
                    w->running = TRUE;
            } else
                __atomic_store_n(&g_worker_spawn_req, 1, __ATOMIC_RELEASE);
        }
    }
    /* Counted under the lock (they are only touched here); reported after it,
     * so a serial write never runs with the worker table held. */
    UINT32 n_used = 0;
    if (!w) {
        for (int i = 0; i < MAX_WORKERS; i++)
            if (g_workers[i].in_use) n_used++;
        report = spawn_failed ? ++g_spawn_fails : ++g_declines;
    }
    const BOOLEAN not_yet = (BOOLEAN)(w && !w->running);   /* §worker-spawn — asked for, the wheel has not got to it */
    pthread_mutex_unlock(&g_workers_lock);
    if (not_yet) return 1;

    if (!w) {
        /* First one always; then thinned, so a persistent condition stays
         * visible without flooding a path that is already stealing guest time. */
        if (report == 1 || (report & 0xFFFu) == 0)
            serial_printf("[timer] dispatch DECLINED #%u (%a, func=%lx, %u/%u "
                          "worker slots in use) -- this callback now runs INLINE "
                          "on the wheel/vCPU thread and its cost lands on the "
                          "guest\n",
                          (UINT64)report,
                          spawn_failed ? "pthread_create failed" : "slots exhausted",
                          (UINT64)(UINTN)func, (UINT64)n_used, (UINT64)MAX_WORKERS);
        return 1;          /* no worker available -> caller runs it inline
                            * (analogous to ap_call's "no idle AP" fallback) */
    }

    /* §disp-wake — wake only a worker that sleeps, and after the unlock: signalling under the lock woke it straight into
     * the held mutex, so the unlock had to wake it a second time — two system calls a dispatch, and in the ring-0 VM two
     * VM exits (vga_render's bands ≈1,100/s · Windows WHPX ≈20 µs each, 11-26).  A busy worker sees pending=1 when it
     * relocks; a late signal only makes it recheck the predicate. */
    pthread_mutex_lock(&w->mtx);
    w->sched = sched;              /* the worker hands this to the callback */
    w->pending = 1;
    const int wake = w->waiting;
    pthread_mutex_unlock(&w->mtx);
#ifdef _WIN32
    if (wake) WakeByAddressSingle((void *)&w->pending);
#else
    if (wake) pthread_cond_signal(&w->cond);
#endif
    return 0;              /* taken asynchronously on the worker thread */
}
