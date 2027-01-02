/*
 * §hyb-meter — HYBRID 0 단계 계측.  설명은 hyb_meter.h · docs/cpu/DESIGN-HYBRID.md §5.
 */
#define _GNU_SOURCE
#include "tools/hist.h"
#include "tools/hyb_meter.h"
#include "guest/machine.h"             /* §post-jit */
#include "guest/pic/pic.h"     /* pic_irq0_fidelity — §time-fidelity */
#include "guest/irq/lapic.h"   /* lapic_tick_fidelity — A4 */
#include "guest/irq/vapic.h"   /* vapic_tpr_patchable — §vapic */
#include "tools/serial.h"
#include "tools/tsc.h"
#include "tools/timer.h"
#include "guest/cpu/x86/cpu_mode.h"
#include "guest/ioport.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/resource.h>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#else
/* Windows: no perf — the HV engine's own guest time comes from WHPX's VP counters (host/win/whpx.c): run − hypervisor time */
extern BOOLEAN whpx_guest_time(UINT64 *guest_100ns);
static UINT64  g_wg0;
#endif

int              g_hyb_meter;
BOOLEAN        (*g_hv_would_trap)(UINT64 gpa, BOOLEAN is_write);
UINT32           g_hyb_hvt[2][HYB_HVT_PAGES / 32u];
UINT64           g_hyb_thunk_n[2];
UINT32           g_hyb_thunk_pg[HYB_HVT_PAGES];   /* HYB_THUNK_PAGES=1 — 페이지별 (10 s 마다 상위 페이지를 찍고 비운다) */
BOOLEAN          g_hyb_thunk_pg_on;
volatile UINT32  g_hyb_tpr_gpa = 0xFFFFFFFFu;
UINT32           g_hyb_hvc[HYB_HVT_PAGES / 32u];   /* §hv-coalesce — HV 에서 «쓰기» 가 coalesced (exit 없음 · 커널 에뮬만) 인 페이지 */
UINT64           g_hyb_thunk_c;                    /* 썽크가 센 coalesced 쓰기 */
static UINT64    g_thk0[2], g_thkc0;
static UINT64    g_ccoal_ns = 1100;                /* coalesced 쓰기 한 번의 HV 비용 (커널 MMIO 에뮬 — Doom2 실측 ~1.1 µs) */
void           (*g_hyb_hvt_rebuild)(void);
__thread BOOLEAN t_hyb_vcpu;

/* 구간 장부 — vCPU 스레드만 쓰고, 보고 콜백도 vCPU 스레드(timer_register_bsp)라 원자 연산이 필요 없다. */
typedef struct {
    UINT64 io1, ios, mmr, mmw;          /* 장치 접근: 단일 IO · 문자열 IO 원소 · MMIO 읽기 · 쓰기 */
    UINT64 mmb;                         /* MMIO 벌크 쓰기 원소 (JIT 런 — HV 에선 원소마다 exit) */
    UINT64 ios_bytes;                   /* 문자열 IO 바이트 — HV (KVM) 는 한 exit 에 한 페이지 (4 KB) 까지 묶는다 */
    UINT64 mmx;                         /* MMIO 접근 중 HV 에선 exit 이 아닌 것 (RAM 매핑 영역 — LFB 등) — 위 넷에 안 든다 */
    UINT64 mmc, ioc;                    /* §hv-coalesce — HV 에선 링에 쌓이는 쓰기 (MMIO · 포트) — exit 아님, 커널 에뮬 비용만 — 위에 안 든다 */
    UINT64 poll_io, poll_mm;            /* ★폴링 — 짧은 주기 (≤ 4) 로 되풀이되는 접근 꼴 안의 접근 (읽기가 든 꼴만).  주기 1 은
                                         * 1 바이트 읽기만 (IN 1F0 워드 데이터 · OUT 3C9 팔레트 같은 «일» 은 빼려고).  값은 안 본다 — IN 3DA
                                         * 귀선 대기는 bit 0 이 줄마다 돈다.  예: IN 3DA (귀선) · IN 608 · IN 1F7 (디스크 준비) · OUT 43 · IN 40 ·
                                         * IN 40 (시간 묻기).  끝나는 시점을 장치가 정해 엔진이 빠를수록 많이 돈다 — 판정에서 뺀다 (DESIGN-HYBRID §3). */
    UINT64 x[HYB_X_N];                  /* HV exit (사유별) */
    UINT64 t_run, t_hdl, t_halt;        /* TSC — KVM_RUN 안 · exit 핸들러 · HLT 대기 */
    UINT64 t_cb, n_cb;                  /* §fx-share (12-10) — 장치 함수 (입구 한 벌 · ioport_dispatch · region_read/write) 의 시간 · 수.  두 엔진 공통 */
    UINT64 t_xlt, n_sw, t_sw;           /* TSC — JIT 번역 · 엔진 전환 수 · 전환 동작 시간 */
    UINT64 t_simd;                      /* §simd-cost — HV 가 못 해 우리가 대신한 x87/MMX/SSE 장치 접근 (kvm_simd_mmio) 의 시간 · KVM_RUN 안에 든다 */
    UINT64 n_slot, t_slot;              /* KVM 슬롯 다시 짜기 수 · 시간 (HV 진입 전 — A20 토글 · 은행 창 · 덫) */
    UINT64 n_dirty, t_dirty;            /* §hyb-dirty — JIT 진입이 알린 HV 더티 페이지 · 그 시간 (준비 + 알림) */
    UINT64 n_dst, t_dst, t_dcol;        /* §dl-split — 준비 (WHPX 조회 · run.c jit_step) 횟수 · 시간 · 알림 (쪽마다 콜백) 시간 */
    UINT64 n_dq, n_dqpg, n_dfound;      /* §dl-split — 준비 안의 WHPX 조회 호출 · 조회 범위 쪽 · 찾은 쪽 */
    UINT64 pf_all, pf_guest;            /* perf — 이 스레드의 전체 사이클 · 게스트 모드 사이클 (틱마다 읽는다) */
    UINT64 i0_m;                        /* §irq-keepup — 그중 앞 IRQ0 이 아직 걸려 있던 엣지 (잃음 · 늦게 몰아 배달) */
    UINT64 i0_cut;                      /* §kpit-floor — KVM 의 주기 하한이 이 틱의 게스트 타이머를 잘랐으면 게스트가 건 빈도 (/s) */
    UINT64 i0_r, i0_l;                  /* §time-fidelity — IRQ0 엣지 올림 · 끝내 잃음 (pic_irq0_fidelity 의 틱 차분) */
    UINT64 n_swd[2], t_swp[2][4];       /* §hyb-swcost — 방향별 (0 = → JIT · 1 = → HV) 전환 수 · 단계별 TSC (SMM 검사 · SMBASE · 캐시 · 엔진 세우기) */
} hyb_acc_t;

static hyb_acc_t g_acc;
static hyb_acc_t g_tot;                 /* §hyb-fast — 지난 틱들의 합 (g_acc 는 틱마다 비운다) */
static UINT64    g_t0;                  /* 구간 시작 TSC */
static int       g_eng0;                /* 구간 시작 엔진 */
static BOOLEAN   g_mixed;               /* 구간 안에 엔진이 바뀌었나 */

/* 폴링이 몰린 주소 — 작은 표 (구간마다 비움 · 표가 차면 새 주소는 안 센다) */
#define HYB_PT 16
static UINT32 g_pt_addr[HYB_PT], g_pt_n[HYB_PT];
static UINT8  g_pt_kind[HYB_PT];
static void poll_note(UINT8 kind, UINT32 addr)
{
    for (int i = 0; i < HYB_PT; i++) {
        if (g_pt_n[i] && g_pt_addr[i] == addr && g_pt_kind[i] == kind) { g_pt_n[i]++; return; }
        if (!g_pt_n[i]) { g_pt_addr[i] = addr; g_pt_kind[i] = kind; g_pt_n[i] = 1; return; }
    }
}

/* §hyb-rec — 이 틱에 가장 많이 접근된 장치 자리 (포트 · MMIO 페이지) — 작은 표, 틱마다 비움 (판정 기록 · 아래) */
static UINT32 g_tk_addr[HYB_PT], g_tk_n[HYB_PT];
static UINT8  g_tk_kind[HYB_PT];
static void tk_note(UINT8 kind, UINT32 addr)
{
    for (int i = 0; i < HYB_PT; i++) {
        if (g_tk_n[i] && g_tk_addr[i] == addr && g_tk_kind[i] == kind) { g_tk_n[i]++; return; }
        if (!g_tk_n[i]) { g_tk_addr[i] = addr; g_tk_kind[i] = kind; g_tk_n[i] = 1; return; }
    }
}

/* 포트별 단일 IO 수 (구간마다 상위 넷을 찍고 비운다) — 어떤 접근이 엔진 속도에 따라 느는지 보려고 */
static UINT32 g_port_n[65536];
static UINT32 g_mm_n[65536], g_mm_r[65536];   /* MMIO 접근 (HV 트랩 자리) 64 KB 칸별 · 그중 읽기 — 상위 넷을 찍는다 (§hv-coalesce 후보 찾기) */

/* 폴링 판별 — 최근 접근 16 개 (키 = 종류 · 방향 · 크기 · 주소) */
#define HYB_RING 16                     /* ≥ 3 × 최대 주기 (4) — 2p 개를 p 앞과 비교한다 */
static UINT64 g_ring[HYB_RING];
static UINT8  g_ring_rd[HYB_RING];
static UINT32 g_ring_i;
static BOOLEAN poll_loop(UINT8 kind, UINT32 addr, UINT8 size, BOOLEAN is_read)
{
    UINT64 k = ((UINT64)kind << 40) | ((UINT64)(is_read ? 1 : 0) << 39) | ((UINT64)size << 32) | addr;
    g_ring_i++;
    g_ring[g_ring_i % HYB_RING] = k; g_ring_rd[g_ring_i % HYB_RING] = is_read ? 1 : 0;
    if (g_ring_i < HYB_RING) return FALSE;
    for (UINT32 p = 1; p <= 4; p++) {
        BOOLEAN per = TRUE, rd = FALSE;
        for (UINT32 j = 0; j < 2 * p && per; j++) {                 /* 최근 2p 개가 주기 p */
            UINT32 a = (g_ring_i - j) % HYB_RING, b = (g_ring_i - j - p) % HYB_RING;
            if (g_ring[a] != g_ring[b]) per = FALSE;
            if (j < p && g_ring_rd[a]) rd = TRUE;
        }
        if (!per || !rd) continue;
        if (p == 1 && !(is_read && size == 1)) continue;
        return TRUE;
    }
    return FALSE;
}


/* perf — 전체 사이클 · 게스트 모드 사이클 (그룹) */
static int    g_pf_all = -1, g_pf_guest = -1;
static UINT64 g_pf_all0, g_pf_guest0;

static int perf_open(BOOLEAN guest_only, int group)
{
#ifdef _WIN32
    (void)guest_only; (void)group;
    return -1;
#else
    struct perf_event_attr a;
    memset(&a, 0, sizeof a);
    a.size   = sizeof a;
    a.type   = PERF_TYPE_HARDWARE;
    a.config = PERF_COUNT_HW_CPU_CYCLES;
    a.exclude_hv = 1;
    if (guest_only) a.exclude_host = 1;  /* SVM Host/Guest-only 비트 — 게스트 모드 (링 0 · 3 둘 다) */
    return (int)syscall(SYS_perf_event_open, &a, 0 /* 이 스레드 */, -1, group, 0);
#endif
}

static BOOLEAN perf_read(UINT64 *all, UINT64 *guest)
{
    if (g_pf_all < 0) return FALSE;
    UINT64 a = 0, g = 0;
    if (read(g_pf_all, &a, sizeof a) != sizeof a) return FALSE;
    if (read(g_pf_guest, &g, sizeof g) != sizeof g) return FALSE;
    *all = a; *guest = g;
    return TRUE;
}

/* ★§hyb-kpio (12-15) — 커널 8254 · 8259 판 (§kirq · §kpit-late) 의 HV 에선 그 포트 접근이 커널 안에서 끝난다 (사용자 공간 exit 아님).
 *   JIT 쪽 «HV 였다면» 은 그것을 사용자 공간 exit (c_exit 15 µs) 로 셌다 — Trio64 Quake 의 PIT 읽기 (40h · 43h · 데모 뒤 콘솔에서 100 ms 에
 *   7.8 만 번) 가 «HV 였다면 10 배 느림» 으로 보여 JIT 에 머물렀다 (HYBRID 915 ↔ HV 1 003 fps · bench-results/20261215-triq).
 *   coalesced 포트와 같은 칸 (g_ccoal_ns · 커널 처리) 으로 센다.  `HYB_KPIO=0` = 예전. */
static UINT64 knob(const char *n, UINT64 d);
/* ★§hyb-outs (12-15) — KVM 은 `rep ins*` 는 한 exit 에 한 페이지까지 묶지만 `rep outs*` 는 원소마다 exit 한다 (§ide-coalesce 와 같은 관찰).
 *   미터는 문자열 IO 를 모두 4 KB 에 exit 하나로 셌다 → IDE PIO 쓰기 (WRITE SECTORS 30h) 구간의 «HV 였다면» 이 1/2048 로 작아 JIT 이
 *   «계산 루프» 로 HV 에 돌려보냈다.  Win98v 7-Zip 풀기 되풀이: HYBRID 7–8 s ↔ HV 2.0 · JIT 2.7 (HV 에서 1F0h exit 초당 7.8 만 ·
 *   bench-results/20261215-unzip).  OUTS 원소는 단일 IO 로 센다 (IDE 데이터 포트가 coalesced 면 커널 처리).  `HYB_OUTS=0` = 예전.
 *   WHPX 는 OUTS 도 한 페이지를 exit 하나에 옮긴다 (§whpx-strio-batch) → 윈도우 기본 = 예전 셈 (`HYB_OUTS=1` 로 켬). */
#ifdef _WIN32
#define HYB_OUTS_DEFAULT 0
#else
#define HYB_OUTS_DEFAULT 1
#endif
static BOOLEAN hyb_outs_each(void) { static int on = -1; if (on < 0) on = knob("HYB_OUTS", HYB_OUTS_DEFAULT) != 0; return on; }
static BOOLEAN hyb_kern_port(UINT16 p)
{
    static int on = -1; if (on < 0) on = knob("HYB_KPIO", 1) != 0;
    if (!on) return FALSE;
    extern BOOLEAN kvm_backend_kpit(void), kvm_backend_kirq(void);
    if (p >= 0x40 && p <= 0x43) return kvm_backend_kpit();
    if (p == 0x20 || p == 0x21 || p == 0xA0 || p == 0xA1 || p == 0x4D0 || p == 0x4D1) return kvm_backend_kirq();
    return FALSE;
}
void hyb_meter_dev_slow(UINT8 kind, UINT32 addr, UINT8 size, BOOLEAN is_read, UINT32 val, BOOLEAN is_str)
{
    extern BOOLEAN kvm_coalesced_pio_port(UINT16 port);
    if (kind == HYB_DEV_IO) {
        if (is_str && !is_read && hyb_outs_each()) {   /* §hyb-outs — OUTS 는 원소마다 exit */
            extern BOOLEAN kvm_coalesced_ide(void);
            g_acc.ios++;
            if (((addr == 0x1F0 || addr == 0x170) && kvm_coalesced_ide()) || kvm_coalesced_pio_port((UINT16)addr) || hyb_kern_port((UINT16)addr)) {
                g_acc.ioc++; return; }                    /* HV 에서도 커널 안 (coalesced · 커널 PIT/PIC) */
            g_acc.io1++; g_port_n[addr & 0xFFFF]++; }
        else if (is_str) { g_acc.ios++; g_acc.ios_bytes += size; }
        else if (!is_read && kvm_coalesced_pio_port((UINT16)addr)) { g_acc.ioc++; return; }   /* §hv-coalesce */
        else if (hyb_kern_port((UINT16)addr)) { g_acc.ioc++; return; }   /* §hyb-kpio — HV 에선 커널 PIT · PIC 가 받는다 (사용자 공간 exit 아님) */
        else { g_acc.io1++; g_port_n[addr & 0xFFFF]++; }
        tk_note(0, addr & 0xFFFF); }
    else {
        if (!is_read && hyb_hvc_page(addr)) { g_acc.mmc++; return; }      /* §hv-coalesce — HV 에선 링 */
        if (!hyb_hvt_traps(addr, !is_read)) { g_acc.mmx++; return; }   /* HV 에선 RAM — exit 아님 (§hyb-hvt) */
        if (vapic_tpr_patchable(addr)) { g_acc.mmx++; return; }       /* §vapic — HV 에선 자리마다 한 번 패치 뒤 RAM */
        if (is_read) g_acc.mmr++; else g_acc.mmw++;
        g_mm_n[addr >> 16]++; if (is_read) g_mm_r[addr >> 16]++;
        tk_note(1, addr & ~0xFFFu);
    }
    (void)val;
    if (is_str) return;                                         /* 문자열 원소는 «일» (데이터 옮기기) */
    if (poll_loop(kind, addr, size, is_read)) {
        if (kind == HYB_DEV_IO) g_acc.poll_io++; else g_acc.poll_mm++;
        poll_note(kind, addr);
    }
}

void hyb_meter_bulk(UINT32 elems) { g_acc.mmb += elems; }
void hyb_meter_bulk_coal(UINT32 elems) { g_acc.mmc += elems; }   /* §bulk-coal */   /* 부르는 쪽이 HV 트랩 여부를 걸렀다 */

static void fx_hv_exit(void);   /* §hyb-fast (아래) */
void hyb_meter_exit_slow(int cls, UINT64 handler_tsc)
{
    if ((unsigned)cls >= HYB_X_N) cls = HYB_X_OTHER;
    g_acc.x[cls]++;
    g_acc.t_hdl += handler_tsc;
    fx_hv_exit();
}

void hyb_meter_add_run(UINT64 tsc)  { if (g_hyb_meter) g_acc.t_run  += tsc; }
void hyb_meter_add_hdl(UINT64 tsc)  { if (g_hyb_meter) g_acc.t_hdl  += tsc; }   /* §fx-share — exit 처리 밖의 장치 일 (coalesced 링 비우기) */
BOOLEAN g_hyb_cb_time;
void hyb_meter_add_cb(UINT64 tsc)   { g_acc.t_cb += tsc; g_acc.n_cb++; }
void hyb_meter_note_simd(UINT64 tsc) { g_acc.t_simd += tsc; }
void hyb_meter_note_slots(UINT64 tsc) { g_acc.n_slot++; g_acc.t_slot += tsc; }
void hyb_meter_add_halt(UINT64 tsc) { if (g_hyb_meter) g_acc.t_halt += tsc; }
void hyb_meter_add_xlate(UINT64 tsc) { g_acc.t_xlt += tsc; }
static BOOLEAN g_sw_note_dirty;          /* 전환 직후 첫 더티 처리를 한 줄 찍는다 */
/* ★§hyb-rt (12-07 · 사용자: (d) 전환 비용을 판정에) — 왕복 비용 C_rt 를 잰다: →JIT 전환 동작 + JIT 진입의 더티 준비·알림 + →HV 전환 동작.
 *   윈도우는 더티 조회가 거의 전부 (~0.85 ms · §dl-split).  이동 평균 (1/8).  HYB_METER 와 무관하게 늘 잰다 (판정이 쓴다). */
static BOOLEAN g_rt_open;                /* →JIT 뒤 →HV 전까지 */
static UINT64  g_rt_acc;                 /* 이번 왕복에 쌓인 TSC */
static UINT64  g_rt_ns, g_rt_n;          /* 배운 C_rt (ns) · 표본 수 */
static UINT64  g_rt_sum_ns, g_rt_cnt;    /* 줄마다: 이번 구간 왕복 합 · 수 */
static void rt_add(UINT64 tsc) { if (g_rt_open) g_rt_acc += tsc; }
/* ★§rt-med (12-17) — 벽시계라 왕복 도중 코어를 뺏기면 표본 하나가 수십 ms (busy 실측 25 ms) 가 되고, 1/8 이동 평균은 그 뒤 여러 왕복 동안 문턱을 몇 ms 로 올린다.
 *   perf 없는 호스트 (박스) 에서는 최근 7 표본의 중앙값.  perf 가 있는 호스트 (베어메탈) 는 이동 평균 그대로.  `HYB_RT_MED=0` = 예전. */
static BOOLEAN g_noperf;                 /* np_cost 가 불린 적 있음 = 게스트 시간을 못 재는 호스트 */
static UINT64 rt_learn(UINT64 ns)
{
    static int on = -1; if (on < 0) on = knob("HYB_RT_MED", 1) != 0;
    static UINT64 v[7]; v[g_rt_n % 7u] = ns;
    if (!on || !g_noperf) return g_rt_n ? (g_rt_ns * 7u + ns) / 8u : ns;
    UINT64 o[7]; const UINT32 k = g_rt_n + 1u < 7u ? (UINT32)g_rt_n + 1u : 7u;
    for (UINT32 i = 0; i < k; i++) { UINT32 j = i; while (j && o[j - 1u] > v[i]) { o[j] = o[j - 1u]; j--; } o[j] = v[i]; }
    return o[(k - 1u) / 2u];
}
static void rt_switch(int to, UINT64 tsc)
{
    if (to == VCPU_CPU_JIT_ONLY) { g_rt_open = TRUE; g_rt_acc = tsc; return; }
    if (!g_rt_open) return;
    g_rt_open = FALSE;
    UINT64 ns = tsc_per_us ? (g_rt_acc + tsc) * 1000u / tsc_per_us : 0;
    g_rt_ns = rt_learn(ns); g_rt_n++;
    g_rt_sum_ns += ns; g_rt_cnt++;
}
/* §dl-split — 더티 알림 시간을 준비 (백엔드가 더티 비트맵을 읽음) 와 알림 (JIT 이 쪽마다 처리) 으로 나눈다 */
void hyb_meter_note_dirty_stage(UINT64 tsc) { rt_add(tsc); if (g_hyb_meter) { g_acc.t_dirty += tsc; g_acc.t_dst += tsc; } }
void hyb_meter_note_dirty_query(UINT64 calls, UINT64 pages, UINT64 found)
{ if (g_hyb_meter) { g_acc.n_dst++; g_acc.n_dq += calls; g_acc.n_dqpg += pages; g_acc.n_dfound += found; } }
void hyb_meter_note_dirty(UINT64 pages, UINT64 tsc)
{
    rt_add(tsc);
    if (!g_hyb_meter) return;
    g_acc.n_dirty += pages; g_acc.t_dirty += tsc; g_acc.t_dcol += tsc;
    if (g_sw_note_dirty && pages) { g_sw_note_dirty = FALSE; serial_printf("[hybrid]   HV 더티 페이지 %lu 개 알림 %lu µs\n", pages, tsc_to_us(tsc)); }
}
/* ══ §hist — engine switch record (2027-01-02 user: what is too much for the log, but needed to see why, is kept all the same) ══
 *   Every switch that took effect, the last HS_N: when · why · the numbers the decision used · how long the engine left had run.
 *   The decision leaves its numbers (hs_note), the one place where an engine changes (hyb_meter_engine_changed) writes the record —
 *   so a switch by hand (Setup · console · hotkey) is in it too, and nothing is added to the paths the guest runs on.
 *   Read: console `hist` · HIST-*.TXT (`hist save`) · FZnn_HIST.TXT · the log at the end of a run (hyb_rec_dump). */
enum { HS_STORM = 0, HS_CALC, HS_QUIET, HS_IRQLATE, HS_PITFLOOR, HS_TICK, HS_FORCED, HS_HAND, HS_POST, HS_WHY_N };
static const char *const g_hs_name[HS_WHY_N] = { "device storm", "calculating", "no storm", "timer late", "timer limit", "0.1 s check", "forced", "by hand", "BIOS start" };
#define HS_N 4096u
typedef struct {
    UINT64 t_us;                                   /* since the machine started, paused time left out */
    UINT32 stay_us, wait_us, cost_us;              /* in the engine left · decision → applied · the switch itself (~0 = not measured) */
    UINT32 win_us, now_us, oth_us, ev, calc_us;    /* the decision's window: this engine · the other one · device accesses · guest code */
    UINT32 top_addr, top_n;                        /* the device place used most in this 0.1 s */
    UINT8  to, why, top_kind;
} hs_rec_t;
static hs_rec_t g_hs[HS_N];
static volatile UINT32 g_hs_n;
static hs_rec_t g_hs_pend; static BOOLEAN g_hs_pend_on; static UINT64 g_hs_pend_t;
static UINT64   g_hs_last_t, g_hs_cnt[HS_WHY_N], g_hs_us[2];       /* g_hs_us = [0] HV · [1] JIT, up to the last switch */
static UINT32   hs32(UINT64 v) { return v > 0xFFFFFFFEull ? 0xFFFFFFFEu : (UINT32)v; }
static void hs_note(int to, int why, UINT64 win, UINT64 now_, UINT64 oth, UINT64 ev, UINT64 calc)
{
    memset(&g_hs_pend, 0, sizeof g_hs_pend);
    g_hs_pend.to = (UINT8)to; g_hs_pend.why = (UINT8)why;
    g_hs_pend.win_us = hs32(win); g_hs_pend.now_us = hs32(now_); g_hs_pend.oth_us = hs32(oth); g_hs_pend.ev = hs32(ev); g_hs_pend.calc_us = hs32(calc);
    g_hs_pend_t = tsc_now(); g_hs_pend_on = TRUE;
}
static void hs_switch(int to)                      /* vCPU thread, just before the engine changes */
{
    const UINT64 t = tsc_now();
    hs_rec_t *r = &g_hs[g_hs_n % HS_N];
    if (!g_hs_last_t) g_hs_last_t = t;
    if (g_hs_pend_on && g_hs_pend.to == to) { *r = g_hs_pend; r->wait_us = hs32(tsc_to_us(t - g_hs_pend_t)); }
    else { memset(r, 0, sizeof *r); r->to = (UINT8)to; r->why = HS_HAND; }
    g_hs_pend_on = FALSE;
    const UINT64 stay = tsc_to_us(t - g_hs_last_t);
    r->t_us = hist_us(); r->stay_us = hs32(stay); r->cost_us = ~0u;
    if (g_hyb_meter) {
        int b = -1;
        for (int i = 0; i < HYB_PT; i++) if (g_tk_n[i] && (b < 0 || g_tk_n[i] > g_tk_n[b])) b = i;
        if (b >= 0) { r->top_addr = g_tk_addr[b]; r->top_n = g_tk_n[b]; r->top_kind = g_tk_kind[b]; }
    }
    g_hs_cnt[r->why]++; g_hs_us[to == VCPU_CPU_JIT_ONLY ? 0 : 1] += stay;
    g_hs_last_t = t;
    __atomic_store_n(&g_hs_n, g_hs_n + 1u, __ATOMIC_RELEASE);
}

static UINT64 g_force_us;                /* HYB_FORCE_MS / HYB_FORCE_US — 측정 전용 강제 전환 간격 (0 = 끔) */
void hyb_meter_note_switch(int to, UINT64 tsc, const UINT64 parts[4])
{
    rt_switch(to, tsc);
    if (g_hs_n) g_hs[(g_hs_n - 1u) % HS_N].cost_us = hs32(tsc_to_us(tsc));   /* §hist */
    if (!g_hyb_meter) return;
    g_acc.n_sw++; g_acc.t_sw += tsc;
    {   int d = to == VCPU_CPU_JIT_ONLY ? 0 : 1;
        g_acc.n_swd[d]++; for (int i = 0; i < 4; i++) g_acc.t_swp[d][i] += parts[i]; }
    {   extern BOOLEAN g_fx_on;
        if (g_fx_on) return; }                         /* §hyb-fast — 전환이 초당 수백 번일 수 있다: 묶음 줄만 ([hyb-sw] · [hyb-fast]) */
    if (g_force_us && g_force_us < 100000u) return;   /* 촘촘한 강제 전환 판 — 한 줄씩 찍으면 그게 비용이 된다 (묶음 줄 [hyb-sw]) */
    if (to == VCPU_CPU_JIT_ONLY) g_sw_note_dirty = TRUE;
    serial_printf("[hybrid]   엔진 전환 동작 → %a %lu µs\n", vcpu_engine_name((vcpu_cpu_t)to), tsc_to_us(tsc));
}

static UINT64 us(UINT64 t) { return tsc_to_us(t); }
static UINT64 us1k(UINT64 t) { return tsc_per_us ? t * 1000u / tsc_per_us : 0; }   /* TSC → ns */

/* ══ §hyb-decide — HYBRID 판정 (DESIGN-HYBRID §3.0 · D4 · D5 · 사용자 11-22) ════════════════════════════════════════════
 *   100 ms 틱마다 «이 틱을 다른 엔진으로 돌렸다면 걸렸을 시간» 을 추정해 고리에 넣는다.  HLT 대기는 두 엔진이 같이 치르므로
 *   그대로 둔다 — 쉬는 구간은 속도비가 저절로 1 에 가까워져 전환이 안 난다 (사용자: «HLT 50 % 면 JIT 이 아무리 빨라도 2 배는 못 된다»).
 *     HV 에서:  G = 바쁨 − exit × c_exit (≥ 0) ·  JIT 이었다면 = HLT + k × G + exit × c_jit
 *     JIT 에서: n = α × (단일 IO + MMIO + 문자열 IO 페이지) ·  HV 였다면 = HLT + 바쁨 ÷ k + n × c_exit   (폴링도 센다 — D5)
 *   속도비 R = Σ 지금 ÷ Σ 다른 엔진 (창 안).  지금 엔진 유지를 선호한다: R 이 문턱을 넘어야만 바꾼다.
 *   창은 비대칭 — HV → JIT 은 짧게 (폭풍 피해가 단위가 다르다 · 기본 100 ms = 틱 하나 — 300 ms 는 Super Tetris 등에서 버벅임으로 보였다 · 사용자 11-26) · JIT → HV 는 길게 (기본 1.5 s).
 *   JIT → HV 뒤 bounce 안에 다시 JIT 으로 가면 JIT → HV 창을 두 배로 (최대 hold_max) · HV 에 hold_max 넘게 머물면 되돌린다.
 *   ★k = 5 (§k5 · 사용자 2026-12-05) — 실측 6~20 (Quake 9.5 · Heretic 6.1 · Debian 8.5 · BTB·캐시 넘치는 장면 20+) 의 근사 10 과
 *     «비슷하면 더 안정적인 JIT» 의 절충.  예전 2.3 (§5.7 관측 하한) 은 너무 작았다.  장면별 실측 k 는 계측 문제가 커서 안 한다.  ★JIT → HV 문턱은 k 보다 작아야 한다 (장치 0 이어도 R ≤ k).
 *   CPU=HYBRID 면 판정대로 vcpu_cpu_request 를 부른다 · 아니면 «시범판» — 판정만 찍는다.
 *   노브: HYB_K_PCT 500 · HYB_CEXIT_US 15 · HYB_CJIT_NS 1000 · HYB_ALPHA_PCT 150 · HYB_UP_X100 200 · HYB_DOWN_X100 200 ·
 *         HYB_HV_WIN_MS 100 · HYB_JIT_WIN_MS 500 · HYB_HOLD_MAX_MS 60000 · HYB_HOLD_RESET_MS 10000 · HYB_BOUNCE_MS 1000 · HYB_TICK_MS 100. */
#define DEC_RING 1024
static BOOLEAN g_cx_have;                 /* §cexit-meas — c_exit 를 한 번이라도 쟀나 (아래) */
static UINT64 g_k_pct = 500, g_cexit_ns = 15000, g_cjit_ns = 1000, g_alpha_pct = 150, g_up = 200, g_down = 200;
static UINT64 g_tick_ms = 100, g_hv_win, g_jit_win0, g_jit_win, g_hold_max_ms = 60000, g_bounce_ms = 1000, g_hold_reset_ms = 10000;
static UINT64 g_cur_us[DEC_RING], g_oth_us[DEC_RING];
static UINT32 g_dec_n;                    /* 고리에 쌓인 틱 수 (엔진이 바뀌면 0) */
static int    g_dec_eng = -1;             /* 고리의 틱을 돈 엔진 */
static BOOLEAN g_dec_want;                /* 지금 «다른 엔진» 판정이 서 있나 (가장자리만 찍는다) */
static BOOLEAN g_hybrid_on;               /* CPU=HYBRID — 판정대로 전환한다 */
static UINT64 g_dec_now_ms, g_dec_since_ms, g_last_r_x100;
static UINT64 g_n_hv2jit, g_n_jit2hv;
BOOLEAN g_fx_on;                          /* §hyb-fast — ms 창 판정 (아래) · HYB_FAST=0 = 이 틱 판정 (11-30 전) */
static BOOLEAN g_keep_hold;               /* §irq-keepup — JIT 에서 «아직 HV 로 가지 마라» (게스트 타이머 빠르기가 HV 가 못 따라간 그대로) */
static UINT64 g_est_cur, g_est_oth, g_est_cmp, g_est_dev;   /* §hyb-est — Σ over the meter line: this tick's cost · the other engine's estimate · its compute part · its device part */
static UINT64 knob(const char *n, UINT64 d) { const char *e = getenv(n); return (e && *e) ? (UINT64)strtoull(e, NULL, 0) : d; }
/* ★§fx-osa (12-17 사용자: «번들 커널에서만 켜고») — §rt-either · §fx-openj · §fx-eager 의 기본값은 우리 번들 커널 (베어메탈) 에서만 켜진다: 거기서만
 *   쟀고, 정품 커널 (박스 러너) 은 왕복이 비싸 예전 값 그대로.  표식은 kvm.c §kirq-pit 과 같은 파일 (kvm_backend_kosa 는 LAPIC 머신에서 거짓이라 못 쓴다). */
static UINT64 osa_dflt(UINT64 bundled, UINT64 stock)
{
#ifdef _WIN32
    (void)bundled; return stock;
#else
    static int on = -1; if (on < 0) on = access("/sys/module/kvm/parameters/osa_pit_gate", F_OK) == 0;
    return on ? bundled : stock;
#endif
}
/* §kpit-win (kvm.c) — a stock kernel whose 8254 stays ours under DOS gets the bundled kernel's switch rules too (only together they gain) */
/* §fx-whpx (12-18) — WHPX has no kernel 8254 at all, so the obstacle §kpit-win clears is never there: the same column.
 *   Measured (2200G · Windows 10 · box runner): Cirrus Quake demo1 HYBRID 153 · 147 · 150 → 171 · 168 · 175 fps · Trio64 Quake
 *   503 · 509 → 515 · 561 · Cirrus Doom2 demo3 576 · 579 → 565 · 574 realtics · Win98 notepad ×40 10.9 · 11.0 → 10.9 · 11.0 ms. */
static UINT64 fx_dflt(UINT64 bundled, UINT64 stock, UINT64 win)
{
#ifdef _WIN32
    (void)bundled; (void)stock; return win;
#else
    extern BOOLEAN kvm_backend_kpit_win(void);
    return osa_dflt(1, 0) ? bundled : kvm_backend_kpit_win() ? win : stock;
#endif
}
static void dec_init(void)
{
    g_k_pct = knob("HYB_K_PCT", 500);  if (!g_cx_have) g_cexit_ns = knob("HYB_CEXIT_US", 15) * 1000u;   /* §cexit-meas: 잰 값은 유지 */  g_cjit_ns = knob("HYB_CJIT_NS", 1000);
    g_alpha_pct = knob("HYB_ALPHA_PCT", 150);  g_ccoal_ns = knob("HYB_CCOAL_NS", 1100);  g_up = knob("HYB_UP_X100", 200);  g_down = knob("HYB_DOWN_X100", 200);
    g_tick_ms = knob("HYB_TICK_MS", 100);  if (!g_tick_ms) g_tick_ms = 100;
    g_hv_win = knob("HYB_HV_WIN_MS", 100) / g_tick_ms;  if (!g_hv_win) g_hv_win = 1;
    g_jit_win0 = knob("HYB_JIT_WIN_MS", 500) / g_tick_ms;  if (!g_jit_win0) g_jit_win0 = 1;   /* ③ 1500 → 500 (11-22) */
    g_hold_reset_ms = knob("HYB_HOLD_RESET_MS", 10000);
    g_jit_win = g_jit_win0;
    g_hold_max_ms = knob("HYB_HOLD_MAX_MS", 60000);  g_bounce_ms = knob("HYB_BOUNCE_MS", 1000);
    g_hybrid_on = vcpu_hybrid_boot();
    if (g_down * 100u >= g_k_pct * 100u)
        serial_printf("[hybrid] ★JIT → HV 문턱 %lu.%02lu× ≥ k %lu.%02lu — 장치가 0 이어도 R ≤ k 라 HV 로 못 돌아간다\n",
                      g_down / 100, g_down % 100, g_k_pct / 100, g_k_pct % 100);
    if (g_hybrid_on || getenv("HYB_METER"))
    serial_printf("[hybrid] %a — k %lu %% · c_exit %lu ns · c_jit %lu ns · α %lu %% · HV→JIT %lu.%02lu× / %lu ms · JIT→HV %lu.%02lu× / %lu ms (최대 %lu · bounce %lu) · 틱 %lu ms\n",
                  g_hybrid_on ? "실행 모드 HYBRID — 판정대로 엔진 HV ↔ JIT" : "시범판 (판정만)", g_k_pct, g_cexit_ns, g_cjit_ns, g_alpha_pct,
                  g_up / 100, g_up % 100, g_hv_win * g_tick_ms, g_down / 100, g_down % 100, g_jit_win * g_tick_ms, g_hold_max_ms, g_bounce_ms, g_tick_ms);
}
static void hyb_meter_start(int ms);   /* 아래 */
static void hyb_meter_stop(void);
static BOOLEAN g_meter_print;            /* 묶음 줄 [hyb-meter] 을 찍나 — HYB_METER 노브를 준 진단 판만 (사용자 11-22) */
/* ══ §hyb-live — Setup · 성능 메뉴 · 핫키로 Hybrid 를 켜고 끈다 (사용자 11-22: 사용자 조작은 드물다 — 비용을 내도 된다) ══
 *   요청은 어느 스레드든 · 적용은 vCPU 가 루프 머리에서 (hyb_live_apply — vcpu.c).  켤 때: 계측 시작 · 장치 썽크를 계수 판으로 같은
 *   자리에 다시 굽기 · 더티 로그 켜기 · JIT 블록 · 소프트 TLB · 디코드 캐시 통째 비우기 (켜기 전 HV 가 쓴 페이지는 기록이 없다) · 판정 켬.
 *   끌 때: 판정 끔 · (부팅이 Hybrid 도 계측 판도 아니면) 썽크를 계수 없는 판으로 · 장치 입구 문 닫기.  더티 로그는 그대로 (JIT_ONLY 도 쓴다).
 *   페이서는 그 판 그대로 — JIT ↔ HV 의 G 이음매는 §engine-live 가 이미 맞춘다 (D2 의 벽시계 G 는 Hybrid 로 «부팅» 한 판). */
static volatile int g_hyb_live_req = -1;
BOOLEAN hyb_hybrid_can_enable(void) { return TRUE; }
/* ══ §post-jit — a board whose BIOS cannot start on the host CPU (machine.h post_needs_jit · DESIGN-486-CLASS §5) ══
 *   Its speed test counts 8254 ticks over 310 divides and overflows a 16-bit quotient when the divides take no time: #DE for
 *   ever.  So a Hybrid machine runs that POST as JIT_ONLY — the JIT engine AND its clock (the cycle ledger; on Hybrid's wall
 *   clock the JIT is too fast as well) — and turns Hybrid at the boot sector.  Begin: power-on (vcpu_cpu_select) · the
 *   chipset's DRAM set-up, which only a POST writes (sis471.c — a warm start is a jump into the ROM, no reset to see).  End: the boot sector
 *   is translated (jit.c) · a snapshot is loaded · POST_JIT_MAX_S. */
#define POST_JIT_MAX_S 180u
static BOOLEAN g_post_jit;
static int     g_post_tmr = -1;
static void    hs_note(int to, int why, UINT64 win, UINT64 now_, UINT64 oth, UINT64 ev, UINT64 calc);
BOOLEAN hyb_post_jit(void) { return g_post_jit; }
static void hyb_live_request(BOOLEAN on)
{
    __atomic_store_n(&g_hyb_live_req, on ? 1 : 0, __ATOMIC_RELEASE);
    extern void vcpu_request_loop_top(void);
    vcpu_request_loop_top();
}
void hyb_post_end(const char *why)
{
    if (!g_post_jit) return;
    g_post_jit = FALSE;
    if (g_post_tmr >= 0) { timer_unregister(g_post_tmr); g_post_tmr = -1; }
    serial_printf("[hybrid] §post-jit: %a — Hybrid 시작\n", why);
    hyb_live_request(TRUE);
}
static void post_jit_late(void *arg, UINT64 sched) { (void)arg; (void)sched; hyb_post_end("시간 초과"); }
void hyb_post_begin(BOOLEAN power_on)
{
    if (g_post_jit || !machine_get()->post_needs_jit || !(power_on || g_hybrid_on)) return;
    g_post_jit = TRUE;
    serial_printf("[hybrid] §post-jit: 이 보드의 BIOS 는 시작하는 동안 JIT 으로 (%a)\n", power_on ? "전원" : "다시 시작");
    g_post_tmr = timer_register_bsp(post_jit_late, NULL, POST_JIT_MAX_S * 1000000ull);
    hyb_live_request(FALSE);
    if (vcpu_cpu() != VCPU_CPU_JIT_ONLY) { hs_note(VCPU_CPU_JIT_ONLY, HS_POST, 0, 0, 0, 0, 0); (void)vcpu_cpu_request(VCPU_CPU_JIT_ONLY); }
}
void    hyb_hybrid_set(BOOLEAN on)
{
    if (g_post_jit) {                            /* picked by hand during that POST: Hybrid = already on its way · else the POST is the user's */
        if (on) return;
        g_post_jit = FALSE;
        if (g_post_tmr >= 0) { timer_unregister(g_post_tmr); g_post_tmr = -1; }
        return;                                  /* Hybrid is off (or its request is in) */
    }
    if (on == g_hybrid_on && g_hyb_live_req < 0) return;
    __atomic_store_n(&g_hyb_live_req, on ? 1 : 0, __ATOMIC_RELEASE);
    extern void vcpu_request_loop_top(void);
    vcpu_request_loop_top();
}
int  hyb_live_pending(void) { return g_hyb_live_req; }
void hyb_live_apply(void)
{
    int r = __atomic_exchange_n(&g_hyb_live_req, -1, __ATOMIC_ACQ_REL);
    if (r < 0 || (r == 1) == g_hybrid_on) return;
    extern void jit_dev_thunks_rebake(BOOLEAN count);
    UINT64 t0 = tsc_rdtsc();
    extern void jit_pace_set_hybrid(BOOLEAN on);
    jit_pace_set_hybrid(r == 1);                 /* §mode-g — G 의 원천은 실행 모드가 고른다 (HYBRID = 시계 · JIT_ONLY = 장부) */
    if (r == 1) {
        extern void kvm_backend_enable_dirty_log(BOOLEAN);
        extern void jit_flush_all(void); extern void tlb_flush_all(void); extern void dcache_flush(void);
        hyb_meter_start(1000);
        jit_dev_thunks_rebake(TRUE);
        kvm_backend_enable_dirty_log(TRUE);
        jit_flush_all(); tlb_flush_all(); dcache_flush();
        g_hybrid_on = TRUE;
    } else {
        g_hybrid_on = FALSE;
        if (!g_meter_print) { jit_dev_thunks_rebake(FALSE); hyb_meter_stop(); }   /* 부팅 방식과 상관없이 — 진단 판 (HYB_METER) 만 계측을 남긴다 */
    }
    g_dec_want = FALSE; g_dec_n = 0; g_dec_eng = -1;
    {   extern const char *vcpu_mode_after_hybrid(void);
        extern const char *vcpu_cpu_name(vcpu_cpu_t);
        if (g_hybrid_on) serial_printf("[exec-mode] 실행 모드 %a → HYBRID (라이브 · 엔진 판정 시작 · %lu µs)\n", vcpu_cpu_name(vcpu_cpu()), tsc_to_us(tsc_rdtsc() - t0));
        else             serial_printf("[exec-mode] 실행 모드 HYBRID → %a (라이브 · 엔진 판정 멈춤 · %lu µs)\n", vcpu_mode_after_hybrid(), tsc_to_us(tsc_rdtsc() - t0));
    }
}
BOOLEAN hyb_hybrid_on(void) { return g_hybrid_on; }
/* ══ §cexit-meas — c_exit 를 잰다 (사용자 11-21 «부팅 때 exit 비용 보정» · 11-27 «왜 상수로 정해») ══════════════════════════════
 *   HV 틱마다 «exit 때문에 게스트가 못 돈 시간» = 바쁜 시간 − 게스트 시간 − 장치 처리 시간 (JIT 도 같은 처리를 치른다 — 그건 HV 만의
 *   비용이 아니다).  최근 HV 틱들 (CEXIT_RING · 2 초) 의 합 ÷ exit 합 = c_exit.  Hybrid 부팅은 HV 로 시작하므로 BIOS·POST 의 exit 가
 *   첫 보정이 되고, 그 뒤 HV 구간마다 갱신된다.  잴 때까지만 HYB_CEXIT_US (기본 15 — 리눅스 KVM §5.7).  윈도우 WHPX 는 PIO 폴링
 *   exit 가 ~27–44 µs (11-27 Super Tetris 판 실측) — 상수 15 로는 JIT 쪽이 HV 를 2–3 배 싸게 보고 HV 로 갔다가 튕겨 나왔다.
 *   게스트 시간을 못 재는 판 (perf · WHPX 카운터 없음) 은 못 잰다 — 상수 그대로.  HYB_CEXIT_MEAS=0 이면 안 잰다. */
#define CEXIT_RING 20u
static UINT64 g_cx_ov[CEXIT_RING], g_cx_n[CEXIT_RING];
static UINT32 g_cx_i;
static BOOLEAN g_cx_off = (BOOLEAN)-1;
static UINT64 g_cx_said_ns, g_cx_said_ms;
static UINT32 g_cx_ticks;                 /* ticks in the ring (≤ CEXIT_RING) */
static BOOLEAN g_cx_skip = TRUE;          /* the next HV tick is the first after a start · a switch — not measured */
static void cexit_add(UINT64 busy_us, UINT64 g_us, UINT64 hdl_us, UINT64 xs, UINT64 coal);
static void cexit_learn(UINT64 busy_us, UINT64 g_us, UINT64 hdl_us, UINT64 xs, UINT64 coal)
{
    if (g_cx_off == (BOOLEAN)-1) { const char *e = getenv("HYB_CEXIT_MEAS"); g_cx_off = (e && e[0] == '0'); }
    /* ★the first HV tick after the meter starts or the engine changes carries that work (a snapshot load · the switch ·
     *   the first entries' page faults): 11-27 the repro's first tick read 300 µs (the clamp) from 342 exits — Hybrid went to
     *   the JIT at 0.1 s and, c_exit being learned on the HV only, never came back (R ≈ 1.1 in the JIT). */
    if (g_cx_skip) { g_cx_skip = FALSE; return; }
    cexit_add(busy_us, g_us, hdl_us, xs, coal);
}
static void cexit_add(UINT64 busy_us, UINT64 g_us, UINT64 hdl_us, UINT64 xs, UINT64 coal)
{
    if (g_cx_off == (BOOLEAN)-1) { const char *e = getenv("HYB_CEXIT_MEAS"); g_cx_off = (e && e[0] == '0'); }
    if (g_cx_off || xs < 200u) return;   /* ★exit 이 적은 틱은 «바쁨 − 게스트» 를 호스트 스케줄링 등이 지배한다 (11-27 Super Tetris 타이틀: 60 개 틱이 56 µs 로 끌어올림) */
    /* ★(11-30 · §5.17) coalesced 쓰기는 사용자 공간 exit 이 아니지만 그 커널 처리 (exit · 링에 넣기) 는 «바쁨 − 게스트» 에 든다 —
     *   그 몫을 빼지 않으면 XP 의 Voodoo 명령 큐 판에서 c_exit 가 40–70 µs 로 부풀었다.  한 항목 = HYB_CCOAL_NS (JIT 쪽 추정과 같은 값). */
    UINT64 used = g_us + hdl_us + coal * g_ccoal_ns / 1000u;
    UINT64 ov = busy_us > used ? busy_us - used : 0;
    g_cx_ov[g_cx_i % CEXIT_RING] = ov; g_cx_n[g_cx_i % CEXIT_RING] = xs; g_cx_i++;
    if (g_cx_ticks < CEXIT_RING) g_cx_ticks++;
    UINT64 so = 0, sn = 0;
    for (UINT32 i = 0; i < CEXIT_RING; i++) { so += g_cx_ov[i]; sn += g_cx_n[i]; }
    if (g_cx_ticks < 5u || sn < 2000u) return;       /* a value from ≥ 5 ticks and ≥ 2000 exits — before that the constant stands */
    UINT64 ns = so * 1000u / sn;
    if (ns < 500u) ns = 500u; if (ns > 300000u) ns = 300000u;
    g_cexit_ns = ns;
    /* 처음 선 값 · 그 뒤 25 % 넘게 바뀐 값만 찍는다 (5 s 에 한 번까지) */
    if (!g_cx_have || ((ns > g_cx_said_ns * 5u / 4u || ns < g_cx_said_ns * 3u / 4u) && g_dec_now_ms - g_cx_said_ms >= 5000u)) {
        engine_log("[hybrid] %lu.%lus c_exit 실측 %lu.%lu µs (HV 틱 exit %lu 개 · %a)\n", g_dec_now_ms / 1000, (g_dec_now_ms % 1000) / 100,
                      ns / 1000, (ns % 1000) / 100, sn, g_cx_have ? "갱신" : "첫 보정");
        g_cx_said_ns = ns; g_cx_said_ms = g_dec_now_ms; g_cx_have = TRUE;
    }
}

/* ★§cexit-win (12-30 · Test Drive 6 주행 · 윈도우) — 위의 배움은 «엔진이 안 바뀐 100 ms 틱» 에서만 돈다.  ms 단위로 오가는 장면은 틱이 전부
 *   섞여 옛 장면의 값에 굳는다: 메뉴 (정수 쓰기) 에서 배운 7.9 µs ↔ 주행 (꼭짓점을 fstp 로 쓴다 · §simd-mmio 가 FPU 상태를 통째로 옮김) 의 실제
 *   ~65 µs → JIT 창이 HV 를 8 배 싸게 보고 «계산 루프» 로 1 ms 만에 돌려보냄 → §fx-futile 문턱 ×16 → HV 에 갇힘 (새 그림 초당 1.3 · JIT_ONLY 25).
 *   섞인 틱 동안은 HV 의 ms 창 (이미 같은 셋을 잰다) 을 모아 틱 하나처럼 넣는다.  넘어온 직후 창은 전환이 남긴 폴트가 들어 뺀다.
 *   리눅스는 기본 끔 — 창의 «바쁨 − 게스트» 에 커널 안 exit · 폴트가 섞여 (§fx-kx · §fx-pfwarm) 따로 재 보기 전.  `HYB_CEXIT_WIN=0/1`. */
static void cexit_window(UINT64 busy_us, UINT64 g_us, UINT64 hdl_us, UINT64 xs)
{
    static int on = -1; static UINT64 b, g, h, n;
#ifdef _WIN32
    if (on < 0) on = knob("HYB_CEXIT_WIN", 1) != 0;
#else
    if (on < 0) on = knob("HYB_CEXIT_WIN", 0) != 0;
#endif
    if (!on) return;
    if (!g_mixed) { b = g = h = n = 0; return; }     /* 틱이 통째로 배운다 — 두 번 세지 않는다 */
    b += busy_us; g += g_us; h += hdl_us; n += xs;
    if (n < 200u) return;
    cexit_add(b, g, h, n, 0); b = g = h = n = 0;
}

static UINT64 g_ckx_ns;                       /* §fx-kx — exit 한 번의 게스트 모드 몫 (아래 fx_exit_share 가 잰다 · 0 = 아직 못 잼) */
static void dec_step(int eng, const hyb_acc_t *a, UINT64 xs, UINT64 busy_us, UINT64 halt_us)
{
    /* ★HV 의 «게스트 계산» 은 perf 게스트 모드 사이클로 «직접» 잰다 (2026-11-22 · 소닉 화면 보호기): exit 한 번 비용은 장면마다 다르다
     *   (Doom2 MMIO ~12 µs · ViRGE 화면 보호기 ~24 µs — KVM 의 MMIO 명령 에뮬레이션 비용이 명령 꼴마다 다르다).  고정 c_exit 로는
     *   게스트 점유율 2.8 % 인 폭풍을 «게스트 계산 38 %» 로 잡아 R ≈ 1.1 — 4 초 넘게 HV 에 남았다.  perf 를 못 연 판만 고정 c_exit 로 추정한다. */
    g_dec_now_ms += g_tick_ms;
    if (eng != g_dec_eng) { g_dec_eng = eng; g_dec_n = 0; g_dec_want = FALSE; g_dec_since_ms = g_dec_now_ms; g_cx_skip = TRUE; }
    UINT64 oth;
    if (eng == VCPU_CPU_HV_ONLY) {
        UINT64 g;
        if (a->pf_all) {
            g = busy_us * a->pf_guest / a->pf_all;                       /* 실측 — 바쁜 시간 × 게스트 모드 사이클 몫 */
            /* ★§cexit-kern (12-05) — 커널 안에서 끝나는 exit (NPT 폴트 등 · KVM 통계 «exits» − 우리 exit) 이 많은 틱은 재지 않는다.  그 시간도
             *   «바쁨 − 게스트» 에 들어 사용자 공간 exit 몇 개로 나뉜다: Debian 부팅에서 KVM_RUN 98 % · 게스트 48 % · exit 3 200 개 틱들이
             *   c_exit 를 160 µs 로 올렸고, JIT 쪽은 그 값으로 «HV 였다면» 을 부풀려 부팅 동안 JIT 에 «폭풍» 으로 머물렀다. */
            BOOLEAN kern_heavy = FALSE; UINT64 dk = 0;
#ifndef _WIN32
            {   extern UINT64 kvm_backend_kstat(int which);
                static UINT64 kp; UINT64 k = kvm_backend_kstat(0); dk = (kp && k >= kp) ? k - kp : 0; kp = k;
                kern_heavy = dk > xs * 3u / 2u + 500u; }
#endif
            if (!kern_heavy) cexit_learn(busy_us, g, us(a->t_hdl), xs, a->mmc + a->ioc);    /* §cexit-meas — 이 HV 틱의 exit 한 번 값 */
            {   UINT64 ex = dk * g_ckx_ns / 1000u; g = g > ex ? g - ex : 0; }                 /* §fx-kx — exit 마다 붙는 게스트 모드 몫은 JIT 에 없다 */
        }
        else { UINT64 ex = xs * g_cexit_ns / 1000u + (a->mmc + a->ioc) * g_ccoal_ns / 1000u + us(a->t_simd);   /* perf 없음 — c_exit 추정 · §noperf-coal: 링에 쌓인 쓰기의 커널 몫도 */
               g = busy_us > ex ? busy_us - ex : 0; }
        oth = halt_us + g * g_k_pct / 100u + xs * g_cjit_ns / 1000u;
        g_est_cmp += g * g_k_pct / 100u; g_est_dev += xs * g_cjit_ns / 1000u;
    } else {
        UINT64 n = (a->io1 + a->mmr + a->mmw + a->mmb + (a->ios_bytes + 4095u) / 4096u) * g_alpha_pct / 100u;
        oth = halt_us + busy_us * 100u / g_k_pct + n * g_cexit_ns / 1000u
            + (a->mmc + a->ioc) * g_ccoal_ns / 1000u;                   /* §hv-coalesce — exit 은 아니지만 커널 에뮬 몫 */
        g_est_cmp += busy_us * 100u / g_k_pct; g_est_dev += n * g_cexit_ns / 1000u + (a->mmc + a->ioc) * g_ccoal_ns / 1000u;
    }
    /* ★§time-fidelity (11-27 Super Tetris) — an engine that loses the guest's timer ticks slows the guest's TIME, which
     *   neither exits nor compute show: the game waited on its own IRQ0 count and HV ran 4–50 % behind with few exits and a
     *   94 % guest share.  Measured here, on whatever machine this is (not a constant): of the IRQ0 edges this tick, the
     *   fraction f finally lost (pic.c) — the guest got (1 − f) of its time, so this tick «cost» (halt + busy) ÷ (1 − f).
     *   The other engine is not assumed to lose any (it is measured when it runs).  Needs ≥ 20 edges · f ≤ 90 %. */
    UINT64 cur = halt_us + busy_us;
    if (g_dec_n > 0 && a->i0_r >= 20u && a->i0_l) {        /* not the first tick of a stint (a snapshot load · the switch) */
        UINT64 kept = a->i0_r > a->i0_l ? a->i0_r - a->i0_l : 0;
        if (kept * 10u < a->i0_r) kept = a->i0_r / 10u;
        cur = cur * a->i0_r / kept;
    }
    g_est_cur += cur; g_est_oth += oth;
    g_cur_us[g_dec_n % DEC_RING] = cur;
    g_oth_us[g_dec_n % DEC_RING] = oth;
    g_dec_n++;
    UINT64 win = (eng == VCPU_CPU_HV_ONLY) ? g_hv_win : g_jit_win;
    if (win > DEC_RING) win = DEC_RING;
    if (g_dec_n < win) { g_last_r_x100 = 0; return; }
    UINT64 sc = 0, so = 0;
    for (UINT64 i = 0; i < win; i++) { UINT32 k = (UINT32)((g_dec_n - 1u - i) % DEC_RING); sc += g_cur_us[k]; so += g_oth_us[k]; }
    UINT64 r = so ? sc * 100u / so : 100000u;
    g_last_r_x100 = r;
    UINT64 th = (eng == VCPU_CPU_HV_ONLY) ? g_up : g_down;
    BOOLEAN want = r > th;
    /* ★§irq-keepup (11-27 Super Tetris digital sound) — the guest plays samples from its IRQ0 handler at 5.6 kHz, one
     *   DAC write per tick, non-reentrant («busy → count a miss, skip the sample»).  HV got ~1.9 kHz of it through (a kick ·
     *   inject · EOI · 4 port exits per tick) — 100 of 562 samples per 100 ms, the sound smeared — while the formula saw
     *   84 % guest time and few exits (R 0.5).  The guest's work there is TIME-paced: compute speed (k) says nothing, the
     *   engine has to keep up with the timer.  Measured on this machine, not a constant:
     *   · HV: ≥ 25 % of the IRQ0 edges of the last 3 ticks (≥ 60 edges) found the previous one still latched → JIT, and
     *     remember that IRQ0 rate as what this machine's HV cannot keep up with;
     *   · JIT: do not go back while the guest's IRQ0 rate is ≥ 3/4 of that rate (the scene has not changed) — forgotten after
     *     HYB_HOLD_MAX_MS, so it is tried again. */
    BOOLEAN keep_fired = FALSE;
    int hw = HS_TICK; UINT64 h1 = sc, h2 = so;      /* §hist */
    {   static UINT64 rr[3], mr[3]; static UINT64 fail_rate, fail_ms;
        UINT32 k3 = (UINT32)(g_dec_n % 3u);
        rr[k3] = a->i0_r; mr[k3] = a->i0_m;
        if (eng == VCPU_CPU_HV_ONLY && g_dec_n > 3u) {         /* 3 ticks of this stint, its first one out */
            UINT64 r3 = rr[0] + rr[1] + rr[2], m3 = mr[0] + mr[1] + mr[2];
            if (r3 >= 60u && m3 * 4u >= r3) {
                if (!want || !fail_rate)
                    serial_printf("[hybrid] %lu.%lus HV 가 게스트 타이머를 못 따라감 — IRQ0 %lu/s 중 %lu %% 가 앞 것이 걸린 채 옴 → JIT\n",
                                  g_dec_now_ms / 1000, (g_dec_now_ms % 1000) / 100, r3 * 1000u / (3u * g_tick_ms), m3 * 100u / r3);
                want = TRUE; keep_fired = TRUE; fail_rate = r3 * 1000u / (3u * g_tick_ms); fail_ms = g_dec_now_ms;
                g_keep_hold = TRUE;
                hw = HS_IRQLATE; h1 = fail_rate; h2 = m3 * 100u / r3;
            }
        } else if (eng == VCPU_CPU_JIT_ONLY && fail_rate) {
            if (g_dec_now_ms - fail_ms > g_hold_max_ms) fail_rate = 0;
            else if (a->i0_r * 1000u / g_tick_ms * 4u >= fail_rate * 3u) want = FALSE;
        }
        /* §kpit-floor — not a guess: KVM runs the timer slower than the guest asked, so the guest's own clock is slow.  One tick
         *   is enough — a Hybrid that visits JIT for a few ms every 100 ms never gets 3 ticks of one stint (Sango: 8 visits/s). */
        if (eng == VCPU_CPU_HV_ONLY && a->i0_cut && !keep_fired) {
            static UINT32 said;
            if (said++ < 4u) serial_printf("[hybrid] %lu.%lus KVM 커널 타이머의 주기 하한에 걸림 — 게스트가 건 IRQ0 %lu/s → JIT (§kpit-floor)\n",
                                           g_dec_now_ms / 1000, (g_dec_now_ms % 1000) / 100, a->i0_cut);
            want = TRUE; keep_fired = TRUE; fail_rate = a->i0_cut; fail_ms = g_dec_now_ms; g_keep_hold = TRUE;
            hw = HS_PITFLOOR; h1 = a->i0_cut; h2 = 0;
        }
        if (eng == VCPU_CPU_JIT_ONLY) g_keep_hold = fail_rate && g_dec_now_ms - fail_ms <= g_hold_max_ms
                                                   && a->i0_r * 1000u / g_tick_ms * 4u >= fail_rate * 3u;   /* §hyb-fast 도 따른다 */
    }
    /* §hyb-fast — 비용 판정은 ms 창이 한다 (아래).  이 틱 판정은 §irq-keepup (HV 가 게스트 타이머를 못 따라감) 만 남긴다. */
    if (g_fx_on && g_hybrid_on) want = eng == VCPU_CPU_HV_ONLY && keep_fired;
    /* HV 에 오래 머물면 (기본 10 s) JIT → HV 창을 처음 값으로 — 부팅 POST 의 bounce 가 뒤의 짐에 남지 않게 (③) */
    if (eng == VCPU_CPU_HV_ONLY && g_dec_now_ms - g_dec_since_ms > g_hold_reset_ms && g_jit_win != g_jit_win0) {
        g_jit_win = g_jit_win0;
        serial_printf("[hybrid] %lu.%lus 복귀 창 %lu ms 로 되돌림 (HV 에 %lu ms 머묾)\n", g_dec_now_ms / 1000, (g_dec_now_ms % 1000) / 100,
                      g_jit_win * g_tick_ms, g_dec_now_ms - g_dec_since_ms);
    }
    if (g_force_us) { g_dec_want = FALSE; return; }   /* HYB_FORCE_* — 판정 대신 force_tick 이 바꾼다 */
    if (want && !g_dec_want) {
        int to = (eng == VCPU_CPU_HV_ONLY) ? VCPU_CPU_JIT_ONLY : VCPU_CPU_HV_ONLY;
        BOOLEAN bounced = FALSE;
        if (to == VCPU_CPU_JIT_ONLY && g_n_jit2hv && g_dec_now_ms - g_dec_since_ms < g_bounce_ms) {   /* 복귀 직후 다시 폭풍 */
            g_jit_win *= 2; if (g_jit_win * g_tick_ms > g_hold_max_ms) g_jit_win = g_hold_max_ms / g_tick_ms;
            bounced = TRUE;
        }
        if (to == VCPU_CPU_JIT_ONLY) g_n_hv2jit++; else g_n_jit2hv++;
        serial_printf("[hybrid] %lu.%lus 엔진 %a → %a  R %lu.%02lu× (창 %lu ms · 이 엔진 %lu ms 째)%a%a\n",
                      g_dec_now_ms / 1000, (g_dec_now_ms % 1000) / 100, vcpu_engine_name((vcpu_cpu_t)eng), vcpu_engine_name((vcpu_cpu_t)to),
                      r / 100, r % 100, win * g_tick_ms, g_dec_now_ms - g_dec_since_ms,
                      to == VCPU_CPU_JIT_ONLY ? "" : "", g_hybrid_on ? "" : " — 시범판");
        if (bounced)
            serial_printf("[hybrid]   복귀 창 %lu ms 로 늘림 (bounce — HV 로 돌아온 지 %lu ms 만에 다시)\n", g_jit_win * g_tick_ms, g_dec_now_ms - g_dec_since_ms);
        if (g_hybrid_on) hs_note(to, hw, win * g_tick_ms * 1000u, h1, h2, 0, 0);
        if (g_hybrid_on && vcpu_cpu_request((vcpu_cpu_t)to) != 0)
            serial_printf("[hybrid]   전환 막힘 (vcpu_cpu_switch_block)\n");
    }
    g_dec_want = want;
}


/* ══ §hyb-fast — ms 창 판정 (DESIGN-HYBRID §3.1 · 사용자 11-30) ═══════════════════════════════════════════════════════════════
 *   전환 한 번이 µs 급이 된 뒤 (§5.18) 사용자가 정한 절충안:
 *   ① HV → JIT: HV 가 자기 비용을 «직접» 잰다 — 따로 타이머를 걸지 않고 원래 나는 exit 자리에서, 지난 판정 뒤 HYB_FAST_HV_US (1 ms)
 *      가 지났으면 그 창을 본다.  게스트 계산 = perf 게스트 사이클 (윈도우 = VP 카운터).  JIT 이었다면 = HLT + 계산 × k + exit × c_jit.
 *      지금 ÷ 그것 > HYB_FAST_UP_X100 (2×) 이면 JIT.  exit 이 없으면 판정도 없다 — 그때 HV 는 어차피 JIT 보다 훨씬 빠르다.
 *   ② JIT → HV: 예전의 «HV 였다면» 추정 (장치 접근 × c_exit · 폴링도 센다 — D5) 을 극값에만 쓴다.  R' = HV 였다면 ÷ 지금.
 *      짧은 창 (HYB_FAST_SHORT_US 1 ms): R' ≤ HYB_FAST_CALM_X100 (0.55 — 계산 루프면 1/k ≈ 0.43) 이면 바로 HV.
 *      긴 창 (HYB_FAST_LONG_US 8 ms): R' ≥ HYB_FAST_STORM_X100 (10×) 인 극명한 폭풍이면 JIT 유지 · 아니면 HV.
 *   ③ 폴링을 빼지 않는다 (사용자: 창이 프레임 이하로 짧으면 폴링 때 JIT 이 오히려 안전하다).
 *   §irq-keepup (HV 가 게스트 타이머를 못 따라감) 은 100 ms 틱 판정에 남는다 — JIT 에서 그 보류 중이면 HV 로 안 간다.
 *   HYB_FAST=0 = 예전 100 ms 틱 판정 (대조축). */
typedef struct { UINT64 t, halt, xs, dev, coal, pa, pg, run, hdl, kx, pf, ioc, mmc, cpu, simd; } fx_base_t;
/* ★§fx-cpu (12-17 · 바쁜 호스트의 Doom: HYBRID 48 ↔ JIT ~200 fps) — 창의 «바쁨» 은 벽시계 − HLT 였다.  코어를 나눠 쓰는 호스트 (박스 러너의 보통 조건) 에선
 *   다른 프로그램에 뺏긴 시간이 게스트가 일한 시간이 되고, HV 쪽은 그것을 «게스트 계산» 으로 남겨 k 배 한다: 평면 쓰기 초당 64 만 개 (= 커널 몫 0.7 s)
 *   의 나머지 0.25 s → «JIT 이면 1.2 s» → 폭풍 창을 초당 1 개밖에 못 알아봤다.  vCPU 스레드가 실제로 쓴 CPU 시간으로 잰다 (권한 필요 없음 · HV 창마다 한 번).
 *   `HYB_FX_CPU=0` = 예전 (벽시계). */
static UINT64 fx_cpu_ns(void)
{
#ifdef _WIN32
    return 0;
#else
    static int on = -1; if (on < 0) on = knob("HYB_FX_CPU", 1) != 0;
    struct timespec ts; if (!on || clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) < 0) return 0;
    return (UINT64)ts.tv_sec * 1000000000u + (UINT64)ts.tv_nsec;
#endif
}
/* 벽시계로 잰 바쁨 (µs) → 실제로 돈 몫.  더한 시간들 (KVM_RUN · 처리기) 도 같은 비율로 줄인다 (어느 쪽에서 뺏겼는지는 모른다). */
static UINT64 fx_ran(const fx_base_t *b, const fx_base_t *c, UINT64 busy)
{
    if (!b->cpu || c->cpu < b->cpu) return busy;
    UINT64 ran = (c->cpu - b->cpu) / 1000u; return ran < busy ? ran : busy;
}
static UINT64   g_fx_out_ns;             /* §fx-shared — exit 하나의 사용자 공간 왕복 (KVM_RUN 밖 · HV 만의 몫) */
static UINT64   g_fx_hdl;                /* HYB_FX_HDL (12-05 · 기본 1): HV 창의 «JIT 이었다면» 에 처리기 시간 · 게스트 계산 ≤ KVM_RUN */
static UINT64   g_fx_hv_tsc, g_fx_short_tsc, g_fx_long_tsc, g_fx_calm, g_fx_storm, g_fx_up, g_fx_minbusy_us;
static fx_base_t g_fxS, g_fxL;            /* 짧은 창 (HV 는 이것만) · 긴 창 (JIT) 의 시작 */
static int      g_fx_eng = -1;            /* 창을 연 엔진 — 다르면 창을 새로 연다 (전환 · 시작) */
static int      g_fx_tmr = -1;
static UINT64   g_fx_tm[2];               /* 엔진별 머문 TSC (0 = HV · 1 = JIT) */
static UINT64   g_fx_eng_t0;              /* 머문 시간을 마지막으로 적은 TSC */
static int      g_fx_teng = -1;           /* 그때의 엔진 */
/* 엔진별 머문 시간 — 엔진이 바뀌는 자리 (hyb_meter_engine_changed) 와 줄을 찍을 때 */
static void fx_time_note(void)
{
    UINT64 now = tsc_rdtsc();
    if (g_fx_teng >= 0) g_fx_tm[g_fx_teng == VCPU_CPU_JIT_ONLY] += now - g_fx_eng_t0;
    g_fx_eng_t0 = now; g_fx_teng = (int)vcpu_cpu();
}
static UINT64   g_rt_on, g_rt_m;           /* §hyb-rt — HYB_RT (1) · HYB_RT_M_X100 (200 = 왕복 비용 두 번) */
static UINT64   g_rt_e;                    /* §hyb-rt — 2× 를 넘은 HV 창이 이어지는 동안 쌓인 손해 (µs · 지금 − JIT 이었다면) */
static UINT64   g_rt_hold;                 /* §hyb-rt — 2× 를 넘었지만 손해가 m × C_rt 에 못 미쳐 넘어가지 않은 창 */
/* ★§rt-net (12-14 · 사용자: «전환 비용은 잦은 왕복을 막아야지 JIT 이 안정적으로 빠른 곳에서 JIT 으로 가는 걸 방해해선 안 된다») —
 *   g_rt_e 는 «2× 창이 끊김 없이 이어지는 동안» 의 손해였다: 2× 아래 창 하나면 0.  §rt-align 으로 C_rt 가 8.5 ms 로 부풀자 Cirrus DOS
 *   (HV 폭풍 창 초당 ~800 개가 덜 진 창과 섞임) 가 문턱 17 ms 를 끝내 못 채워 HV 에 갇혔다 (Quake 60 ↔ 220 fps · bench-results/20261214-hyb).
 *   이제 바쁜 창마다 (지금 − JIT 이었다면) 을 부호째 쌓는다 (0 아래로 안 감 · HLT 창은 0) — 꾸준히 JIT 이 빠르면 어떤 문턱이든 넘고,
 *   짧은 폭풍은 HV 가 이기는 창이 깎는다.  왕복은 손해가 m × C_rt 쌓일 때마다 한 번이라 왕복 비용 ≤ 피한 손해 / m.
 *   `HYB_RT_NET=0` = 예전 (끊기면 0). */
static UINT64   g_rt_net = (UINT64)-1;
/* §rt-either (12-17 · `HYB_RT_NET=2` · 번들 커널 기본) — 계산 창 하나가 JIT 쪽으로 −(k−1)× 를 더해, 왕복이 싼 호스트에서도 0.1 s 안에 계산이 섞이면 짧은 폭풍을
 *   못 탄다.  끊김 없이 이어진 폭풍의 손해가 m × C_rt 를 넘어도 넘어간다 (둘 중 하나). */
static UINT64   g_rt_streak;
/* §rt-net 의 JIT 쪽 — 왕복을 막는 것은 양쪽 다다.  JIT 창마다 (지금 − HV 였다면) 을 부호째 쌓아 (HV 가 빠를 때 +) m × C_rt 를 넘어야 HV 로.
 *   Cirrus DOS Quake (정품 커널): HV→JIT 뒤 20–50 ms 만에 «계산 루프» 창 하나로 HV 로 돌아가 (그 JIT 머무름은 거의 §kirq-align 기다림)
 *   초당 한 번 왕복 · HV 에 95 % — HYB_RT_NET=1 에서도 Quake 66 fps (JIT_ONLY 213 · bench-results/20261214-rtnet).
 *   ★기본 끔 (12-15 사용자 ①): 켜면 Cirrus Quake 225 · 3DBench 866 이지만 Trio64 Heretic 2 909 → 1 920 · Quake −6 % (C_rt 가 위상 기다림으로 4–17 ms 라
 *   0.1 s 안에 갚기 어렵다 · bench-results/20261214-rtspan).  Cirrus 가 HV 에 갇히는 건 HV 쪽 추정 오류라 그쪽을 고친다.  `HYB_RT_NETJ=1` = 켬. */
static UINT64   g_rt_netj = (UINT64)-1;
/* ★§rt-span (12-15 · 사용자: «무한히 누적되면 안 된다 — 0.1 초면 장면이 바뀌기에 충분») — 순손해는 최근 HYB_RT_SPAN_MS (100) 안의 창만
 *   부호째 더한다.  오래전 손해가 남아 장면이 바뀐 뒤 전환을 일으키지 않고, 그 창 안에 m × C_rt 를 못 채우는 왕복은 «장면이 바뀌기 전에
 *   본전을 못 찾는 전환» 이라 안 한다.  HV 쪽 · JIT 쪽 따로 (엔진이 바뀌면 비움). */
#define RT_SPAN_N 256u
typedef struct { UINT64 t[RT_SPAN_N]; INT64 v[RT_SPAN_N]; UINT32 h, n; INT64 sum; } rt_span_t;
static rt_span_t g_rsH, g_rsJ;
static UINT64    g_rt_span_tsc;
static void rs_clear(rt_span_t *r) { r->h = r->n = 0; r->sum = 0; }
static INT64 rs_add(rt_span_t *r, UINT64 now, INT64 v)
{
    if (!g_rt_span_tsc) g_rt_span_tsc = knob("HYB_RT_SPAN_MS", 100) * 1000u * tsc_per_us;
    while (r->n && (r->n == RT_SPAN_N || now - r->t[(r->h + RT_SPAN_N - r->n) % RT_SPAN_N] > g_rt_span_tsc)) {
        r->sum -= r->v[(r->h + RT_SPAN_N - r->n) % RT_SPAN_N]; r->n--;
    }
    r->t[r->h] = now; r->v[r->h] = v; r->h = (r->h + 1) % RT_SPAN_N; r->n++; r->sum += v;
    return r->sum;
}
static UINT64   g_fx_n[4];                /* 사유별 전환: HV 폭풍 → JIT · 계산 루프 → HV · 폭풍 아님 → HV · (긴 창) 폭풍이라 JIT 유지 */
static UINT64   g_fx_keep;                /* §irq-keepup 보류로 HV 로 안 간 판정 */
static void fx_take(fx_base_t *b, UINT64 now, BOOLEAN perf)
{
    const hyb_acc_t *t = &g_tot, *c = &g_acc;
    b->t = now; b->cpu = 0;
    b->halt = t->t_halt + c->t_halt;
    b->run = t->t_run + c->t_run; b->hdl = t->t_hdl + c->t_hdl; b->simd = t->t_simd + c->t_simd;
    UINT64 x = 0; for (int i = 0; i < HYB_X_N; i++) x += t->x[i] + c->x[i];
    b->xs = x;
    b->dev = t->io1 + c->io1 + t->mmr + c->mmr + t->mmw + c->mmw + t->mmb + c->mmb + (t->ios_bytes + c->ios_bytes) / 4096u
           + g_hyb_thunk_n[0] + g_hyb_thunk_n[1];
    b->coal = t->mmc + c->mmc + t->ioc + c->ioc + g_hyb_thunk_c;
    b->ioc = t->ioc + c->ioc; b->mmc = t->mmc + c->mmc;          /* §fx-share — 커널 안에서 끝나는 쓰기를 포트 / MMIO 로 */
    b->pa = b->pg = b->kx = b->pf = 0;
    if (!perf) return;
#ifndef _WIN32
    {   extern UINT64 kvm_backend_kstat(int which); b->kx = kvm_backend_kstat(0); b->pf = kvm_backend_kstat(1); }   /* §fx-kx — KVM 이 센 exit 전부 (커널 안에서 끝난 것 포함) */
#endif
#ifdef _WIN32
    { UINT64 g_; if (whpx_guest_time(&g_)) { b->pa = 1; b->pg = g_; } }
#else
    (void)perf_read(&b->pa, &b->pg);
#endif
    if (!b->pa) b->cpu = fx_cpu_ns();      /* §fx-cpu — HV 창 · perf 없는 호스트만.  JIT 은 링 0 VM 안이라 시스템콜이 비싸고, 거기선 뺏긴 시간이 양변에 같이 든다 */
}
static UINT64   g_fx_warm_n, g_fx_warm;    /* §fx-warm — HV 에 들어온 뒤 판정에서 뺄 창 수 (HYB_FX_WARM) · 남은 수 */
static UINT64   g_fx_warm_skip;            /* 뺀 창 (줄에 찍음) */
static UINT64   g_fx_open_t;               /* 지금 엔진 창을 연 TSC (전환 뒤 경과 — §fx-warm 로그) */
static void fx_open(UINT64 now, int eng)
{
    g_fx_open_t = now;
    g_fx_eng = eng; g_rt_e = 0; g_rt_streak = 0; rs_clear(&g_rsH); rs_clear(&g_rsJ);
    g_fx_warm = (eng == VCPU_CPU_HV_ONLY) ? g_fx_warm_n : 0;
    fx_take(&g_fxS, now, eng == VCPU_CPU_HV_ONLY);
    g_fxL = g_fxS;
}
/* ★§fx-futile (12-13) — 헛걸음 되물림 (손익 판정).  ms 창 판정 (§hyb-fast) 이 HV→JIT 으로 넘긴 뒤 JIT 에 머문 동안의 이득 —
 *   창마다 JIT 쪽이 이미 내는 «HV 였다면 − 지금 (JIT 실제)» 의 합 (장치 접근 × exit 비용이 «HV 였다면» 에 든다) — 이 왕복 비용 C_rt 에
 *   못 미치면 그 왕복은 헛걸음이다.  머문 시간은 안 본다: 게스트가 exit 잦은 구간과 계산 구간을 ms 단위로 오가고 우리가 거기 맞춰 오가는
 *   판도 머무름은 짧지만, 그 JIT 창들엔 장치 접근이 몰려 이득이 양수다.  헛걸음의 꼴 (Win98 메모장 ×40 HYBRID · bench-results/20261213-fxlazy-np):
 *   HV 의 짧은 묶음 (IDE PIO 섹터 · 커널 PIT 폴링 지연 루프) 이 1 ms 창에 잡혀 넘어갔는데 JIT 에 닿을 무렵 묶음은 끝나 있다 — JIT 창
 *   «dev 0–15 · 지금 975 · HV 였다면 195» → 이득 −780 µs.  열기마다 ~8 번 · 중앙값 9.9–10.6 ↔ HV_ONLY 9.3–9.4 ms.
 *   헛걸음마다 §hyb-rt 문턱 (C_rt × m) 을 두 배로 (HYB_FX_FUTILE_CAP 까지) · 이득이 C_rt 를 넘은 왕복이 나오거나 헛걸음 없이
 *   HYB_FX_FUTILE_DECAY_MS 가 지나면 1 배로.  `HYB_FX_FUTILE=0` = 예전 길. */
static UINT64  g_fb_on = (UINT64)-1, g_fb_cap, g_fb_decay_tsc, g_fb_mult = 1, g_fb_last, g_fb_n, g_fb_ok, g_fb_max;
/* §fx-eager (12-17) — 왕복이 잇달아 이득을 내는 장면 (Cirrus Quake: 프레임마다 계산 = HV · 화면 복사 = JIT) 에선 HV 의 1 ms 창 자체가 손해다.
 *   점수 (이득 +1 · 헛걸음 −4 · 0–8) 가 4 이상인 동안만 HV 창을 `HYB_FX_EAGER_US` 로 줄인다 (0 = 끔). */
static UINT32  g_eg_score; static UINT64 g_eg_tsc = (UINT64)-1;
static UINT64  eg_window(UINT64 dflt)
{
    if (g_eg_tsc == (UINT64)-1) g_eg_tsc = knob("HYB_FX_EAGER_US", fx_dflt(150, 0, 150)) * tsc_per_us;
    return g_eg_tsc && g_eg_score >= 4 && g_eg_tsc < dflt ? g_eg_tsc : dflt;
}
static INT64   g_fb_gain;                       /* 이번 JIT 머무름의 이득 (µs · 음수 = 손해) */
static BOOLEAN g_fb_from_fast;
static void fb_init(void)
{
    if (g_fb_on != (UINT64)-1) return;
    g_fb_on = knob("HYB_FX_FUTILE", 1); g_fb_cap = knob("HYB_FX_FUTILE_CAP", 16); if (!g_fb_cap) g_fb_cap = 1;
    g_fb_decay_tsc = knob("HYB_FX_FUTILE_DECAY_MS", 1000) * 1000u * tsc_per_us;
}
static UINT64 fb_mult(UINT64 now)
{
    fb_init();
    if (g_fb_mult > 1 && now - g_fb_last > g_fb_decay_tsc) g_fb_mult = 1;
    return g_fb_mult;
}
static void fb_left_jit(UINT64 now)             /* JIT 을 떠난다 (어느 길이든) — 빠른 판정이 보낸 JIT 이었으면 손익을 본다 */
{
    if (!g_fb_from_fast) return;
    g_fb_from_fast = FALSE; fb_init();
    if (!g_fb_on) return;
    if (g_fb_gain * 1000 < (INT64)g_rt_ns) {     /* 이득 < C_rt (C_rt 를 아직 못 쟀으면 0 — 손해일 때만) */
        g_fb_mult = g_fb_mult * 2u > g_fb_cap ? g_fb_cap : g_fb_mult * 2u; g_fb_last = now; g_fb_n++;
        if (g_fb_mult > g_fb_max) g_fb_max = g_fb_mult;
        g_eg_score = g_eg_score > 4 ? g_eg_score - 4 : 0;
    } else {
        g_fb_mult = 1; g_fb_ok++;
        static UINT64 eg_m = (UINT64)-1; if (eg_m == (UINT64)-1) eg_m = knob("HYB_FX_EAGER_GAIN", 8);   /* 이득이 C_rt 의 이만큼 배는 돼야 +1 (작은 이득을 잦게 좇으면 Trio64 Quake −4 %) */
        if (g_eg_score < 8 && g_fb_gain * 1000 >= (INT64)(g_rt_ns * eg_m)) g_eg_score++;
    }
}
/* ★§fx-futile-hv (12-30 · 사용자) — 거울 쪽: «폭풍 아님» (8 ms 창 R' < 10) 으로 떠본 HV 가 헛걸음이면 다음 떠보기까지 더 기다린다.
 *   JIT 의 «HV 였다면» 은 추정이라 문턱 10 을 낮추면 빗나간 추정이 JIT 에 가둔다 (사용자) — 대신 HV 가 «직접 잰» 손익으로 정한다: 머문 동안의
 *   Σ(JIT 이었다면 − 지금) 이 C_rt 에 못 미치고 8 ms 안에 되돌아왔으면 헛걸음 → JIT 에 머물 최소 시간 8 ms × 2 · 4 · 8 (HYB_FX_FUTILE_HV_CAP · 최대 64 ms).
 *   이득을 낸 떠보기나 헛걸음 없는 1 초 (HYB_FX_FUTILE_DECAY_MS) 면 처음으로.  계산 루프 (1 ms 창 R' ≤ 0.55) 는 안 기다린다.
 *   보기: Quake 2 콘솔 (3dfxgl) — 묶인 Voodoo 쓰기 초당 600 만 번이면 R' ≈ 7 이라 초당 60–70 번 헛걸음 (두 판 동시 170 → 140 장).
 *   `HYB_FX_FUTILE_HV=0` = 예전 길. */
static UINT64  g_hf_on = (UINT64)-1, g_hf_cap, g_hf_mult = 1, g_hf_last, g_hf_n, g_hf_ok, g_hf_max, g_hf_hold;
static INT64   g_hf_gain;                       /* 이번 HV 머무름의 이득 (µs) */
static BOOLEAN g_hf_probe;                      /* 긴 창이 보낸 HV 인가 */
static UINT64 hf_mult(UINT64 now)
{
    fb_init();
    if (g_hf_on == (UINT64)-1) { g_hf_on = knob("HYB_FX_FUTILE_HV", 1); g_hf_cap = knob("HYB_FX_FUTILE_HV_CAP", 8); if (!g_hf_cap) g_hf_cap = 1; }
    if (!g_hf_on) return 1;
    if (g_hf_mult > 1 && now - g_hf_last > g_fb_decay_tsc) g_hf_mult = 1;
    return g_hf_mult;
}
static void hf_left_hv(UINT64 now)
{
    if (!g_hf_probe) return;
    g_hf_probe = FALSE;
    if (!g_hf_on) return;
    /* 헛걸음은 «떠본 HV 가 곧바로 폭풍» 만 (긴 창 하나 안에 되돌아옴) — 오래 머문 뒤 만난 폭풍은 다른 장면이다.  다 세면 XP 의 짧은 파일 복사가
     *   JIT 에 더 머물러 190 → 237–251 ms (bench-results/20261230-hf). */
    if (g_hf_gain * 1000 < (INT64)g_rt_ns && now - g_fx_open_t < g_fx_long_tsc) {
        g_hf_mult = g_hf_mult * 2u > g_hf_cap ? g_hf_cap : g_hf_mult * 2u; g_hf_last = now; g_hf_n++;
        if (g_hf_mult > g_hf_max) g_hf_max = g_hf_mult;
    } else { g_hf_mult = 1; g_hf_ok++; }
}
/* ★§fx-futile-calc (12-30 · 사용자) — «계산 루프» (1 ms 창 하나) 로 간 HV 가 잇달아 헛걸음이면, 다음부터는 끊기지 않고 이어진 계산 창들의 이득이
 *   C_rt × m × 배수만큼 쌓여야 간다.  평소 (배수 0) 는 예전 그대로 창 하나에 간다 — 잦은 왕복이 이득인 장면 (도스 Heretic 초당 62 번 · 헛걸음 25 % ·
 *   잇단 것 최대 4) 을 늦추지 않는다.  최근 0.1 초 순합 (HYB_RT_NETJ) 은 화면 쓰기 창이 계산 창을 지워 Heretic 을 JIT 에 가둔다 (−33 %).
 *   헛걸음 = HV 가 직접 잰 Σ(JIT 이었다면 − 지금) < C_rt.  FREE 번까지는 봐주고, 그 뒤 헛걸음마다 배수 1 · 2 · 4 … CAP · 이득 낸 왕복이면 0 · 헛걸음 없는
 *   1 초마다 반 (JIT 에 갇히지 않게).  배수가 있는 동안은 8 ms 창 («폭풍 아님») 도 같은 이득을 내야 간다.
 *   보기: BM98 (XP · WHPX) — 1 ms 계산으로 떠나는 JIT 이 §fx-futile 문턱을 ×16 으로 올려 HV 에 31 ms 씩 갇힘 (헛걸음 100 % · 번마다 −18 ms).
 *   `HYB_FX_FUTILE_CALC=0` = 예전 길. */
static UINT64  g_fc_on = (UINT64)-1, g_fc_free, g_fc_cap, g_fc_run, g_fc_mult, g_fc_last, g_fc_n, g_fc_max, g_fc_hold;
static INT64   g_fc_gain;                       /* 이번 HV 머무름의 이득 (µs) */
static UINT64  g_fc_streak;                     /* JIT: 이어진 계산 창들의 이득 (µs) */
static BOOLEAN g_fc_calc;                       /* 계산 루프로 간 HV 인가 */
static UINT64 fc_need_us(UINT64 now)            /* 0 = 창 하나면 간다 */
{
    if (g_fc_on == (UINT64)-1) { g_fc_on = knob("HYB_FX_FUTILE_CALC", 1); g_fc_free = knob("HYB_FX_FUTILE_CALC_FREE", 4); g_fc_cap = knob("HYB_FX_FUTILE_CALC_CAP", 16); }
    if (!g_fc_on || !g_fc_mult || !g_rt_on) return 0;
    fb_init();
    if (now - g_fc_last > g_fb_decay_tsc) { g_fc_mult /= 2u; g_fc_last = now; }
    return g_rt_m * g_rt_ns * g_fc_mult / 100000u;
}
static void fc_left_hv(UINT64 now)
{
    const BOOLEAN calc = g_fc_calc; const INT64 gain = g_fc_gain;
    g_fc_calc = FALSE; g_fc_gain = 0; g_fc_streak = 0;
    if (!g_fc_on || g_fc_on == (UINT64)-1 || (!calc && !g_fc_mult)) return;
    if (gain * 1000 >= (INT64)g_rt_ns) { g_fc_run = 0; g_fc_mult = 0; return; }
    if (++g_fc_run <= g_fc_free) return;
    g_fc_mult = !g_fc_mult ? 1u : g_fc_mult * 2u > g_fc_cap ? g_fc_cap : g_fc_mult * 2u; g_fc_last = now; g_fc_n++;
    if (g_fc_mult > g_fc_max) g_fc_max = g_fc_mult;
}
/* ★§rt-align-meas (12-15) — 미뤄진 →HV 동안 게스트는 JIT 으로 계속 돈다.  그 손해를 →HV 를 정한 창 (계산 단계) 의 비율로 늘려 세면
 *   그사이 게스트가 JIT 이 이기는 단계로 넘어간 경우 (Cirrus Quake: 계산 → VRAM 쓰기) 를 손해로 친다 — C_rt 11–18 ms 로 부풀어 HV 에 남았다
 *   (bench-results/20261215-cirhv).  미뤄진 동안의 1 ms 창마다 (지금 − HV 였다면) 을 부호째 더해 그 합 (0 아래는 0) 을 쓰고, 창으로 못 덮은
 *   꼬리만 마지막 창의 비율로 센다.  `HYB_RT_ALIGN_MEAS=0` = 예전 (정한 창의 비율로 전체). */
static BOOLEAN   g_alm_on, g_alm_v; static fx_base_t g_alm_S; static INT64 g_alm_sum; static UINT64 g_alm_n, g_alm_t, g_alm_cur, g_alm_hv;
static UINT64    g_alm_knob = (UINT64)-1;
static void fx_switch(int to, int why)
{
    if (g_alm_knob == (UINT64)-1) g_alm_knob = knob("HYB_RT_ALIGN_MEAS", 1);
    g_alm_on = (to == VCPU_CPU_HV_ONLY) && g_alm_knob; g_alm_v = FALSE; g_alm_sum = 0; g_alm_n = 0; g_alm_t = 0;
    g_fx_n[why]++;
    if (to == VCPU_CPU_JIT_ONLY) g_n_hv2jit++; else g_n_jit2hv++;
    (void)vcpu_cpu_request((vcpu_cpu_t)to);
    g_fx_eng = -2;                        /* 적용될 때까지 판정 안 함 (hyb_meter_engine_changed 가 -1 로) */
}
/* ★§fx-kx (12-05 · 사용자: «exit 의 부가비용은 JIT 에서 실행되지 않는 부분») — perf 의 게스트 모드 사이클에는 exit 마다 붙는 몫 (VM 진입·
 *   탈출 전이 · 그 뒤 캐시 · TLB) 이 든다.  k 는 «같은 코드를 JIT 이 몇 배 느리게 도나» 이므로 그 몫은 g 에서 빼고 곱한다.
 *   Doom2 화면 녹아내림 폭풍 (HV · 1 ms 창 1 654 개): g 174 µs = 220 ns × 커널 exit 781 + 0.01 ns × 게스트 명령 — 게스트 명령은 8 616 개
 *   (계산은 몇 µs) 인데 g × 5 = 877 µs 를 «JIT 이었다면» 으로 봐 HV 에 남았다 (JIT 의 같은 일은 ~50 µs).
 *   c (exit 한 번의 게스트 모드 몫) 는 잰다: 어느 창이든 g = c × kx + 계산 ≥ c × kx 이므로 exit 이 몰린 창 (≥ FX_KX_DENSE) 의 g / kx 최솟값은
 *   c 를 넘지 않는다 (보수적 — 덜 뺄 뿐).  그 창들의 g / kx 는 1–10 백분위 208–212 ns 로 좁다.  표본 FX_KX_MIN 개 전에는 안 뺀다 (예전 그대로). */
#define FX_KX_RING  32u
#define FX_KX_MIN    8u
#define FX_KX_DENSE 200u                      /* 1 ms 창에 exit 200 개 ↑ (5 µs 에 하나) */
#define FX_KX_CAP   1000u                     /* ns — 전이 몫이 µs 일 수는 없다 (계산이 섞인 창이 바닥을 못 올리게) */
static UINT64 g_kx_s[FX_KX_RING];
static UINT32 g_kx_n;
static UINT64 fx_exit_share(UINT64 g, UINT64 kx)
{
    if (kx >= FX_KX_DENSE) {
        UINT64 s = g * 1000u / kx;
        if (s <= FX_KX_CAP) {
            g_kx_s[g_kx_n++ % FX_KX_RING] = s;
            if (g_kx_n >= FX_KX_MIN) {
                UINT32 n = g_kx_n < FX_KX_RING ? g_kx_n : FX_KX_RING; UINT64 m = ~0ull;
                for (UINT32 i = 0; i < n; i++) if (g_kx_s[i] < m) m = g_kx_s[i];
                if (!g_ckx_ns && g_meter_print) serial_printf("[hybrid] §fx-kx exit 한 번의 게스트 모드 몫 %lu ns (첫 보정)\n", m);
                g_ckx_ns = m;
            }
        }
    }
    UINT64 ex = kx * g_ckx_ns / 1000u;
    return g > ex ? g - ex : 0;
}
/* ★§noperf-cost (12-17) — 게스트 시간을 못 재는 호스트 (perf 없음 = 보통 Ubuntu) 에서 «게스트 계산 = 바쁨 − 커널 · 우리가 쓴 시간» 의 빼는 몫.
 *   쓰기 한 번 = 1.1 µs 상수였다: 낱개 평면 쓰기 (Doom) 는 1.41 이라 계산이 남아 HV 에 갇힌다.  2200G 를 HV 에 묶고 창마다 잰 값 —
 *   커널 안에서 끝난 exit 0.86 µs (KVM 통계 · 권한 필요 없음) · 거기 붙은 화면 쓰기 +0.55 · 포트 쓰기 +0.25 · rep 의 나머지 쓰기 0.3–0.62 (폭에 따라).
 *   호스트 빠르기 S 는 «낱개 화면 쓰기 · exit 만» 인 창에서만 배운다 (싼 종류가 섞이면 S 가 반으로 내려앉아 평면 쓰기를 다시 놓친다 — Quake 32 fps).
 *   rep 값은 rep 창에서 따로.  둘 다 최근 32 창의 아래 사분위 (계산이 섞이면 커지기만 한다).  perf 가 있는 호스트 (베어메탈) 는 이 길을 안 탄다.
 *   `HYB_NPCOST=0` = 예전 (상수) · `HYB_NPEXIT=0` = 사용자 exit 값은 안 배운다 (15 µs 상수). */
#define NP_KX_NS   860u
#define NP_WR_NS   550u
#define NP_IO_NS   250u
#define NP_RING    32u
typedef struct { UINT64 v[NP_RING]; UINT32 n; } np_ring_t;
static UINT64 np_low(np_ring_t *r, UINT64 v)          /* 넣고 아래 사분위 · 표본 8 개 전엔 0 */
{
    r->v[r->n++ % NP_RING] = v; if (r->n < 8u) return 0;
    UINT64 o[NP_RING]; const UINT32 k = r->n < NP_RING ? r->n : NP_RING;
    for (UINT32 i = 0; i < k; i++) { UINT32 j = i; const UINT64 x = r->v[i]; while (j && o[j - 1u] > x) { o[j] = o[j - 1u]; j--; } o[j] = x; }
    return o[k / 4u];
}
static UINT64 np_cost(UINT64 busy, UINT64 hdl, UINT64 xs, UINT64 wr, UINT64 io, UINT64 kx, UINT64 pf)      /* µs — 게스트 계산이 아닌 몫 · io = wr 중 포트 */
{
    g_noperf = TRUE;
    static int on = -1, lx; if (on < 0) { on = knob("HYB_NPCOST", 1) != 0 && !getenv("HYB_CCOAL_NS"); lx = knob("HYB_NPEXIT", 1) != 0; }
    if (!on) return xs * g_cexit_ns / 1000u + wr * g_ccoal_ns / 1000u + hdl;
    static np_ring_t rs, rr, rx; static UINT64 S = 100, R = 620, said_s = 100, said_r = 620;     /* S = 호스트 빠르기 % (2200G = 100) · R = rep 의 쓰기 하나 ns */
    const UINT64 inner = !kx ? wr : kx > xs + pf ? kx - xs - pf : 0;
    const UINT64 one = wr < inner ? wr : inner, rep = wr - one, io1 = io < one ? io : one;
    const UINT64 m100 = (inner * NP_KX_NS + (one - io1) * NP_WR_NS + io1 * NP_IO_NS) / 1000u;    /* 낱개 몫 (S = 100 일 때 µs) */
    const UINT64 base = xs * g_cexit_ns / 1000u + hdl;
    if (busy > base && xs * g_cexit_ns / 1000u * 5u < busy) {                                    /* 사용자 exit 이 적은 창에서만 배운다 */
        const UINT64 left = busy - base;
        if (rep * 10u < inner && io * 10u < inner && m100 * 100u >= busy * 60u) {
            UINT64 q = np_low(&rs, left * 100u / m100); if (q) { S = q < 20u ? 20u : q > 400u ? 400u : q; g_ccoal_ns = (NP_KX_NS + NP_WR_NS) * S / 100u; }
        } else if (rep > inner * 2u && io * 10u < wr && rep * 620u * S / 100u >= busy * 400u && left > m100 * S / 100u) {
            UINT64 q = np_low(&rr, (left - m100 * S / 100u) * 1000u / rep); if (q) R = q < 100u ? 100u : q > 2500u ? 2500u : q;
        }
    }
    if (lx && xs >= 20u && m100 * 10u < busy && rep * 10u < xs && xs * g_cexit_ns >= busy * 600u && busy > hdl) {
        UINT64 q = np_low(&rx, (busy - hdl) * 1000u / xs); if (q) g_cexit_ns = q < 1000u ? 1000u : q > 60000u ? 60000u : q;
    }
    if (S * 4u > said_s * 5u || S * 4u < said_s * 3u || R * 4u > said_r * 5u || R * 4u < said_r * 3u) {
        static UINT32 n; if (n++ < 40u) engine_log("[hybrid] §noperf-cost 호스트 비율 %lu %% (커널 exit %lu ns · 화면 쓰기 +%lu ns) · rep 쓰기 %lu ns · 사용자 exit %lu ns\n",
                                                      S, NP_KX_NS * S / 100u, NP_WR_NS * S / 100u, R, g_cexit_ns);
        said_s = S; said_r = R; }
    return base + m100 * S / 100u + rep * R / 1000u;
}
#define FX_SC(v) (wbusy ? (v) * busy / wbusy : (v))      /* §fx-cpu */
/* ① HV — exit 자리마다 (hyb_meter_exit_slow) */
static void fx_hv_exit(void)
{
    if (!g_fx_on || !g_hybrid_on || g_force_us || g_fx_eng == -2) return;
    if ((int)vcpu_cpu() != VCPU_CPU_HV_ONLY) return;      /* JIT 의 틈 리프 (한 명령 HV) 도 여기를 지난다 */
    UINT64 now = tsc_rdtsc();
    if (g_fx_eng != VCPU_CPU_HV_ONLY) { fx_open(now, VCPU_CPU_HV_ONLY); return; }
    if (now - g_fxS.t < eg_window(g_fx_hv_tsc)) return;
    fx_base_t c; fx_take(&c, now, TRUE);
    UINT64 wall = us(now - g_fxS.t), halt = us(c.halt - g_fxS.halt), wbusy = wall > halt ? wall - halt : 0, busy = fx_ran(&g_fxS, &c, wbusy), xs = c.xs - g_fxS.xs;
    UINT64 dpa = c.pa - g_fxS.pa, dpg = c.pg - g_fxS.pg, g;
#ifdef _WIN32
    if (c.pa) { g = dpg / 10u; if (g > busy) g = busy; }
#else
    if (dpa) g = busy * dpg / dpa;
#endif
    /* 게스트 시간을 못 잼 (perf_event_paranoid > 1 — Ubuntu 기본값 4) — c_exit 추정.  ★§noperf-coal (12-17): 링에 쌓인 쓰기 (exit 아님 · 커널
     *   에뮬 몫 · 비우기) 를 안 빼면 Doom2 의 평면 쓰기 폭풍이 «게스트 계산» 으로 보여 HV 에 남았다 (310 → 10 fps). */
    /* ★§simd-cost (12-31): x87/MMX/SSE 로 장치에 쓰면 KVM 이 못 해 우리가 대신한다 (§simd-mmio) — FPU 상태를 통째로 옮겨 exit 하나가 보통의 두 배다.
     *   그 시간을 안 빼면 «게스트 계산» 으로 보인다: Win98 Test Drive 6 주행 (꼭짓점을 fstp 로) 이 HV 에 갇혀 새 그림 초당 1–2 (JIT_ONLY 60). */
    else { UINT64 sd = FX_SC(us(c.simd - g_fxS.simd)); if (sd > busy) sd = busy;
           const UINT64 ex = sd + np_cost(busy - sd, FX_SC(us(c.hdl - g_fxS.hdl)), xs, c.coal - g_fxS.coal, c.ioc - g_fxS.ioc, c.kx - g_fxS.kx, c.pf - g_fxS.pf); g = busy > ex ? busy - ex : 0; }
    const UINT64 cb0 = g_fxS.coal;
    UINT64 hdl_us = FX_SC(us(c.hdl - g_fxS.hdl)), run_us = FX_SC(us(c.run - g_fxS.run)), g_fxS_kx = g_fxS.kx, dpf = c.pf - g_fxS.pf;
    UINT64 g_fxS_ioc = g_fxS.ioc, g_fxS_mmc = g_fxS.mmc;
    const BOOLEAN first = g_fxS.t == g_fx_open_t;    /* 넘어온 직후 창 */
    g_fxS = c;
    if (c.pa && !first && c.coal == cb0) cexit_window(busy, g < busy ? g : busy, hdl_us, xs);   /* §cexit-win */
    /* ★§fx-warm (12-10 · 대조 벤치 Y3) — JIT → HV 직후 창은 전환이 남긴 데우기 (더티 로그가 다시 쓰기 보호한 페이지의 첫 쓰기 폴트 ·
     *   TLB · 캐시) 를 HV 비용으로 센다.  Quake demo2 타임데모: HYBRID 의 HV 창은 perf 게스트 몫 3–6 % (HV_ONLY 같은 장면 40–63 %) ·
     *   KVM pf_fast 초당 1.9 만 (HV_ONLY 0) → «JIT 이었다면 5 배 빠름» 으로 보고 초당 ~200 번 오감 (733 fps · HV 930).
     *   전환 뒤 HYB_FX_WARM 개 창은 판정 없이 흘려보낸다 — 폭풍이면 그다음 창이 잡는다 (반응 +N ms). */
    if (g_fx_warm) { g_fx_warm--; g_fx_warm_skip++; g_rt_e = 0; return; }
    if (g_rt_net == (UINT64)-1) g_rt_net = knob("HYB_RT_NET", fx_dflt(2, 1, 2));
    if (busy < g_fx_minbusy_us) { g_rt_streak = 0; if (!g_rt_net) g_rt_e = 0; return; }   /* 거의 HLT — 두 엔진이 같다 (예전: 쌓인 손해도 끊김 · §rt-net: 0 을 더한 셈 — 창은 §rt-span 이 흘려보낸다) */
    if (g_fx_hdl && g > run_us) g = run_us;          /* perf 사이클 몫은 처리기가 잠든 시간을 못 봐 부푼다 — 게스트 시간 ≤ KVM_RUN */
    if (dpa) g = fx_exit_share(g, c.kx - g_fxS_kx);  /* §fx-kx — exit 마다 붙는 게스트 모드 몫은 JIT 에 없다 */
    /* ★§fx-shared (12-05) — KVM_RUN 밖의 시간 (exit 처리기 · 타이머 콜백 · 장치 일) 은 JIT 에서도 vCPU 스레드가 똑같이 치른다.  HV 만의
     *   몫은 exit 하나의 사용자 공간 왕복 (HYB_FX_OUT_NS · 5 µs — Debian 계산 루프에서 (바쁨 − KVM_RUN − 처리기) ÷ exit).  처리기 시간만
     *   넣으면 (12-05 HYB_FX_HDL=1 판) Debian virtio-blk 읽기의 1 ms 창이 «KVM_RUN 밖 250–650 µs» 를 HV 비용으로 보고 초당 20 번 JIT 로 갔다. */
    UINT64 shared = 0;
    if (g_fx_hdl >= 2) { UINT64 out = busy > run_us ? busy - run_us : 0, rt = xs * g_fx_out_ns / 1000u; shared = out > rt ? out - rt : 0;
                         if (shared < hdl_us) shared = hdl_us; }
    else if (g_fx_hdl) shared = hdl_us;
    UINT64 cur = halt + busy, oth = halt + g * g_k_pct / 100u + xs * g_cjit_ns / 1000u + shared;
    /* ★§fx-pfwarm (12-10 · 대조 벤치 Y1 · 사용자: «계속 HV 였다면 치르지 않을 비용은 대조에서 뺀다») — JIT → HV 때 더티 로그가 다시
     *   쓰기 보호한 페이지의 첫 쓰기 폴트 (KVM pf_fast) 는 HV 에 머물면 사라지는 전환 비용이다.  XP 7-Zip 압축: HV 창 2 ms 에 폴트 ~1 500 ·
     *   (KVM_RUN − 게스트) ÷ 폴트 = 1.1–1.3 µs → «지금» 2 000 ↔ «JIT 이었다면» 7–800 으로 넘어가고, JIT 에서 압축이 느려 «계산 루프» 로 돌아와
     *   초당 ~190 번 오감 (HV 에 머문 초는 폴트 0).  넘어가는지가 판마다 달라 압축 시간이 27–43 s 로 흔들렸다.
     *   HYB_FX_PF_NS = 폴트 하나 (기본 1 200 · 0 = 예전).  (Quake 회귀 0.08 µs 는 폴트가 드문 창이라 틀린 값.) */
    {   static UINT64 pfn = (UINT64)-1; if (pfn == (UINT64)-1) pfn = knob("HYB_FX_PF_NS", 1200);
        UINT64 w = dpf * pfn / 1000u, floor_ = halt + g; cur = cur > w && cur - w > floor_ ? cur - w : (cur > floor_ ? floor_ : cur); }
    /* §fx-kxjit (12-10 · 사용자: 양쪽 다 치르는 일은 비교에 같이) — 커널 안에서 끝난 exit (coalesced PIO/MMIO 등 · kx − 사용자 exit − 폴트) 도
     *   JIT 에선 장치 접근으로 그대로 남는다.  HV 쪽 «지금» 에는 그 비용 (~0.96 µs · Quake 회귀) 이 들어 있는데 «JIT 이었다면» 엔 빠져 있었다
     *   (Quake demo2 타임데모: 1 ms 창에 600–800 개 → 지금 1 000 ↔ JIT 이었다면 200–330 으로 늘 넘어감).  HYB_FX_KXJIT_NS = JIT 의 접근당 비용. */
    /* ★§fx-share (12-10 · 사용자: «JIT 으로 가도 그 포트 쓰기는 같은 장치 함수 호출 — 왜 추정이어야 하나») — 셋으로 가른다:
     *   ① 장치 함수 몫은 양쪽 공통 — HV 의 coalesced 링 비우기 시간을 처리기 시간 (shared) 에 넣었다 (kvm.c) → «지금» 과 «JIT 이었다면» 에 같은 값.
     *   ② 전달 비용만 엔진마다 다르다 — HV 는 KVM 이 이미 «지금» 에 넣었고, JIT 쪽은 잰 값: 단일 포트 I/O ~1.1 µs (Quake PIT 폴링 구간 ·
     *      JIT_ONLY · 장치 함수 20 ns 포함 — = HYB_CJIT_NS 1000) · VGA 창 쓰기는 직행 썽크 (HYB_FX_CMM_NS · 기본 50).
     *   ③ 게스트 계산 × k 만 추정으로 남는다.
     *   HYB_FX_COAL=0 = 예전 (coalesced 쓰기는 «JIT 이었다면» 에 없음). */
    {   static UINT64 fxc = (UINT64)-1, cmm = 0; if (fxc == (UINT64)-1) { fxc = knob("HYB_FX_COAL", 1); cmm = knob("HYB_FX_CMM_NS", 50); }
        if (fxc) oth += (c.ioc - g_fxS_ioc) * g_cjit_ns / 1000u + (c.mmc - g_fxS_mmc) * cmm / 1000u; }
    {   static UINT64 kxj = (UINT64)-1; if (kxj == (UINT64)-1) kxj = knob("HYB_FX_KXJIT_NS", 0);
        UINT64 dkx = c.kx - g_fxS_kx, inner = dkx > xs + dpf ? dkx - xs - dpf : 0;
        if (kxj && dpa) oth += inner * kxj / 1000u; }
    g_fc_gain += (INT64)oth - (INT64)cur;                   /* §fx-futile-calc */
    if (g_hf_probe) g_hf_gain += (INT64)oth - (INT64)cur;   /* §fx-futile-hv */
    if (cur * 100u > oth * g_fx_up) {
        /* ★§hyb-rt — 손해가 왕복 비용의 m 배만큼 쌓여야 넘어간다 (왕복이 싼 호스트는 첫 창에서 · 비싼 호스트는 손해의 세기에 따라 늦게) */
        if (g_rt_on && g_rt_n) {
            if (g_rt_net) { INT64 e = rs_add(&g_rsH, now, (INT64)cur - (INT64)oth); g_rt_e = e > 0 ? (UINT64)e : 0;      /* §rt-net · §rt-span */
                            if (g_rt_net == 2) { g_rt_streak += cur - oth; if (g_rt_streak > g_rt_e) g_rt_e = g_rt_streak; } }   /* §rt-either */
            else g_rt_e += cur - oth;
            if (g_rt_e * 1000u * 100u < g_rt_m * g_rt_ns * fb_mult(now)) { g_rt_hold++; return; }   /* §fx-futile — × 되물림 */
        }
        g_rt_e = 0;
        static UINT32 lg = (UINT32)-1; if (lg == (UINT32)-1) lg = (UINT32)knob("HYB_FX_LOG", 0);
        if (lg) { lg--; serial_printf("[hyb-fx] HV→JIT 창 mmc %lu ioc %lu wall %lu halt %lu busy %lu run %lu hdl %lu g %lu (perf %lu/%lu) xs %lu kx %lu pf %lu 진입 뒤 %lu us → 지금 %lu · JIT 였다면 %lu\n",
                                      g_fxS.mmc - g_fxS_mmc, g_fxS.ioc - g_fxS_ioc, wall, halt, busy, run_us, hdl_us, g, dpg, dpa, xs, c.kx - g_fxS_kx, dpf, us(now - g_fx_open_t), cur, oth); }
        hs_note(VCPU_CPU_JIT_ONLY, HS_STORM, wall, cur, oth, c.kx - g_fxS_kx > xs ? c.kx - g_fxS_kx : xs, g);
        fx_switch(VCPU_CPU_JIT_ONLY, 0);
        g_fb_from_fast = TRUE; g_fb_gain = 0;   /* §fx-futile */
    } else {
        g_rt_streak = 0;
        if (!g_rt_net) g_rt_e = 0;        /* §hyb-rt 예전 — 폭풍 창이 끊기면 처음부터 */
        else (void)rs_add(&g_rsH, now, (INT64)cur - (INT64)oth);       /* §rt-net — 덜 진 창은 더하고 HV 가 이긴 창은 깎는다 (최근 §rt-span 안) */
        static UINT32 la = (UINT32)-1; if (la == (UINT32)-1) la = (UINT32)knob("HYB_FX_LOGALL", 0);   /* 진단 — 남은 창도 */
        if (la) { la--; serial_printf("[hyb-fx] HV 유지 창 wall %lu mmc %lu ioc %lu busy %lu run %lu hdl %lu g %lu xs %lu kx %lu pf %lu 진입 뒤 %lu us → 지금 %lu · JIT 였다면 %lu\n",
                                      wall, g_fxS.mmc - g_fxS_mmc, g_fxS.ioc - g_fxS_ioc, busy, run_us, hdl_us, g, xs, c.kx - g_fxS_kx, dpf, us(now - g_fx_open_t), cur, oth); }
    }
}
/* ② JIT — 짧은 창마다 (타이머) */
static UINT64 g_rj_cur, g_rj_hv;
static UINT64 fx_rjit(const fx_base_t *b, const fx_base_t *c, UINT64 *busy_out)
{
    UINT64 wall = us(c->t - b->t), halt = us(c->halt - b->halt), busy = fx_ran(b, c, wall > halt ? wall - halt : 0);
    UINT64 n = (c->dev - b->dev) * g_alpha_pct / 100u, co = c->coal - b->coal;
    UINT64 hv = halt + busy * 100u / g_k_pct + n * g_cexit_ns / 1000u + co * g_ccoal_ns / 1000u, cur = halt + busy;
    *busy_out = busy; g_rj_cur = cur; g_rj_hv = hv;
    return cur ? hv * 100u / cur : 100u;
}
/* ★§rt-align (12-14 · 사용자: «전환 비용에 기다림 평균값도 넣어서 같은 코드로 양쪽에서 정확한 정책이») — 정품 커널 + 커널 PIT 에선
 *   JIT → HV 가 우리 카운터 0 의 주기 머리까지 미뤄진다 (§kirq-align · DOS 18.2 Hz 면 최대 ~55 ms).  그동안 게스트는 JIT 으로 돈다 —
 *   잃는 몫 = 기다림 × (1 − HV 였다면 / 지금) 을 이번 왕복 비용 (§hyb-rt C_rt) 에 더한다.  비율은 →HV 를 정한 JIT 창의 것 (g_rj_* ·
 *   판정은 전환이 적용될 때까지 멈춰 있어 그 값이 남아 있다).  C_rt 가 기다림만큼 커지면 HV→JIT 문턱 (C_rt × m) 이 따라 올라가
 *   짧은 폭풍으로는 HV 를 떠나지 않는다 — 위상을 넘겨받는 번들 커널 · 커널 PIT 없는 판은 기다림 0 이라 예전 그대로.
 *   (HYBRID Trio64 Quake demo1: 커널 PIT 593–640 fps ↔ KERNEL_IRQCHIP=0 921–929 · 배운 C_rt 0.1 ms · bench-results/20261214-hyb-quake)
 *   `HYB_RT_ALIGN=0` = 예전 (기다림을 재기만). */
static UINT64 g_al_n, g_al_tsc, g_al_loss, g_alm_ex, g_alm_ms, g_alm_cnt;        /* 줄마다: 미뤄진 넘김 수 · 기다림 합 · 왕복 비용에 더한 몫 (TSC) */
void hyb_meter_note_align_wait(UINT64 tsc)
{
    static int on = -1; if (on < 0) on = knob("HYB_RT_ALIGN", 1) != 0;
    UINT64 loss = g_rj_cur ? (g_rj_cur > g_rj_hv ? tsc * (g_rj_cur - g_rj_hv) / g_rj_cur : 0)
                           : (g_k_pct > 100u ? tsc * (g_k_pct - 100u) / g_k_pct : 0);   /* JIT 창 판정 전이면 계산 × k */
    if (g_alm_on && g_alm_n) {                     /* §rt-align-meas — 잰 창의 합 + 못 덮은 꼬리 (마지막 창의 비율) */
        INT64 m = g_alm_sum > 0 ? g_alm_sum * (INT64)tsc_per_us : 0;
        UINT64 tail = tsc > g_alm_t ? tsc - g_alm_t : 0;
        UINT64 tl = g_alm_cur > g_alm_hv && g_alm_cur ? tail * (g_alm_cur - g_alm_hv) / g_alm_cur : 0;
        g_alm_ex += loss; loss = (UINT64)m + tl; g_alm_ms += loss; g_alm_cnt++;
    }
    g_alm_on = FALSE;
    g_al_n++; g_al_tsc += tsc;
    if (!on) return;
    g_al_loss += loss; rt_add(loss);
}
/* ★§fx-lazy (12-13) — 이 1 ms 타이머는 JIT 위에서만 할 일이 있다.  HV 위에서도 «급한» BSP 발화라 매 ms vCPU 를 신호로 KVM_RUN
 *   밖으로 끌어냈다 (콜백은 곧장 돌아온다): Win98 HYBRID 가 HV 로 머문 동안 signal exit 초당 ~1 000 (HV_ONLY ~40) · Quake 2 soft
 *   타임데모 392–402 ↔ HV_ONLY 424–427 fps (bench-results/20261213-y6b).  HV 에선 lazy (vCPU 가 어차피 나오는 지점에서 돈다) ·
 *   JIT 로 가는 순간 (hyb_meter_engine_changed) 급함으로 되돌린다.  `HYB_FX_LAZY=0` = 예전 길. */
static int g_fx_lazy_on = -1;              /* 노브 */
static BOOLEAN g_fx_tmr_lazy;              /* 지금 타이머에 건 값 */
static void fx_tmr_lazy(BOOLEAN lazy)
{
    if (g_fx_lazy_on < 0) g_fx_lazy_on = knob("HYB_FX_LAZY", 1) != 0;
    if (!g_fx_lazy_on || g_fx_tmr < 0 || g_fx_tmr_lazy == lazy) return;
    g_fx_tmr_lazy = lazy; timer_set_lazy(g_fx_tmr, lazy);
}
static void fx_jit_tick(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if ((int)vcpu_cpu() != VCPU_CPU_JIT_ONLY) { fx_tmr_lazy(TRUE); return; }   /* §fx-lazy */
    if (g_fx_eng == -2 && g_alm_on) {                 /* §rt-align-meas — 넘김을 기다리는 JIT 창 */
        UINT64 tn = tsc_rdtsc(); fx_base_t tc; fx_take(&tc, tn, FALSE);
        if (g_alm_v) {
            UINT64 sc = g_rj_cur, sh = g_rj_hv, tb; (void)fx_rjit(&g_alm_S, &tc, &tb);
            g_alm_sum += (INT64)g_rj_cur - (INT64)g_rj_hv; g_alm_n++; g_alm_t += tn - g_alm_S.t;
            g_alm_cur = g_rj_cur; g_alm_hv = g_rj_hv; g_rj_cur = sc; g_rj_hv = sh;
        }
        g_alm_S = tc; g_alm_v = TRUE;
    }
    if (!g_fx_on || !g_hybrid_on || g_force_us || g_fx_eng == -2) return;
    UINT64 now = tsc_rdtsc();
    if (g_fx_eng != VCPU_CPU_JIT_ONLY) { fx_open(now, VCPU_CPU_JIT_ONLY); return; }
    /* §fx-jmin — the 1 ms timer's beat is unrelated to the JIT entry: a stub window right after it (0.1–0.3 ms) is no evidence. */
    {   static UINT64 jm = (UINT64)-1; if (jm == (UINT64)-1) jm = knob("HYB_FX_JMIN_US", fx_dflt(0, 0, 900)) * tsc_per_us;
        if (now - g_fxS.t < jm) return; }
    fx_base_t c; fx_take(&c, now, FALSE);
    UINT64 bs, bl;
    UINT64 rs = fx_rjit(&g_fxS, &c, &bs);
    if (g_fb_from_fast) g_fb_gain += (INT64)g_rj_hv - (INT64)g_rj_cur;   /* §fx-futile — 이 창의 이득 */
    if (g_rt_netj == (UINT64)-1) g_rt_netj = knob("HYB_RT_NETJ", 0);
    BOOLEAN rj_hold = FALSE;                                             /* §rt-net JIT 쪽 */
    if (g_rt_netj && g_rt_on && g_rt_n) {
        INT64 e = rs_add(&g_rsJ, now, bs >= g_fx_minbusy_us ? (INT64)g_rj_cur - (INT64)g_rj_hv : 0);   /* §rt-span */
        rj_hold = e <= 0 || (UINT64)e * 1000u * 100u < g_rt_m * g_rt_ns;
    }
    const UINT64 need = fc_need_us(now);                                 /* §fx-futile-calc */
    if (bs >= g_fx_minbusy_us && rs <= g_fx_calm) g_fc_streak += g_rj_cur > g_rj_hv ? g_rj_cur - g_rj_hv : 0; else g_fc_streak = 0;
    const BOOLEAN fc_hold = need && g_fc_streak < need;
    fx_base_t g_fxP = g_fxS;
    g_fxS = c;
    if (g_keep_hold) { g_fx_keep++; g_fxL = c; return; }
    if (bs >= g_fx_minbusy_us && rs <= g_fx_calm && !rj_hold && !fc_hold) {
        {   static UINT32 lj = (UINT32)-1; if (lj == (UINT32)-1) lj = (UINT32)knob("HYB_FX_LOG", 0);
            if (lj) { lj--; serial_printf("[hyb-fx] JIT→HV 창 busy %lu dev %lu coal %lu → 지금 %lu · HV 였다면 %lu\n",
                                          bs, c.dev - g_fxP.dev, c.coal - g_fxP.coal, g_rj_cur, g_rj_hv); } }
        hs_note(VCPU_CPU_HV_ONLY, HS_CALC, us(c.t - g_fxP.t), g_rj_cur, g_rj_hv, c.dev - g_fxP.dev + c.coal - g_fxP.coal, bs);
        g_fc_calc = TRUE; fx_switch(VCPU_CPU_HV_ONLY, 1); return;
    }
    if (now - g_fxL.t < g_fx_long_tsc) return;
    UINT64 rl = fx_rjit(&g_fxL, &c, &bl);
    const UINT64 lw = us(now - g_fxL.t), ld = c.dev - g_fxL.dev + c.coal - g_fxL.coal;
    g_fxL = c;
    if (rl >= g_fx_storm) { g_fx_n[3]++; return; }
    if (rj_hold) { g_rt_hold++; return; }
    if (need && (g_rj_cur <= g_rj_hv || g_rj_cur - g_rj_hv < need)) { g_fc_hold++; return; }   /* §fx-futile-calc — 긴 창의 이득 */
    if (now - g_fx_open_t < g_fx_long_tsc * hf_mult(now)) { g_hf_hold++; return; }   /* §fx-futile-hv */
    g_hf_probe = TRUE; g_hf_gain = 0;
    hs_note(VCPU_CPU_HV_ONLY, HS_QUIET, lw, g_rj_cur, g_rj_hv, ld, bl);
    fx_switch(VCPU_CPU_HV_ONLY, 2);
}
static void fx_init(void)
{
    g_fx_on = knob("HYB_FAST", 1) != 0;   /* 쓰이는 것은 Hybrid 가 켜진 동안만 (g_hybrid_on — 라이브로 켤 수도 있다) */
    if (!g_fx_on) return;
    g_fx_hv_tsc    = knob("HYB_FAST_HV_US", 1000) * tsc_per_us;
    g_fx_hdl       = knob("HYB_FX_HDL", 1);   /* 12-05 사용자: 기본 1 (DESIGN-HYBRID §5.25) · 0 = 예전 */
    g_fx_out_ns    = knob("HYB_FX_OUT_NS", 5000);
    UINT64 sh      = knob("HYB_FAST_SHORT_US", 1000);
    g_fx_short_tsc = sh * tsc_per_us;
    g_fx_long_tsc  = knob("HYB_FAST_LONG_US", 8000) * tsc_per_us;
    g_fx_calm      = knob("HYB_FAST_CALM_X100", 55);
    g_fx_storm     = knob("HYB_FAST_STORM_X100", 1000);
    g_fx_up        = knob("HYB_FAST_UP_X100", 200);
    g_fx_minbusy_us = knob("HYB_FAST_MINBUSY_US", 100);
    g_fx_warm_n    = knob("HYB_FX_WARM", 0);
    g_rt_on        = knob("HYB_RT", 1);
    g_rt_m         = knob("HYB_RT_M_X100", 200);
    serial_printf("[hybrid] §hyb-rt — HV→JIT 은 2× 창의 손해가 왕복 비용 (잼) × %lu.%02lu 만큼 쌓여야 %a\n", g_rt_m / 100, g_rt_m % 100, g_rt_on ? "(켬)" : "(HYB_RT=0 — 끔)");
    serial_printf("[hybrid] §fx-osa — 전환 규칙: RT_NET %lu · OPENJ %lu · EAGER %lu µs (이득 ×%lu) — %a 커널 기본\n", knob("HYB_RT_NET", fx_dflt(2, 1, 2)),
                  knob("HYB_FX_OPENJ", fx_dflt(1, 0, 1)), knob("HYB_FX_EAGER_US", fx_dflt(150, 0, 150)), knob("HYB_FX_EAGER_GAIN", 8), osa_dflt(1, 0) ? "번들" :
#ifdef _WIN32
                  "WHPX · §fx-whpx");
#else
                  fx_dflt(0, 0, 1) ? "정품 · §kpit-win" : "정품");
#endif
    /* §win-spin-late (12-30) — 판정용이라 1–3 ms 늦어도 된다 (HV 위는 §win-spin-lazy · 여긴 JIT 위).  HYB_FX_SPIN=1 = 예전. */
    if (g_fx_tmr < 0) { g_fx_tmr = timer_register_bsp(fx_jit_tick, NULL, sh); if (!knob("HYB_FX_SPIN", 0)) timer_set_nospin(g_fx_tmr, TRUE); }
    serial_printf("[hybrid] §hyb-fast — HV→JIT: exit 자리에서 %lu µs 창 · 지금/JIT이었다면 > %lu.%02lu× · JIT→HV: %lu µs 창 R' ≤ %lu.%02lu (계산 루프) · %lu µs 창 R' < %lu.%02lu (폭풍 아님)\n",
                  knob("HYB_FAST_HV_US", 1000), g_fx_up / 100, g_fx_up % 100, sh, g_fx_calm / 100, g_fx_calm % 100,
                  knob("HYB_FAST_LONG_US", 8000), g_fx_storm / 100, g_fx_storm % 100);
}
static void fx_print(void)
{
    if (!g_fx_on) return;
    fx_time_note();
    serial_printf("[hyb-fast] HV %lu ms · JIT %lu ms | → JIT (HV 폭풍) %lu · → HV (계산 루프) %lu · → HV (폭풍 아님) %lu · JIT 유지 (폭풍) %lu · keepup 보류 %lu\n",
                  us(g_fx_tm[0]) / 1000, us(g_fx_tm[1]) / 1000, g_fx_n[0], g_fx_n[1], g_fx_n[2], g_fx_n[3], g_fx_keep);
    if (g_fb_n || g_fb_ok) serial_printf("[hyb-fast] §fx-futile 헛걸음 %lu 번 · 이득 낸 왕복 %lu 번 · 문턱 최대 ×%lu\n", g_fb_n, g_fb_ok, g_fb_max);
    g_fb_n = 0; g_fb_ok = 0; g_fb_max = 0;
    if (g_hf_n || g_hf_ok || g_hf_hold) serial_printf("[hyb-fast] §fx-futile-hv 헛걸음 %lu 번 · 이득 낸 떠보기 %lu 번 · 기다림 최대 ×%lu · 미룬 창 %lu\n", g_hf_n, g_hf_ok, g_hf_max, g_hf_hold);
    g_hf_n = g_hf_ok = g_hf_max = g_hf_hold = 0;
    if (g_fc_n || g_fc_mult || g_fc_hold) serial_printf("[hyb-fast] §fx-futile-calc 헛걸음 %lu 번 · 배수 지금 ×%lu · 최대 ×%lu · 미룬 긴 창 %lu\n", g_fc_n, g_fc_mult, g_fc_max, g_fc_hold);
    g_fc_n = g_fc_max = g_fc_hold = 0;
    if (g_rt_cnt || g_rt_hold)
        serial_printf("[hyb-rt] 왕복 %lu 번 · 평균 %lu µs · 배운 C_rt %lu µs (표본 %lu) · 손해 모자라 보류한 창 %lu\n",
                      g_rt_cnt, g_rt_cnt ? g_rt_sum_ns / g_rt_cnt / 1000u : 0, g_rt_ns / 1000u, g_rt_n, g_rt_hold);
    if (g_al_n)
        serial_printf("[hyb-rt] §rt-align 미뤄진 →HV %lu 번 · 기다림 평균 %lu µs · 왕복 비용에 더한 몫 평균 %lu µs\n",
                      g_al_n, us(g_al_tsc) / g_al_n, us(g_al_loss) / g_al_n);
    if (g_alm_cnt) serial_printf("[hyb-rt] §rt-align-meas 잰 넘김 %lu 번 · 잰 손해 평균 %lu µs (정한 창 비율이면 %lu µs)\n",
                                 g_alm_cnt, us(g_alm_ms) / g_alm_cnt, us(g_alm_ex) / g_alm_cnt);
    g_alm_cnt = g_alm_ms = g_alm_ex = 0;
    g_al_n = g_al_tsc = g_al_loss = 0;
    g_rt_sum_ns = g_rt_cnt = 0; g_rt_hold = 0;
    memset(g_fx_tm, 0, sizeof g_fx_tm); memset(g_fx_n, 0, sizeof g_fx_n); g_fx_keep = 0;
}

/* ══ §hyb-rec — 판정 비행 기록 (사용자 11-27: Hybrid 판이 끄기 전 수 초 «어마어마하게» 느렸는데 로그엔 엔진 전환만 있어 왜
 *   HV 에 머물렀는지 알 수 없었다) ══
 *   계측이 도는 판 (Hybrid · HYB_METER) 은 늘 — 틱마다 한 칸, 최근 REC_N 틱 (기본 100 = 10 s).  창 닫기 · 전원 끔 · Manager 로
 *   돌아가기 때 hyb_rec_dump 가 로그에 [hyb-rec] 줄로 쓴다.  기록 비용 = 틱 (100 ms) 마다 칸 하나 + 장치 접근마다 작은 표 한 번. */
#define REC_N 100u
typedef struct {
    UINT32 t_ms, h_ms;                             /* the [hybrid] lines' clock · the switch record's (§hist) */
    UINT8  eng, mixed, want, _p;
    UINT32 busy_us, halt_us, hdl_us, g_us;         /* g = HV 게스트 시간 (못 재면 ~0) */
    UINT32 x[HYB_X_N];
    UINT32 io1, ios, mmr, mmw, mmb, mmx, poll;
    UINT32 r_x100, cexit_ns;
    UINT32 i0_r, i0_l;
    UINT32 top_addr[2], top_n[2];
    UINT8  top_kind[2];
} hyb_rec_t;
static hyb_rec_t g_rec[REC_N];
static volatile UINT32 g_rec_n;
static UINT32 c32(UINT64 v) { return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : (UINT32)v; }
static void rec_tick(int eng, const hyb_acc_t *a, UINT64 busy_us, UINT64 halt_us)
{
    hyb_rec_t *r = &g_rec[g_rec_n % REC_N];
    memset(r, 0, sizeof *r);
    r->t_ms = c32(g_dec_now_ms); r->h_ms = c32(hist_us() / 1000u); r->eng = (UINT8)eng; r->mixed = g_mixed; r->want = g_dec_want;
    r->busy_us = c32(busy_us); r->halt_us = c32(halt_us); r->hdl_us = c32(us(a->t_hdl));
    r->g_us = a->pf_all ? c32(busy_us * a->pf_guest / a->pf_all) : 0xFFFFFFFFu;
    for (int i = 0; i < HYB_X_N; i++) r->x[i] = c32(a->x[i]);
    r->io1 = c32(a->io1); r->ios = c32(a->ios); r->mmr = c32(a->mmr); r->mmw = c32(a->mmw); r->mmb = c32(a->mmb); r->mmx = c32(a->mmx);
    r->poll = c32(a->poll_io + a->poll_mm);
    r->r_x100 = c32(g_last_r_x100); r->cexit_ns = c32(g_cexit_ns);
    r->i0_r = c32(a->i0_r); r->i0_l = c32(a->i0_l);
    int b0 = -1, b1 = -1;
    for (int i = 0; i < HYB_PT; i++) {
        if (!g_tk_n[i]) continue;
        if (b0 < 0 || g_tk_n[i] > g_tk_n[b0]) { b1 = b0; b0 = i; }
        else if (b1 < 0 || g_tk_n[i] > g_tk_n[b1]) b1 = i;
    }
    if (b0 >= 0) { r->top_addr[0] = g_tk_addr[b0]; r->top_n[0] = g_tk_n[b0]; r->top_kind[0] = g_tk_kind[b0]; }
    if (b1 >= 0) { r->top_addr[1] = g_tk_addr[b1]; r->top_n[1] = g_tk_n[b1]; r->top_kind[1] = g_tk_kind[b1]; }
    memset(g_tk_n, 0, sizeof g_tk_n);
    __atomic_store_n(&g_rec_n, g_rec_n + 1u, __ATOMIC_RELEASE);
}
/* ---- §hist — reading the records.  Any thread; the guest is stopped (console) or ending.  Lines are for people: ASCII. */
static void hs_line(const hs_rec_t *r, char *o, size_t cap)
{
    char w[160] = "", d[48] = "", c[48] = "";
    const char *en = r->to == VCPU_CPU_JIT_ONLY ? "JIT" : "HV";
    if (r->why <= HS_QUIET || r->why == HS_TICK)
        snprintf(w, sizeof w, " | %u.%u ms: %u us here, %u us on %s", r->win_us / 1000, r->win_us % 1000 / 100, r->now_us, r->oth_us, en);
    else if (r->why == HS_IRQLATE)  snprintf(w, sizeof w, " | timer %u/s, %u %% came late", r->now_us, r->oth_us);
    else if (r->why == HS_PITFLOOR) snprintf(w, sizeof w, " | the guest asks for timer %u/s", r->now_us);
    if (r->why <= HS_QUIET) { size_t k = strlen(w); snprintf(w + k, sizeof w - k, " (%u device, %u us code)", r->ev, r->calc_us); }
    if (r->top_n) snprintf(d, sizeof d, " | busiest %s %X x%u", r->top_kind ? "page" : "port", r->top_addr, r->top_n);
    if (r->cost_us != ~0u) snprintf(c, sizeof c, r->wait_us >= 1000u ? " | took %u us, waited %u ms" : " | took %u us", r->cost_us, r->wait_us / 1000u);
    snprintf(o, cap, "%6u.%03u s %s -> %-3s %-12s after %u.%03u ms%s%s%s", (unsigned)(r->t_us / 1000000u), (unsigned)(r->t_us / 1000u % 1000u),
             r->to == VCPU_CPU_JIT_ONLY ? "HV " : "JIT", en, r->why < HS_WHY_N ? g_hs_name[r->why] : "?", r->stay_us / 1000u, r->stay_us % 1000u, w, d, c);
}
void hyb_hist_engine(void (*put)(const char *), UINT32 max)
{
    char l[420];
    const UINT32 n = __atomic_load_n(&g_hs_n, __ATOMIC_ACQUIRE), have = n < HS_N ? n : HS_N, cnt = have < max ? have : max;
    if (!n) { put("no engine switch so far"); return; }
    snprintf(l, sizeof l, "engine switches: %u so far, the last %u (kept: %u).  time = the machine's run time, pauses left out", n, cnt, have); put(l);
    for (UINT32 i = n - cnt; i != n; i++) { hs_line(&g_hs[i % HS_N], l, sizeof l); put(l); }
}
void hyb_hist_sum(void (*put)(const char *))
{
    static const char *const what[HS_WHY_N] = {
        "HV -> JIT: device accesses cost more than JIT would take", "JIT -> HV: almost only guest code", "JIT -> HV: few enough device accesses",
        "HV -> JIT: the guest's timer interrupts came too late", "HV -> JIT: the guest's timer is faster than KVM's limit",
        "either way: the 0.1 s estimate (HYB_FAST=0)", "either way: HYB_FORCE_MS / _US", "Setup, the menu, a hotkey or the console",
        "HV -> JIT: this board's BIOS starts on JIT; Hybrid goes on at the boot sector" };
    char l[200];
    const BOOLEAN jit = (int)vcpu_cpu() == VCPU_CPU_JIT_ONLY;
    UINT64 t[2] = { g_hs_us[0], g_hs_us[1] }; if (g_hs_last_t) t[jit] += us(tsc_now() - g_hs_last_t);
    const UINT64 all = t[0] + t[1] ? t[0] + t[1] : 1;
    snprintf(l, sizeof l, "engine now: %s%s.  time on HV %u.%u s (%u %%), on JIT %u.%u s (%u %%)", jit ? "JIT" : "HV", g_hybrid_on ? " (Hybrid)" : "",
             (unsigned)(t[0] / 1000000u), (unsigned)(t[0] / 100000u % 10u), (unsigned)(t[0] * 100u / all),
             (unsigned)(t[1] / 1000000u), (unsigned)(t[1] / 100000u % 10u), (unsigned)(t[1] * 100u / all)); put(l);
    for (int i = 0; i < HS_WHY_N; i++) if (g_hs_cnt[i]) { snprintf(l, sizeof l, "%8u  %-12s  %s", (unsigned)g_hs_cnt[i], g_hs_name[i], what[i]); put(l); }
}
void hyb_hist_load(void (*put)(const char *), UINT32 max)
{
    char l[300];
    const UINT32 n = __atomic_load_n(&g_rec_n, __ATOMIC_ACQUIRE), have = n < REC_N ? n : REC_N, cnt = have < max ? have : max;
    if (!n) { put("no load record: it is kept while the engine is Hybrid"); return; }
    snprintf(l, sizeof l, "load, every %u ms: the last %u.  ms of busy / halted; exits and device accesses are counts", (unsigned)g_tick_ms, cnt); put(l);
    for (UINT32 i = n - cnt; i != n; i++) {
        const hyb_rec_t *r = &g_rec[i % REC_N];
        UINT32 xs = 0; for (int j = 0; j < HYB_X_N; j++) xs += r->x[j];
        int o = snprintf(l, sizeof l, "%6u.%u s %s busy %u halted %u | exits %u | io %u string %u mmio r %u w %u ram %u | irq0 %u lost %u",
                         r->h_ms / 1000u, r->h_ms % 1000u / 100u, r->mixed ? "both" : r->eng == VCPU_CPU_JIT_ONLY ? "JIT " : "HV  ", r->busy_us / 1000u, r->halt_us / 1000u,
                         xs, r->io1, r->ios, r->mmr, r->mmw + r->mmb, r->mmx, r->i0_r, r->i0_l);
        for (int k = 0; k < 2 && o > 0 && o < (int)sizeof l; k++) if (r->top_n[k])
            o += snprintf(l + o, sizeof l - (size_t)o, "%s %s %X x%u", k ? "," : " |", r->top_kind[k] ? "page" : "port", r->top_addr[k], r->top_n[k]);
        put(l);
    }
}
/* everything kept, as a text file in the machine's folder */
static char *g_hsf; static size_t g_hsf_n, g_hsf_cap;
static void hsf_put(const char *s)
{
    size_t k = strlen(s);
    if (g_hsf_n + k + 2u > g_hsf_cap) return;
    memcpy(g_hsf + g_hsf_n, s, k); g_hsf_n += k; g_hsf[g_hsf_n++] = '\n';
}
BOOLEAN hyb_hist_save(const char *path)
{
    extern EFI_STATUS meta_write_file(const char *path, const void *buf, UINTN size);
    g_hsf_cap = (HS_N + REC_N + 4096u) * 300u; g_hsf_n = 0; g_hsf = malloc(g_hsf_cap);
    if (!g_hsf) return FALSE;
    hist_events_sum(hsf_put); hsf_put(""); hist_events(hsf_put, -1, ~0u); hsf_put("");
    hyb_hist_sum(hsf_put); hsf_put(""); hyb_hist_engine(hsf_put, HS_N); hsf_put(""); hyb_hist_load(hsf_put, REC_N);
    const BOOLEAN ok = !EFI_ERROR(meta_write_file(path, g_hsf, g_hsf_n));
    free(g_hsf); g_hsf = NULL;
    return ok;
}
static void hs_log_put(const char *s) { serial_printf("[hist] %a\n", s); }
static UINT32 g_hs_tail = 64;                      /* switches in the log at the end of a run */
void hyb_rec_dump_died(const char *why) { g_hs_tail = 256; hyb_rec_dump(why); }   /* the machine or the program broke */
/* 어느 스레드든 (창 닫기 = SDL 스레드) — 기록 중인 칸 하나가 찢겨 보일 수는 있다 (판이 끝나는 자리라 잠그지 않는다). */
void hyb_rec_dump(const char *why)
{
    static volatile int done;
    UINT32 n = __atomic_load_n(&g_rec_n, __ATOMIC_ACQUIRE);
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    hist_events(hs_log_put, -1, g_hs_tail);
    if (g_hs_n) { hyb_hist_sum(hs_log_put); hyb_hist_engine(hs_log_put, g_hs_tail); }   /* §hist */
    if (!n) return;
    UINT32 cnt = n < REC_N ? n : REC_N;
    if (g_fb_n || g_fb_ok) serial_printf("[hyb-rec] §fx-futile 헛걸음 %lu 번 · 이득 낸 왕복 %lu 번 · 문턱 최대 ×%lu (누적)\n", g_fb_n, g_fb_ok, g_fb_max);
    serial_printf("[hyb-rec] 판정 기록 — 마지막 %lu 틱 (%lu ms 마다 · %a) · 시간 = [hybrid] 줄과 같은 축 · 단위 µs\n",
                  (UINT64)cnt, g_tick_ms, why);
    serial_printf("[hyb-rec]   열: 엔진 · 바쁨 HLT 처리 게스트(HV) · exit 합 (io mmio hlt intr 기타) · 장치 (io1 ios mmr mmw mmb ram(HV 에선 RAM) poll) · R(창) 판정 · c_exit · 상위 자리 (p=포트 m=MMIO 페이지)\n");
    for (UINT32 i = n - cnt; i != n; i++) {
        const hyb_rec_t *r = &g_rec[i % REC_N];
        UINT32 xs = 0; for (int j = 0; j < HYB_X_N; j++) xs += r->x[j];
        char gb[16], tb[64] = "";
        if (r->g_us == 0xFFFFFFFFu) snprintf(gb, sizeof gb, "-"); else snprintf(gb, sizeof gb, "%u", r->g_us);
        int o = 0;
        for (int k = 0; k < 2; k++) if (r->top_n[k])
            o += snprintf(tb + o, sizeof tb - o, " %s%x:%u", r->top_kind[k] ? "m" : "p", r->top_addr[k], r->top_n[k]);
        serial_printf("[hyb-rec] %lu.%lus %a%a 바쁨 %lu HLT %lu 처리 %lu 게스트 %a · exit %lu (%lu %lu %lu %lu %lu) · 장치 %lu %lu %lu %lu %lu %lu %lu · IRQ0 %lu 잃음 %lu · R %lu.%02lu %a · c_exit %lu.%lu%a\n",
                      (UINT64)r->t_ms / 1000, (UINT64)(r->t_ms % 1000) / 100, vcpu_engine_name((vcpu_cpu_t)r->eng), r->mixed ? "*" : "",
                      (UINT64)r->busy_us, (UINT64)r->halt_us, (UINT64)r->hdl_us, gb,
                      (UINT64)xs, (UINT64)r->x[HYB_X_IO], (UINT64)r->x[HYB_X_MMIO], (UINT64)r->x[HYB_X_HLT], (UINT64)r->x[HYB_X_INTR], (UINT64)r->x[HYB_X_OTHER],
                      (UINT64)r->io1, (UINT64)r->ios, (UINT64)r->mmr, (UINT64)r->mmw, (UINT64)r->mmb, (UINT64)r->mmx, (UINT64)r->poll,
                      (UINT64)r->i0_r, (UINT64)r->i0_l,
                      (UINT64)r->r_x100 / 100, (UINT64)r->r_x100 % 100, r->want ? "다른엔진" : "유지",
                      (UINT64)r->cexit_ns / 1000, (UINT64)(r->cexit_ns % 1000) / 100, tb);
    }
}

/* 출력 묶음 — 틱들을 더해 HYB_METER ms 마다 한 줄 */
static hyb_acc_t g_pacc;
static UINT64    g_p_wall, g_p_ms;
static void acc_add(hyb_acc_t *d, const hyb_acc_t *s)
{
    UINT64 *dp = (UINT64 *)d; const UINT64 *sp = (const UINT64 *)s;
    for (UINTN i = 0; i < sizeof *d / sizeof(UINT64); i++) dp[i] += sp[i];
}
/* §hyb-sum — `ENGINE_LOG=1` 일 때만 (12-20 사용자: 엔진 로그가 이미 많다) 10 초마다 한 줄 (처음 5 분 · 그 뒤 1 분마다).  12-19 사용자의 XP (p4-xp-hd · HYBRID · 윈도우) 가 한 번 첫 소리까지
 *   ~104 s 걸렸는데 (같은 머신 11 번은 11–18 s) 로그만으로는 vCPU 가 CPU 를 못 받았나 · 엔진이 오갔나 · 틱이 안 왔나를 가를 수 없었다.
 *   틱 수가 벽시계 ÷ 100 ms 보다 크게 적으면 타이머가 안 온 것 · 섞임 = 엔진이 바뀐 틱 · vCPU CPU < 바쁨 이면 다른 프로그램에 뺏긴 것. */
#ifdef _WIN32
extern int osa_host_cpu_times(unsigned long long *busy, unsigned long long *all);   /* host/win/compat.c */
#else
static int osa_host_cpu_times(unsigned long long *busy, unsigned long long *all)
{
    FILE *f = fopen("/proc/stat", "r"); if (!f) return -1;
    unsigned long long v[8] = {0}; int n = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    fclose(f); if (n < 4) return -1;
    *all = 0; for (int i = 0; i < 8; i++) *all += v[i];
    *busy = *all - v[3] - v[4]; return 0;
}
#endif
static UINT64 sum_cpu_ms(void)                /* 이 (vCPU) 스레드가 쓴 CPU */
{
    struct rusage ru; if (getrusage(RUSAGE_THREAD, &ru)) return 0;
    return (UINT64)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000u + (UINT64)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000u;
}
static void sum_tick(const hyb_acc_t *a, int eng, UINT64 now, UINT64 wall)
{
    if (!engine_log_on()) return;
    static hyb_acc_t s; static UINT64 t_first, t0, n, mixed, gap, w_hv, cpu0; static unsigned long long hb0, ha0;
    if (!t_first) { t_first = t0 = now - wall; cpu0 = sum_cpu_ms(); (void)osa_host_cpu_times(&hb0, &ha0); }
    acc_add(&s, a); n++; if (g_mixed) mixed++;
    if (wall > gap) gap = wall;
    if (eng == VCPU_CPU_HV_ONLY) w_hv += wall;
    UINT64 el = now - t0;
    if (us(el) < (us(now - t_first) > 310000000u ? 60000000u : 10000000u)) return;
    const UINT64 cpu = sum_cpu_ms();
    unsigned long long hb = 0, ha = 0; UINT64 host = 0;
    if (!osa_host_cpu_times(&hb, &ha) && ha > ha0) host = (hb - hb0) * 100u / (ha - ha0);
    serial_printf("[hyb-sum] +%lu s: %lu ms · 틱 %lu (섞임 %lu · 가장 긴 틱 %lu ms) · HV 틱 %lu ms · HLT %lu · 처리 %lu · 게스트(HV) %lu%a · vCPU CPU %lu ms · PC 부하 %lu %% · "
                  "exit io %lu mmio %lu hlt %lu intr %lu 기타 %lu · 전환 %lu (%lu ms) · 번역 %lu ms · IRQ0 %lu 잃음 %lu\n",
                  us(now - t_first) / 1000000u, us(el) / 1000u, n, mixed, us(gap) / 1000u, us(w_hv) / 1000u, us(s.t_halt) / 1000u, us(s.t_hdl) / 1000u,
#ifdef _WIN32
                  s.pf_guest / 1000u, " ms",       /* 틱의 pf_guest 가 µs (위 whpx_guest_time) */
#else
                  s.pf_all ? s.pf_guest * 100u / s.pf_all : 0, " %",
#endif
                  cpu - cpu0, host, s.x[HYB_X_IO], s.x[HYB_X_MMIO], s.x[HYB_X_HLT], s.x[HYB_X_INTR], s.x[HYB_X_OTHER],
                  s.n_sw, us(s.t_sw) / 1000u, us(s.t_xlt) / 1000u, s.i0_r, s.i0_l);
    memset(&s, 0, sizeof s); n = mixed = gap = w_hv = 0; t0 = now; cpu0 = cpu; hb0 = hb; ha0 = ha;
}
static void hyb_meter_print(void);
static void hyb_meter_tick(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    UINT64 now  = tsc_rdtsc();
    UINT64 wall = now - g_t0;
    int    eng  = (int)vcpu_cpu();
    hyb_acc_t a = g_acc;
    memset(&g_acc, 0, sizeof g_acc);
    g_t0 = now;
    acc_add(&g_tot, &a);                                       /* §hyb-fast — 누적 (썽크 몫은 그쪽 카운터에서 따로) */
    {   /* HV 의 coalesced 쓰기 — 링을 비운 항목 수 (HV 에선 장치 입구가 안 센다 · §cexit-meas 가 그 커널 몫을 뺀다) */
        extern UINT64 kvm_coalesced_count(void);
        static UINT64 cm0; UINT64 cm = kvm_coalesced_count();
        if (eng == VCPU_CPU_HV_ONLY) a.mmc += cm - cm0;
        cm0 = cm; }
    {   UINT64 pa_, pg_;                                       /* perf — 틱마다 (판정이 HV 의 게스트 계산을 직접 잰다) */
        if (perf_read(&pa_, &pg_)) { a.pf_all = pa_ - g_pf_all0; a.pf_guest = pg_ - g_pf_guest0; g_pf_all0 = pa_; g_pf_guest0 = pg_; } }
    g_hyb_tpr_gpa = vapic_tpr_gpa();                         /* §hyb-tpr — 다음 틱 동안 썽크가 거를 TPR (LAPIC 기준 · vapic 켜짐) */
    {   UINT64 r_ = g_hyb_thunk_n[0], w_ = g_hyb_thunk_n[1];   /* 썽크가 직접 센 «HV 였다면 exit» 인 MMIO */
        a.mmr += r_ - g_thk0[0]; a.mmw += w_ - g_thk0[1]; g_thk0[0] = r_; g_thk0[1] = w_;
        UINT64 c_ = g_hyb_thunk_c; a.mmc += c_ - g_thkc0; g_thkc0 = c_; }
    if (g_hyb_thunk_pg_on) {   /* HYB_THUNK_PAGES — 10 s (100 틱) 마다 썽크가 센 페이지 상위 8 개를 찍고 비운다 */
        static UINT32 nt;
        if (++nt >= 100u) {
            UINT32 top[8] = {0}, tn[8] = {0}; UINT64 all = 0;
            for (UINT32 p = 0; p < HYB_HVT_PAGES; p++) {
                UINT32 v = g_hyb_thunk_pg[p]; if (!v) continue;
                all += v; g_hyb_thunk_pg[p] = 0;
                for (int i = 0; i < 8; i++) if (v > tn[i]) { for (int j = 7; j > i; j--) { tn[j] = tn[j - 1]; top[j] = top[j - 1]; } tn[i] = v; top[i] = p; break; }
            }
            char b[400]; int q = 0;
            for (int i = 0; i < 8 && tn[i]; i++) q += snprintf(b + q, sizeof b - (size_t)q, " %x:%u", top[i] << 12, tn[i]);
            serial_printf("[hyb-thunk-pg] %lu 틱 · 합 %lu ·%a\n", (UINT64)nt, all, q ? b : " (없음)");
            nt = 0;
        }
    }
    {   static UINT64 r0, l0; UINT64 r_, l_;                   /* §time-fidelity */
        pic_irq0_fidelity(&r_, &l_); a.i0_r = r_ - r0; a.i0_l = l_ - l0; r0 = r_; l0 = l_;
        static UINT64 m0; UINT64 m_ = pic_irq0_merged(); a.i0_m = m_ - m0; m0 = m_;
        /* ★A4 — an APIC-mode guest masks the 8259 (or leaves it unrouted): its timer edges are the local APIC's
         *   (I/O APIC IRQ0 pin · LVT timer).  Where the 8259 does not reach the CPU its counts describe nothing the
         *   guest sees — the APIC's replace them; where both are live (virtual wire with the APIC timer on) both add. */
        static UINT64 ar0, am0, al0; UINT64 ar, am, al;
        lapic_tick_fidelity(&ar, &am, &al);
        if (!lapic_pic_path_live()) { a.i0_r = 0; a.i0_l = 0; a.i0_m = 0; }
        a.i0_r += ar - ar0; a.i0_m += am - am0; a.i0_l += al - al0; ar0 = ar; am0 = am; al0 = al; }
#ifndef _WIN32
    {   /* §kpit-floor (2027-01-01 Sango) — HV with the 8254 in the kernel: pic.c counts none of its edges, so §irq-keepup saw 0
         *   and could not fire.  Due = this tick's HV time ÷ the guest's period; short = what KVM's period floor cuts off, or due − injections (that statistic counts every vector
         *   and repeats, so it only errs towards «kept up»). */
        extern BOOLEAN pit_kirq_rate(UINT64 *asked_ns, UINT64 *run_ns); extern UINT64 kvm_backend_kstat(int which);
        static UINT64 j0; const UINT64 j = kvm_backend_kstat(2), inj = j - j0; j0 = j;
        UINT64 want_ns, run_ns;
        if (eng == VCPU_CPU_HV_ONLY && pit_kirq_rate(&want_ns, &run_ns)) {
            const UINT64 due = us(a.t_run + a.t_hdl) * 1000u / want_ns;
            const UINT64 got = us(a.t_run + a.t_hdl) * 1000u / run_ns;
            const UINT64 in = j && inj < got ? inj : got;
            hist_timer_rate((1000000000ull + want_ns / 2u) / want_ns);      /* §hist — the kernel has the 8254: its writes do not pass pit.c */
            a.i0_r += due; a.i0_l += due - in;
            a.i0_m += due - in;
            if (run_ns > want_ns && due >= 20u) a.i0_cut = 1000000000ull / want_ns;
        }
    }
#endif
    UINT64 busy = wall > a.t_halt ? wall - a.t_halt : 0;
#ifdef _WIN32
    {   /* §hyb-meter on Windows — the HV engine's guest computation, measured (perf's job on Linux): VP 0's own time this
         *   tick.  As «all» = the busy time, so dec_step's busy × guest ÷ all = that time (capped at busy). */
        UINT64 g_;
        if (whpx_guest_time(&g_)) {
            UINT64 gu = (g_ - g_wg0) / 10u, bu = us(busy);
            g_wg0 = g_;
            if (bu) { a.pf_all = bu; a.pf_guest = gu < bu ? gu : bu; }
        }
    }
#endif
    UINT64 xs   = 0;
    for (int i = 0; i < HYB_X_N; i++) xs += a.x[i];
    if (!g_mixed) dec_step(eng, &a, xs, us(busy), us(a.t_halt));   /* 엔진이 틱 중간에 바뀐 틱은 판정에 안 넣는다 */
    else          g_dec_eng = -1;
    rec_tick(eng, &a, us(busy), us(a.t_halt));                      /* §hyb-rec */
    sum_tick(&a, eng, now, wall);                                   /* §hyb-sum */
    acc_add(&g_pacc, &a);
    g_p_wall += wall;
    g_p_ms += g_tick_ms;
    if (g_p_ms >= (UINT64)g_hyb_meter) {
        if (g_meter_print) hyb_meter_print();
        else { memset(&g_pacc, 0, sizeof g_pacc); g_p_wall = 0; g_p_ms = 0; }   /* 묶음 줄은 진단 판만 — 장부만 비운다 */
    }
    g_eng0 = eng; g_mixed = FALSE;
}

static void hyb_meter_print(void)
{
    int    eng  = (int)vcpu_cpu();
    hyb_acc_t a = g_pacc;
    UINT64 wall = g_p_wall;
    memset(&g_pacc, 0, sizeof g_pacc); g_p_wall = 0; g_p_ms = 0;

    UINT64 busy = wall > a.t_halt ? wall - a.t_halt : 0;      /* HLT 대기를 뺀 시간 */
    UINT64 xs   = 0;
    for (int i = 0; i < HYB_X_N; i++) xs += a.x[i];
    UINT64 dev  = a.io1 + a.ios + a.mmr + a.mmw + a.mmb;
    UINT64 poll = a.poll_io + a.poll_mm;

    char tbuf[96] = "";                                         /* 폴링 상위 둘 */
    {   int b0 = -1, b1 = -1;
        for (int i = 0; i < HYB_PT; i++) {
            if (!g_pt_n[i]) continue;
            if (b0 < 0 || g_pt_n[i] > g_pt_n[b0]) { b1 = b0; b0 = i; }
            else if (b1 < 0 || g_pt_n[i] > g_pt_n[b1]) b1 = i;
        }
        int o = 0;
        if (b0 >= 0) o += snprintf(tbuf + o, sizeof tbuf - o, " top %s%x:%u", g_pt_kind[b0] ? "m" : "p", g_pt_addr[b0], g_pt_n[b0]);
        if (b1 >= 0) o += snprintf(tbuf + o, sizeof tbuf - o, " %s%x:%u", g_pt_kind[b1] ? "m" : "p", g_pt_addr[b1], g_pt_n[b1]);
        memset(g_pt_n, 0, sizeof g_pt_n);
    }
    char pbuf[128] = "";                                        /* 단일 IO 포트 상위 넷 */
    {   UINT32 bp[4] = {0}, bn[4] = {0};
        for (UINT32 p = 0; p < 65536; p++) {
            UINT32 n = g_port_n[p]; if (!n) continue;
            g_port_n[p] = 0;
            for (int k = 0; k < 4; k++) if (n > bn[k]) {
                for (int j = 3; j > k; j--) { bn[j] = bn[j-1]; bp[j] = bp[j-1]; }
                bn[k] = n; bp[k] = p; break; }
        }
        int o = 0;
        for (int k = 0; k < 4 && bn[k]; k++) o += snprintf(pbuf + o, sizeof pbuf - o, " %x:%u", bp[k], bn[k]);
    }
    char mbuf[160] = "";                                        /* MMIO 64 KB 칸 상위 넷 (읽기 수) */
    {   UINT32 bp[4] = {0}, bn[4] = {0}, br[4] = {0};
        for (UINT32 p = 0; p < 65536; p++) {
            UINT32 n = g_mm_n[p]; if (!n) continue;
            UINT32 r = g_mm_r[p];
            g_mm_n[p] = 0; g_mm_r[p] = 0;
            for (int k = 0; k < 4; k++) if (n > bn[k]) {
                for (int j = 3; j > k; j--) { bn[j] = bn[j-1]; bp[j] = bp[j-1]; br[j] = br[j-1]; }
                bn[k] = n; bp[k] = p; br[k] = r; break; }
        }
        int o = 0;
        for (int k = 0; k < 4 && bn[k]; k++) o += snprintf(mbuf + o, sizeof mbuf - o, " %x0000:%u(r%u)", bp[k], bn[k], br[k]);
    }
    char gbuf[160] = "";
    if (a.pf_all) {
        UINT64 da = a.pf_all, dg = a.pf_guest;
        /* 게스트 점유율 = 게스트 모드 사이클 / 이 스레드의 전체 사이클 (클럭이 흔들려도 비율은 그대로) */
        UINT64 permille = da ? dg * 1000 / da : 0;
        snprintf(gbuf, sizeof gbuf, " guest=%llu.%llu%%", (unsigned long long)(permille / 10), (unsigned long long)(permille % 10));
    }
    {   /* §icnt — JIT 이 실행한 게스트 명령 수 (JIT_ICNT=1 일 때만) · 줄마다 델타 */
        extern UINT64 g_jit_icnt; extern int g_icnt_on;
        static UINT64 i0; UINT64 i = g_jit_icnt; size_t l = strlen(gbuf);
        if (g_icnt_on) snprintf(gbuf + l, sizeof gbuf - l, " gi=%llu", (unsigned long long)(i - i0));
        i0 = i;
    }
#ifndef _WIN32
    {   /* §kexit-stat — KVM 이 센 exit 전부 (커널 안에서 끝난 것 포함) · NPT 폴트.  줄마다 델타 */
        extern UINT64 kvm_backend_kstat(int which);
        static UINT64 k0, p0; UINT64 k = kvm_backend_kstat(0), pf = kvm_backend_kstat(1);
        size_t l = strlen(gbuf);
        if (k) snprintf(gbuf + l, sizeof gbuf - l, " kx=%llu pf=%llu", (unsigned long long)(k - k0), (unsigned long long)(pf - p0));
        k0 = k; p0 = pf;
    }
#endif
    /* exit 한 번의 겉보기 비용 (µs×100) = (바쁜 시간 − KVM_RUN 안 시간 + KVM_RUN 안의 비게스트 몫은 perf 로) 은
     * 분석에서 한다 — 여기선 원재료만. */
    {   /* HYB_WATCH=<physical address, hex> — that guest dword each line (a guest's own clock or counter: the same
         *   value on both engines, so «where did the guest get to» can be compared — 11-27 Super Tetris's tick counter) */
        static INT64 wa = -2;
        if (wa == -2) { const char *e = getenv("HYB_WATCH"); wa = (e && *e) ? (INT64)strtoull(e, NULL, 16) : -1; }
        extern UINT8 *guest_mem_base;
        if (wa >= 0 && guest_mem_base) serial_printf("[hyb-meter] watch %x = %lu\n", (UINT64)wa, (UINT64)*(volatile UINT32 *)(guest_mem_base + wa));
    }
    {   /* HYB_PEEK=<physical address>[:<bytes>] (hex · ≤ 256) — those guest bytes on the 30th line (3 s in), once;
         *   «seg:off» as the address = the real-mode vector there (HYB_PEEK=iv8 → IVT[8]'s handler) */
        static int done; static UINT32 nline;
        const char *e = getenv("HYB_PEEK");
        extern UINT8 *guest_mem_base;
        if (e && *e && !done && ++nline >= 30 && guest_mem_base) {
            done = 1;
            UINT32 at, len = 128; const char *c = strchr(e, ':');
            if (!strncmp(e, "iv", 2)) { UINT32 v = (UINT32)strtoul(e + 2, NULL, 16); const UINT8 *iv = guest_mem_base + v * 4u;
                                        at = ((UINT32)(iv[2] | iv[3] << 8) << 4) + (UINT32)(iv[0] | iv[1] << 8);
                                        serial_printf("[hyb-meter] peek IVT[%x] = %x:%x\n", (UINT64)v, (UINT64)(iv[2] | iv[3] << 8), (UINT64)(iv[0] | iv[1] << 8)); }
            else at = (UINT32)strtoul(e, NULL, 16);
            if (c) len = (UINT32)strtoul(c + 1, NULL, 16); if (len > 256) len = 256;
            char hx[600]; int q = 0;
            for (UINT32 i = 0; i < len; i++) q += snprintf(hx + q, sizeof hx - q, "%02x", guest_mem_base[at + i]);
            serial_printf("[hyb-meter] peek %x: %a\n", (UINT64)at, hx);
        }
    }
    for (int d = 0; d < 2; d++) if (a.n_swd[d])
        serial_printf("[hyb-sw] → %a %lu 번 · 평균 %lu ns = SMM 검사 %lu · SMBASE %lu · 캐시 %lu · 엔진 세우기 %lu\n",
                      d ? "HV" : "JIT", a.n_swd[d],
                      us1k(a.t_swp[d][0] + a.t_swp[d][1] + a.t_swp[d][2] + a.t_swp[d][3]) / a.n_swd[d],
                      us1k(a.t_swp[d][0]) / a.n_swd[d], us1k(a.t_swp[d][1]) / a.n_swd[d], us1k(a.t_swp[d][2]) / a.n_swd[d], us1k(a.t_swp[d][3]) / a.n_swd[d]);
    if (a.n_dst)
        serial_printf("[hyb-dirty] 준비 %lu 번 · %lu µs (조회 호출 %lu · 조회 범위 %lu 쪽 · 찾은 쪽 %lu) · 알림 %lu µs (%lu 쪽)\n",
                      a.n_dst, us(a.t_dst), a.n_dq, a.n_dqpg, a.n_dfound, us(a.t_dcol), a.n_dirty);
    fx_print();
    serial_printf("[hyb-est] eng=%a 지금 %lums (HLT 포함) · 다른 엔진 추정 %lums = HLT + 계산 %lums + 장치 %lums · c_exit %lu ns\n",
                  vcpu_engine_name((vcpu_cpu_t)eng), g_est_cur / 1000, g_est_oth / 1000, g_est_cmp / 1000, g_est_dev / 1000, g_cexit_ns);
    g_est_cur = g_est_oth = g_est_cmp = g_est_dev = 0;
    serial_printf("[hyb-cb] eng=%a 장치 함수 %lu 번 %lu us (평균 %lu ns) · thunk %lu\n", vcpu_engine_name((vcpu_cpu_t)eng),
                  a.n_cb, us(a.t_cb), a.n_cb ? us(a.t_cb) * 1000u / a.n_cb : 0, (UINT64)(g_hyb_thunk_n[0] + g_hyb_thunk_n[1]));
    serial_printf("[hyb-meter] eng=%a%a wall=%lums busy=%lums run=%lums hdl=%lums halt=%lums xlt=%lums sw=%lu dirty=%lu/%lums"
                  " exits=%lu (io %lu mmio %lu hlt %lu intr %lu oth %lu) irq0=%lu lost %lu"
                  " slots=%lu/%lums dev=%lu (io %lu ios %lu mmr %lu mmw %lu mmb %lu) coal=%lu/%lu ports%a mm%a ram=%lu poll=%lu (io %lu mm %lu%a)%a R=%lu.%02lu want=%a\n",
                  vcpu_engine_name((vcpu_cpu_t)eng), (g_mixed || eng != g_eng0) ? "*" : "",
                  us(wall) / 1000, us(busy) / 1000, us(a.t_run) / 1000, us(a.t_hdl) / 1000, us(a.t_halt) / 1000, us(a.t_xlt) / 1000, a.n_sw, a.n_dirty, us(a.t_dirty) / 1000,
                  xs, a.x[HYB_X_IO], a.x[HYB_X_MMIO], a.x[HYB_X_HLT], a.x[HYB_X_INTR], a.x[HYB_X_OTHER], a.i0_r, a.i0_l,
                  a.n_slot, us(a.t_slot) / 1000, dev, a.io1, a.ios, a.mmr, a.mmw, a.mmb, a.mmc, a.ioc, pbuf, mbuf, a.mmx, poll, a.poll_io, a.poll_mm, tbuf, gbuf, g_last_r_x100 / 100, g_last_r_x100 % 100, g_dec_want ? "다른엔진" : "유지");
}

/* ★JIT 초기화 (jit_ensure) 맨 앞에서 부른다 — 장치 직행 썽크를 굽기 «전» 에 g_hyb_meter 가 서야 계측 판이 그것을 안 굽는다.
 *   vcpu_run 머리의 호출은 멱등한 뒷받침.  둘 다 vCPU 스레드다 (jitrr 의 t_jrr_vcpu 와 같은 자리). */
void hyb_meter_init(void)
{
    static BOOLEAN done;
    if (done) return;
    done = TRUE;
    g_hs_last_t = tsc_now();              /* §hist — the machine starts */
    const char *e = getenv("HYB_METER");
    int ms = (e && *e) ? atoi(e) : 0;
    if (ms <= 0 && vcpu_hybrid_boot()) ms = 1000;   /* HYBRID 는 계측 위에서 판정한다 */
    if (ms <= 0) return;
    hyb_meter_start(ms);
}
/* 계측 시작 — 부팅 (hyb_meter_init) 또는 Hybrid 라이브 켜기 (hyb_live_apply).  vCPU 스레드. */
static int     g_tick_tmr = -1;          /* 판정 틱 타이머 */
static int     g_force_tmr = -1;         /* §hyb-swcost 강제 전환 타이머 */
static void force_tick(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if (!g_hybrid_on || !g_force_us) return;
    int to = (vcpu_cpu() == VCPU_CPU_HV_ONLY) ? VCPU_CPU_JIT_ONLY : VCPU_CPU_HV_ONLY;
    if (to == VCPU_CPU_JIT_ONLY) g_n_hv2jit++; else g_n_jit2hv++;
    hs_note(to, HS_FORCED, 0, 0, 0, 0, 0);
    vcpu_cpu_request((vcpu_cpu_t)to);
}
static BOOLEAN g_pf_tried;
static void hyb_meter_start(int ms)
{
    if (g_hyb_meter) { dev_tap_set(DEV_TAP_HYB, TRUE); return; }
    t_hyb_vcpu = TRUE;
    {   const char *e = getenv("HYB_METER"); g_meter_print = (e && *e && atoi(e) > 0); g_hyb_cb_time = g_meter_print; }
    if (!g_pf_tried) {                    /* perf 계수기는 한 번만 연다 (끄고 다시 켜도 같은 fd) */
        g_pf_tried = TRUE;
        g_pf_all = perf_open(FALSE, -1);
        if (g_pf_all >= 0) {
            g_pf_guest = perf_open(TRUE, g_pf_all);
            if (g_pf_guest < 0) { close(g_pf_all); g_pf_all = -1; }
        }
#ifndef _WIN32
        if (g_pf_all < 0 && g_meter_print)
            serial_printf("[hyb-meter] perf 사이클 계수기를 못 엶 (perf_event_paranoid ≤ 1 필요) — 게스트 점유율 없이 보고\n");
#else
        {   UINT64 g_;
            if (!whpx_guest_time(&g_) && g_meter_print)
                serial_printf("[hyb-meter] WHPX VP 카운터 없음 (윈도우 1809 이전?) — HV 게스트 시간을 고정 c_exit 로 추정\n"); }
#endif
    }
    if (g_pf_all >= 0) (void)perf_read(&g_pf_all0, &g_pf_guest0);
#ifdef _WIN32
    (void)whpx_guest_time(&g_wg0);
#endif
    g_t0   = tsc_rdtsc();
    g_eng0 = (int)vcpu_cpu();
    dec_init();
    fx_init();
    {   const char *e_ = getenv("HYB_THUNK_PAGES"); g_hyb_thunk_pg_on = e_ && *e_ && *e_ != '0'; }
    g_hyb_tpr_gpa = vapic_tpr_gpa();            /* §hyb-tpr */
    g_hyb_meter = ms;
    if (g_hyb_hvt_rebuild) g_hyb_hvt_rebuild();     /* 켜지기 전의 매핑을 비트맵에 (그 뒤는 바뀌는 자리마다) */
    dev_tap_set(DEV_TAP_HYB, TRUE);             /* 장치 입구의 느린 갈래를 연다 (ioport.h) */
    memset(&g_acc, 0, sizeof g_acc); memset(&g_pacc, 0, sizeof g_pacc); g_p_wall = 0; g_p_ms = 0;
    g_tick_tmr = timer_register_bsp(hyb_meter_tick, NULL, g_tick_ms * 1000ull);
    {   /* §hyb-swcost — HYB_FORCE_MS=<n> | HYB_FORCE_US=<n>: measurement only — ignore the decision and switch engines every n
         *   (its own timer, not the 100 ms decision tick, so the interval can be a frame or less).  HYBRID only. */
        UINT64 f = knob("HYB_FORCE_US", 0); if (!f) f = knob("HYB_FORCE_MS", 0) * 1000u;
        g_force_us = g_hybrid_on ? f : 0;
        if (g_force_us) {
            g_force_tmr = timer_register_bsp(force_tick, NULL, g_force_us);
            serial_printf("[hybrid] 강제 전환 %lu µs 마다 (측정 전용 · 판정 끔)\n", g_force_us);
        }
    }
    if (g_meter_print) serial_printf("[hyb-meter] 켬 — %d ms 마다 (perf %a)\n", (INT64)ms, g_pf_all >= 0 ? "켬" : "없음");
}
/* 계측을 멈춘다 — Hybrid 끄기 (진단 판이 아닐 때).  g_hyb_meter = 0 이면 KVM_RUN · exit · 번역 · 비트맵 · 더티 갈고리가 모두 쉰다. */
static void hyb_meter_stop(void)
{
    if (!g_hyb_meter) return;
    if (g_tick_tmr >= 0) { timer_unregister(g_tick_tmr); g_tick_tmr = -1; }
    if (g_fx_tmr >= 0) { timer_unregister(g_fx_tmr); g_fx_tmr = -1; g_fx_tmr_lazy = FALSE; }
    if (g_force_tmr >= 0) { timer_unregister(g_force_tmr); g_force_tmr = -1; }
    dev_tap_set(DEV_TAP_HYB, FALSE);
    g_hyb_meter = 0;
}

/* 엔진이 구간 중간에 바뀌면 그 줄에 * 를 단다 — vcpu_cpu_set 이 부른다 */
void hyb_meter_engine_changed(void) {
    hs_switch((int)vcpu_cpu() == VCPU_CPU_JIT_ONLY ? VCPU_CPU_HV_ONLY : VCPU_CPU_JIT_ONLY);   /* §hist — called before the new engine is set */
    if (g_hyb_meter) g_mixed = TRUE;
    g_fx_eng = -1;
    if ((int)vcpu_cpu() != VCPU_CPU_JIT_ONLY) {
        fx_tmr_lazy(FALSE);                                          /* §fx-lazy — 지금 엔진을 떠나 JIT 로 간다 */
        fc_left_hv(tsc_rdtsc()); hf_left_hv(tsc_rdtsc());                                     /* §fx-futile-hv */
        /* ★§fx-openj (12-17) — JIT 창은 첫 1 ms 틱이 열기만 해서 «넘어온 직후» 가 안 재였다.  Cirrus Quake (프레임 2.5 ms) 는 JIT 이 크게 이기는
         *   화면 복사가 바로 거기라 이득이 안 보여 헛걸음으로 (191 번 중 184) → §fx-futile 문턱 ×16.  넘어오는 순간 연다.  `HYB_FX_OPENJ=0` = 예전. */
        static int oj = -1; if (oj < 0) oj = knob("HYB_FX_OPENJ", fx_dflt(1, 0, 1)) != 0;
        if (oj && g_fx_on && g_hybrid_on) fx_open(tsc_rdtsc(), VCPU_CPU_JIT_ONLY);
    }
    else fb_left_jit(tsc_rdtsc());                                   /* §fx-futile */
    if (g_fx_on) { fx_time_note();   /* vcpu_cpu_set 이 새 엔진을 적기 «전» 에 부른다 — 다음은 다른 쪽 */
    g_fx_teng = g_fx_teng == VCPU_CPU_JIT_ONLY ? VCPU_CPU_HV_ONLY : VCPU_CPU_JIT_ONLY; } }
