/* Guest CPU clock — the one rate the guest sees, and the time-stamp counter
 * derived from it.  Design: docs/cpu/DESIGN-GUEST-TSC.md.
 *
 * ★One fact, many consumers.  The core clock of the part the ini names decides
 * the guest TSC rate, the front-side bus speed (i440FX reg 0x51 straps), the
 * core:bus multiplier (EBL_CR_POWERON, MSR 0x2A) and the clock the POST screen
 * prints.  They are all read from here so they cannot disagree.
 *
 * ★Guest TSC = scale(host TSC) + offset, with scale() done in the SAME fixed
 * point KVM's hardware TSC scaling uses.  The JIT evaluates it directly; on the
 * hypervisor leg the CPU evaluates it natively, because the backend programs
 * KVM with the same ratio (KVM_SET_TSC_KHZ) and the same offset
 * (KVM_VCPU_TSC_OFFSET).  Both engines therefore return the same counter, and
 * neither needs to trap RDTSC.
 *
 * ★Pause-aware like tsc_now(): time the host spends in tsc_pause_begin/end
 * (UI pause, snapshot save/load) is removed from the guest's counter too.
 */
#ifndef GUEST_CPU_X86_CPU_CLOCK_H
#define GUEST_CPU_X86_CPU_CLOCK_H

#include <efi.h>

typedef struct {
    UINT32 mhz;        /* core clock, MHz (the part's marketing speed)        */
    UINT32 bus_khz;    /* front-side bus, kHz                                  */
    UINT8  multi_x2;   /* core:bus multiplier × 2  (3.5x → 7)                  */
} cpu_clock_t;

/* Pick the part.  `cpu_model` as in setup_cfg (0 = Pentium II Klamath,
 * 1 = Pentium Pro, 2 = 486DX2, 3 = Pentium 4 Northwood), `mhz` from the ini's cpu_mhz (0 = the model's default).
 * A speed that part never shipped at is refused loudly and replaced by the
 * default — every value here is one of 86Box's cpu_table rows, which is what
 * lets the oracle axis run the identical part. */
void cpu_clock_select(UINT8 cpu_model, UINT32 mhz);

/* The speeds `cpu_model` shipped at, ascending, into out[0..max) — the same parts
 * table cpu_clock_select validates against.  Returns the count. */
UINTN  cpu_clock_bins(UINT8 cpu_model, UINT32 *out, UINTN max);
/* The part's top bin — what cpu_mhz = 0 means. */
UINT32 cpu_clock_default_mhz(UINT8 cpu_model);
const cpu_clock_t *cpu_clock(void);

/* ★§pace-max (DESIGN-PACER §11) — «장부 사이클 → 게스트 시간 G» 환산의 클럭 (MHz).  JIT_PACE=5 에서는 조정기가 호스트
 * 처리량에 맞춰 움직이고, 그 밖에는 0 (= 모델 클럭 그대로).  청구 (CPU · 버스 ns → 사이클) 는 늘 모델 클럭이다 — 기계 전체가
 * 한 비율로 빨라진다.  게스트 TSC 의 기울기도 모델 클럭이다. */
extern volatile UINT32 g_pace_mhz;
/* §cpu-slow — CPU Speed 1/2 … 1/64 (`shift` 1 … 6): a part clocked down, whole MHz, rounded, never 0.  The pacer runs at it
 * and the UI prints it. */
static inline UINT32 cpu_clock_slowed(UINT32 mhz, UINT32 shift) { UINT32 m = (mhz + ((1u << shift) >> 1)) >> shift; return m ? m : 1u; }
static inline UINT32 cpu_pace_mhz(void) { UINT32 m = g_pace_mhz; return m ? m : cpu_clock()->mhz; }

/* ★§pace — 모델 CPU 에서 «시간이 곧 뜻» 인 명령(관용구) 하나가 드는 코어 사이클.  게스트가 그 명령의 반복 수로
 * 시간을 재는 자리(지연 계수 보정)에서 실행기가 모델 속도를 지키는 데 쓴다 — 표에 행을 더하면 항목이 는다.
 * 호스트 틱 = 사이클 × tsc_per_us ÷ mhz (게스트 TSC 와 같은 비율). */
typedef enum {
    CPU_PACE_LOOP = 0,     /* LOOP rel8 한 반복 (`loop $` 의 접기 — run.c §loop-self) */
    CPU_PACE_N
} cpu_pace_t;
UINT32 cpu_pace_cycles(cpu_pace_t item);

/* Guest time-stamp counter. */

/* Bind the counter to the backend's view of the host clock.  `host_khz` is the
 * rate of the host TSC as the backend knows it; `frac_bits` the fixed-point
 * width of its TSC ratio (0 = the backend cannot scale: the guest TSC then runs
 * at host rate on every engine, which keeps the engines consistent).  Sets the
 * counter to 0, as at power-on. */
void   gtsc_bind(UINT32 host_khz, UINT32 frac_bits);
UINT32 gtsc_khz(void);                   /* guest TSC rate actually in effect   */
UINT64 gtsc_ratio(void);                 /* fixed-point ratio, for the backend */

void   gtsc_continue_from(UINT64 hv_tsc);    /* §tsc-mono — HV → JIT: 게스트 TSC 가 뒤로 가지 않게 */
void   gtsc_follow_g(BOOLEAN on);          /* §pacer 2 안 — 게스트 TSC 가 G 를 따른다 */
UINT64 gtsc_read(void);                  /* RDTSC · RDMSR 0x10                 */
void   gtsc_write(UINT64 value);         /* WRMSR 0x10                         */

/* For the backend, just before it enters the guest natively: TRUE when the
 * offset it programmed is stale (a pause ended, the guest wrote the TSC), with
 * the new offset in *offset.  The caller programs it and calls gtsc_offset_set. */
BOOLEAN gtsc_offset_stale(UINT64 *offset);
void    gtsc_offset_set(void);

#endif /* GUEST_CPU_X86_CPU_CLOCK_H */
