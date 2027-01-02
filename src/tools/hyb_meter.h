/*
 * §hyb-meter — HYBRID 0 단계 계측 (docs/cpu/DESIGN-HYBRID.md §5).
 *
 * 전환은 하지 않는다.  두 엔진이 같은 장부로 «한 구간에 무엇을 했나» 를 적는다 — 이 데이터로 HYBRID 의 판정
 * 모델 (HV 의 exit 오버헤드 비율 f 와, JIT 이 본 장치 접근 × exit 비용) 이 «어느 엔진이 빠른가» 를 맞히는지 본다.
 *
 * 노브: HYB_METER=<ms> (없거나 0 = 끔) — 그 간격마다 `[hyb-meter]` 한 줄.
 * 끈 판의 비용: JIT 의 뜨거운 장치 입구 (ioport_dispatch · region_read/write) 는 0 — 기존 dev-stat 문 (g_dev_tap) 에 얹혀
 *   분기가 늘지 않는다.  HV exit · KVM_RUN · HLT 자리는 전역 하나 읽고 분기 하나 (exit 왕복 µs 대비 무시) .
 *
 * 세는 것 (vCPU 스레드만 — t_hyb_vcpu):
 *   - 장치 접근 (두 엔진 공통 입구 ioport_dispatch · mmio_try_access) — 단일 IO · 문자열 IO 원소 · MMIO 읽기/쓰기
 *   - 폴링으로 보이는 접근 — 바로 앞 장치 접근과 (종류 · 주소 · 크기 · 읽은 값) 이 같은 «읽기»
 *   - HV exit (사유별) · KVM_RUN 안 시간 · exit 핸들러 시간 · HLT 대기 시간 (두 엔진)
 *   - (perf 가 열리면) vCPU 스레드의 전체 사이클 · 게스트 모드 사이클 → 게스트 점유율
 */
#pragma once
#include <efi.h>

extern int g_hyb_meter;                 /* 0 = 끔 · 아니면 보고 간격 ms */
extern __thread BOOLEAN t_hyb_vcpu;     /* 이 스레드가 vCPU 인가 */

enum { HYB_DEV_IO = 0, HYB_DEV_MMIO = 1 };
enum { HYB_X_IO = 0, HYB_X_MMIO, HYB_X_HLT, HYB_X_INTR, HYB_X_OTHER, HYB_X_N };

void hyb_meter_init(void);              /* vCPU 스레드에서 한 번 (두 번째부터 무시) */
BOOLEAN hyb_hybrid_can_enable(void);    /* Setup ▶ Engine — Hybrid 로 라이브 전환이 되는 판인가 */
void    hyb_hybrid_set(BOOLEAN on);     /* 판정대로 전환 켬 · 끔 — 요청 (아무 스레드) · 적용은 vCPU 루프 머리 (hyb_live_apply) */
int     hyb_live_pending(void);         /* −1 = 없음 */
void    hyb_live_apply(void);
BOOLEAN hyb_hybrid_on(void);
void    hyb_post_begin(BOOLEAN power_on); /* §post-jit — a Hybrid machine whose BIOS must start on the JIT */
void    hyb_post_end(const char *why);
BOOLEAN hyb_post_jit(void);
void hyb_meter_dev_slow(UINT8 kind, UINT32 addr, UINT8 size, BOOLEAN is_read, UINT32 val, BOOLEAN is_str);
void hyb_meter_exit_slow(int cls, UINT64 handler_tsc);
void hyb_meter_bulk(UINT32 elems);
void hyb_meter_bulk_coal(UINT32 elems);
/* «HV 였다면 이 MMIO 접근이 exit 인가» — KVM 백엔드가 건다 (kvm.c kvm_hv_would_trap).  NULL 이면 다 exit 으로 본다.
 *   JIT 은 HV 가 RAM 으로 매핑하는 영역 (LFB 등) 도 장치 콜백으로 처리하므로, 이것 없이 세면 «HV 였다면» 이 부풀려진다. */
extern BOOLEAN (*g_hv_would_trap)(UINT64 gpa, BOOLEAN is_write);
/* ★HV 트랩 비트맵 (§hyb-hvt) — 4 GB 를 4 KB 페이지로: [0] = HV 가 이 페이지 «읽기» 를 트랩 · [1] = «쓰기» 를 트랩.
 *   KVM 백엔드가 매핑을 바꾸는 자리 (kvm_set_page_perm · kvm_remap_page · kvm_map_region · kvm_region_hole_note) 에서 고친다 —
 *   계측 판에서만 (g_hyb_meter) · 계측이 켜질 때 통째로 다시 만든다 (hyb_hvt_rebuild).  일반 판은 안 만진다.
 *   JIT 장치 직행 썽크는 계측 판에서만 «gpa → 비트 → 맞으면 inc [g_hyb_thunk_n[rw]]» 를 굽는다 (jit_emit_dev_thunk · C 호출 없음). */
#define HYB_HVT_PAGES (1u << 20)
extern UINT32 g_hyb_hvt[2][HYB_HVT_PAGES / 32u];
extern UINT64 g_hyb_thunk_n[2];
extern UINT32 g_hyb_thunk_pg[HYB_HVT_PAGES];   /* HYB_THUNK_PAGES=1 (진단) — 썽크가 «HV 였다면 exit» 로 센 접근의 페이지별 수 */
extern BOOLEAN g_hyb_thunk_pg_on;
extern volatile UINT32 g_hyb_tpr_gpa;   /* §hyb-tpr — 썽크가 안 셀 TPR dword (vapic_tpr_gpa · 계측 틱마다) */
extern UINT32 g_hyb_hvc[HYB_HVT_PAGES / 32u];   /* §hv-coalesce */
extern UINT64 g_hyb_thunk_c;
extern void (*g_hyb_hvt_rebuild)(void);    /* KVM 백엔드가 건다 */
static inline BOOLEAN hyb_hvt_traps(UINT32 gpa, BOOLEAN wr)
{
    UINT32 pn = gpa >> 12;
    return (g_hyb_hvt[wr ? 1 : 0][pn >> 5] >> (pn & 31u)) & 1u;
}
static inline BOOLEAN hyb_hvc_page(UINT32 gpa)   /* §hv-coalesce — HV 에서 이 페이지의 쓰기는 링 */
{
    UINT32 pn = gpa >> 12;
    return (g_hyb_hvc[pn >> 5] >> (pn & 31u)) & 1u;
}
static inline BOOLEAN hyb_thunk_countable(void)   /* abs32 로 짚을 수 있나 (비트맵 · 계수기) */
{
    return (UINT64)(UINTN)&g_hyb_thunk_n[1] < 0x7FFFFFFFull && (UINT64)(UINTN)&g_hyb_hvt[1][HYB_HVT_PAGES / 32u - 1u] < 0x7FFFFFFFull
        && (UINT64)(UINTN)&g_hyb_thunk_c < 0x7FFFFFFFull && (UINT64)(UINTN)&g_hyb_hvc[HYB_HVT_PAGES / 32u - 1u] < 0x7FFFFFFFull
        && (UINT64)(UINTN)&g_hyb_thunk_pg[HYB_HVT_PAGES - 1u] < 0x7FFFFFFFull && (UINT64)(UINTN)&g_hyb_tpr_gpa < 0x7FFFFFFFull;
}      /* 장치 벌크 쓰기 런 (JIT 의 REP 문자열 → MMIO) — 원소 수 */
void hyb_meter_add_run(UINT64 tsc);
void hyb_meter_add_hdl(UINT64 tsc);
void hyb_meter_add_cb(UINT64 tsc);
extern BOOLEAN g_hyb_cb_time;   /* §fx-share — 장치 함수의 시간을 재나: [hyb-cb] 줄을 찍는 진단 판 (HYB_METER) 만.  판정은 안 쓰는데 접근마다 TSC 두 번이었다 (12-31) */
void hyb_meter_note_simd(UINT64 tsc);   /* §simd-cost — kvm_simd_mmio 한 번 */
void hyb_meter_note_slots(UINT64 tsc);  /* KVM 슬롯 다시 짜기 (진입 전) */     /* KVM_RUN ioctl 안 */
void hyb_meter_add_halt(UINT64 tsc);    /* HLT 대기 (HV 파크 · JIT 파크) */
void hyb_meter_add_xlate(UINT64 tsc);   /* JIT 번역 시간 */
void hyb_meter_note_dirty(UINT64 pages, UINT64 tsc);
void hyb_meter_note_dirty_stage(UINT64 tsc);                           /* §dl-split — 준비 시간 (run.c jit_step) */
void hyb_meter_note_dirty_query(UINT64 calls, UINT64 pages, UINT64 found);   /* §dl-split — 준비 한 번의 조회 내역 (백엔드) */   /* §hyb-dirty — JIT 진입이 처리한 HV 더티 페이지 */
/* 엔진 전환 동작 시간 (vcpu_cpu_apply_request) · parts = 단계별 (SMM 검사 · SMBASE · 캐시 · 엔진 세우기) — §hyb-swcost */
void hyb_meter_note_switch(int to, UINT64 tsc, const UINT64 parts[4]);
void hyb_meter_note_align_wait(UINT64 tsc);                           /* §rt-align — JIT → HV 가 §kirq-align 으로 미뤄진 TSC (vcpu.c) */

static inline void hyb_meter_exit(int cls, UINT64 handler_tsc)
{
    if (__builtin_expect(g_hyb_meter != 0, 0))
        hyb_meter_exit_slow(cls, handler_tsc);
}

/* §hist — engine switches (why · numbers) and the 0.1 s load record, kept all the time.  put = one line (ASCII, no newline).
 *   The guest is stopped or ending.  Console `hist` · the freeze bundle · the log at the end of a run. */
void    hyb_hist_engine(void (*put)(const char *), UINT32 max);
void    hyb_hist_sum(void (*put)(const char *));
void    hyb_hist_load(void (*put)(const char *), UINT32 max);
BOOLEAN hyb_hist_save(const char *path);       /* everything kept, a text file under META */
void    hyb_rec_dump(const char *why);         /* to the log, once: the end of a run */
void    hyb_rec_dump_died(const char *why);    /* … that broke: a longer tail */
