/*
 * timer.c — APIC-based one-shot callback service.
 *
 * Each registered callback has an interval in microseconds and belongs
 * to one of two clock domains:
 *
 *   - GUEST (default)  — deadline in virtual TSC (tsc_now()).  Frozen
 *                        during checkpoint pauses.
 *   - HOST             — deadline in raw TSC (tsc_rdtsc()).  Keeps
 *                        ticking through pauses.
 *
 * On every LAPIC timer interrupt we:
 *
 *   1. Sample now_guest = tsc_now() and now_host = tsc_rdtsc().
 *   2. For each entry, compare its next_tsc against the sample from
 *      its own clock, firing any overdue callbacks.
 *   3. Compute the minimum per-entry delta-to-next (already in real-
 *      time TSC units regardless of domain, since guest virtual TSC
 *      runs at the same rate as real TSC when not paused).
 *   4. Rearm the LAPIC one-shot with min_delta, capped at POLL_INTERVAL_US.
 *
 * Pause semantics: when tsc_now() is frozen, GUEST entries never fire
 * (their next_tsc stays ahead of now_guest).  HOST entries are unaffected
 * and continue to fire on their own cadence.  LAPIC still fires at real
 * cadence (hardware is pause-unaware).
 *
 * The POLL_INTERVAL_US cap bounds pause-detection latency and prevents
 * LAPIC count overflow on distant deadlines.
 */

#define _GNU_SOURCE          /* PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP */
#include "tools/hist.h"
#include "tools/selfcheck.h"
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "tools/timer.h"
#include <stdio.h>   /* snprintf — §kstat-dump */
#include <string.h>  /* memset */
#include "tools/tsc.h"
#include "tools/debug/config.h"
#include "tools/serial.h"
/* ★백엔드는 하나뿐이다 (DESIGN-GUEST-TIMER §1.5) — 이 층은 호스트 스레드 위에
 * 산다.  「베어메탈 LAPIC 백엔드」는 이 설계에 없으므로 pthread 를 이음매 뒤로
 * 숨기지 않는다. */
#include <pthread.h>
/* The thread/timerfd driver and the worker dispatch live behind the timer_hw_*
 * seam, implemented by host/timer_timerfd.c. */

/* ================================================================== */
/* Registered callbacks                                                */
/* ================================================================== */

typedef enum {
    TIMER_CLOCK_GUEST,   /* next_tsc in virtual TSC (tsc_now()) */
    TIMER_CLOCK_HOST,    /* next_tsc in raw TSC  (tsc_rdtsc()) */
} timer_clock_t;

typedef struct {
    timer_func_t  func;
    void         *arg;
    UINT64        interval_tsc;  /* TSC ticks between calls */
    UINT64        next_tsc;      /* absolute deadline in the entry's clock */
    BOOLEAN       active;
    BOOLEAN       bsp_only;      /* TRUE = queue for the vCPU, never a worker */
    timer_clock_t clock;
    /* 슬롯 세대.  register/unregister 마다 오른다.  큐에 실린 발화가 «그때 그
     * 엔트리의 것» 인지를 소비자가 확인하는 유일한 수단이다 — 슬롯은 재사용
     * 되므로 인덱스만으로는 못 가린다 (사건을 색인이 아니라 내용으로 키잉). */
    UINT32        gen;
    /* P3b (timer.h) — 엣지는 타이머 스레드에서 즉시, 나머지는 큐로. */
    void        (*edge)(void *arg);
    BOOLEAN       lazy;
    BOOLEAN       nospin;        /* §win-spin-late — 1–3 ms 늦어도 되는 짧은 주기 */
    BOOLEAN       turbo_worker;  /* §turbo — 터보에서도 작업자로 (합쳐져도 되는 일 = 그리기만) */
} timer_entry_t;

static timer_entry_t entries[TIMER_MAX_FUNCS];

/* §kstat-dump (12-10 · 진단) — KSTAT_PERIOD 가 켜면 bsp_only 발화를 엔트리별로 센다 (kvm.c 가 [kstat] 줄에 싣는다).
 *   q = vCPU 로 넘긴 발화 · k = 그중 «급한» (깨움을 부른) 것.  이름은 함수 주소 → addr2line. */
volatile int g_kstat_on;
static UINT32 g_dbg_bspq[TIMER_MAX_FUNCS], g_dbg_bspk[TIMER_MAX_FUNCS];
int timer_dbg_dump(char *buf, int cap)
{
    int n = 0;
    for (int i = 0; i < TIMER_MAX_FUNCS && n < cap - 48; i++)
        if (g_dbg_bspq[i]) n += snprintf(buf + n, (size_t)(cap - n), "%lx:%u/%u,",
                                         (unsigned long)(UINTN)(entries[i].func ? (void *)entries[i].func : (void *)entries[i].edge),
                                         g_dbg_bspq[i], g_dbg_bspk[i]);
    return n;
}

/* ★§gtime-vcpu — 2 안 2 단계 (docs/cpu/DESIGN-PACER.md §9.3 · §9.5).  켜지면(`timer_vcpu_mode`) GUEST 도메인 엔트리는 휠이
 *   아니라 vCPU 가 쥔다: G 가 «실행한 사이클» 이라 벽시계로 사는 휠은 그 마감이 언제인지 모른다.  vCPU 는 페이서 자리마다
 *   `timer_vcpu_fire_due(G)` 로 만기를 마감 순서대로 발화하고, 돌려받은 «다음 마감» 까지를 예산으로 건다.  휠에 남는 일은
 *   HOST 도메인과 1 ms 동기 초인종(깃발만 — 신호·인터럽트 없음 §9.5) 둘뿐이다.  끄면 예전 그대로. */
volatile int  g_gtime_cyc;           /* gtime.h — G 의 원천이 장부다 */
volatile int  g_turbo;               /* gtime.h — §turbo */
/* gtime.h — Fast Forward outside the JIT ledger (HV engine).  Two slots, swapped
 * whole: the one not published is the one written. */
static gtime_ff_t g_ff_slot[2] = { { 0, 0, 1 }, { 0, 0, 1 } };
const gtime_ff_t *volatile g_gtime_ff = &g_ff_slot[0];
UINT32 gtime_ff_rate(void) { return (UINT32)g_gtime_ff->n; }
int gtime_ff_set(UINT32 n)
{
    static volatile int busy;
    if (n != 2 && n != 4 && n != 8) n = 1;
    while (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) __builtin_ia32_pause();
    const gtime_ff_t *cur = g_gtime_ff;
    if (cur->n != n) {
        UINT64 t = tsc_now(), g = cur->base + (t - cur->t0) * cur->n;   /* G continues where it is */
        gtime_ff_t *nx = (cur == &g_ff_slot[0]) ? &g_ff_slot[1] : &g_ff_slot[0];
        nx->base = g; nx->t0 = t; nx->n = n;
        __atomic_store_n(&g_gtime_ff, nx, __ATOMIC_RELEASE);
        g_turbo = n > 1;                     /* device side: frame skip · disk waits · typematic on the wall */
        serial_printf("[fast-forward] HV ×%u · G−tsc_now %d ms\n", (UINT64)n,
                      (INT64)(g - t) / (INT64)(tsc_per_us ? tsc_per_us : 1) / 1000);
    }
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
    timer_wake_now();                        /* re-arm the wheel at the new rate */
    return (int)n;
}
/* gtime.h — G 의 원천을 장부에서 시계로 되돌린다 (§gt-leave): 시계 원천이 지금 g 에서 이어지게 (×1) 한 «뒤» 깃발을 내린다 —
 *   깃발이 내려간 순간부터 읽는 쪽은 이 슬롯을 본다.  G 는 연속이다 (장부가 W 보다 뒤처진 몫은 그대로 남는다). */
void gtime_clock_resume(UINT64 g)
{
    const gtime_ff_t *cur = g_gtime_ff;
    gtime_ff_t *nx = (cur == &g_ff_slot[0]) ? &g_ff_slot[1] : &g_ff_slot[0];
    nx->base = g; nx->t0 = tsc_now(); nx->n = 1;
    __atomic_store_n(&g_gtime_ff, nx, __ATOMIC_RELEASE);
    g_turbo = 0;
    timer_vcpu_mode(FALSE, 0);        /* g_gtime_cyc = 0 · GUEST 엔트리는 다시 휠이 쥔다 (새 규칙으로 다시 무장) */
}
volatile UINT32 g_gtime_lag_us;      /* gtime.h — §audio-lag-debt */
static BOOLEAN g_tv_on;
static UINT64  g_tv_sync_tsc, g_tv_sync_next;   /* 동기 간격 · 다음 초인종 (호스트 raw) */
static UINT64  g_tv_next = ~0ull;    /* vCPU 가 건 예산의 끝 마감 — 그보다 이른 등록은 초인종으로 예산을 끊는다 */
UINT64 g_tv_fires, g_tv_late_sum, g_tv_late_max;   /* 발화 수 · 지각(G − 마감, TSC 틱) 합·최대 — §9.3 계수 */
BOOLEAN g_tv_late_skip;              /* 이번 발화들은 지각으로 세지 않는다 (탕감이 민 것) */

/* Wheel telemetry (read by perf_dump; see timer.h).
 *
 * The wheel's deadline rate IS the KVM_RUN preemption rate: timer_hw_arm arms
 * the preempt signal for the same instant (host/timer_timerfd.c arm_ns).  So
 * "why is VM_EXIT_INTR firing 48k times a second when the shortest registered
 * period is 1 ms" is answerable only from here — the exit counters can see the
 * rate but not WHICH entry set it. */
UINT64 g_timer_wheel_ticks;      /* timer_tick invocations */
UINT64 g_timer_fires;            /* callback invocations (catch-up counts each) */
UINT64 g_timer_min_delta_ns;     /* last rearm delta */
UINT64 g_timer_min_interval_us;  /* period of the entry that set it (0 = the cap) */
int    g_timer_min_idx = -1;     /* which entry, -1 = none/cap */
static int entry_count;

/* ================================================================== */
/* P3 — 타이밍 평면 (DESIGN-GUEST-TIMER §1.0 / §2.1 P3)                 */
/* ================================================================== */

/* 휠 상태(entries · entry_count · armed_host_tsc)를 지키는 락.
 *
 * ★P3 가 «만든» 경쟁이 아니라 «드러낸» 경쟁이다.  오늘도 등록은 두 스레드에서
 * 온다 — 게스트 I/O(vCPU)와 UI 토스트 TTL(present 워커).  휠이 vCPU 위에 앉아
 * 있어서 안 보였을 뿐이고, 휠이 자기 스레드로 나가면 즉시 보인다.
 *
 * **재귀**다.  콜백이 휠 안에서 자기 엔트리를 건드리는 것이 정상 경로이기
 * 때문이다 — PIT `ch0_fire` 는 원샷 계열에서 `ch0_halt()` → `timer_unregister`
 * 를 부르고, 그건 오늘 인라인 실행에서 이미 일어나는 일이다.  비재귀로 두면
 * 그 자리가 곧 데드락이다 (dma_mtx 가 캐스케이드 때문에 재귀인 것과 같은 이유).
 *
 * 순서: **장치락 → timer_mtx**.  timer_mtx 를 쥔 채 장치 코드로 들어가는 곳은
 * 「옛 평면의 인라인 실행」 하나뿐이고, 그건 같은 스레드의 재귀라 순환이 아니다.
 * 큐 배수(`timer_bsp_drain`)는 **반드시 락 밖에서** 콜백을 부른다 — 거기서
 * 쥐면 휠이 배수 시간만큼 멈춰, 떼어 내려던 결합을 다시 붙인다. */
static pthread_mutex_t timer_mtx = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
#define TIMER_LOCK()    pthread_mutex_lock(&timer_mtx)
#define TIMER_UNLOCK()  pthread_mutex_unlock(&timer_mtx)

/* ---- bsp_only 발화 큐 (타이머 스레드 → vCPU) --------------------------
 *
 * SPSC: 생산자는 타이머 스레드 하나, 소비자는 vCPU 하나.  락 없이 index 두 개.
 * ★큐는 «합치지» 않는다 (§1.2) — 밀린 발화는 전부 실린다.  타이머 층이 대신
 * 합치면 A2 를 타이머가 위반하면서 원인이 장치처럼 보인다.  넘치면 삼키는 대신
 * **세고 소리친다**.
 *
 * ★원샷의 이중 발화는 세대로 막힌다: 휠은 배수를 기다리지 않고 next_tsc 를
 * 계속 밀므로 느린 배수 동안 같은 원샷이 여러 번 실릴 수 있는데, 첫 콜백이
 * `timer_unregister` 하면 gen 이 올라 나머지가 stale 로 버려진다.  주기 엔트리는
 * gen 이 그대로라 catch-up 이 온전히 전달된다 — 정확히 원하는 비대칭이다. */
#define TIMER_BSPQ_SZ 1024u          /* 2 의 거듭제곱.  3.4 ms 구멍 × ~10k/s ≈ 34 */
typedef struct {
    timer_func_t func;
    void        *arg;
    UINT64       sched;
    int          idx;
    UINT32       gen;
} bspq_ent_t;
static bspq_ent_t bspq[TIMER_BSPQ_SZ];
/* TIMER_LAT=1 — every 2 s: how late the wheel handed bsp fires over (its tick vs the fire's deadline) and how late the
 *   vCPU then ran them (drain vs deadline), µs bins — «are guest timer edges spaced as programmed» (11-27 Super Tetris
 *   5.6 kHz sample DAC on WHPX: edges arrived in batches) */
static int g_tlat = -1;
static UINT64 g_tlat_w[4], g_tlat_d[4], g_tlat_t0;
static void tlat_bin(UINT64 *b, UINT64 us) { b[us < 50 ? 0 : us < 150 ? 1 : us < 500 ? 2 : 3]++; }
static UINT32     bspq_w, bspq_r;
UINT64 g_tsc_bspq_drops, g_tsc_bspq_depth_max;
static UINT64 g_tsc_bspq_stale, g_tsc_bspq_ran;

/* 생산자: 휠 스레드 전용 (timer_mtx 안에서 불린다). */
static void bspq_push(const timer_entry_t *e, int idx, UINT64 sched)
{
    UINT32 w = bspq_w;
    UINT32 depth = w - __atomic_load_n(&bspq_r, __ATOMIC_ACQUIRE);
    if (depth > g_tsc_bspq_depth_max) g_tsc_bspq_depth_max = depth;
    if (depth >= TIMER_BSPQ_SZ) { g_tsc_bspq_drops++; return; }   /* ★A2 위반 — 자가검사가 운다 */
    bspq_ent_t *q = &bspq[w & (TIMER_BSPQ_SZ - 1u)];
    q->func = e->func; q->arg = e->arg; q->sched = sched; q->idx = idx; q->gen = e->gen;
    __atomic_store_n(&bspq_w, w + 1u, __ATOMIC_RELEASE);
}

/* 소비자: vCPU 전용.  호스트 이벤트 집합의 깨우기 fd 콜백에서 불린다 —
 * 즉 오늘 휠이 돌던 바로 그 지점들이다. */
void timer_bsp_drain(void)
{
    for (;;) {
        UINT32 r = bspq_r;
        if (r == __atomic_load_n(&bspq_w, __ATOMIC_ACQUIRE)) break;
        bspq_ent_t q = bspq[r & (TIMER_BSPQ_SZ - 1u)];
        __atomic_store_n(&bspq_r, r + 1u, __ATOMIC_RELEASE);

        TIMER_LOCK();
        BOOLEAN stale = (q.idx < 0 || q.idx >= entry_count ||
                         !entries[q.idx].active || entries[q.idx].gen != q.gen);
        TIMER_UNLOCK();
        if (stale) { g_tsc_bspq_stale++; continue; }

        if (g_tlat < 0) { const char *e_ = getenv("TIMER_LAT"); g_tlat = (e_ && e_[0] == '1'); }
        if (g_tlat > 0 && tsc_per_us) {
            UINT64 nw = tsc_now();
            tlat_bin(g_tlat_d, nw > q.sched ? (nw - q.sched) / tsc_per_us : 0);
            if (!g_tlat_t0) g_tlat_t0 = nw;
            if ((nw - g_tlat_t0) / tsc_per_us >= 2000000u) {
                g_tlat_t0 = nw;
                serial_printf("[timer-lat] wheel hand-over late µs <50 %lu · <150 %lu · <500 %lu · ≥500 %lu | vCPU ran it late <50 %lu · <150 %lu · <500 %lu · ≥500 %lu\n",
                              g_tlat_w[0], g_tlat_w[1], g_tlat_w[2], g_tlat_w[3], g_tlat_d[0], g_tlat_d[1], g_tlat_d[2], g_tlat_d[3]);
                memset(g_tlat_w, 0, sizeof g_tlat_w); memset(g_tlat_d, 0, sizeof g_tlat_d);
            }
        }
        q.func(q.arg, q.sched);        /* ★락 밖 — 콜백은 휠 API 로 되돌아온다 */
        g_tsc_bspq_ran++;
    }
}

/* ================================================================== */
/* 자가검사 (DESIGN-GUEST-TIMER §0.2(3)) — ★게이트 있음: `SELFCHECK=1`     */
/*                                                                     */
/* 게스트가 할 수 있는 일은 열거할 수 없으므로 시나리오를 표본으로 덮지     */
/* 않는다.  대신 **불변식에 계측을 붙여** 앞으로의 모든 실행이 곧 시험이     */
/* 되게 한다.  어떤 게스트를 어떤 이유로 돌리든 로그에 한 줄이 남는다.       */
/*                                                                     */
/* 재는 것은 «타이머 서비스가 자기 약속을 지켰는가» 둘뿐이다:               */
/*   1. 넘겨주기 지각  = 휠이 콜백을 넘긴 순간 − 그 발화의 예정 시각        */
/*   2. 휠 구멍        = tick 과 tick 사이가 벌어진 것                     */
/* 워커 깨우기·콜백 실행시간·엔트리별 분포는 재지 않는다 — 이 층은          */
/* **항상 켜져 있어야 하므로 싸야 한다**.                                   */
/*                                                                     */
/* ★설계는 원래 «상시» 였다.  실사용에서 로그량과 부하 때문에 노브 뒤로       */
/* 옮겼다 (사용자 결정 2026-08-17, tools/selfcheck.h).  **지우지는 말 것** —  */
/* 켜면 바로 같은 자가 나온다.  그리고 꺼져 있을 때의 침묵은 «위반 없음» 이   */
/* 아니라 «안 쟀음» 이다.                                                     */
/*                                                                     */
/* 비용: tick 당 뺄셈 1 + 비교 2, 발화당 뺄셈 1 + 비교 2.  rdtsc 추가 호출  */
/* 없음(휠이 tick 진입에서 이미 샘플한 now 를 넘겨주기 시각으로 쓴다 —       */
/* tick 본문만큼 과소평가하지만 그 값은 조사 계측이 별도로 재고, 이 층은     */
/* 보수적으로 «적어도 이만큼은 늦었다» 를 말한다).                          */
/*                                                                     */
/* ★**엔트리의 자기 클럭으로 잰다.**  GUEST 도메인은 pause-aware 한          */
/* `tsc_now()` 기준이므로 체크포인트 정지·스냅샷 로드가 지각으로 잡히지      */
/* 않는다.  raw 로 재면 스냅샷 로드 한 번에 worst=654 ms 가 찍혀(실측)       */
/* 검사가 매 런 늑대를 부른다 — 정당한 정지는 위반이 아니다.                */
/*                                                                     */
/* ★A2(장기 편향)는 여기 없다.  휠 층에서는 catch-up 루프가 구조적으로      */
/* 보장하고(만기가 지나면 반드시 발화한다), 실제로 문 A2 위반은 전부        */
/* **장치 층**이었다(VGA 귀선 창 삭제).  그러므로 A2 자가검사는 장치가       */
/* 각자 갖는다 — `VGA_VR_RATE` 의 deleted 카운터가 그 첫 사례다.            */
/* ================================================================== */

UINT64 g_tsc_fires;              /* 넘겨준 발화 총수 */
UINT64 g_tsc_late_200us;         /* 그중 200 us 초과 지각 */
UINT64 g_tsc_late_1ms;           /* 그중 1 ms 초과 지각 */
UINT64 g_tsc_worst_us;           /* 최악 지각 */
int    g_tsc_worst_idx = -1;     /* 그 엔트리 */
UINT64 g_tsc_holes;              /* tick 간격 > 1 ms */
UINT64 g_tsc_hole_worst_us;
static UINT64 tsc_prev_tick_raw;
static UINT64 tsc_report_prev_raw;

/* 60 초마다 한 줄.  조용한 런도 «검사가 돌았다» 를 남겨야 하므로 위반이
 * 없어도 찍는다 — 침묵은 「위반 없음」과 「검사 안 함」을 구분 못 한다. */
static void timer_selfcheck_tick(UINT64 now_host)
{
    if (!selfcheck_on()) return;   /* §selfcheck — 기본 OFF (tools/selfcheck.h) */
    if (!tsc_report_prev_raw) { tsc_report_prev_raw = now_host; return; }
    UINT64 per_us = tsc_per_us ? tsc_per_us : 1;
    UINT64 dt_us  = (now_host - tsc_report_prev_raw) / per_us;
    if (dt_us < 60000000ULL) return;
    tsc_report_prev_raw = now_host;
    serial_printf("[timer-selfcheck] %ds: fires=%d  late>200us=%d  late>1ms=%d  "
                  "worst=%dus(entry %d)  wheel holes>1ms=%d worst=%dus\n",
                  (INT64)(dt_us / 1000000), (INT64)g_tsc_fires,
                  (INT64)g_tsc_late_200us, (INT64)g_tsc_late_1ms,
                  (INT64)g_tsc_worst_us, (INT64)g_tsc_worst_idx,
                  (INT64)g_tsc_holes, (INT64)g_tsc_hole_worst_us);
    /* 큐가 그 «지각» 의 나머지 절반이다.  휠은 제때 돌아도
     * vCPU 가 안 빼 가면 콜백은 늦는다 — 그래서 깊이·삼킴을 같이 찍는다.
     * ★drops 는 0 이어야 한다.  0 이 아니면 엣지를 잃은 것이고 A2 위반이다. */
    serial_printf("[timer-selfcheck]   bspq: ran=%d  stale(one-shot 정리)=%d  "
                  "depth_max=%d/%d  ★drops=%d\n",
                  (INT64)g_tsc_bspq_ran, (INT64)g_tsc_bspq_stale,
                  (INT64)g_tsc_bspq_depth_max, (INT64)TIMER_BSPQ_SZ,
                  (INT64)g_tsc_bspq_drops);
    g_tsc_fires = g_tsc_late_200us = g_tsc_late_1ms = 0;
    g_tsc_worst_us = 0; g_tsc_worst_idx = -1;
    g_tsc_holes = g_tsc_hole_worst_us = 0;
    g_tsc_bspq_ran = g_tsc_bspq_stale = g_tsc_bspq_depth_max = 0;
    /* ★drops 는 창 경계에서 지우지 않는다 — 누적이다.  「이 창엔 없었다」가
     * 「한 번도 없었다」로 읽히면 안 된다. */
}

/* Maximum rearm interval — bounds pause-detection latency and caps
 * the LAPIC initial-count write to a comfortable range.  100 ms. */
#define POLL_INTERVAL_US  100000ULL

/* When the host one-shot is currently set to fire, in RAW TSC.
 *
 * ★The wheel only re-arms from timer_tick, so a deadline registered BETWEEN
 * ticks used to wait for whatever was already armed — up to POLL_INTERVAL_US.
 * That is invisible for periodic sources (their first fire being late by less
 * than one period of some other entry changes nothing) and fatal for one-shots,
 * which are armed precisely because the guest is about to WAIT on them.
 *
 * Measured 2026-08-12 with the layer in isolation (timer.o + timer_timerfd.o,
 * no guest): with a 14.285 ms entry owning the wheel — the VGA retrace period
 * on the axis that hangs — a freshly registered 7 us entry fired after 12, 16,
 * 20, 21 and 64 ms, even with the tightest possible drain loop.  7 us IS a real
 * arming: the period Award BIOS programs PIT ch0 mode 0 with count 8 and spins
 * on IRQ0 (E000:0F5C, POST code 0x18); when that IRQ misses the spin the BIOS
 * halts at `cli; jmp $` and the machine never boots.  Intermittently, because
 * whether it misses depends on how much of the OTHER entry's period was left. */
static UINT64 armed_host_tsc;

/* Arm the host one-shot for `delta` from now and remember when that lands. */
int g_timer_arm_precise;          /* §win-timer-spin — the deadline being armed is a fast timer's: 1 = period ≤ 2 ms · 2 = < 0.5 ms (§wheel-vcpu keeps the spin) */
static int fast_level(UINT64 interval_tsc) { return interval_tsc < 500u * (tsc_per_us ? tsc_per_us : 1) ? 2 : 1; }
static void arm_from_now(UINT64 delta_tsc)
{
    armed_host_tsc = tsc_rdtsc() + delta_tsc;
    timer_hw_arm(delta_tsc);
}

/* §pause-kick — 정지가 «풀린 순간» 휠을 깨운다 (DESIGN-GUEST-TIMER §1.2 «제어 채널»).
 *
 * 정지 중에는 GUEST 도메인 엔트리가 최소 기한 계산에서 빠지므로(timer_tick), 해제된
 * 사실을 휠이 알아야 다시 무장한다.  그런데 아무도 안 알려 주고 POLL_INTERVAL_US
 * (100 ms) 캡이 그것을 대신하고 있었다 — 그래서 **재개 직후 첫 게스트 타이머가 최대
 * 100 ms 늦었다**.  문서는 이 제어 채널이 필요하다고 적어 놓고(§1.2, 실측된 실패
 * 사례까지 인용) 구현은 캡으로 갈음돼 있었다.  여기서 그 한 줄을 채운다.
 *
 * 하는 일은 «즉시 깨어나라» 뿐이다 — 최소 기한 계산을 여기서 다시 하지 않는다.
 * 그 계산은 휠 스레드의 일이고, 여기서 하면 콜백이 UI 스레드에서 돌 위험이 생긴다.
 * 깨어난 휠이 자기 문맥에서 정상 경로로 다시 무장한다.
 *
 * 락: 호출자(ui.c 재개 경로)는 실행 루프 밖이고, timer_mtx 는 §lock-holds-nothing
 * 이라 «타이머락 → 장치락» 간선이 없다.  ABBA 가 성립하지 않는다.
 * 경합: 휠이 마침 timer_tick 안이면 그 끝의 재무장이 이 깨우기를 덮을 수 있다.
 * 그때는 100 ms 캡이 그대로 안전망이다(즉 최악이 예전과 같고, 보통은 즉시다). */
void timer_wake_now(void)
{
    TIMER_LOCK();
    arm_from_now(1);            /* ≈지금 — 휠이 깨어나 제대로 다시 무장한다 */
    TIMER_UNLOCK();
    { static BOOLEAN noted;     /* 채널이 실제로 배선됐다는 한 줄 (최초 1회) */
      if (!noted) { noted = TRUE;
          serial_print("[timer] resume kick — 정지 해제를 휠에 알린다 (§pause-kick)\n"); } }
}

/* Pull the host wake forward if this entry is due before the armed one.
 *
 * Only ever moves the deadline EARLIER: the wheel still owns the real schedule
 * and will re-arm to the true minimum when it runs, so an early wake costs one
 * extra pass over a handful of entries, never a missed deadline.  A GUEST-clock
 * entry under a pause is skipped for the same reason timer_tick skips it — it
 * cannot fire until unpause, so pulling the wake forward would only busy-spin. */
static void arm_if_sooner(const timer_entry_t *e)
{
    if (!e->active) return;
    if (g_tv_on && e->clock == TIMER_CLOCK_GUEST) {      /* §gtime-vcpu — vCPU 의 예산이 이 마감을 넘어 걸려 있으면 끊는다 */
        if (e->next_tsc < g_tv_next) { g_tv_next = e->next_tsc; timer_hw_ring_doorbell(); }
        return;
    }
    if (e->clock == TIMER_CLOCK_GUEST && tsc_paused) return;

    UINT64 now = (e->clock == TIMER_CLOCK_HOST) ? tsc_rdtsc() : guest_now();
    UINT64 delta = (e->next_tsc > now) ? (e->next_tsc - now) : 1;
    if (e->clock == TIMER_CLOCK_GUEST) delta = gtime_to_host_delta(delta);   /* Fast Forward — guest time runs ×n */
    if (delta > POLL_INTERVAL_US * tsc_per_us) return;   /* the cap already covers it */
    if (tsc_rdtsc() + delta < armed_host_tsc) {
        g_timer_arm_precise = !e->lazy && !e->nospin && e->interval_tsc && e->interval_tsc <= 2000u * (tsc_per_us ? tsc_per_us : 1)   /* §win-spin-lazy */
                              ? fast_level(e->interval_tsc) : 0;
        arm_from_now(delta);
    }
}

/* ================================================================== */
/* Wheel tick (timer thread) — fires due entries and rearms            */
/* ================================================================== */

static void timer_tick(void)
{
    UINT64 now_guest = guest_now();
    UINT64 now_host  = tsc_rdtsc();
    UINT32 queued    = 0;

    /* ★휠 상태 전체를 한 패스 동안 쥔다.  P3 평면에서는 이 안에서 장치 코드가
     * 돌지 않으므로(전부 큐잉/워커 깨우기) 유지 시간은 µs 다.  옛 평면에서는
     * 인라인 콜백이 이 안에서 돌지만 재귀 락이라 자기 재진입은 문제가 없다. */
    TIMER_LOCK();
    /* §dispatch-outside-lock — 넘기기는 타이머 DB 접근이 아니다(워커 테이블 락 +
     * 슬롯 스캔 + condvar + 필요시 pthread_create).  실측 2026-08-19: 그것이
     * timer_mtx 유지의 대부분이었다(5초 중 0.68초, 1회 최대 4.1 ms).  락 안에서는
     * «누구를 넘길지» 만 모으고, 실제 넘기기는 UNLOCK 뒤에서 한다. */
    /* ★크기: 엔트리 수가 아니라 «캐치업 발화 수» 로 잡아야 한다.  만기 루프는
     * `while (e->next_tsc <= now)` 라 한 패스에서 같은 엔트리가 놓친 만큼 반복
     * 발화한다(주석이 그 캐치업을 자르지 말라고 명시한다).  16 으로 잡았더니
     * 넘침 폴백이 돌아 그 패스가 33 ms 동안 락을 쥐었다 — 실측 2026-08-19. */
#define TIMER_DQ_MAX 512u
    struct { void (*edge)(void *); timer_func_t func; void *arg; UINT64 sched; }
        dq[TIMER_DQ_MAX];
    UINT32 dq_n = 0;

    /* Start at the POLL_INTERVAL cap so no-active-entries and
     * all-entries-far-in-future cases fall out of the same min logic. */
    UINT64 min_delta = POLL_INTERVAL_US * tsc_per_us;
    int    fast = 0;                 /* §win-timer-spin — an active entry with a period ≤ 2 ms */
    int    min_idx   = -1;
    g_timer_wheel_ticks++;

    /* 상시 자가검사 — tick 간격(휠 구멍).  게이트 없음.  ★게스트 시간으로
     * 재므로 일시정지는 0 으로 접힌다. */
    if (tsc_prev_tick_raw && tsc_per_us) {
        UINT64 g = (now_guest > tsc_prev_tick_raw)
                 ? (now_guest - tsc_prev_tick_raw) / tsc_per_us : 0;
        if (g > 1000) {
            g_tsc_holes++;
            if (g > g_tsc_hole_worst_us) g_tsc_hole_worst_us = g;
        }
    }
    tsc_prev_tick_raw = now_guest;
    timer_selfcheck_tick(now_guest);

    for (int i = 0; i < entry_count; i++) {
        timer_entry_t *e = &entries[i];
        if (!e->active) continue;

        if (g_tv_on && e->clock == TIMER_CLOCK_GUEST) continue;   /* §gtime-vcpu — vCPU 가 쥔다 */
        UINT64 now = (e->clock == TIMER_CLOCK_HOST) ? now_host : now_guest;

        /* Catch-up: fire every missed interval.  The wheel stays "dumb" — it
         * advances next_tsc one interval per fire — so a device that keeps
         * per-call bookkeeping in lock-step with next_tsc (PIT ch0_fire:
         * cycle_start_tsc += interval, for accurate counter readback) stays
         * consistent across a stall.  Catch-up storms are handled DEVICE-side,
         * not here: periodic IRQ sources coalesce their spark (pic_spark_irq_
         * coalesce — PIT/RTC: one IR latch per period regardless of missed
         * edges, the real-HW behavior), typematic self-limits to one repeat per
         * due interval, and rate sources (audio) self-pace off measured Δt.
         * A blunt per-pass cap here would instead desync those device counters
         * from next_tsc — do NOT add one. */
        while (e->active && e->next_tsc <= now) {
            /* bsp_only (+ the debug force) is queued for the vCPU; everything
             * else is collected and handed to a worker thread outside the lock
             * (run inline only if that hand-off fails). */
            /* 상시 자가검사 — 넘겨주기 지각.  rdtsc 추가 없이 tick 진입 샘플을
             * 쓰고, **엔트리의 자기 클럭**(`now` = 도메인별 샘플)으로 잰다. */
            if (tsc_per_us) {
                UINT64 late = (now > e->next_tsc)
                            ? (now - e->next_tsc) / tsc_per_us : 0;
                g_tsc_fires++;
                if (g_tlat > 0 && e->bsp_only) tlat_bin(g_tlat_w, late);
                if (late > 200)  g_tsc_late_200us++;
                if (late > 1000) g_tsc_late_1ms++;
                if (late > HIST_LATE_MS * 1000u) hist_ev(HIST_LATE, 0, 0, (UINT32)(late / 1000u), 0);
                if (late > g_tsc_worst_us) { g_tsc_worst_us = late; g_tsc_worst_idx = i; }
            }

            UINT64 sched = e->next_tsc;   /* 이 발화의 기한 (엔트리 자신의 클럭) */
            BOOLEAN run_here = (DEBUG_TIMER_BSP_ONLY || e->bsp_only);
            if (run_here) {
                /* 휠은 vCPU 가 아니다.  bsp_only 는 «지금 여기서» 돌면 안
                 * 되므로(피벗 §2.4 의 의미론) 큐에 싣는다.
                 * 넘겨주기는 여기서 끝 — 타이밍 평면은 절대 기다리지 않는다. */
                if (dq_n >= TIMER_DQ_MAX) break;   /* §lock-holds-nothing (아래) */
                bspq_push(e, i, sched);
                /* P3b: 엣지 조각도 **모으기만** 한다.  ★2026-08-19: 예전에는 여기서
                 * 즉시 불렀다(「가장 이른 순간」이 이유였다).  그 한 줄이 timer_mtx
                 * 안에서 장치(PIC)로 들어가는 유일한 통로였고, 「타이머 락은 오직
                 * 타이머 큐 접근용」이라는 규율의 예외였다.  락 밖으로 옮겨도 지연은
                 * 수 µs 이고, 예외를 없애면 BA 간선이 «설계상» 사라진다. */
                if (e->edge) {
                    dq[dq_n].edge = e->edge; dq[dq_n].func = NULL;
                    dq[dq_n].arg = e->arg;   dq[dq_n].sched = sched; dq_n++;
                } else if (!e->lazy) { queued++; if (g_kstat_on) g_dbg_bspk[i]++; }   /* 깨워야 하는 «급한» 넘겨주기 */
                if (g_kstat_on) g_dbg_bspq[i]++;
            } else {
                if (dq_n >= TIMER_DQ_MAX) break;   /* §lock-holds-nothing */
                dq[dq_n].edge = NULL;
                dq[dq_n].func = e->func; dq[dq_n].arg = e->arg;
                dq[dq_n].sched = sched; dq_n++;    /* 락 밖에서 처리한다 */
            }
            e->next_tsc += e->interval_tsc;
            g_timer_fires++;
        }

        /* A frozen GUEST-clock entry can't fire until unpause (now_guest is
         * stuck below its deadline), so it must NOT pull the rearm in — else a
         * guest entry whose deadline sits just past the freeze point makes the
         * driver rearm near-zero and busy-spin for the whole pause.  Skip its
         * contribution; the POLL_INTERVAL cap still bounds unpause-detection
         * latency, and HOST-clock entries keep their own cadence. */
        if (e->active && !(e->clock == TIMER_CLOCK_GUEST && tsc_paused)) {
            /* §win-timer-spin — only a guest-clock entry the vCPU runs (an IRQ source: PIT · RTC · device completions)
             *   needs its edge on time; the display's 1 ms present_tick and the VGA band renderer (~0.9 ms, workers) are
             *   always there and do not (11-27: counting them spun a core on an idle Win98 desktop). */
            /* ★§win-spin-lazy (12-19) — a lazy entry does not wake the vCPU (it runs where the vCPU comes out anyway), so its edge
             *   being late costs nothing: no spin for it.  The Hybrid meter's 1 ms window timer (hyb_meter.c §fx-lazy · lazy while on
             *   HV) spun a host core on Windows for the whole HV stretch — Win98 Cirrus HV_ONLY with the meter on: warm notepad 50–54
             *   ↔ 42–49 ms off · HYBRID 54–60 (meter always on).  Windows only in effect (the flag feeds osa_timerfd_precise). */
            if (e->bsp_only && !e->lazy && !e->nospin && e->clock == TIMER_CLOCK_GUEST && e->interval_tsc && e->interval_tsc <= 2000u * (tsc_per_us ? tsc_per_us : 1)) {
                const int l_ = fast_level(e->interval_tsc);
                if (l_ > fast) fast = l_;
            }
            UINT64 delta = (e->next_tsc > now) ? (e->next_tsc - now) : 1;
            if (e->clock == TIMER_CLOCK_GUEST) delta = gtime_to_host_delta(delta);   /* Fast Forward ×n */
            if (delta < min_delta) { min_delta = delta; min_idx = i; }
        }
    }

    if (g_tv_on) {                    /* §gtime-vcpu §9.5 — 1 ms 동기 초인종: 깃발만 세운다 */
        if (now_host >= g_tv_sync_next) {
            timer_hw_ring_doorbell();
            g_tv_sync_next = now_host + g_tv_sync_tsc;
        }
        if (g_tv_sync_next - now_host < min_delta) { min_delta = g_tv_sync_next - now_host; min_idx = -1; }
    }
    g_timer_min_idx        = min_idx;
    g_timer_min_delta_ns   = min_delta * 1000ULL / (tsc_per_us ? tsc_per_us : 1);
    g_timer_min_interval_us = (min_idx >= 0)
        ? entries[min_idx].interval_tsc / (tsc_per_us ? tsc_per_us : 1) : 0;

    g_timer_arm_precise = fast;      /* any fast timer running: its next edge may come right after the armed deadline */
    arm_from_now(min_delta);
    TIMER_UNLOCK();

    /* §dispatch-outside-lock — 여기서 넘긴다.  넘기기가 실패하면(워커 슬롯 소진 등)
     * 그 콜백은 여기서 인라인으로 돈다 — 락 밖이므로 DB 를 막지 않는다. */
    /* §lock-holds-nothing — 타이머 락은 «타이머 DB 접근용» 이다.  부를 함수와 인자를
     * 받아 왔으면 놓는다.  엣지 호출·워커 넘기기·인라인 폴백·스레드 생성은 전부
     * 여기(락 밖)에서 한다.  그래야 `timer_mtx → 장치락` (BA) 간선이 아예 없고,
     * ABBA 가 «설계상» 성립하지 않는다.
     *
     * 엣지를 먼저 도는 이유: 그 조각의 존재 이유가 「가장 이른 순간에 IRQ 선을
     * 세운다」이기 때문이다. */
    for (UINT32 k = 0; k < dq_n; k++)
        if (dq[k].edge) dq[k].edge(dq[k].arg);
    for (UINT32 k = 0; k < dq_n; k++)
        if (dq[k].func && timer_hw_dispatch(dq[k].func, dq[k].arg, dq[k].sched) != 0)
            dq[k].func(dq[k].arg, dq[k].sched);


    /* 깨우기는 락 밖에서, 그리고 **큐에 실제로 뭔가 들어갔을 때만**.
     *
     * ★처음엔 조건 없이 매 tick 보냈다 — 「옛 평면에서도 타이머 fd 가 vCPU 의
     * poll 집합에 있었으니 깨우기 빈도를 보존하자」는 논리였다.  **측정이 그
     * 논리를 기각했다** (2026-08-17, SR CREDITS): 할 일 없는 깨우기가 게스트
     * 실행을 들쑤셔, 게스트가 「귀선을 본 뒤 스크롤 레지스터를 쓸 때까지」의
     * 시간이 스프레드 372 → 819 µs 로 벌어졌다.  그 폭은 스크롤 두 소비 지점의
     * 간격 Δ(1513 µs)와 같은 자릿수라, 쓰기가 경계를 프레임마다 넘나들며
     * **가로 진동**으로 보였다.  보존하려던 성질(HLT 파크 깨우기·호스트 입력
     * 배수)은 전부 poll 집합의 다른 fd 가 이미 덮는다 — 지킨 것은 없고 값만
     * 치렀다.
     *
     * 「방해는 할 일이 있을 때만」이 §0.2(1) 의 결합면 축소와 같은 원칙이다. */
    if (queued)
        timer_hw_notify_bsp();
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void timer_init(void)
{
    /* Arm the first firing at POLL_INTERVAL — no entries registered yet.
     * Once consumers register, each subsequent rearm comes from
     * timer_tick which picks up whatever deadlines are shortest. */
    armed_host_tsc = tsc_rdtsc() + POLL_INTERVAL_US * tsc_per_us;

    /* 휠은 전용 스레드에서 돈다 (DESIGN-GUEST-TIMER §2.1 P3a). */
    timer_hw_start_thread(timer_tick, POLL_INTERVAL_US * tsc_per_us);

    serial_printf("[TIMER] Started (one-shot, poll=%dus, dedicated thread)\n",
                  (INT64)POLL_INTERVAL_US);
}

void timer_census(const char *tag);   /* §timer-census (아래) */
static int timer_register_internal(timer_func_t func, void *arg,
                                   UINT64 interval_us, BOOLEAN bsp_only,
                                   timer_clock_t clock)
{
    /* Reuse the first inactive slot so handles stay stable across
     * unregister — callers may hold handles to other timers. */
    TIMER_LOCK();
    int handle = -1;
    for (int i = 0; i < entry_count; i++) {
        if (!entries[i].active) { handle = i; break; }
    }
    if (handle < 0) {
        if (entry_count >= TIMER_MAX_FUNCS) {
            TIMER_UNLOCK();
            /* §timer-full — 표가 찼다.  −1 만 돌려주면 부른 장치가 «등록됐다» 고 믿고 조용히 죽는다:
             * i8042 페이서가 그랬다 (2026-10-01 — 가드 감사·JIT_STATS·계측 타이머가 16 칸을 채워
             * 여러 바이트 응답이 큐에 갇혔고, 몇 시간 뒤 MOUSE 탐지 실패 → DOS 런어웨이로만 보였다).
             * 거부된 콜백과 표 전체를 찍고 얼린다 (프로덕션 빌드는 로그만). */
            serial_printf("[timer] ★★표가 찼다 (%d 칸) — func=%lx interval=%luus bsp=%d 등록 거부\n",
                          (INT64)TIMER_MAX_FUNCS, (UINT64)(UINTN)func, interval_us, (INT64)bsp_only);
            timer_census("표가 찼다");
#if DEBUG_MODE >= 1 && DEBUG_FREEZE
            { void debug_freeze_request(const char *, BOOLEAN);
              debug_freeze_request("timer: registry full — registration refused", TRUE); }
#endif
            return -1;
        }
        handle = entry_count++;
    }

    timer_entry_t *e = &entries[handle];
    e->gen++;                    /* 슬롯 재사용 — 큐에 남은 옛 발화를 무효화한다 */
    e->func         = func;
    e->arg          = arg;
    e->interval_tsc = tsc_per_us * interval_us;
    e->next_tsc     = ((clock == TIMER_CLOCK_HOST) ? tsc_rdtsc() : guest_now())
                      + e->interval_tsc;
    e->active       = TRUE;
    e->bsp_only     = bsp_only;
    e->clock        = clock;
    /* ★슬롯은 재사용된다 — P3b 속성은 반드시 여기서 지운다.  안 지우면 새
     * 등록자가 앞 임차인의 엣지 콜백을 물려받아 «엉뚱한 IRQ 를 세우는 타이머»가
     * 된다 (기계의 사실을 옆에 베낀 것이 조용히 썩는 그 부류). */
    e->edge         = NULL;
    e->lazy         = FALSE;
    e->nospin       = FALSE;
    e->turbo_worker = FALSE;

    /* Report any registration fast enough to dominate the wheel — and with it
     * the KVM_RUN preemption rate (timer_hw_arm arms the preempt signal for the
     * wheel's next deadline).  Nothing legitimate in this machine is below
     * ~122 us (an RTC periodic at its maximum 8192 Hz), so a period under that
     * is either a device mis-deriving its timing or a guest programming an
     * absurd divisor — and either way it is the thing to look at first when the
     * exit counters show a storm.  Bounded so a re-arming device cannot flood.
     *
     * ★A hit is not automatically a defect — the wheel has no one-shot concept,
     * so a genuine 82C54 MODE-0 arming lands here as a "period".  Measured: the
     * Award BIOS at E000:0F7E programs ch0 mode 0 with count 8 (~7 us), spins
     * until its IRQ0 lands, then restores mode 2 / 65536; ch0_fire calls
     * ch0_halt() for the one-shot family, so that entry fires ONCE and
     * unregisters.  What matters is whether the short period PERSISTS — read
     * `[PERF:wheel] by_entry=/its_period_us=` for that, not this line. */
    if (interval_us < 122) {
        static int shown;
        if (shown < 24) { shown++;
            serial_print("[timer] FAST register: entry=");
            serial_print_dec((UINT32)handle);
            serial_print(" period_us=");
            serial_print_dec((UINT32)interval_us);
            serial_print(" func=0x");
            serial_print_hex((UINT32)(UINTN)func);
            serial_print("\n");
        }
    }

    /* Pull the host wake forward if this entry is due first.  This used to be a
     * deliberate no-op ("the running one-shot will fire at its currently-
     * scheduled deadline, at most POLL_INTERVAL_US away, and pick the new entry
     * up from there") — see armed_host_tsc for the measurement that retired it. */
    arm_if_sooner(e);

    TIMER_UNLOCK();
    return handle;
}

int timer_register(timer_func_t func, void *arg, UINT64 interval_us)
{
    return timer_register_internal(func, arg, interval_us, FALSE, TIMER_CLOCK_GUEST);
}

int timer_register_bsp(timer_func_t func, void *arg, UINT64 interval_us)
{
    return timer_register_internal(func, arg, interval_us, TRUE, TIMER_CLOCK_GUEST);
}

int timer_register_host(timer_func_t func, void *arg, UINT64 interval_us)
{
    return timer_register_internal(func, arg, interval_us, FALSE, TIMER_CLOCK_HOST);
}

int timer_register_host_bsp(timer_func_t func, void *arg, UINT64 interval_us)
{
    return timer_register_internal(func, arg, interval_us, TRUE, TIMER_CLOCK_HOST);
}

/* Remaining time until this entry's next fire, in microseconds.  0 = the entry
 * is inactive or already due.
 *
 * Exists for SNAPSHOTS.  A one-shot completion timer (a device modelling "the
 * media access takes this long") is the one piece of machine state that lives
 * ONLY here: the guest side says "busy" but nothing in any guest register says
 * WHEN it ends, so a save that omits it produces a load that is busy forever.
 * Devices whose deadline IS derivable from saved guest registers (PIT mode 0
 * recomputes from reload/mode) do not need this — they rebuild it themselves. */
UINT64 timer_remaining_us(int handle)
{
    if (handle < 0) return 0;
    TIMER_LOCK();
    UINT64 rem = 0;
    if (handle < entry_count) {
        timer_entry_t *e = &entries[handle];
        if (e->active && tsc_per_us) {
            UINT64 now = (e->clock == TIMER_CLOCK_HOST) ? tsc_rdtsc() : guest_now();
            if (e->next_tsc > now) rem = (e->next_tsc - now) / tsc_per_us;
        }
    }
    TIMER_UNLOCK();
    return rem;
}

/* §timer-census — 「같은 콜백이 레지스트리에 몇 개 걸려 있나」.
 *
 * timer_register_internal 은 «비활성 슬롯 재사용, 없으면 추가» 라서, 기존 handle 을
 * unregister 하지 않고 다시 등록하면 옛 엔트리가 active 인 채 남아 **같은 콜백이 두
 * 곳에서 발화한다**.  그런 누수는 「발화율이 2 배」로 나타날 것 같지만, 게스트가
 * 인터럽트를 막고 있거나 PIC 가 IRR 에서 병합하면 라인 위에서 사라져 **올림 수만
 * 보면 안 보인다** — 그래서 레지스트리 자체를 센다(장치·게스트 양쪽이 아니라 그
 * 사이의 층). */
void timer_census(const char *tag)
{
    TIMER_LOCK();
    int n = 0;
    for (int i = 0; i < entry_count; i++) {
        if (!entries[i].active) continue;
        n++;
        serial_printf("[timer-census] %a #%d func=%lx interval=%luus bsp=%d\n",
                      tag, (INT64)i, (UINT64)(UINTN)entries[i].func,
                      tsc_per_us ? entries[i].interval_tsc / tsc_per_us : 0,
                      (INT64)entries[i].bsp_only);
    }
    serial_printf("[timer-census] %a — 활성 %d / 슬롯 %d\n",
                  tag, (INT64)n, (INT64)entry_count);
    TIMER_UNLOCK();
}

void timer_unregister(int handle)
{
    if (handle < 0) return;
    TIMER_LOCK();
    if (handle < entry_count) {
        /* Mark inactive without shifting — other consumers' handles must
         * stay valid.  The slot will be reused by the next register call.
         * ★gen 을 올려 **이미 큐에 실린 이 엔트리의 발화를 무효화**한다.  원샷
         * (FDC/ATA/MPU-401 완료)이 배수 지연 동안 두 번 실렸다가 두 번 도는
         * 것을 막는 것이 이 한 줄이다 — 첫 콜백이 여기 오면 나머지는 stale. */
        entries[handle].active = FALSE;
        entries[handle].gen++;
    }
    TIMER_UNLOCK();
}

/* P3b — timer.h 의 계약을 읽고 쓸 것.  둘 다 «지금 무장된 기한» 은 안 건드린다. */
void timer_set_edge(int handle, void (*edge)(void *arg))
{
    if (handle < 0) return;
    TIMER_LOCK();
    if (handle < entry_count) entries[handle].edge = edge;
    TIMER_UNLOCK();
}

/* §observe-catchup — timer.h 의 계약.  휠이 늦게 깨어 «기한은 지났는데 엣지는 아직» 인 틈을
 * 게스트가 관측하면 안 된다.  휠이 할 일을 그 자리에서 대신한다: 락 안에서 만기 발화를 큐에
 * 싣고 next_tsc 를 전진시킨다(그래서 휠은 같은 기한을 다시 발화하지 않는다), 엣지는 락 밖에서
 * 발화 수만큼 — timer_tick 의 만기 루프와 같은 규칙이다. */
UINT64 timer_edge_overdue(int handle)
{
    if (handle < 0 || handle >= entry_count) return 0;
    timer_entry_t *e = &entries[handle];
    UINT64 now = guest_now(), nt = __atomic_load_n(&e->next_tsc, __ATOMIC_RELAXED);
    return (e->edge && e->active && nt <= now) ? now - nt : 0;
}
void timer_catch_up_edge(int handle)
{
    if (handle < 0 || handle >= entry_count) return;
    timer_entry_t *e = &entries[handle];
    UINT64 now = guest_now();
    /* 락 없는 사전 판정 — 대부분의 관측은 기한 전이다.  틀려도 아래에서 락 안에서 다시 본다. */
    if (!e->edge || __atomic_load_n(&e->next_tsc, __ATOMIC_RELAXED) > now) return;

    void (*edge)(void *) = NULL;
    void *arg = NULL;
    UINT32 n = 0;
    TIMER_LOCK();
    if (e->active && e->edge && e->bsp_only && e->clock == TIMER_CLOCK_GUEST && !tsc_paused) {
        while (e->next_tsc <= now && n < TIMER_DQ_MAX) {
            bspq_push(e, handle, e->next_tsc);
            e->next_tsc += e->interval_tsc;
            g_timer_fires++;
            n++;
        }
        edge = e->edge;
        arg  = e->arg;
    }
    TIMER_UNLOCK();
    for (UINT32 k = 0; k < n; k++)
        edge(arg);
    if (n && g_tv_on) timer_hw_ring_doorbell();   /* §gtime-vcpu — 휠의 깨우기가 없다: 경계가 큐를 비우게 */
}

void timer_set_turbo_worker(int handle)
{
    if (handle < 0) return;
    TIMER_LOCK();
    if (handle < entry_count) entries[handle].turbo_worker = TRUE;
    TIMER_UNLOCK();
}

void timer_set_nospin(int handle, BOOLEAN on)
{
    if (handle < 0) return;
    TIMER_LOCK();
    if (handle < entry_count) entries[handle].nospin = on;
    TIMER_UNLOCK();
}

void timer_set_lazy(int handle, BOOLEAN lazy)
{
    if (handle < 0) return;
    TIMER_LOCK();
    if (handle < entry_count) entries[handle].lazy = lazy;
    TIMER_UNLOCK();
}

void timer_fire_now(int handle)
{
    if (handle < 0) return;
    TIMER_LOCK();
    if (handle < entry_count && entries[handle].active) {
        timer_entry_t *e = &entries[handle];
        const UINT64 now = (e->clock == TIMER_CLOCK_HOST) ? tsc_rdtsc() : guest_now();
        e->lazy = FALSE;
        if (e->next_tsc > now) e->next_tsc = now;
        arm_if_sooner(e);
    }
    TIMER_UNLOCK();
}

void timer_set_interval(int handle, UINT64 interval_us)
{
    if (handle < 0) return;
    TIMER_LOCK();
    if (handle >= entry_count) { TIMER_UNLOCK(); return; }
    timer_entry_t *e = &entries[handle];
    if (!e->active) { TIMER_UNLOCK(); return; }
    /* Same alarm as the registration path (see there): a period this short makes
     * this entry the wheel's permanent next-deadline, and the wheel's deadline
     * rate is the KVM_RUN preemption rate.  set_interval is the likelier source
     * of the two, because the three callers all DERIVE the period from guest
     * state (VGA CRTC timing, PS/2 sample rate, PIT divisor) — so a half-written
     * register or a nonsense divisor lands here, not at registration. */
    if (interval_us < 122) {
        static int shown;
        if (shown < 24) { shown++;
            serial_print("[timer] FAST set_interval: entry=");
            serial_print_dec((UINT32)handle);
            serial_print(" period_us=");
            serial_print_dec((UINT32)interval_us);
            serial_print(" func=0x");
            serial_print_hex((UINT32)(UINTN)e->func);
            serial_print("\n");
        }
    }
    e->interval_tsc = tsc_per_us * interval_us;
    /* next_tsc deliberately untouched — the next fire still lands at
     * its existing deadline; subsequent fires advance by the new
     * interval. */
    arm_if_sooner(e);   /* that existing deadline may still beat the armed one */
    TIMER_UNLOCK();
}

/* Move this entry's next deadline (absolute, in the entry's clock) — for a device that restores a cycle already under
 * way (PIT counter 0's phase after a snapshot load or a §kirq import: registration alone puts the first fire a whole
 * interval from «now», and the time already spent in the cycle is lost on every load).  Later fires keep the interval. */
void timer_set_next(int handle, UINT64 next_tsc)
{
    if (handle < 0) return;
    TIMER_LOCK();
    if (handle < entry_count && entries[handle].active) {
        entries[handle].next_tsc = next_tsc;
        arm_if_sooner(&entries[handle]);
    }
    TIMER_UNLOCK();
}

/* ================================================================== */
/* §gtime-vcpu — vCPU 가 GUEST 도메인 마감을 쥔다 (DESIGN-PACER §9.3)    */
/* ================================================================== */

void timer_vcpu_mode(BOOLEAN on, UINT64 sync_us)
{
    TIMER_LOCK();
    g_tv_sync_tsc  = (sync_us ? sync_us : 1u) * tsc_per_us;
    g_tv_sync_next = tsc_rdtsc() + g_tv_sync_tsc;
    g_tv_next      = ~0ull;
    g_tv_on        = on;
    __atomic_store_n(&g_gtime_cyc, on ? 1 : 0, __ATOMIC_SEQ_CST);
    arm_from_now(1);              /* 휠이 새 규칙으로 다시 무장한다 (초인종 포함) */
    TIMER_UNLOCK();
}

/* G 에 만기인 GUEST 엔트리를 «마감 순서대로» 발화한다 — vCPU 스레드에서만.  bsp_only 는 여기서(엣지 → 콜백), 나머지(RTC ·
 * VGA 래스터)는 작업자로 넘긴다 (거절되면 여기서).  콜백은 락 밖에서 — 휠 API 로 되돌아온다(원샷의 unregister 등).
 * 반환 = 다음 마감 (없으면 ~0). */
UINT64 timer_vcpu_fire_due(UINT64 g)
{
    for (UINT32 n = 0; n < 100000u; n++) {
        int best = -1;
        UINT64 bn = ~0ull;
        TIMER_LOCK();
        for (int i = 0; i < entry_count; i++) {
            const timer_entry_t *e = &entries[i];
            if (e->active && e->clock == TIMER_CLOCK_GUEST && e->next_tsc < bn) { bn = e->next_tsc; best = i; }
        }
        if (best < 0 || bn > g) { g_tv_next = bn; TIMER_UNLOCK(); return bn; }
        timer_entry_t *e = &entries[best];
        timer_func_t func = e->func;
        void *arg = e->arg, (*edge)(void *) = e->edge;
        /* §turbo — 작업자에 넘긴 발화는 도는 중이면 하나로 합쳐진다.  터보의 HLT 는 마감을 µs 안에 연달아 밟으니 RTC 틱·IRQ8 이
         * 사라진다 — 합쳐져도 되는 그리기 말고는 여기서 부른다. */
        BOOLEAN bsp = (BOOLEAN)(DEBUG_TIMER_BSP_ONLY || e->bsp_only || (g_turbo && !e->turbo_worker));
        UINT64 sched = e->next_tsc;
        e->next_tsc += e->interval_tsc;
        if (!e->interval_tsc) e->active = FALSE;      /* 그물 — 0 주기는 무한 발화다 */
        g_timer_fires++; g_tv_fires++;
        if (!g_tv_late_skip) {
            g_tv_late_sum += g - sched;
            if (g - sched > g_tv_late_max) g_tv_late_max = g - sched;
            if (!g_turbo && g - sched > HIST_LATE_MS * 1000u * tsc_per_us) hist_ev(HIST_LATE, 1, 0, (UINT32)(tsc_to_us(g - sched) / 1000u), 0);
        }
        TIMER_UNLOCK();
        if (edge) edge(arg);
        if (bsp || timer_hw_dispatch(func, arg, sched) != 0)
            func(arg, sched);
    }
    return g;   /* 폭주 그물 — 다음 페이서 자리에서 이어서 */
}
