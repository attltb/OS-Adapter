/*
 * Local APIC — see lapic.h.  DESIGN-P4-CLASS §6 A2.
 *
 * Register map (offsets in the 4 KB window, 16-byte aligned, 32-bit):
 *   020 ID (31:24 R/W)          030 VER 00050014h        080 TPR (7:0)      090 APR (0)      0A0 PPR (RO)
 *   0B0 EOI (WO)                0C0 RRD (0)              0D0 LDR (31:24)    0E0 DFR (31:28 · rest 1)
 *   0F0 SVR (9:0 · reset FFh)   100-170 ISR  180-1F0 TMR  200-270 IRR (RO)   280 ESR
 *   300/310 ICR lo/hi           320 LVT timer  330 thermal  340 perf  350 LINT0  360 LINT1  370 error
 *   380 TMICT                   390 TMCCT (RO)           3E0 TDCR
 *
 * Locking: one leaf mutex.  EOI of a level interrupt calls ioapic_eoi() after the lock is released (the I/O
 * APIC may then send again, which re-enters lapic_accept — apic_bus.h's lock order).
 */
#include <pthread.h>
#include <stdlib.h>
#include "guest/irq/lapic.h"
#include "guest/irq/ioapic.h"
#include "guest/irq/apic_bus.h"
#include <string.h>
#include "guest/irq/intc.h"        /* intc_snap_register (A6) */
#include "guest/irq/vapic.h"       /* §vapic — vapic_tpr_access */
#include "guest/command.h"         /* mem_read8 · mem_write8 — the vapic TPR record */
#include "guest/machine.h"
#include "guest/mmio.h"
#include "guest/pic/pic.h"       /* pic_mark_irq_dirty — the run loops' «re-evaluate interrupts» flag */
#include "guest/command.h"       /* bsp_kick */
#include "guest/cpu/x86/cpu_clock.h"
#include "tools/debug/debug_printf.h"
#include "tools/gtime.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/timer.h"
#include "tools/tsc.h"

#define BASE_RESET      0xFEE00900ull           /* FEE00000 · BSP (8) · global enable (11) */
#define BASE_BSP        (1ull << 8)
#define BASE_EN         (1ull << 11)
#define BASE_ADDR_MASK  0x0000000FFFFFF000ull    /* 35:12 — a 36-bit part */
#define BASE_WMASK      (BASE_ADDR_MASK | BASE_EN)
#define BASE_RSVD       (~(BASE_ADDR_MASK | BASE_EN | BASE_BSP))

enum { LVT_TIMER, LVT_THERMAL, LVT_PERF, LVT_LINT0, LVT_LINT1, LVT_ERROR, LVT_N };
static const UINT32 lvt_wmask[LVT_N] = {
    0x000300FFu,   /* timer: vector · mask · periodic (17) */
    0x000107FFu,   /* thermal: vector · mode · mask */
    0x000107FFu,   /* perf */
    0x0001A7FFu,   /* LINT0: vector · mode · polarity (13) · trigger (15) · mask — remote IRR (14) RO */
    0x0001A7FFu,   /* LINT1 */
    0x000100FFu,   /* error: vector · mask */
};
#define LVT_MASKED   (1u << 16)
#define LVT_PERIODIC (1u << 17)

typedef struct {
    UINT64 base;
    UINT32 id, tpr, ldr, dfr, svr, esr, esr_pend, icr_lo, icr_hi;
    UINT32 lvt[LVT_N];
    UINT32 tmict, tdcr;
    UINT32 isr[8], tmr[8], irr[8];
    UINT8  pend_nmi, pend_smi, pend_init, pend_extint;   /* for A3 */
    /* timer, saved as architecture units: */
    UINT32 tm_running;      /* a count is in progress */
    UINT32 tm_cur;          /* TMCCT at save (load re-anchors the start) */
} lapic_state_t;

static lapic_state_t    s;
static BOOLEAN          g_present;
static int              g_mmio = -1;
static UINT64           g_mmio_base;
static UINT64           g_tm_t0;        /* guest_now() at the count's start (or its re-anchor) */
static int              g_tm_handle = -1;
static pthread_mutex_t  g_mtx = PTHREAD_MUTEX_INITIALIZER;

static snapshot_device_ops_t lapic_snap_ops;

/* ★A4 — the 8259's §irq-relatch · §pit-reinject · §time-fidelity · §irq-keepup (pic.c), on this chip's IRR.
 *   · relatch: the HV back ends ACK deferred (kvm.c — IRR → ISR waits for the next exit to CONFIRM delivery), so a
 *     delivered vector's IRR bit stays set until then and the next edge of that vector merged into it — on the chip
 *     the INTA had already cleared IRR and the edge latches.  One edge onto the in-flight vector is kept here and set
 *     back into IRR by its ACK (lapic_ack_fixed).  Edge vectors only (a level one is held by the I/O APIC's remote IRR).
 *   · backlog: a timer edge (I/O APIC IRQ0 pin · LVT timer) onto an IRR bit the guest has not been able to take
 *     (not in service — the guest is at IF=0 or a TPR above it) is kept as a backlog tick, re-latched after the
 *     vector's next ACK.  Cap 8 per vector · under pit_reinject_on() (HV · Hybrid only — JIT_ONLY keeps the chip's).
 *   · counts (lapic_tick_fidelity) for the Hybrid decision (hyb_meter.c), timer edges only.
 *   Not in the snapshot (the 8259's relatch and backlog are not either). */
static UINT32           g_relatch[8];
static UINT8            g_backlog[256];
static volatile UINT64  g_tick_raised, g_tick_merged, g_tick_lost;
void lapic_tick_fidelity(UINT64 *raised, UINT64 *merged, UINT64 *lost)
{
    *raised = g_tick_raised; *merged = g_tick_merged; *lost = g_tick_lost;
}

/* LAPIC_STATS=<s> — Q1 (DESIGN-P4-CLASS §0.2): every <s> seconds of host time, the register accesses (each one an
 * exit on the HV engine) and the timer edges, per second.  Off by default (one branch per access). */
enum { ST_TPR_R, ST_TPR_W, ST_EOI, ST_TMCCT, ST_ICR, ST_OTHER_R, ST_OTHER_W, ST_N };
static UINT64           g_st[ST_N];
static int              g_st_on;

BOOLEAN lapic_present(void) { return g_present; }

/* ★§vapic-sync (DESIGN-P4-CLASS §6 A5 (a) · vapic.c) — while the kvmvapic ROM is active, the TPR the patched guest code
 * reads and writes lives in a RAM record (QEMU VAPICState: byte 0 TPR · 1 highest in-service vector & F0h · 2 zero ·
 * 3 highest pending vector · 4 enabled).  QEMU apic_sync_vapic: every TPR user reads the record first (FROM), and every
 * IRR / ISR change is written back (ISR_IRR_TO) so the ROM can tell when a lowered TPR un-masks something.
 * g_vapic = the record's guest-physical address, 0 = off.  Under g_mtx. */
static volatile UINT32  g_vapic;
static int bv_highest(const UINT32 *v);
static void vapic_from_locked(void) { if (g_vapic) s.tpr = mem_read8(g_vapic); }
static void vapic_to_locked(BOOLEAN with_tpr)
{
    if (!g_vapic || apic_bus_kernel()) return;        /* §split-irqchip — the kernel's APIC writes the record then (at each exit) */
    int isrv = bv_highest(s.isr), irrv = bv_highest(s.irr);
    if (with_tpr) { mem_write8(g_vapic, (UINT8)s.tpr); mem_write8(g_vapic + 4, 1); }
    mem_write8(g_vapic + 1, isrv < 0 ? 0 : (UINT8)(isrv & 0xF0));
    mem_write8(g_vapic + 2, 0);
    mem_write8(g_vapic + 3, irrv < 0 ? 0 : (UINT8)irrv);
}

/* ------------------------------------------------------------------ */
/* Bit vectors                                                         */
/* ------------------------------------------------------------------ */

static void bv_set(UINT32 *v, UINT8 n, BOOLEAN on) { if (on) v[n >> 5] |= 1u << (n & 31); else v[n >> 5] &= ~(1u << (n & 31)); }
static BOOLEAN bv_get(const UINT32 *v, UINT8 n) { return (v[n >> 5] >> (n & 31)) & 1; }
static int bv_highest(const UINT32 *v)
{
    for (int w = 7; w >= 0; w--)
        if (v[w]) return w * 32 + 31 - __builtin_clz(v[w]);
    return -1;
}

static UINT32 ppr(void)
{
    vapic_from_locked();
    int isrv = bv_highest(s.isr);
    UINT32 hi = isrv < 0 ? 0 : (UINT32)isrv & 0xF0;
    return ((s.tpr & 0xF0) >= hi) ? (s.tpr & 0xFF) : hi;
}

/* A3 — something that can change what the CPU may take (a new IRR bit, an EOI, a TPR / SVR / LINT0 write): ring
 * the same doorbell the 8259 rings, OUTSIDE the lock. */
static void doorbell(void) { pic_mark_irq_dirty(); bsp_kick(); }

/* ------------------------------------------------------------------ */
/* Reset · base                                                        */
/* ------------------------------------------------------------------ */

static void timer_stop_locked(void)
{
    if (g_tm_handle >= 0) { timer_unregister(g_tm_handle); g_tm_handle = -1; }
    s.tm_running = 0;
}

static void reset_regs_locked(void)
{
    timer_stop_locked();
    s.id = 0; s.tpr = 0; s.ldr = 0; s.dfr = 0xFFFFFFFFu; s.svr = 0xFF; s.esr = 0; s.esr_pend = 0;
    s.icr_lo = 0; s.icr_hi = 0; s.tmict = 0; s.tdcr = 0;
    for (int i = 0; i < LVT_N; i++) s.lvt[i] = LVT_MASKED;
    /* ★A3 — the BSP's LINT0 comes up as ExtINT, unmasked (QEMU apic_reset_common: «so PIC interrupts can be
     * delivered to the processor when local APIC is enabled»).  The SDM's power-up value is masked; a real
     * board's BIOS programs virtual-wire mode before it needs a timer tick.  SeaBIOS (smp_scan) writes 8700h
     * itself, but not before its first PIT interrupts — so the period-correct masked value would stall POST. */
    s.lvt[LVT_LINT0] = 0x700;
    for (int i = 0; i < 8; i++) s.isr[i] = s.tmr[i] = s.irr[i] = 0;
    s.pend_nmi = s.pend_smi = s.pend_init = s.pend_extint = 0;
    for (int i = 0; i < 8; i++) g_relatch[i] = 0;
    for (int i = 0; i < 256; i++) g_backlog[i] = 0;
    vapic_to_locked(TRUE);
}

static UINT32 JIT_ABI lapic_mmio_read(void *ctx, UINT32 addr, UINT32 size);
static void   JIT_ABI lapic_mmio_write(void *ctx, UINT32 addr, UINT32 value, UINT32 size);

/* Decode = the window at the base while the global enable is set.  Called WITHOUT the lock. */
static void apply_decode(void)
{
    pthread_mutex_lock(&g_mtx);
    UINT64 want = (s.base & BASE_EN) ? (s.base & BASE_ADDR_MASK) : 0;
    pthread_mutex_unlock(&g_mtx);
    if (want == g_mmio_base && (want == 0) == (g_mmio < 0)) return;
    if (g_mmio >= 0) { mmio_unregister(g_mmio); g_mmio = -1; }
    g_mmio_base = want;
    if (want) { g_mmio = mmio_register(want, 0x1000, 0, NULL, lapic_mmio_read, lapic_mmio_write); mmio_set_cpu_local(g_mmio); }
    serial_printf("[LAPIC] window %a at %lx\n", want ? "on" : "off", want ? want : (s.base & BASE_ADDR_MASK));
}

UINT64 lapic_base_msr(void)
{
    if (!g_present) return 0xFEE00100ull;        /* the old answer: BSP · global enable clear */
    pthread_mutex_lock(&g_mtx);
    UINT64 v = s.base;
    pthread_mutex_unlock(&g_mtx);
    return v;
}

BOOLEAN lapic_enabled(void) { return g_present && (lapic_base_msr() & BASE_EN); }

BOOLEAN lapic_write_base_msr(UINT64 v)
{
    if (!g_present) return TRUE;                 /* no LAPIC: the write is dropped (enable stays clear) */
    if (v & BASE_RSVD) return FALSE;
    pthread_mutex_lock(&g_mtx);
    BOOLEAN was_en = (s.base & BASE_EN) != 0;
    s.base = (s.base & BASE_BSP) | (v & BASE_WMASK);
    /* SDM 10.4.3: clearing the global enable puts the local APIC in its power-up state.  (The P4 may set it
     * again without a reset.) */
    if (was_en && !(s.base & BASE_EN)) reset_regs_locked();
    pthread_mutex_unlock(&g_mtx);
    apply_decode();
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Timer — the bus clock / TDCR, counted on the G clock                */
/* ------------------------------------------------------------------ */

static UINT32 tm_div(void)
{
    UINT32 v = (s.tdcr & 3) | ((s.tdcr >> 1) & 4);
    return 1u << ((v + 1) & 7);                  /* 000 → 2 … 110 → 128 · 111 → 1 */
}
static UINT64 bus_hz(void) { UINT64 k = cpu_clock()->bus_khz; return (k ? k : 100000) * 1000ull; }

/* Counter ticks elapsed since g_tm_t0. */
static UINT64 tm_elapsed(void)
{
    UINT64 dt = guest_now() - g_tm_t0;
    UINT64 tsc_hz = (UINT64)tsc_per_us * 1000000ull;
    if (!tsc_hz) return 0;
    return (UINT64)(((unsigned __int128)dt * bus_hz()) / tsc_hz) / tm_div();
}

static UINT32 tmcct_locked(void)
{
    if (!s.tm_running || !s.tmict) return 0;
    UINT64 el = tm_elapsed();
    if (s.lvt[LVT_TIMER] & LVT_PERIODIC) return s.tmict - (UINT32)(el % s.tmict);
    return el >= s.tmict ? 0 : s.tmict - (UINT32)el;
}

static UINT64 ticks_to_us(UINT64 ticks)
{
    UINT64 us = (ticks * tm_div() * 1000000ull) / bus_hz();
    return us ? us : 1;
}

static void accept_locked(UINT8 vector, BOOLEAN level, BOOLEAN tick);

/* ★§pit-reinject-space (12-08 · pic.c 와 같은 생각) — 쌓인 틱은 ACK 자리에서 곧바로 IRR 에 세우지 않는다: 그 틱 원천의 반 주기 뒤
 *   한 발 타이머가 하나씩 세운다 (곧바로면 EOI 직후 다음 틱이 «수십 µs 간격» 으로 몰린다 — 8259 판에서 DOOM2 가 그 셋째 EOI 를 안 냈다).
 *   원천 = 로컬 APIC 타이머 (그 LVT 벡터) 또는 I/O APIC 핀 0 의 PIT. */
static int    g_bl_timer = -1;
static volatile UINT64 g_bl_rel;                              /* LAPIC_STATS — 쌓인 틱을 띄워 놓은 수 */
static UINT64 g_bl_armed_tsc;
static UINT64 backlog_half_us(UINT8 vec)
{
    extern UINT32 pit_ch0_period_us(void);
    UINT64 per = (vec == (UINT8)s.lvt[LVT_TIMER] && s.tm_running && s.tmict) ? ticks_to_us(s.tmict) : pit_ch0_period_us();
    per /= 2u;
    return per < 50u ? 50u : per;
}
static void lapic_backlog_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    BOOLEAN rang = FALSE;
    timer_unregister(g_bl_timer); g_bl_timer = -1;           /* (휠 잠금은 g_mtx 밖에서 — 휠 스레드가 쥔 채 lapic_timer_fire 로 g_mtx 를 잡는다) */
    pthread_mutex_lock(&g_mtx);
    for (int v = 16; v < 256; v++)                            /* 남은 것은 그 틱의 ACK 가 다시 건다 */
        if (g_backlog[v] && !bv_get(s.irr, (UINT8)v)) { g_backlog[v]--; bv_set(s.irr, (UINT8)v, TRUE); rang = TRUE; g_bl_rel++; }   /* 진짜 엣지가 서 있으면 그것이 이번 틱 */
    if (rang) vapic_to_locked(FALSE);
    pthread_mutex_unlock(&g_mtx);
    if (rang) doorbell();
}
static void lapic_backlog_arm(UINT8 vec)
{
    pthread_mutex_lock(&g_mtx);
    UINT64 half = backlog_half_us(vec);
    pthread_mutex_unlock(&g_mtx);
    if (g_bl_timer >= 0) {                                    /* 이미 걸림 — 스냅샷 로드 등으로 휠에서 사라졌으면 다시 */
        if (tsc_now() - g_bl_armed_tsc < (half * 4u + 1000u) * tsc_per_us) return;
        timer_unregister(g_bl_timer); g_bl_timer = -1;
    }
    g_bl_armed_tsc = tsc_now();
    g_bl_timer = timer_register_bsp(lapic_backlog_fire, NULL, half);
}

static void lapic_timer_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    pthread_mutex_lock(&g_mtx);
    if (s.tm_running) {
        if (!(s.lvt[LVT_TIMER] & LVT_MASKED)) accept_locked((UINT8)s.lvt[LVT_TIMER], FALSE, TRUE);
        if (!(s.lvt[LVT_TIMER] & LVT_PERIODIC)) {   /* one-shot: TMCCT reads 0 from here on */
            if (g_tm_handle >= 0) { timer_unregister(g_tm_handle); g_tm_handle = -1; }
        }
    }
    pthread_mutex_unlock(&g_mtx);
    doorbell();
}

/* (Re)arm for `remaining` counter ticks to the next expiry; the start anchor is set by the caller. */
static void timer_arm_locked(UINT64 remaining)
{
    if (g_tm_handle >= 0) { timer_unregister(g_tm_handle); g_tm_handle = -1; }
    if (!s.tmict) { s.tm_running = 0; return; }
    s.tm_running = 1;
    if (!remaining) return;                      /* a one-shot already at 0 */
    g_tm_handle = timer_register_bsp(lapic_timer_fire, NULL, ticks_to_us(remaining));
    if (g_tm_handle >= 0 && (s.lvt[LVT_TIMER] & LVT_PERIODIC))
        timer_set_interval(g_tm_handle, ticks_to_us(s.tmict));
}

/* ------------------------------------------------------------------ */
/* Acceptance · EOI · IPI                                              */
/* ------------------------------------------------------------------ */

/* §irqlog — LAPIC_STATS only: the last IRQLOG_N interrupt events (accept · inject · confirm · ack · unget · EOI), dumped
 * once when a stall shows (timer edges but no EOI for a whole stats interval with a vector in service). */
#define IRQLOG_N 32768
static struct { UINT64 us; char code; INT16 a; INT32 b; } g_irqlog[IRQLOG_N];
static UINT32 g_irqlog_i;
void lapic_irqlog(char code, int a, int b)
{
    if (!g_st_on) return;
    UINT32 i = __atomic_fetch_add(&g_irqlog_i, 1, __ATOMIC_RELAXED) % IRQLOG_N;
    g_irqlog[i].us = tsc_to_us(tsc_now()); g_irqlog[i].code = code; g_irqlog[i].a = (INT16)a; g_irqlog[i].b = b;
}
void lapic_irqlog_dump(void)
{
    UINT32 n = g_irqlog_i, from = n > IRQLOG_N ? n - IRQLOG_N : 0;
    serial_printf("[irqlog] ★stall — last %u events (T timer-accept · X other-accept · I inject (b = rc/errno) · C confirm · "
                  "A ack · U unget · R relatch · E eoi (a = vector · -1 = empty) · S smi · P set-sregs · V set-events (a = queued vec) · K KVM_RUN in (a = IF|win<<1|inflight<<2 · b = rip) · k out (a = exit/-errno · b = if_flag|ready<<1) · c still queued · D drain (deferred ACK) · A b = caller)\n", (UINT64)(n - from));
    UINT64 t0 = g_irqlog[from % IRQLOG_N].us;
    for (UINT32 k = from; k < n; k++) {
        const typeof(g_irqlog[0]) *e = &g_irqlog[k % IRQLOG_N];
        serial_printf("[irqlog] +%lu us %c %d %d\n", e->us - t0, (UINT64)(UINT8)e->code, (INT64)e->a, (INT64)e->b);
    }
}

static void accept_locked(UINT8 vector, BOOLEAN level, BOOLEAN tick)
{
    if (!(tick && bv_get(s.irr, vector))) lapic_irqlog(tick ? 'T' : 'X', vector, level);   /* a merged tick is not logged (it floods a stall) */
    if (vector < 16) { s.esr_pend |= 1u << 6; return; }        /* «receive illegal vector» */
    if (tick) g_tick_raised++;
    if (bv_get(s.irr, vector) && !level) {                     /* the previous edge is still latched — A4 */
        extern int kvm_backend_extint_in_flight_vec(void);
        if (tick) g_tick_merged++;
        if (!bv_get(g_relatch, vector) && kvm_backend_extint_in_flight_vec() == vector)
        {   bv_set(g_relatch, vector, TRUE);                    /* §irq-relatch */
            lapic_irqlog('R', vector, 0); }
        else if (tick && !bv_get(s.isr, vector) && g_backlog[vector] < 8 && pit_reinject_on())
            g_backlog[vector]++;                                /* §pit-reinject */
        else if (tick)
            g_tick_lost++;                                      /* §time-fidelity */
    }
    bv_set(s.irr, vector, TRUE);
    bv_set(s.tmr, vector, level);
    vapic_to_locked(FALSE);
}

BOOLEAN lapic_accept(UINT8 mode, UINT8 vector, BOOLEAN level, BOOLEAN tick)
{
    if (!g_present) return FALSE;
    pthread_mutex_lock(&g_mtx);
    BOOLEAN ok = (s.base & BASE_EN) != 0;
    if (ok) switch (mode) {
    case APIC_DM_FIXED: case APIC_DM_LOWPRI: accept_locked(vector, level, tick); break;
    case APIC_DM_NMI:    s.pend_nmi = 1;    break;
    case APIC_DM_SMI:    s.pend_smi = 1;    break;
    case APIC_DM_INIT:   s.pend_init = 1;   break;
    case APIC_DM_EXTINT: s.pend_extint = 1; break;
    default:             ok = FALSE;        break;
    }
    pthread_mutex_unlock(&g_mtx);
    if (ok) doorbell();
    return ok;
}

BOOLEAN lapic_matches(UINT8 dest, BOOLEAN logical)
{
    if (!g_present) return FALSE;
    pthread_mutex_lock(&g_mtx);
    BOOLEAN m;
    if (!logical) m = dest == 0xFF || dest == (UINT8)(s.id >> 24);
    else if (dest == 0xFF) m = TRUE;
    else {
        UINT8 ld = (UINT8)(s.ldr >> 24);
        if ((s.dfr >> 28) == 0xF) m = (ld & dest) != 0;                             /* flat */
        else m = ((ld ^ dest) & 0xF0) == 0 && (ld & dest & 0x0F) != 0;             /* cluster */
    }
    pthread_mutex_unlock(&g_mtx);
    return m;
}

/* ICR write: on a uniprocessor only «self» can be reached — the others are addressed and nobody answers. */
static void send_ipi_locked(void)
{
    UINT32 lo = s.icr_lo;
    UINT8  mode = (UINT8)((lo >> 8) & 7), vector = (UINT8)lo, sh = (UINT8)((lo >> 18) & 3);
    BOOLEAN self;
    switch (sh) {
    case 1:  self = TRUE;  break;                /* self */
    case 2:  self = TRUE;  break;                /* all including self */
    case 3:  self = FALSE; break;                /* all excluding self */
    default: {
        UINT8 dest = (UINT8)(s.icr_hi >> 24);
        BOOLEAN logical = (lo >> 11) & 1;
        UINT8 ld = (UINT8)(s.ldr >> 24);
        if (!logical) self = dest == 0xFF || dest == (UINT8)(s.id >> 24);
        else if (dest == 0xFF) self = TRUE;
        else if ((s.dfr >> 28) == 0xF) self = (ld & dest) != 0;
        else self = ((ld ^ dest) & 0xF0) == 0 && (ld & dest & 0x0F) != 0;
    } }
    s.icr_lo &= ~(1u << 12);                     /* delivery status: idle again */
    if (!self) return;
    switch (mode) {
    case APIC_DM_FIXED: case APIC_DM_LOWPRI: accept_locked(vector, FALSE, FALSE); break;   /* IPIs are edge */
    case APIC_DM_NMI:  s.pend_nmi = 1;  break;
    case APIC_DM_SMI:  s.pend_smi = 1;  break;
    default: break;                              /* INIT / start-up to the BSP itself: not modelled (A3) */
    }
}

/* EOI: retire the highest in-service vector.  Returns the vector for an I/O APIC EOI broadcast, or -1. */
static UINT64 g_eoi_empty;          /* EOIs that found nothing in service (LAPIC_STATS) */
static int eoi_locked(void)
{
    int v = bv_highest(s.isr);
    lapic_irqlog('E', v, 0);
    if (v < 0) { g_eoi_empty++; return -1; }
    bv_set(s.isr, (UINT8)v, FALSE);
    vapic_to_locked(FALSE);
    return bv_get(s.tmr, (UINT8)v) ? v : -1;
}

/* ------------------------------------------------------------------ */
/* Registers                                                           */
/* ------------------------------------------------------------------ */

static UINT32 reg_read_locked(UINT32 r)
{
    switch (r) {
    case 0x020: return s.id;
    case 0x030: return 0x00050014u;
    case 0x080: vapic_from_locked(); return s.tpr;
    case 0x090: return 0;
    case 0x0A0: return ppr();
    case 0x0C0: return 0;
    case 0x0D0: return s.ldr;
    case 0x0E0: return s.dfr;
    case 0x0F0: return s.svr;
    case 0x280: return s.esr;
    case 0x300: return s.icr_lo;
    case 0x310: return s.icr_hi;
    case 0x380: return s.tmict;
    case 0x390: return tmcct_locked();
    case 0x3E0: return s.tdcr;
    }
    if (r >= 0x100 && r < 0x180) return s.isr[(r - 0x100) >> 4];
    if (r >= 0x180 && r < 0x200) return s.tmr[(r - 0x180) >> 4];
    if (r >= 0x200 && r < 0x280) return s.irr[(r - 0x200) >> 4];
    if (r >= 0x320 && r < 0x380) return s.lvt[(r - 0x320) >> 4];
    return 0;
}

/* Returns the I/O APIC EOI vector to broadcast after the unlock, or -1. */
static int reg_write_locked(UINT32 r, UINT32 v)
{
    switch (r) {
    case 0x020: s.id = v & 0xFF000000u; return -1;
    case 0x080: s.tpr = v & 0xFF; vapic_to_locked(TRUE); return -1;
    case 0x0B0: return eoi_locked();
    case 0x0D0: s.ldr = v & 0xFF000000u; return -1;
    case 0x0E0: s.dfr = (v & 0xF0000000u) | 0x0FFFFFFFu; return -1;
    case 0x0F0:
        s.svr = v & 0x3FF;
        if (!(s.svr & 0x100)) for (int i = 0; i < LVT_N; i++) s.lvt[i] |= LVT_MASKED;   /* software disable */
        return -1;
    case 0x280: s.esr = s.esr_pend; s.esr_pend = 0; return -1;
    case 0x300: s.icr_lo = v & 0x000CDFFFu; send_ipi_locked(); return -1;
    case 0x310: s.icr_hi = v & 0xFF000000u; return -1;
    case 0x380: {
        s.tmict = v;
        g_tm_t0 = guest_now();
        timer_arm_locked(v);
        return -1;
    }
    case 0x3E0: {
        UINT32 cur = tmcct_locked();
        s.tdcr = v & 0x0B;
        if (s.tm_running && s.tmict) {           /* keep the count where it is, at the new rate */
            UINT64 done = (UINT64)(s.tmict - cur) * tm_div();
            UINT64 tsc_hz = (UINT64)tsc_per_us * 1000000ull;
            g_tm_t0 = guest_now() - (UINT64)(((unsigned __int128)done * tsc_hz) / bus_hz());
            timer_arm_locked(cur);
        }
        return -1;
    }
    }
    if (r >= 0x320 && r < 0x380) {
        int i = (int)((r - 0x320) >> 4);
        UINT32 nv = (s.lvt[i] & ~lvt_wmask[i]) | (v & lvt_wmask[i]);
        if (!(s.svr & 0x100)) nv |= LVT_MASKED;  /* software-disabled: the mask cannot be cleared */
        BOOLEAN mode_changed = i == LVT_TIMER && ((s.lvt[i] ^ nv) & LVT_PERIODIC);
        s.lvt[i] = nv;
        if (mode_changed && s.tm_running) {      /* the expiry shape changed: re-arm from the current count */
            UINT32 cur = tmcct_locked();
            timer_arm_locked(cur);
        }
    }
    return -1;
}

static UINT32 JIT_ABI lapic_mmio_read(void *ctx, UINT32 addr, UINT32 size)
{
    (void)ctx;
    UINT32 off = addr & 0xFFF;
    if (g_st_on) {
        UINT32 r = off & 0xFF0;
        g_st[r == 0x080 ? ST_TPR_R : r == 0x390 ? ST_TMCCT : ST_OTHER_R]++;
    }
    pthread_mutex_lock(&g_mtx);
    UINT32 v = reg_read_locked(off & 0xFF0);
    pthread_mutex_unlock(&g_mtx);
    if ((off & 0xFF0) == 0x080) vapic_tpr_access(FALSE);   /* §vapic — may patch the instruction (HV) */
    v >>= (off & 3) * 8;
    return size >= 4 ? v : v & ((1u << (size * 8)) - 1u);
}

static void JIT_ABI lapic_mmio_write(void *ctx, UINT32 addr, UINT32 value, UINT32 size)
{
    (void)ctx; (void)size;
    UINT32 off = addr & 0xFFF;
    if (off & 0xF) return;                       /* registers are written as aligned dwords */
    if (g_st_on) g_st[off == 0x080 ? ST_TPR_W : off == 0x0B0 ? ST_EOI : off == 0x300 ? ST_ICR : ST_OTHER_W]++;
    pthread_mutex_lock(&g_mtx);
    /* ★§tpr-ring (12-16) — a TPR write rings only when it can un-mask something: the class went DOWN and IRR holds a
     *   vector.  A raise never makes a vector deliverable, and every taker re-reads PPR at delivery (intc_get_pending_vector
     *   → lapic_peek_fixed), so a latch armed before the raise just finds nothing.  XP's HAL (un-patched on the JIT engine ·
     *   §vapic-leaf) writes TPR on each IRQL change: ~0.7 M/s during a file copy, each ring breaking the JIT window. */
    BOOLEAN ring = off != 0x080;
    if (!ring) { vapic_from_locked(); ring = (value & 0xF0) < (s.tpr & 0xF0) && bv_highest(s.irr) >= 0; }
    int eoi_vec = reg_write_locked(off, value);
    pthread_mutex_unlock(&g_mtx);
    if (eoi_vec >= 0) ioapic_eoi((UINT8)eoi_vec);
    if (off == 0x080) vapic_tpr_access(TRUE);              /* §vapic */
    if (ring && (off == 0x0B0 || off == 0x080 || off == 0x0F0 || off == 0x300 || off == 0x350)) doorbell();
}

/* ------------------------------------------------------------------ */
/* A3 — what the CPU may take                                          */
/* ------------------------------------------------------------------ */

BOOLEAN lapic_active(void) { return g_present && (lapic_base_msr() & BASE_EN); }

/* QEMU apic_accept_pic_intr: the 8259's INTR reaches the core while the APIC is globally disabled (the pin is
 * INTR then), or through LINT0 programmed ExtINT and unmasked — or an I/O APIC ExtINT message is pending. */
BOOLEAN lapic_takes_pic(void)
{
    if (!g_present || apic_bus_kernel()) return TRUE;        /* §split-irqchip — the kernel's APIC gates it (ready_for_interrupt_injection) */
    pthread_mutex_lock(&g_mtx);
    UINT32 l0 = s.lvt[LVT_LINT0];
    BOOLEAN t = !(s.base & BASE_EN) || (!(l0 & LVT_MASKED) && ((l0 >> 8) & 7) == APIC_DM_EXTINT) || s.pend_extint;
    pthread_mutex_unlock(&g_mtx);
    return t;
}

/* The highest IRR vector above the processor priority (software-enabled APIC), `except` skipped; -1 = none. */
static int fixed_locked(int except)
{
    if (!(s.base & BASE_EN) || !(s.svr & 0x100)) return -1;
    UINT32 p = ppr() & 0xF0;
    for (int v = 255; v >= 16; v--) {
        if (v == except || !bv_get(s.irr, (UINT8)v)) continue;
        return ((UINT32)v & 0xF0) > p ? v : -1;
    }
    return -1;
}
int lapic_peek_fixed(int except)
{
    if (!g_present) return -1;
    pthread_mutex_lock(&g_mtx);
    int v = fixed_locked(except);
    pthread_mutex_unlock(&g_mtx);
    return v;
}
BOOLEAN lapic_irr_has(UINT8 vec)
{
    if (!g_present) return FALSE;
    pthread_mutex_lock(&g_mtx);
    BOOLEAN h = bv_get(s.irr, vec);
    pthread_mutex_unlock(&g_mtx);
    return h;
}
/* INTA for a fixed vector: IRR → ISR. */
void lapic_ack_fixed(UINT8 vec)
{
    lapic_irqlog('A', vec, (int)(UINT32)(UINTN)__builtin_return_address(0));
    pthread_mutex_lock(&g_mtx);
    bv_set(s.irr, vec, FALSE);
    bv_set(s.isr, vec, TRUE);
    if (bv_get(g_relatch, vec)) { bv_set(g_relatch, vec, FALSE); bv_set(s.irr, vec, TRUE); }   /* §irq-relatch */
    BOOLEAN arm = !bv_get(s.irr, vec) && g_backlog[vec];      /* §pit-reinject (-space) — a backlog tick waits half a period */
    vapic_to_locked(FALSE);
    pthread_mutex_unlock(&g_mtx);
    if (arm) lapic_backlog_arm(vec);
}
/* Undo it (the engine could not deliver after all). */
/* §stall-watch — the state a correct guest cannot reach: a vector in service AND pending again, nothing deliverable, and the
 * guest halted with IF=1 (on real hardware that guest would be waiting for an interrupt its own ISR blocks).  -1 = no. */
int lapic_stall_vec(void)
{
    if (!g_present) return -1;
    pthread_mutex_lock(&g_mtx);
    int v = bv_highest(s.isr);
    int r = (v >= 0 && bv_get(s.irr, (UINT8)v) && fixed_locked(-1) < 0) ? v : -1;
    pthread_mutex_unlock(&g_mtx);
    return r;
}

void lapic_unget_fixed(UINT8 vec)
{
    lapic_irqlog('U', vec, 0);
    pthread_mutex_lock(&g_mtx);
    bv_set(s.isr, vec, FALSE);
    bv_set(s.irr, vec, TRUE);
    vapic_to_locked(FALSE);
    pthread_mutex_unlock(&g_mtx);
}
/* The INTA of an 8259 vector taken through the APIC consumes a pending I/O APIC ExtINT message. */
void lapic_extint_taken(void)
{
    if (!g_present) return;
    pthread_mutex_lock(&g_mtx);
    s.pend_extint = 0;
    pthread_mutex_unlock(&g_mtx);
}

/* §vapic — vapic.c turns the record on (its address) or off (0).  sync = write the record from this chip now (QEMU
 * apic_enable_vapic → SYNC_TO_VAPIC); a snapshot load passes FALSE (the record's bytes come back with guest memory). */
void lapic_vapic_set(UINT32 gpa, BOOLEAN sync)
{
    if (!g_present) return;
    if (apic_bus_kernel()) { extern void kvm_backend_vapic_addr(UINT32 gpa); kvm_backend_vapic_addr(gpa); }   /* §split-irqchip — the kernel's APIC uses the same record */
    pthread_mutex_lock(&g_mtx);
    if (g_vapic && g_vapic != gpa) vapic_from_locked();      /* leaving a record: keep its TPR */
    g_vapic = gpa;
    if (sync) vapic_to_locked(TRUE);
    pthread_mutex_unlock(&g_mtx);
}
/* The ROM's «poll for IRQs» hypercall: a lowered TPR un-masked a pending vector (apic_poll_irq). */
void lapic_vapic_poll(void)
{
    if (!g_present) return;
    pthread_mutex_lock(&g_mtx);
    vapic_from_locked();
    pthread_mutex_unlock(&g_mtx);
    doorbell();
}

/* ------------------------------------------------------------------ */
/* Init · snapshot 'LAPC' v1                                           */
/* ------------------------------------------------------------------ */

BOOLEAN lapic_pic_path_live(void)
{
    if (!g_present) return TRUE;
    pthread_mutex_lock(&g_mtx);
    UINT32 l0 = s.lvt[LVT_LINT0];
    BOOLEAN t = !(s.base & BASE_EN) || (!(l0 & LVT_MASKED) && ((l0 >> 8) & 7) == APIC_DM_EXTINT);
    pthread_mutex_unlock(&g_mtx);
    return t || ioapic_extint_routed();
}

/* LAPIC_STATS — see g_st.  Host-time interval: the question is «exits per real second». */
static void lapic_stats_tick(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    static UINT64 p[ST_N], pr, pm, pl, pt, pb;
    UINT64 now = tsc_to_us(tsc_now());
    if (!pt) { pt = now; return; }
    UINT64 dt = now - pt; if (!dt) return;
    UINT64 d[ST_N], all = 0;
    for (int i = 0; i < ST_N; i++) { d[i] = g_st[i] - p[i]; p[i] = g_st[i]; all += d[i]; }
    UINT64 r = g_tick_raised - pr, m = g_tick_merged - pm, l = g_tick_lost - pl;
    UINT64 b = g_bl_rel - pb; pb = g_bl_rel;
    pr = g_tick_raised; pm = g_tick_merged; pl = g_tick_lost; pt = now;
    {   static BOOLEAN dumped;
        if (!dumped && r > 10 && d[ST_EOI] == 0 && bv_highest(s.isr) >= 0) { dumped = TRUE; lapic_irqlog_dump(); } }
#define PS(x) ((x) * 1000000ull / dt)
    serial_printf("[lapic-stats] %lu ms · MMIO %lu/s (TPR r %lu w %lu · EOI %lu · TMCCT %lu · ICR %lu · other r %lu w %lu) · "
                  "timer edges %lu/s merged %lu lost %lu backlog-out %lu · tpr %x lvt-timer %x tmict %x · isr-hi %d irr-hi %d svr %x · eoi-empty %lu\n",
                  dt / 1000, PS(all), PS(d[ST_TPR_R]), PS(d[ST_TPR_W]), PS(d[ST_EOI]), PS(d[ST_TMCCT]), PS(d[ST_ICR]),
                  PS(d[ST_OTHER_R]), PS(d[ST_OTHER_W]), PS(r), m, l, b, (UINT64)s.tpr, (UINT64)s.lvt[LVT_TIMER],
                  (UINT64)s.tmict, (INT64)bv_highest(s.isr), (INT64)bv_highest(s.irr), (UINT64)s.svr, g_eoi_empty);
#undef PS
}

void lapic_init(void)
{
    if (!machine_get()->has_lapic) return;
    {   const char *e = getenv("LAPIC_STATS");
        int sec = e ? atoi(e) : 0;
        if (sec > 0) {
            g_st_on = 1;
            int h = timer_register_host(lapic_stats_tick, NULL, (UINT64)sec * 1000000ull);
            if (h >= 0) timer_set_interval(h, (UINT64)sec * 1000000ull);
        } }
    g_present = TRUE;
    pthread_mutex_lock(&g_mtx);
    s.base = BASE_RESET;
    reset_regs_locked();
    pthread_mutex_unlock(&g_mtx);
    apply_decode();
    snapshot_register(&lapic_snap_ops);
    intc_snap_register();
}

/* ------------------------------------------------------------------ */
/* §split-irqchip — to and from KVM's register page (apic_bus.c)       */
/* ------------------------------------------------------------------ */

static inline void kreg_w(UINT8 *r, UINT32 off, UINT32 v) { memcpy(r + off, &v, 4); }
static inline UINT32 kreg_r(const UINT8 *r, UINT32 off) { UINT32 v; memcpy(&v, r + off, 4); return v; }

void lapic_note_kernel_tick(void) { g_tick_raised++; }
UINT32 lapic_vapic_gpa(void) { return g_vapic; }

void lapic_kvm_export(UINT8 *r)
{
    memset(r, 0, 1024);
    pthread_mutex_lock(&g_mtx);
    vapic_from_locked();
    UINT32 cur = tmcct_locked();
    timer_stop_locked();                         /* the kernel counts from TMCCT now */
    kreg_w(r, 0x020, s.id);   kreg_w(r, 0x030, 0x00050014u); kreg_w(r, 0x080, s.tpr);
    kreg_w(r, 0x0D0, s.ldr);  kreg_w(r, 0x0E0, s.dfr);       kreg_w(r, 0x0F0, s.svr);
    for (int i = 0; i < 8; i++) {
        kreg_w(r, 0x100 + 16u * i, s.isr[i]); kreg_w(r, 0x180 + 16u * i, s.tmr[i]); kreg_w(r, 0x200 + 16u * i, s.irr[i]);
    }
    kreg_w(r, 0x280, s.esr);  kreg_w(r, 0x300, s.icr_lo);    kreg_w(r, 0x310, s.icr_hi);
    for (int i = 0; i < LVT_N; i++) kreg_w(r, 0x320 + 16u * i, s.lvt[i]);
    kreg_w(r, 0x380, s.tmict); kreg_w(r, 0x390, s.tmict ? cur : 0); kreg_w(r, 0x3E0, s.tdcr);
    for (int i = 0; i < 8; i++) g_relatch[i] = 0;              /* A4 bookkeeping does not cross */
    for (int i = 0; i < 256; i++) g_backlog[i] = 0;
    pthread_mutex_unlock(&g_mtx);
}

void lapic_kvm_import(const UINT8 *r, BOOLEAN arm)
{
    pthread_mutex_lock(&g_mtx);
    if (arm) timer_stop_locked();
    s.id  = kreg_r(r, 0x020) & 0xFF000000u;
    s.tpr = kreg_r(r, 0x080) & 0xFF;
    s.ldr = kreg_r(r, 0x0D0) & 0xFF000000u;
    s.dfr = (kreg_r(r, 0x0E0) & 0xF0000000u) | 0x0FFFFFFFu;
    s.svr = kreg_r(r, 0x0F0) & 0x3FF;
    for (int i = 0; i < 8; i++) {
        s.isr[i] = kreg_r(r, 0x100 + 16u * i); s.tmr[i] = kreg_r(r, 0x180 + 16u * i); s.irr[i] = kreg_r(r, 0x200 + 16u * i);
    }
    s.esr = kreg_r(r, 0x280); s.icr_lo = kreg_r(r, 0x300) & 0x000CDFFFu; s.icr_hi = kreg_r(r, 0x310) & 0xFF000000u;
    for (int i = 0; i < LVT_N; i++) s.lvt[i] = (kreg_r(r, 0x320 + 16u * i) & (lvt_wmask[i] | (1u << 12) | (1u << 14)));
    s.tmict = kreg_r(r, 0x380); s.tdcr = kreg_r(r, 0x3E0) & 0x0B;
    s.tm_cur = s.tmict ? kreg_r(r, 0x390) : 0;
    s.tm_running = s.tmict != 0;
    if (arm) {
        for (int i = 0; i < 8; i++) g_relatch[i] = 0;
        for (int i = 0; i < 256; i++) g_backlog[i] = 0;
        if (s.tm_running) {                      /* re-anchor at the kernel's current count (as a snapshot load) */
            UINT64 done = (UINT64)(s.tmict - s.tm_cur) * tm_div();
            UINT64 tsc_hz = (UINT64)tsc_per_us * 1000000ull;
            g_tm_t0 = guest_now() - (UINT64)(((unsigned __int128)done * tsc_hz) / bus_hz());
            timer_arm_locked(s.tm_cur);
        }
    }
    vapic_to_locked(FALSE);
    pthread_mutex_unlock(&g_mtx);
    if (arm) doorbell();
}

static UINT32 lapic_snap_size(void) { return (UINT32)sizeof(lapic_state_t); }

static void lapic_snap_save(void *buf)
{
    apic_bus_kernel_sync_out();                  /* §split-irqchip — the kernel's state into ours first */
    pthread_mutex_lock(&g_mtx);
    vapic_from_locked();                         /* apic_pre_save */
    s.tm_cur = tmcct_locked();
    *(lapic_state_t *)buf = s;
    pthread_mutex_unlock(&g_mtx);
}

static EFI_STATUS lapic_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(lapic_state_t)) return EFI_COMPROMISED_DATA;
    pthread_mutex_lock(&g_mtx);
    timer_stop_locked();
    s = *(const lapic_state_t *)buf;
    if (s.tm_running && s.tmict) {               /* re-anchor the count at the saved TMCCT */
        UINT64 done = (UINT64)(s.tmict - s.tm_cur) * tm_div();          /* one-shot at 0: the whole count */
        UINT64 tsc_hz = (UINT64)tsc_per_us * 1000000ull;
        g_tm_t0 = guest_now() - (UINT64)(((unsigned __int128)done * tsc_hz) / bus_hz());
        timer_arm_locked(s.tm_cur);
    }
    pthread_mutex_unlock(&g_mtx);
    apply_decode();
    apic_bus_kernel_forget();                    /* §split-irqchip — ours is the state now; the next HV entry pushes it */
    debug_printf(DBG_CLS_PIC, "[LAPIC] snap load: base=%lx svr=%x tmict=%x tmcct=%x\n",
                 s.base, (UINT64)s.svr, (UINT64)s.tmict, (UINT64)s.tm_cur);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t lapic_snap_ops = {
    .name        = "lapic",
    .magic       = 0x4350414CU,    /* 'LAPC' */
    .version     = 1,
    .size        = lapic_snap_size,
    .fingerprint = NULL,
    .save        = lapic_snap_save,
    .load        = lapic_snap_load,
};
