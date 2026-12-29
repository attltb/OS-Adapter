#ifndef HOST_EVENT_H
#define HOST_EVENT_H

/*
 * host/event.h — run-loop host-event wait (DESIGN-LINUX-KVM-PIVOT §2.3 / §5.4).
 *
 * On a KVM HLT exit the guest is halted and we have no in-kernel irqchip, so
 * the run loop must block until a host event that could make a guest IRQ
 * deliverable arrives.  This is the blocking primitive that wait on — kept in
 * its own tiny header (no EFI/boot_info dependencies) so both the freestanding
 * build and the hosted KVM dev-box can pull it in cheaply.
 *
 * Source-agnostic by design: ANY registered host event fd (PIT timerfd, evdev
 * input, disk-completion eventfd, …) wakes it.  The caller re-checks
 * pic_has_pending() after waking — a wake is just a poke, not a guest interrupt.
 *
 * Implementations:
 *   - Linux/KVM host  : ppoll() over the host event fds (host I/O layer, §5.4).
 *   - bare-metal      : stub — SVM/VMX do NOT intercept HLT, so the run loop
 *                       never reaches the park and never calls this.
 *   - KVM dev-box     : links the Linux backend and registers a timerfd.
 */
void host_wait_for_event(void);
void host_wait_for_event_ns(unsigned long long ns);   /* 같은 파크, 상한 ns (§pacer 2 안 — 다음 게스트 마감까지) */

/*
 * Idle the host CPU for one host event while the GUEST is paused (UI overlay up
 * / UI_MODE_PAUSED_NO_UI).  Distinct from host_wait_for_event (the HLT park): the
 * pause gate is reached on BOTH backends, whereas the park is KVM-only.
 *   - bare-metal : `hlt` — the caller opened the host interrupt window first, so
 *                  a physical IRQ wakes the CPU and the ISR runs ring-0 async.
 *   - Linux/KVM  : `hlt` is privileged in userspace (it faults), so block on the
 *                  host poll set instead (services the timer wheel / input wake),
 *                  the same primitive the park uses.
 * Returns after a single event so the caller re-checks ui_is_guest_paused().
 */
void host_pause_idle(void);

/*
 * Non-blocking sibling of host_wait_for_event: service any host event source
 * that is ALREADY ready and return immediately (poll with a zero timeout).
 *
 * The run loop calls this once per iteration (§2.4 "between-vmexit event
 * phase"): the guest runs inside KVM_RUN and the host thread cannot see the
 * timerfd while blocked there, so timers only advance at vmexits.  Draining
 * ready sources here lets the timerfd-driven wheel fire (PIT/RTC tick → PIC
 * IRR) so the loop's IRQ dispatch injects it before the next KVM_RUN — without
 * it, periodic guest IRQs would arrive only during the HLT park.  No-op on bare
 * metal (the LAPIC ISR preempts the guest asynchronously instead).
 */
void host_poll_events(void);

/* ★§host-ev-pending — JIT 경계의 사건 꺼내기는 «호스트 쪽이 뭔가 넣었을 때만» (2026-10-03).
 * 초인종(`g_jit_exit`)은 호스트 사건(BSP 큐 · 입력)뿐 아니라 JIT 자신도 울린다 — no_chain 블록 끝(IN/OUT · IF/IDT 를 바꾸는 명령)
 * 과 RIPSET 은 «IRQ 를 다시 보라» 일 뿐 호스트에 꺼낼 것이 없다.  그런데 경계가 이유를 안 가리고 매번 poll(0) 을 불러, VCPI 아래
 * Doom2 에서 초당 ≈ 4,300 번이 됐다 (밖에선 안 보이지만 링 0 VM 안에서는 한 번이 exit 왕복).
 * 생산자(BSP 큐에 넣는 타이머 스레드 · SDL 입력 깨우기)가 fd 를 쓰기 «전» 에 표식을 세우고, 경계는 표식이 섰을 때만 poll 한다.
 * ★그래서 poll 집합의 원천은 전부 «쓰기 전에 host_ev_note()» 여야 한다 (host_event_register).  커널이 직접 깨우는 fd(evdev 등)는
 * 표식을 세울 자리가 없으니 집합에 넣지 말고 자기 스레드에서 읽는다 — host/evdev.c. */
extern volatile int g_host_ev_pending;
static inline void host_ev_note(void) { __atomic_store_n(&g_host_ev_pending, 1, __ATOMIC_RELEASE); }
void host_poll_events_if_pending(void);

/*
 * Register a host event source.  `fd` is a Linux pollable descriptor (timerfd
 * for the PIT tick, evdev for input, an eventfd for disk completion, …); when
 * it becomes readable host_wait_for_event() invokes `cb(ctx)`, which drains the
 * fd and pushes the corresponding edge into the guest device model (e.g. raise
 * the guest PIC's IRQ line).  The host I/O backend (§5.4) owns the poll set;
 * device host-backends register their source once at setup.  No-op on bare
 * metal (no fds; HLT is not intercepted there).
 * ★The producer must call host_ev_note() BEFORE making the fd readable (§host-ev-
 * pending): the JIT boundary polls only when that flag is up, so a source that
 * becomes readable without it is drained only by an HLT park or a VM-loop poll.
 * A fd the kernel wakes on its own (evdev) has no such hook — read it on its own
 * thread instead (host/evdev.c).
 */
typedef void (*host_event_cb)(void *ctx);
void host_event_register(int fd, host_event_cb cb, void *ctx);

#endif /* HOST_EVENT_H */
