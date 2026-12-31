#ifndef TIMER_H
#define TIMER_H

#include <efi.h>

/*
 * timer.h — periodic callback service («the wheel»).
 *
 * A persistent system timer that runs for the lifetime of the system.
 * Register functions to be called at specified intervals.
 * The wheel runs on its own timerfd thread (host/timer_timerfd.c, the only
 * backend — DESIGN-GUEST-TIMER §1.5); it only computes deadlines and hands
 * firings off, it never runs device work under its lock.
 *
 * Two clock domains are supported:
 *   - GUEST (default)  — deadlines compared against tsc_now() (pause-aware
 *                        virtual TSC).  Frozen during checkpoint pauses.
 *                        Use for guest device emulation.
 *   - HOST             — deadlines compared against raw tsc_rdtsc().  Keeps
 *                        ticking through pauses.  Use for host-side work
 *                        whose cadence must not stall when the guest is
 *                        paused (e.g. display presenter, UI animations,
 *                        toast auto-dismiss).
 *
 * Usage:
 *   1. timer_init()                                   — start the timer
 *   2. int h = timer_register[_host][_bsp](f, a, us)  — register
 *   3. timer_unregister(h)                            — remove by handle
 *
 * ★DELIVERY: how many times you are called depends on _bsp.  Choose by whether
 * your callback COUNTS calls or reads the clock.
 *
 *   _bsp        queued by the wheel thread (an SPSC queue that never merges)
 *               and run on the vCPU thread at its poll points (timer_bsp_drain),
 *               so the wheel's catch-up is delivered in full: a stall is
 *               followed by one call per missed interval, in order.  An edge
 *               piece (timer_set_edge) is raised on the timer thread itself,
 *               outside timer_mtx.  Pick this when per-call bookkeeping has to
 *               stay in lock-step with the schedule — PIT ch0_fire advances
 *               cycle_start_tsc += interval per call so the guest's counter
 *               readback stays right across a stall, and skipping calls would
 *               desync it.  i8042 / CMOS / ACPI / NE2000 / FDC are here for the
 *               same reason.  Cost: a slow callback delays every other _bsp
 *               firing behind it in the queue (and the vCPU).
 *
 *   non-_bsp    dispatched to a per-(func,arg) worker thread, whose request is
 *               a single pending flag.  Firings that arrive while the worker is
 *               busy COLLAPSE INTO ONE — the wheel counts them as delivered and
 *               your callback never sees them.  So a non-_bsp callback must not
 *               derive anything from how often it ran.  Pace off the clock
 *               instead: audio_tick measures elapsed wall time up front and
 *               produces for that span; present_tick keeps the wheel's own
 *               absolute grid and asks whether the slot is due.  Callbacks that
 *               are naturally idempotent per period (vga_render, toast TTL) are
 *               fine as they are.
 *
 * Getting this backwards is quiet rather than loud.  present_tick used to count
 * missed firings to decide how many frames to skip, while registered non-_bsp
 * where those firings were being swallowed; it saw reent=0 forever, credited
 * nothing, and skipped on top of frames already lost — roughly double the
 * intended drop, with no error anywhere.
 */

/* 슬롯 수 — 벤치 경로 평상시 13 칸 (present · i8042 typematic/aux · RTC · ACPI · VGA · 오디오 · NE2K ·
 * probe · blkring wedge · 스크린샷 · 키 펌프 · PIT) 에 필요할 때만 거는 것(i8042 페이서 · toast TTL)과
 * 디버그 노브의 주기 타이머(가드 감사 · JIT_STATS …)가 더해진다.  넘치면 등록이 거부되고
 * §timer-full(timer.c)이 표 전체를 찍고 strict 로 멈춘다. */
#define TIMER_MAX_FUNCS  32

/* ★콜백은 «이 발화의 예정 시각» 을 인자로 받는다 (DESIGN-GUEST-TIMER §1.4).
 *
 * `sched` = 이 발화의 기한, **엔트리 자신의 클럭 도메인**의 절대값
 * (GUEST 엔트리는 `tsc_now()` 축, HOST 엔트리는 `tsc_rdtsc()` 축).
 * 흉내내는 하드웨어에서 «그 사건이 일어났어야 할 순간» 이다.
 *
 * ★**시각이 필요한 콜백은 `tsc_now()` 가 아니라 이것을 써라.**  `tsc_now()` 는
 * «도착 시각» 이라 넘겨주기 지각이 그대로 섞여 들어가고, 그 값에서 상태를
 * 유도하면 지각이 게스트가 보는 시간축을 영구히 오염시킨다 — `vga_render` 의
 * 위상 앵커가 정확히 그래서 깨졌다(조사 문서 §5).  `sched` 는 격자 위에 있으므로
 * 콜백이 언제 돌았든 연속한 값의 간격이 정확히 주기다.
 *
 * ★인자인 이유: 전역/TLS 로 두면 호출부에서 안 보이고, 안 부르면 그만이다.
 * 인자는 «넘기지 않고는 콜백을 부를 수 없게» 만들고, 콜백 본문의 `tsc_now()` 를
 * 눈에 띄는 이상 신호로 바꾼다.  실제 호스트 시간이 필요한 콜백(예: 프레임 드롭
 * 판정)은 `tsc_rdtsc()` 를 **의도적으로** 부르면 된다 — 금지가 아니라 명시다.
 *
 * catch-up 으로 여러 번 불릴 때는 각 호출이 **자기 몫의** sched 를 받는다
 * (T, T+P, T+2P) — 그래야 장치가 타임라인을 복원할 수 있다. */
typedef void (*timer_func_t)(void *arg, UINT64 sched);

/* Initialize and start the system timer.
 * Call once after tsc_calibrate().
 * MUST be called on the vCPU/run-loop thread — the threaded plane (below)
 * takes that thread's identity as the queue's consumer. */
void timer_init(void);

/* ================================================================== */
/* P3 — 타이밍 평면 분리 (DESIGN-GUEST-TIMER §1.0 / §2.1 P3)            */
/*                                                                     */
/* 「시각을 만드는 일」과 「일을 하는 일」을 다른 스레드에 둔다.  휠은        */
/* 전용 스레드에서 돌고, vCPU 가 무엇을 하든(REP 문자열 명령 한복판이라도)   */
/* 기한은 제때 온다 — **결합면이 「타이머 스레드가 코어를 받는가」 하나로**  */
/* 줄어드는 것이 이 단계의 전부다.                                        */
/*                                                                     */
/* ★실행 의미론은 바뀌지 않는다 (P3a).  `bsp_only` 콜백은 여전히 vCPU      */
/* 스레드에서, 여전히 「게스트가 실행 중이 아닐 때」 돈다 — 휠이 인라인으로   */
/* 부르는 대신 **큐에 넣고 vCPU 가 poll 지점에서 빼서 돌린다**.  피벗 §2.4  */
/* 의 정의(`bsp_only` = 동시성 안전 «미증명»)가 그대로 보존된다.          */
/* 엣지를 타이머 스레드에서 «즉시» 세우는 것은 그 다음 단계(P3b)다.        */
/* ================================================================== */

/* vCPU: 큐에 쌓인 `bsp_only` 발화를 순서대로 실행한다.  호스트 이벤트 집합의
 * eventfd 콜백에서 불리므로, 오늘 휠이 돌던 바로 그 지점들에서 돈다. */
void timer_bsp_drain(void);

/* §pause-kick — 게스트 일시정지가 «풀린 순간» 휠을 깨운다 (DESIGN-GUEST-TIMER §1.2
 * 의 «제어 채널»).  정지 중 GUEST 도메인 엔트리는 최소 기한 계산에서 빠지므로, 이
 * 호출이 없으면 휠은 POLL_INTERVAL(100 ms) 캡이 만료될 때까지 그 사실을 모른다 =
 * 재개 직후 첫 게스트 타이머가 최대 100 ms 늦는다.  재개 경로에서 tsc_pause_end()
 * «뒤에» 부른다(그 전에 부르면 휠이 아직 정지로 보고 다시 건너뛴다). */
void timer_wake_now(void);

/* 상시 자가검사에 딸린 큐 계측 (DESIGN-GUEST-TIMER §1.6).  drops 가 0 이
 * 아니면 **A2 위반**이다 — 삼킨 발화는 게스트가 못 보는 엣지다.  절대
 * 조용히 두지 않는다. */
extern UINT64 g_tsc_bspq_drops, g_tsc_bspq_depth_max;

/* ---- P3b — 엣지 / 나머지 분리 (DESIGN-GUEST-TIMER §2.1 P3) -------------
 *
 * 콜백 하나를 두 조각으로 본다:
 *   **엣지**  — IRQ 선을 세우는 것.  싸고, 게스트가 «지금» 봐야 하는 것.
 *   **나머지** — 장치 상태머신·큐 펌프·파일 쓰기.  vCPU 에서 돌아야 하는 것.
 *
 * 엣지를 타이머 스레드로 내보내면 두 가지가 동시에 풀린다:
 *   ① 게스트가 REP 문자열 명령 한복판이어도 `__pic_irq_dirty` 가 서므로
 *      `do_string` 의 양보 조건이 **루프 도중에** 성립한다 — 자기가 막고 있는
 *      것을 기다리던 교착이 풀린다.
 *   ② 나머지는 더 이상 급하지 않으므로 **vCPU 를 깨울 이유가 없어진다.**
 *      게스트를 찌르는 횟수가 「실제 엣지 수」로 떨어진다 (실측: 방해가
 *      게스트 프레임 내부 타이밍을 흔들어 SR CREDITS 가 가로로 떨었다). */

/* 엣지 콜백을 단다.  **타이머 스레드에서, 락 밖에서** 불린다.
 * ★계약: PIC 만 만져라(`pic_spark_*`).  장치 상태를 만지면 그 장치가 cross-thread
 * 가 되고, 그건 이 함수가 약속하는 바가 아니다.  NULL 이면 해제(= 옛 동작). */
void timer_set_edge(int handle, void (*edge)(void *arg));

/* §observe-catchup — 게스트가 엣지 엔트리의 장치를 «관측» 할 때(PIT 카운터 래치) vCPU 에서 부른다.
 * 기한이 지났는데 휠이 아직 안 돌렸으면 그 발화를 여기서 한다(큐 + 엣지, next_tsc 전진).
 * 실기에서 카운터가 0 을 지나는 순간 OUT 과 IRR 이 같이 움직이는 것을 지킨다 — 휠의 깨어남
 * 지연(중첩 KVM 에서 ms 급)이 «감긴 카운터 + 빈 IRR» 로 보이지 않게.  기한 전이면 락 없이 끝난다. */
void timer_catch_up_edge(int handle);
/* 기한이 지났는데 엣지가 아직이면 그 늦음 (guest TSC) · 아니면 0 — 따라잡지 않고 재기만 한다 (PIT_NO_CATCHUP 판의 틈 세기). */
UINT64 timer_edge_overdue(int handle);

/* 「이 발화는 vCPU 를 깨울 만큼 급하지 않다」.  큐에는 그대로 실리고, vCPU 가
 * 어차피 나오는 다음 지점에서 순서대로 돈다.  엣지를 만들면 그때 `pic_spark_*`
 * 가 스스로 깨우므로 지연이 문제되지 않는 콜백에만 쓴다. */
void timer_set_lazy(int handle, BOOLEAN lazy);
/* §win-spin-late — 주기가 2 ms 이하라도 1–3 ms 늦어도 되는 타이머: 윈도우에서 이것 때문에 호스트 코어를 헛돌리지 않는다
 * (§win-timer-spin).  vCPU 는 그대로 깨운다. */
void timer_set_nospin(int handle, BOOLEAN on);

/* §fire-now — «일이 왔다»: 급함으로 올리고 다음 발화를 지금으로 당긴다 (어느 스레드에서든).  timer_set_lazy(FALSE) 만으로는
 * 이미 잡힌 다음 눈금까지 기다린다 — 완료 하나가 한 주기를 문다 (vhost-user-blk 4k 직접 읽기 4 MB/s = 1 ms 에 하나).
 * 그 뒤 발화는 여기서부터 원래 간격이다. */
void timer_fire_now(int handle);

/* Register a periodic callback on the GUEST clock domain.
 * interval_us: desired call interval in microseconds.
 * Returns a handle (>= 0) on success, -1 if full. */
/* Wheel telemetry — the KVM_RUN preemption rate is the wheel's deadline rate
 * (timer_hw_arm arms the preempt signal for the same instant), so diagnosing an
 * exit storm needs to know WHICH entry keeps setting the next deadline, not just
 * how often exits happen.  Printed by perf_dump under KVM_PERF. */
extern UINT64 g_timer_wheel_ticks;
extern UINT64 g_timer_fires;
extern UINT64 g_timer_min_delta_ns;
extern UINT64 g_timer_min_interval_us;
extern int    g_timer_min_idx;

int timer_register(timer_func_t func, void *arg, UINT64 interval_us);

/* Same as timer_register, but callback always runs on BSP (never dispatched
 * to AP).  Use for callbacks that touch VM state (e.g. PIC IRQ raise). */
int timer_register_bsp(timer_func_t func, void *arg, UINT64 interval_us);

/* Register on the HOST clock domain — keeps ticking through guest pauses. */
int timer_register_host(timer_func_t func, void *arg, UINT64 interval_us);

/* Host-domain + BSP-only. */
int timer_register_host_bsp(timer_func_t func, void *arg, UINT64 interval_us);

/* Unregister a callback by handle. */
/* Remaining µs until the entry fires (0 = inactive/due).  For snapshots: a
 * one-shot completion deadline exists only in the wheel, so a save must carry
 * it or the load resumes a device that is busy forever.  See timer.c. */
UINT64 timer_remaining_us(int handle);

void timer_unregister(int handle);

/* Update the interval of an existing periodic entry without disturbing
 * its currently-scheduled deadline.  The next fire continues to land at
 * its existing next_tsc; subsequent fires use the new interval.
 *
 * Models real-HW behavior for devices whose count register can be
 * reloaded mid-cycle without restarting the running count — Intel
 * 82C54 PIT mode 2/3 is the canonical case (inlatch updated, count
 * register reloads from inlatch at terminal count).  Without this,
 * a guest that reloads the count register more often than the count
 * interval keeps pushing next_tsc into the future and the IRQ never
 * fires.  Use for periodic-mode reloads only; one-shot modes still
 * want the unregister + fresh register path. */
void timer_set_interval(int handle, UINT64 interval_us);
void timer_set_next(int handle, UINT64 next_tsc);   /* absolute first deadline — a restored cycle's phase */

/* ================================================================== */
/* Backend seam (DESIGN-LINUX-KVM-PIVOT §2.4)                          */
/*                                                                     */
/* The wheel (entries, deadlines, GUEST/HOST clock domains, pause) is  */
/* host-agnostic and lives in timer.c.  Only the hardware *driver* and */
/* the thread/worker *dispatch* live behind this seam, implemented by  */
/* host/timer_timerfd.c (the only backend): a timerfd on a dedicated   */
/* thread + vCPU queue / worker-thread dispatch.                       */
/* ================================================================== */

/* Start the periodic driver: install `tick` as the wheel callback and arm
 * the first firing `first_delta_tsc` TSC ticks out.
 *
 * 드라이버 fd 는 **전용 스레드**가 소유하고, 대신 «큐 깨우기» fd 를 vCPU 의
 * 호스트 이벤트 집합에 등록한다 → 휠은 vCPU 와 무관하게 돈다.  호출 스레드가
 * vCPU(=큐 소비자)로 기록된다. */
void timer_hw_start_thread(void (*tick)(void), UINT64 first_delta_tsc);

/* 타이밍 평면 → vCPU: 큐에 발화를 넣었으니 poll 에서 깨어나 빼 가라.
 * ★블록하면 안 된다(§1.3) — eventfd 쓰기 한 번, 그게 전부다. */
void timer_hw_notify_bsp(void);

/* Re-arm the one-shot driver `delta_tsc` TSC ticks out (called from `tick`). */
void timer_hw_arm(UINT64 delta_tsc);

/* Dispatch one due non-bsp_only callback.  Returns 0 if the backend took it
 * asynchronously (AP / worker thread), non-zero if the caller must run it
 * inline.  bsp_only callbacks never reach here — timer.c runs them inline.
 * `sched` rides along so the worker can hand the callback its own deadline
 * (see timer_func_t) — the backend must not substitute «now» for it. */
int timer_hw_dispatch(timer_func_t func, void *arg, UINT64 sched);

/* How many dispatches the backend has declined so far.  Non-zero means at least
 * one timer callback has been running INLINE on the wheel thread — which is the
 * vCPU thread — so its cost is being charged to the guest.  Read this before
 * attributing a guest slowdown to anything else. */
UINT32 timer_hw_dispatch_declines(void);

/* Consume the backend's KVM_RUN-preemption signal after a signal-interrupted
 * guest run (DESIGN §2.4 step 2).  The Linux/timerfd backend raises a signal,
 * blocked in the normal mask, to bound KVM_RUN; the VM backend calls this on a
 * -EINTR'd run to dequeue that pending signal so it does not permanently
 * re-trigger. */
void timer_hw_consume_preempt(void);

/* Quiesce the preempt signal before this process is replaced by execve
 * (host/reset.c §exec-safe): delete the timer + block the signal, so the new
 * image cannot be killed by it before it installs the handler.  Hosted backend
 * only; the bare-metal timer backend has no exec. */
void timer_hw_prepare_exec(void);

/* jit-mode preemption: make the preempt signal DELIVERABLE on the calling
 * (vCPU) thread so its handler runs and sets g_jit_exit — the JIT's
 * cue to poll the host event set at its next instruction boundary.  This is the
 * jit analogue of the VM path's KVM_RUN -EINTR; the SAME signal (timer
 * deadline / bsp_kick) drives both.  Bracket the jit_run call: deliverable=
 * TRUE before, FALSE after (restoring the VM path's blocked-except-KVM_RUN
 * discipline).  No-op for backends without a preemption signal. */
void timer_hw_jit_signal(BOOLEAN deliverable);

/* 초인종(`g_jit_exit`)만 세운다 — 신호·깨우기 없음 (DESIGN-PACER §9.5). */
void timer_hw_ring_doorbell(void);

/* §gtime-vcpu (DESIGN-PACER §9.3) — 켜면 GUEST 도메인 엔트리를 휠이 아니라 vCPU 가 쥔다 (G = 장부).  휠은 HOST 도메인과
 * `sync_us` 마다의 동기 초인종만 돈다.  `timer_vcpu_fire_due(G)` 는 vCPU 스레드에서만: 만기를 마감 순서대로 발화하고 다음
 * 마감(없으면 ~0)을 돌려준다. */
void   timer_vcpu_mode(BOOLEAN on, UINT64 sync_us);
void   timer_set_turbo_worker(int handle);   /* §turbo — 합쳐져도 되는 작업자 콜백 (그리기) */
UINT64 timer_vcpu_fire_due(UINT64 g);
extern UINT64 g_tv_fires, g_tv_late_sum, g_tv_late_max;
extern BOOLEAN g_tv_late_skip;

#endif /* TIMER_H */
