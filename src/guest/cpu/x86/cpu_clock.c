/* Guest CPU clock and time-stamp counter — see cpu_clock.h and
 * docs/cpu/DESIGN-GUEST-TSC.md. */
#include "guest/cpu/x86/cpu_clock.h"
#include "tools/tsc.h"
#include "tools/gtime.h"
#include "tools/serial.h"

/* The parts, as 86Box's cpu_table.c lists them (rspeed / multi): the bus is
 * derived, never stated, exactly as 86Box derives cpu_busspeed.  Only the
 * speeds each part actually shipped at on a 60/66 MHz bus. */
typedef struct { UINT8 model; UINT32 mhz; UINT8 multi_x2; } part_t;
static const part_t g_parts[] = {
    /* Pentium Pro (cpu_model 1) */
    { 1, 150, 5 }, { 1, 166, 5 }, { 1, 180, 6 }, { 1, 200, 6 },
    /* Pentium II Klamath (cpu_model 0) */
    { 0, 233, 7 }, { 0, 266, 8 }, { 0, 300, 9 },
    /* Intel 486DX2 (cpu_model 2) — 86Box i486dx2: 40/50/66 at ×2 (bus 20/25/33) */
    { 2, 40, 4 }, { 2, 50, 4 }, { 2, 66, 4 },
    /* Pentium 4 Northwood B0 (cpu_model 3) — Intel spec update 249199-071, the 0F24h
     * 400 MHz-FSB parts (SL62P … SL65R): 1.80 / 2.00 / 2.20 / 2.40 GHz on a 100 MHz
     * quad-pumped bus — the only bus the i845 (DDR) MCH runs (298604-001).  No 86Box
     * row exists for this part (DESIGN-P4-CLASS §5 C6). */
    { 3, 1800, 36 }, { 3, 2000, 40 }, { 3, 2200, 44 }, { 3, 2400, 48 },
};
/* The top bin of each part — the machine this project models first is the best
 * PC of its day (user decision 2026-09-25: PII 300 / PPro 200). */
static UINT32 default_mhz(UINT8 model) { return model == 3 ? 2400u : model == 2 ? 66u : model == 1 ? 200u : 300u; }
static const char *part_name(UINT8 model)
{ return model == 3 ? "Pentium 4" : model == 2 ? "486DX2" : model == 1 ? "Pentium Pro" : "Pentium II"; }

static cpu_clock_t g_clock;
static UINT8       g_model;          /* cpu_model — §pace 표의 행 */

/* ★§pace 표 — [cpu_model][항목] 코어 사이클.
 *   LOOP: 86Box 의 P5 표는 `CYCLES(5)`(codegen_timing_pentium.c), P6 모델은 «복합 디코드 · ALU µop 5 개»
 *   (codegen_timing_p6.c `loop_op` — 사이클이 아니라 파이프라인 모델이 셈한다).  P6 값 6 은 그보다 느린 쪽의 근사다:
 *   게스트가 반복 수로 재는 보정(Win95 IOS)에서 위험한 것은 «빠를 때» 이고, 느리면 보정 계수가 작아질 뿐 실제 지연은
 *   같다. */
static const UINT8 g_pace[4][CPU_PACE_N] = {
    /* 0 Pentium II Klamath */ { 6 },
    /* 1 Pentium Pro        */ { 6 },
    /* 2 486DX2 — 86Box cpu/codegen_timing_486.c opcode table: E2 LOOP = CYCLES(6). */ { 6 },
    /* 3 Pentium 4 — no oracle axis has the part (§5 C6): the P6 value until a better source. */ { 6 },
};
UINT32 cpu_pace_cycles(cpu_pace_t item)
{
    return (g_model < 4u && (unsigned)item < CPU_PACE_N) ? g_pace[g_model][item] : 6u;
}

void cpu_clock_select(UINT8 cpu_model, UINT32 mhz)
{
    UINT32 want = mhz ? mhz : default_mhz(cpu_model);
    const part_t *p = NULL;
    for (UINTN i = 0; i < sizeof g_parts / sizeof g_parts[0]; i++)
        if (g_parts[i].model == cpu_model && g_parts[i].mhz == want) { p = &g_parts[i]; break; }
    if (!p) {
        serial_printf("[cpu-clock] ★ cpu_mhz=%d is not a speed this part shipped at — using %d MHz\n",
                      (INT64)want, (INT64)default_mhz(cpu_model));
        want = default_mhz(cpu_model);
        for (UINTN i = 0; i < sizeof g_parts / sizeof g_parts[0]; i++)
            if (g_parts[i].model == cpu_model && g_parts[i].mhz == want) { p = &g_parts[i]; break; }
    }
    g_model          = cpu_model;
    g_clock.mhz      = p->mhz;
    g_clock.multi_x2 = p->multi_x2;
    /* 200 MHz / 3 = 66.67 MHz: the part's clock is the rounded marketing value
     * of multi × 66.67, so derive the bus the same way 86Box does. */
    g_clock.bus_khz  = (UINT32)(((UINT64)p->mhz * 1000u * 2u) / p->multi_x2);
    serial_printf("[cpu-clock] %a %d MHz = %d.%d x %d kHz bus\n",
                  part_name(cpu_model), (INT64)g_clock.mhz,
                  (INT64)(p->multi_x2 / 2), (INT64)(p->multi_x2 & 1 ? 5 : 0),
                  (INT64)g_clock.bus_khz);
}

const cpu_clock_t *cpu_clock(void) { return &g_clock; }

UINTN cpu_clock_bins(UINT8 cpu_model, UINT32 *out, UINTN max)
{
    UINTN n = 0;
    for (UINTN i = 0; i < sizeof g_parts / sizeof g_parts[0] && n < max; i++)
        if (g_parts[i].model == cpu_model) out[n++] = g_parts[i].mhz;
    return n;
}

UINT32 cpu_clock_default_mhz(UINT8 cpu_model) { return default_mhz(cpu_model); }
volatile UINT32 g_pace_mhz;   /* §pace-max — 0 = 모델 클럭 */

/* ---- guest TSC ---------------------------------------------------------- */

static UINT32 g_host_khz;
static UINT32 g_frac;        /* 0 = no scaling (ratio 1)                         */
static UINT64 g_ratio;       /* guest/host in 0.frac fixed point                 */
static UINT64 g_off;         /* guest = scale(host) + g_off  (mod 2^64)          */
static UINT64 g_seen_pause;  /* tsc_pause_offset already folded into g_off       */
static UINT32 g_gen, g_set_gen;

static UINT64 scale(UINT64 h)
{
    if (!g_frac) return h;
    return (UINT64)(((unsigned __int128)h * g_ratio) >> g_frac);
}

/* Fold pauses that ended since the last look into the offset.  guest(h) =
 * scale(h) - scale(d) + off stays >= the value read before the pause (scale is
 * floor-monotonic), so the counter never runs backwards across a pause. */
static void catch_up(void)
{
    UINT64 p = tsc_pause_offset;
    if (p == g_seen_pause) return;
    g_off -= scale(p - g_seen_pause);
    g_seen_pause = p;
    g_gen++;
}

/* The host instant the guest is at: frozen at the pause start while paused. */
static UINT64 host_now(void) { return tsc_paused ? tsc_pause_start : tsc_rdtsc(); }

void gtsc_bind(UINT32 host_khz, UINT32 frac_bits)
{
    g_host_khz = host_khz;
    g_frac     = frac_bits;
    g_ratio    = frac_bits
        ? (UINT64)((((unsigned __int128)1 << frac_bits) * g_clock.mhz * 1000u) / host_khz)
        : 1;
    g_seen_pause = tsc_pause_offset;
    g_off = 0 - scale(host_now());      /* 0 at power-on */
    g_gen++;
    serial_printf("[gtsc] guest TSC %d kHz (host %d kHz, %a)\n", (INT64)gtsc_khz(),
                  (INT64)host_khz, frac_bits ? "scaled" : "★ NOT scaled — host rate on every engine");
}

UINT32 gtsc_khz(void)   { return g_frac ? g_clock.mhz * 1000u : g_host_khz; }
UINT64 gtsc_ratio(void) { return g_ratio; }

/* §pacer 2 안 (DESIGN-PACER §9.2) — 켜지면 게스트 TSC 는 G(장부)를 따른다: guest = scale(G) + g_goff.  G 는 이미 정지를
 * 뺀 시계라 catch_up 이 필요 없다.  켜는 순간의 값에서 이어지게 오프셋을 잡는다. */
static BOOLEAN g_follow_g;
static UINT64  g_goff;

UINT64 gtsc_read(void)
{
    if (g_follow_g) return scale(guest_now()) + g_goff;
    catch_up();
    return scale(host_now()) + g_off;
}

void gtsc_write(UINT64 value)
{
    if (g_follow_g) { g_goff = value - scale(guest_now()); g_gen++; return; }
    catch_up();
    g_off = value - scale(host_now());
    g_gen++;
}

void gtsc_follow_g(BOOLEAN on)
{
    UINT64 v = gtsc_read();          /* 바꾸기 전 원천의 지금 값 */
    if (on) g_goff = v - scale(guest_now());
    g_follow_g = on;
}

/* §turbo — VM 으로 넘어가는 명령의 하드웨어 RDTSC 는 g_off 를 쓴다.  평상시엔 G 와 빚 상한 안이지만 터보 중·뒤에는 G 가 수 초 앞서
 * 있어 TSC 가 뒤로 간다 — 진입 전에 G 의 값으로 맞춘다 (100 µs 넘게 어긋났을 때만: 진입마다 ioctl 을 내지 않게). */
void gtsc_hv_realign(void)
{
    if (!g_follow_g) return;          /* §audio-lag-debt — 평상시에도: G 는 W 보다 빚 상한 (한 프레임) 까지 뒤처져 TSC 가 뒤로 갈 수 있다 */
    catch_up();
    {   const UINT64 v = gtsc_read(), cur = scale(host_now()) + g_off;
        const INT64 d = (INT64)(v - cur);
        /* ★§tsc-mono (11-30) — HV 쪽이 JIT 쪽 (G) 보다 뒤면 (d > 0) 문턱 없이 맞춘다: 그대로 들어가면 게스트 TSC 가 뒤로 간다.
         *   앞서 있으면 (d < 0) 앞으로 뛰는 것이라 해가 없다 — 100 µs 넘을 때만 (진입마다 ioctl 을 내지 않게). */
        if (d <= 0 && (UINT64)(-d) <= (UINT64)gtsc_khz() / 10u) return;
        g_off = v - scale(host_now());
        g_gen++; }
}

/* ★§tsc-mono (11-30) — HV → JIT 전환: KVM 이 마지막으로 낸 게스트 TSC (hv) 보다 JIT 쪽 (G 를 따르는 값) 이 뒤면 이어 붙인다.
 *   HYBRID 의 G 는 벽시계를 조금 늦게 따라가 (장부 · 정지 접기) 전환마다 0.1–8 µs 뒤로 갔다 — 실기 TSC 는 절대 뒤로 안 간다. */
void gtsc_continue_from(UINT64 hv)
{
    const UINT64 cur = gtsc_read();
    if ((INT64)(hv - cur) <= 0) return;
    if (g_follow_g) g_goff += hv - cur;
    else { catch_up(); g_off += hv - cur; }
    g_gen++;
}

BOOLEAN gtsc_offset_stale(UINT64 *offset)
{
    catch_up();
    if (g_gen == g_set_gen) return FALSE;
    *offset = g_off;
    return TRUE;
}

void gtsc_offset_set(void) { g_set_gen = g_gen; }
