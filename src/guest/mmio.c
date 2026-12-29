/*
 * mmio.c — Memory-Mapped I/O dispatch framework.
 *
 * Dispatches EPT/NPT violations to device-registered callbacks.
 * Regions are dynamically registered/unregistered as devices enter
 * and leave modes that require memory access trapping.
 *
 * Layer 2 (docs/device/DESIGN-MMIO-EMULATION.md): the trapped instruction is
 * decoded via insn_decode so callbacks receive a real width and the
 * value source / destination matches the instruction (reg vs imm vs
 * AX-via-moffs).  String ops (STOS / LODS / MOVS, with or without REP)
 * run in a REP-aware loop that processes up to MMIO_STRING_REP_MAX
 * iterations per exit; AND/OR/XOR mem,reg go through a read-modify-write
 * path, and CMP mem,reg / reg,mem through a read-only one.  Anything the
 * decoder marks unsupported is logged (log_unsupported) and returned as
 * unhandled.
 */

#include <stdlib.h>                 /* calloc */
#include "tools/hyb_meter.h"           /* §hyb-meter */
#include "guest/ioport.h"   /* g_dev_stat */
#include "guest/mmio.h"
#include "guest/cpu/x86/cpu_clock.h"   /* §pacer — 버스 ns → 모델 사이클 */
#include "guest/command.h"
#include "guest/insn_decode.h"
#include "tools/serial.h"
#include "tools/tsc.h"
#include "guest/debug/jitrr.h"

/* i440FX PAM registers all 13 legacy-ROM subregions (16-KB each across
 * 0xC0000-0xFFFFF) as MMIO in attr=00 at POR, plus VGA (0xA0000) and
 * room for future devices.
 * ★48, not 24 (2026-11-20, §dual-head): a second video card brings its own set
 * (legacy windows, B window, LFB pace, MMIO windows, the Cirrus BLT windows and
 * stream trap), and 24 ran out — the Cirrus primary's LFB stream trap then failed
 * to register, its CPU-fed blit took its source bytes straight to VRAM and the
 * engine stayed BUSY forever (Win98 hung in the display driver). */
#define MMIO_MAX_REGIONS  48

/* §handle-gen — a handle is (generation << MMIO_SLOT_BITS) | slot, not a bare
 * slot index, and `mmio_unregister` refuses one whose generation no longer
 * matches the slot's.  Two properties come out of that, and both are the
 * difference between a log line and a silently wrong machine:
 *
 *   · A STALE handle is inert.  Slots are reused (`mmio_register` takes the
 *     lowest free one), so a holder that lets its handle outlive its region —
 *     a device restoring a snapshot, a load path tearing down the machine it
 *     replaces — used to unregister whatever moved in afterwards.  MEASURED
 *     twice: the 2026-08-08 region leak (§load-mmio-teardown) and the
 *     2026-08-17 S3 B-window theft (§mmio-sentinel, vga_regs.c), where the
 *     window ended up owned by nobody and guest text writes fell through to
 *     the card's linear alias with no screen and no complaint.
 *   · 0 IS NO LONGER A VALID HANDLE (generations start at 1).  A zero-init
 *     struct field therefore reads as "not registered" by construction rather
 *     than as a claim on slot 0 — which is exactly how the second incident
 *     got in.
 *
 * Diagnostics that want the slot (to compare against `mmio_region_index`, i.e.
 * "who wins this GPA") go through `mmio_handle_slot`. */
#define MMIO_SLOT_BITS  6
#define MMIO_SLOT_MASK  ((1 << MMIO_SLOT_BITS) - 1)
_Static_assert(MMIO_MAX_REGIONS <= (MMIO_SLOT_MASK + 1),
               "MMIO slot field too narrow for MMIO_MAX_REGIONS");

typedef struct {
    UINT64        base;
    UINT64        end;       /* base + size - 1 (inclusive) */
    mmio_read_fn  read;
    mmio_write_fn write;
    mmio_write_bulk_fn write_bulk;   /* §mmio-bulk — 선택. NULL = 없음 */
    BOOLEAN       active;
    UINT32        gen;       /* §handle-gen — bumped on every (re)claim, never 0 */
    UINT32        delta;     /* 콜백이 받는 내부 주소 = gpa + delta (mmio.h — 디코더가 한 번 센다) */
    void         *ctx;       /* 콜백의 첫 인자 — 장치 인스턴스 */
    UINT16        cyc[2][3]; /* §pacer — 접근 한 번의 모델 사이클 [읽기·쓰기][1·2·4 B] (mmio_set_ctx_bus_ns) */
    UINT8        *direct;    /* §vram-direct — 콜백이 «이 메모리에 그대로 읽고 쓰기» 뿐인 영역 (NULL = 진짜 장치) */
    UINT32        direct_mask;   /* 내부 주소 (gpa + delta) 의 마스크 */
    const UINT8  *over_lo, *over_hi;   /* §win-pace — [lo, hi) 호스트 백킹에 «직접 사상된» 페이지에서도 이 영역이 이긴다 (NULL = 보통 영역) */
    BOOLEAN     (*decode)(void);       /* §dual-head — FALSE 면 이 영역은 없는 것 (그 카드가 메모리를 디코드 안 함).  NULL = 늘 있음 */
    UINT8         rank;                /* §dual-head — 술어 영역끼리 겹치면 작은 rank (주 카드 0) 가 이긴다 */
    BOOLEAN       cpu_local;           /* §cpu-local — CPU 안의 창 (LAPIC): 버스의 어떤 영역과 겹쳐도 이긴다 */
} mmio_region_t;

static mmio_region_t regions[MMIO_MAX_REGIONS];
static int           g_cpu_local_n;   /* §cpu-local — 활성 cpu_local 영역 수 (0 이면 검사 안 함) */
_Static_assert(__builtin_offsetof(mmio_region_t, read)  == MMIO_REGION_READ_OFF,  "§dev-direct: read 칸 변위");
_Static_assert(__builtin_offsetof(mmio_region_t, write) == MMIO_REGION_WRITE_OFF, "§dev-direct: write 칸 변위");
_Static_assert(__builtin_offsetof(mmio_region_t, delta) == MMIO_REGION_DELTA_OFF, "§dev-direct: delta 칸 변위");
_Static_assert(__builtin_offsetof(mmio_region_t, ctx)   == MMIO_REGION_CTX_OFF,   "§dev-direct: ctx 칸 변위");
_Static_assert(__builtin_offsetof(mmio_region_t, cyc)   == MMIO_REGION_CYC_OFF,   "§pacer: cyc 칸 변위");
_Static_assert(__builtin_offsetof(mmio_region_t, direct) == MMIO_REGION_DIRECT_OFF, "§vram-direct: direct 칸 변위");
_Static_assert(__builtin_offsetof(mmio_region_t, direct_mask) == MMIO_REGION_DMASK_OFF, "§vram-direct: mask 칸 변위");

/* ★§pacer — 장치 문맥별 버스 시간 (ns) → 영역의 사이클.  등록은 드물고 문맥은 몇 개뿐이라 작은 표로 충분하다. */
void (*g_mmio_pace_hook)(UINT32 cycles);
#define MMIO_BUS_CTX_MAX 8
static struct { void *ctx; UINT16 ns[2][3]; } g_bus_ns[MMIO_BUS_CTX_MAX];
static inline UINT32 mmio_wi(UINT32 size) { return size >= 4u ? 2u : size >= 2u ? 1u : 0u; }
static void region_fill_cyc(mmio_region_t *r)
{
    UINT32 mhz = cpu_clock()->mhz, i, d, w;
    for (d = 0; d < 2u; d++) for (w = 0; w < 3u; w++) r->cyc[d][w] = 0;
    for (i = 0; i < MMIO_BUS_CTX_MAX; i++)
        if (g_bus_ns[i].ctx && g_bus_ns[i].ctx == r->ctx)
            for (d = 0; d < 2u; d++) for (w = 0; w < 3u; w++)
                r->cyc[d][w] = (UINT16)(((UINT32)g_bus_ns[i].ns[d][w] * mhz + 999u) / 1000u);
}
void mmio_set_ctx_bus_ns(void *ctx, const UINT16 rd_ns[3], const UINT16 wr_ns[3])
{
    UINT32 i, w, slot = MMIO_BUS_CTX_MAX;
    for (i = 0; i < MMIO_BUS_CTX_MAX; i++)
        if (g_bus_ns[i].ctx == ctx || (!g_bus_ns[i].ctx && slot == MMIO_BUS_CTX_MAX)) { slot = i; if (g_bus_ns[i].ctx == ctx) break; }
    if (slot == MMIO_BUS_CTX_MAX) { serial_printf("[mmio] ★버스 시간 표가 찼다 — 등록 무시\n"); return; }
    g_bus_ns[slot].ctx = ctx;
    for (w = 0; w < 3u; w++) { g_bus_ns[slot].ns[0][w] = rd_ns[w]; g_bus_ns[slot].ns[1][w] = wr_ns[w]; }
    for (i = 0; i < MMIO_MAX_REGIONS; i++)            /* 이미 등록된 영역도 */
        if (regions[i].active && regions[i].ctx == ctx) region_fill_cyc(&regions[i]);
}

/* §dev-stat (JIT_STATS=dev) — 영역별 접근 수 [영역][R/W] 와 벌크 쓰기(호출 수 · 바이트).  모든 엔진(JIT·HV)의 장치
 * 접근이 아래 두 입구를 지난다.  꺼져 있으면 예측되는 분기 하나. */
static UINT64 g_mmio_n[MMIO_MAX_REGIONS + 1][2], g_mmio_bulk_n, g_mmio_bulk_bytes;
void mmio_dev_totals(UINT64 *w, UINT64 *bulk)   /* §s3-cmd-log — 누적 MMIO 쓰기 수 · 벌크 바이트 (JIT_STATS=dev 일 때만 센다) */
{
    UINT64 t = 0;
    for (UINTN k = 0; k <= MMIO_MAX_REGIONS; k++) t += g_mmio_n[k][1];
    *w = t; *bulk = g_mmio_bulk_bytes;
}
/* §dev-stat-time — 영역별 콜백 «호스트» 시간 (TSC) [영역][R/W].  장치가 콜백 안에서 하는 일(동기 BLT 등)이 어느 영역에
 *   몰렸나를 본다 — 접근 «수» 만으로는 「한 번이 비싼」 자리를 못 가른다. */
static UINT64 g_mmio_tsc[MMIO_MAX_REGIONS + 1][2];
/* 칸 번호 — `mmio_region_pseudo` 영역(§smc-guard 코드 페이지 직행 등)은 `regions[]` 밖에 있어 맨 끝 칸 하나에 모은다. */
static inline UINTN mmio_stat_slot(const mmio_region_t *r)
{
    UINTN i = (UINTN)(r - regions);
    return (r >= regions && i < MMIO_MAX_REGIONS) ? i : MMIO_MAX_REGIONS;
}

/* 장치 영역 읽기의 입구 한 벌 — JIT_RECORD/REPLAY 가 게스트가 본 값을 적거나 덮는다
 * (jitrr.h).  이 파일의 읽기 자리는 전부 이것을 부른다. */
static inline UINT32 region_read(const mmio_region_t *r, UINT32 gpa, UINT32 size)
{
    if (g_mmio_pace_hook && r->cyc[0][mmio_wi(size)]) g_mmio_pace_hook(r->cyc[0][mmio_wi(size)]);   /* §pacer */
    UINT32 v;
    if (__builtin_expect(g_dev_tap, 0)) {
        if (g_dev_stat) {
            UINTN k = mmio_stat_slot(r); UINT64 t0 = tsc_rdtsc();
            g_mmio_n[k][0]++;
            v = r->read(r->ctx, gpa + r->delta, size);
            g_mmio_tsc[k][0] += tsc_rdtsc() - t0;
        } else if ((g_dev_tap & DEV_TAP_HYB) && t_hyb_vcpu) {   /* §fx-share */
            UINT64 t0 = tsc_rdtsc(); v = r->read(r->ctx, gpa + r->delta, size); hyb_meter_add_cb(tsc_rdtsc() - t0);
        } else
            v = r->read(r->ctx, gpa + r->delta, size);
        if ((g_dev_tap & DEV_TAP_HYB) && t_hyb_vcpu)        /* §hyb-meter — 읽기의 입구 한 벌 (값은 기록/재생 덮기 «전») */
            hyb_meter_dev_slow(HYB_DEV_MMIO, gpa, (UINT8)size, TRUE, v, FALSE);
    } else
        v = r->read(r->ctx, gpa + r->delta, size);
    if (__builtin_expect(g_jrr_mode != JRR_OFF, 0) && t_jrr_vcpu) jrr_mmio(gpa, (UINT8)size, &v);
    return v;
}
/* 쓰기의 입구 한 벌 — 이 파일의 쓰기 자리는 전부 이것을 부른다. */
static inline void region_write(const mmio_region_t *r, UINT32 gpa, UINT32 val, UINT32 size)
{
    if (!r->cpu_local && (gpa < 0xFEC00000u || gpa >= 0xFF000000u)) g_vram_ugen++;   /* §vbe-dirty — 장치 쓰기 (LAPIC · IOAPIC · HPET 밖) */
    if (g_mmio_pace_hook && r->cyc[1][mmio_wi(size)]) g_mmio_pace_hook(r->cyc[1][mmio_wi(size)]);   /* §pacer */
    if (__builtin_expect(g_dev_tap, 0)) {
        if (g_dev_stat) {
            UINTN k = mmio_stat_slot(r); UINT64 t0 = tsc_rdtsc();
            g_mmio_n[k][1]++;
            r->write(r->ctx, gpa + r->delta, val, size);
            g_mmio_tsc[k][1] += tsc_rdtsc() - t0;
        } else if ((g_dev_tap & DEV_TAP_HYB) && t_hyb_vcpu) {   /* §fx-share */
            UINT64 t0 = tsc_rdtsc(); r->write(r->ctx, gpa + r->delta, val, size); hyb_meter_add_cb(tsc_rdtsc() - t0);
        } else
            r->write(r->ctx, gpa + r->delta, val, size);
        if ((g_dev_tap & DEV_TAP_HYB) && t_hyb_vcpu)        /* §hyb-meter — 쓰기의 입구 한 벌 */
            hyb_meter_dev_slow(HYB_DEV_MMIO, gpa, (UINT8)size, FALSE, val, FALSE);
    } else
        r->write(r->ctx, gpa + r->delta, val, size);
}

/* O(1) MMIO pre-filter (page-membership bitmap) --------------------------------
 * region_for was a 24-entry linear scan run on EVERY JIT memory operand
 * (mmio_is_mmio in lmem_get/lmem_put), so a plain-RAM access — the ~99% case,
 * stack/data — paid 24 base/end compares before concluding "RAM".  The profiler
 * (handler reg-vs-mem split) isolated this per-access machinery as the dominant
 * operand cost (paged AND unpaged alike, so it is not the page walk).
 *
 * The bitmap records, at 4KB-page granularity over the 32-bit guest-physical
 * space, whether a page OVERLAPS any active region.  Clear ⇒ no region covers it
 * ⇒ RAM (return NULL with no loop).  Set ⇒ maybe MMIO ⇒ run the exact original
 * loop (which also applies the dynamic W-overlay rule).  So the bitmap is a pure
 * superset filter: behaviour is byte-identical, only the RAM fast path is O(1).
 * It encodes STATIC region membership only (not the SMM W-overlay, which stays
 * inside the loop), so it changes solely on register/unregister — rebuilt there. */
#define MMIO_PM_PAGES (1u << 20)               /* 4 GiB / 4 KiB — covers 32-bit phys */
static UINT8 g_mmio_pm[MMIO_PM_PAGES / 8];     /* 128 KiB; bit set = page overlaps a region */

static inline BOOLEAN mmio_pm_test(UINT64 gpa)
{
    UINT32 pg = (UINT32)(gpa >> 12);
    if (gpa >= ((UINT64)MMIO_PM_PAGES << 12)) return TRUE;   /* above the map: take slow path */
    return (g_mmio_pm[pg >> 3] >> (pg & 7)) & 1u;
}

void tlb_flush_gpa_range(UINT64 base, UINT64 size);   /* jit/mmu.c — §fast: 등록/해제된 영역의 프레임을 든 소프트 TLB 항목을 비운다 (전체 flush 는 재채움 폭풍) */
/* §region-last — region_for 가 마지막으로 찾은 영역.  영역 표는 첫 일치가 이기므로 «앞 칸에 겹치는
 *   영역이 없는» 영역만 담는다 (그러면 범위 안 = 그 영역이 정답).  표가 바뀌는 자리에서 비운다. */
static mmio_region_t *g_region_last;
static void mmio_pm_rebuild(void)
{
    g_region_last = NULL;
    for (UINT32 i = 0; i < sizeof g_mmio_pm; i++) g_mmio_pm[i] = 0;
    for (int i = 0; i < MMIO_MAX_REGIONS; i++) {
        if (!regions[i].active) continue;
        UINT32 pb = (UINT32)(regions[i].base >> 12);
        UINT64 pe64 = regions[i].end >> 12;
        UINT32 pe = pe64 >= MMIO_PM_PAGES ? (MMIO_PM_PAGES - 1u) : (UINT32)pe64;
        for (UINT32 p = pb; p <= pe; p++) g_mmio_pm[p >> 3] |= (UINT8)(1u << (p & 7));
    }
}

/* ★판정 규칙은 하나다 — «그 접근 종류의 권한이 소프트 EPT 에 있으면 직접, 없으면 장치».
 *   읽기는 R, 쓰기는 W.  JIT 빠른 길(`mem_fast_hostptr`)·HV 의 EPT 가 같은 규칙이다.
 *   전에는 여기가 W 만 봐서, R 이 있는 PAM(ROM 그림자) 페이지의 읽기가 느린 길에서는
 *   핸들러로, 빠른 길(TLB 적중)에서는 직접으로 갈렸다 — 값은 같아도 경로가 캐시 상태를 탔다. */
/* ★§win-pace — «직접 사상 위» 영역 (페이서 판 VGA 창, vbe.c §win-pace).  위 규칙(perm 이 있으면 직접)의 유일한 예외:
 *   그 페이지가 지금 [over_lo, over_hi) 호스트 백킹(VRAM)에 직접 사상돼 있으면 «장치» 다 — 바이트는 같은 백킹에 그대로 가고
 *   (핸들러가 guest_pages 를 그 자리에서 읽는다) 버스 시간만 청구된다.  트랩된 페이지(perm 없음)는 보통 영역의 몫이라
 *   여기 오지 않는다.  백킹을 보는 까닭: SMRAM 덧씌우기가 A0000 을 DRAM 으로 RWX 사상하면 그것은 VRAM 이 아니다. */
static UINT64 g_over_base = 1, g_over_end = 0;   /* «직접 사상 위» 영역들의 게스트 범위 [base, end] — 빠른 거절용 (base > end = 없음) */
static mmio_region_t *mmio_over_direct(UINT64 gpa)
{
    if (gpa < g_over_base || gpa > g_over_end) return NULL;
    UINTN pfn = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    if (pfn >= g_guest_num_pages || !guest_pages) return NULL;
    const UINT8 *hp = guest_pages[pfn];
    for (int i = 0; i < MMIO_MAX_REGIONS; i++) {
        mmio_region_t *r = &regions[i];
        if (r->active && r->over_lo && gpa >= r->base && gpa <= r->end && hp >= r->over_lo && hp < r->over_hi
            && (!r->decode || r->decode()))
            return r;
    }
    return NULL;
}
/* JIT 빠른 길(mem_fast_hostptr)이 묻는다 — 이 프레임은 «직접 사상 위» 영역의 몫인가 */
BOOLEAN mmio_over_direct_frame(UINT32 gpa) { return mmio_over_direct(gpa) != NULL; }
static void mmio_over_rebuild(void)
{
    g_over_base = 1; g_over_end = 0;
    for (int i = 0; i < MMIO_MAX_REGIONS; i++) {
        if (!regions[i].active || !regions[i].over_lo) continue;
        if (g_over_base > g_over_end) { g_over_base = regions[i].base; g_over_end = regions[i].end; }
        if (regions[i].base < g_over_base) g_over_base = regions[i].base;
        if (regions[i].end  > g_over_end)  g_over_end  = regions[i].end;
    }
}
void mmio_set_over_direct(int handle, const UINT8 *lo, const UINT8 *hi)
{
    if (handle < 0) return;
    int slot = handle & MMIO_SLOT_MASK;
    UINT32 gen = (UINT32)handle >> MMIO_SLOT_BITS;
    if (slot >= MMIO_MAX_REGIONS) return;
    if (!regions[slot].active || regions[slot].gen != gen) return;
    regions[slot].over_lo = lo; regions[slot].over_hi = hi;
    g_region_last = NULL;                              /* §region-last — over 영역은 스캔에서 빠진다 */
    mmio_over_rebuild();
    tlb_flush_gpa_range(regions[slot].base, regions[slot].end - regions[slot].base + 1u);   /* §fast — 이 범위의 빠른 포인터는 낡았다 */
}

static inline mmio_region_t *region_hit(mmio_region_t *r, UINT64 gpa, BOOLEAN is_write)
{
    /* The NPT/EPT perm shadow is the canonical trap-vs-direct truth:
     * a page currently mapped WRITABLE decodes as RAM here, not MMIO
     * — the chipset overlay won.  Concretely: during SMM the SMRAM
     * overlay remaps 0xA0000.. to DRAM (RWX) on top of the VGA trap
     * region; routing by the static region alone sent the SMM
     * handler's JIT save-area writes into vga_mem_write, so
     * SeaBIOS call32_smm's RSM resumed an unmodified context and
     * crashed to f000:0000.  A genuinely trapping page never carries
     * W (its writes couldn't trap), so W ⇒ direct RAM is exact —
     * and it also matches PAM attr=11 (RW DRAM) subregions. */
    UINTN pfn = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    if (pfn < g_guest_num_pages &&
        (guest_pages_perm[pfn] & (is_write ? GUEST_PERM_W : GUEST_PERM_R)))
        return mmio_over_direct(gpa);
    return r;
}
static mmio_region_t *region_for(UINT64 gpa, BOOLEAN is_write)
{
    if (!mmio_pm_test(gpa)) return NULL;        /* O(1): page overlaps no region → RAM */
    /* §cpu-local — the local APIC sits in the CPU: an access to its window never reaches the bus, whatever a device BAR
     * claims there.  Linux sizes the i845 AGP aperture with decode on (host bridge · mmio_always_on) — APBASE = FFFFFFFFh
     * put the 64 MB aperture at FC000000h over FEE00000h, and a timer EOI that landed in that window went to the aperture:
     * vector ECh stayed in service, no timer ever again (Debian HV boot stalls ~1 in 7 · 12-02). */
    if (g_cpu_local_n)
        for (int i = 0; i < MMIO_MAX_REGIONS; i++) {
            mmio_region_t *r = &regions[i];
            if (r->active && r->cpu_local && gpa >= r->base && gpa <= r->end) return region_hit(r, gpa, is_write);
        }
    {   mmio_region_t *l = g_region_last;       /* §region-last */
        if (l && gpa >= l->base && gpa <= l->end) return region_hit(l, gpa, is_write); }
    mmio_region_t *undecoded = NULL;   /* §dual-head — 술어가 FALSE 인 첫 영역 (아무도 디코드 안 할 때의 몫) */
    mmio_region_t *decoded   = NULL;   /* §dual-head — 술어가 TRUE 인 영역 중 rank 가 가장 작은 첫 영역 */
    for (int i = 0; i < MMIO_MAX_REGIONS; i++) {
        mmio_region_t *r = &regions[i];
        if (r->active && !r->over_lo && gpa >= r->base && gpa <= r->end) {
            /* §dual-head — 디코드 안 하는 카드의 영역은 «다른 카드가 디코드하면» 진다.  아무도 디코드
             * 안 하면 첫 영역이 그대로 받는다: 그 카드의 핸들러가 자기 게이트로 열린 버스 (0xFF) 를
             * 답한다 — 카드 하나일 때와 같다.  영역이 없어지면 접근이 «주인 없는 주소» 로 떨어져 페이지의
             * 백킹 (VRAM) 을 그대로 읽었고, Win98 은 «주 VGA 를 꺼도 메모리가 답한다» 로 보고 다중
             * 모니터를 포기했다 (2026-11-20). */
            if (r->decode && !r->decode()) { if (!undecoded) undecoded = r; continue; }
            /* §dual-head — 두 카드가 같은 창을 디코드하면 주 카드 (rank 0) 가 이긴다.  표의 순서로 고르면
             * 카드가 영역을 다시 등록할 때마다 주인이 바뀐다: Win98 이 보조 카드를 다루느라 주 카드의 디코드를
             * 껐다 켜자 주 Cirrus 의 BLT 원본 쓰기가 보조 ViRGE 의 A0000 영역으로 가서 BLT 가 영영 바빴다
             * (2026-11-20).  같은 카드 안의 겹침은 전처럼 먼저 등록된 쪽. */
            if (r->decode) { if (!decoded || r->rank < decoded->rank) decoded = r; continue; }
            BOOLEAN solo = !r->decode;          /* §region-last — 앞 칸에 겹치는 영역이 없나 (술어 영역은 담지 않는다) */
            for (int j = 0; j < i; j++) {
                const mmio_region_t *q = &regions[j];
                if (q->active && !q->over_lo && q->base <= r->end && r->base <= q->end) { solo = FALSE; break; }
            }
            if (solo) g_region_last = r;
            return region_hit(r, gpa, is_write);
        }
    }
    if (decoded)   return region_hit(decoded, gpa, is_write);
    if (undecoded) return region_hit(undecoded, gpa, is_write);
    {   /* 보통 영역이 없는 페이지 — 직접 사상(그 접근 종류의 perm)일 때만 «직접 사상 위» 영역 (트랩된 빈 페이지는 그대로 NULL) */
        UINTN pfn = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
        if (pfn < g_guest_num_pages && guest_pages_perm &&
            (guest_pages_perm[pfn] & (is_write ? GUEST_PERM_W : GUEST_PERM_R)))
            return mmio_over_direct(gpa);
    }
    return NULL;
}

/* ---- unclaimed-GPA default policy (see mmio.h) --------------------------- */

static void note_unclaimed(UINT64 gpa, BOOLEAN is_write);   /* defined below */

/* The JIT's own accessors, size-dispatched.  Deliberately mem_* and not
 * a hand-written "read 0 / drop": mem_* picks the RAM-vs-himap branch exactly as
 * the JIT does, so the two engines cannot drift apart later — including
 * the system-flash offer that guest_himap_write makes for the ROM window (that
 * is what keeps ESCD programming working, so it must NOT be duplicated by
 * callers; route through here). */
void mmio_absorb_unclaimed(UINT32 gpa, BOOLEAN is_write, UINT32 size, UINT32 *val)
{
    /* ★Inside the absorb itself, NOT in the pseudo-region callbacks below: the
     * kernel-decoded backend (the live one) calls this directly, so a hook that
     * only sat on the callbacks reported nothing on the path that actually
     * runs.  Turning a fatal into silence without a trace is the one thing this
     * change must not do. */
    note_unclaimed(gpa, is_write);

    if (is_write) {
        switch (size) {
        case 1:  mem_write8 (gpa, (UINT8) *val); break;
        case 2:  mem_write16(gpa, (UINT16)*val); break;
        default: mem_write32(gpa, *val);         break;
        }
    } else {
        switch (size) {
        case 1:  *val = mem_read8 (gpa); break;
        case 2:  *val = mem_read16(gpa); break;
        default: *val = mem_read32(gpa); break;
        }
    }
}

/* Absorbing turns what used to be a loud fatal into silence, so keep it
 * diagnosable: report the first access into each of the first few 4KB frames.
 * A wild pointer still shows up in the log; it just no longer kills the VM. */
volatile UINT64 g_vram_ugen;   /* §vbe-dirty (mmio.h) */
UINT64 g_mmio_unclaimed_count;

static void note_unclaimed(UINT64 gpa, BOOLEAN is_write)
{
    static UINT32 seen[8];
    static UINT32 nseen;

    g_mmio_unclaimed_count++;

    UINT32 frame = (UINT32)(gpa >> 12);
    for (UINT32 i = 0; i < nseen; i++)
        if (seen[i] == frame) return;
    if (nseen >= (sizeof seen / sizeof seen[0])) return;
    seen[nseen++] = frame;

    serial_printf("[MMIO] unclaimed GPA=%x %a — no device models it; "
                  "absorbed with the JIT's default (see mmio.h)\n",
                  (UINT64)gpa, is_write ? "WRITE" : "READ");
}

JIT_ABI static UINT32 unclaimed_read_cb(void *ctx, UINT32 addr, UINT32 size)
{
    UINT32 v = 0;
    mmio_absorb_unclaimed(addr, FALSE, size, &v);
    return v;
}

JIT_ABI static void unclaimed_write_cb(void *ctx, UINT32 addr, UINT32 value, UINT32 size)
{
    mmio_absorb_unclaimed(addr, TRUE, size, &value);
}

/* A pseudo-region spanning everything, used ONLY when region_for finds no real
 * owner.  Never in `regions[]`, so it is invisible to mmio_is_mmio / the page
 * bitmap — the JIT must keep taking its own inline path, not route
 * every plain-RAM access through here.  base/end cover the whole space so the
 * string-loop boundary checks (do_string_loop) let a REP run to completion,
 * which is what the JIT does for the same instruction. */
static mmio_region_t g_unclaimed = {
    .base = 0, .end = ~(UINT64)0,
    .read = unclaimed_read_cb, .write = unclaimed_write_cb,
    .active = FALSE,
};

/* ---- JIT device-routed memory access (shared with guest/jit.c) --
 * mmio_is_mmio: is `gpa` covered by an active registered MMIO region?
 * mmio_try_access: if so, perform the device read/write via the SAME callback
 *   the NPF path (mmio_dispatch) uses — operating on a plain value, no vcpu
 *   needed — and return TRUE.  FALSE = plain RAM (caller does a normal access).
 *   This lets the JIT run MMIO accesses inline with no NPF VMEXIT,
 *   the memory analogue of routing IN/OUT through ioport_dispatch. */
BOOLEAN mmio_is_mmio(UINT32 gpa, BOOLEAN is_write) { return region_for(gpa, is_write) != NULL; }
UINT32  mmio_region_delta(const void *region) { return ((const mmio_region_t *)region)->delta; }
void   *mmio_region_lookup(UINT32 gpa) { return (void *)region_for(gpa, FALSE); }
void   *mmio_region_lookup_w(UINT32 gpa) { return (void *)region_for(gpa, TRUE); }   /* §split-owner (mmu.c tlb_set_fast) */   /* 읽기 R 이 없는 프레임에서만 불린다 (tlb_set_fast) */                      /* §proc */
UINT32  mmio_region_read(void *r, UINT32 gpa, UINT32 size) { return region_read((const mmio_region_t *)r, gpa, size); }
void    mmio_region_write(void *r, UINT32 gpa, UINT32 size, UINT32 val) { region_write((const mmio_region_t *)r, gpa, val, size); }
BOOLEAN mmio_region_spans(const void *r, UINT32 gpa, UINT32 len) { const mmio_region_t *x = (const mmio_region_t *)r; return len && gpa >= x->base && (UINT64)gpa + len - 1u <= x->end; }
/* §smc-guard 3b — 영역 표 «밖» 의 영역 하나 (코드 페이지 쓰기의 장치 직행 대상).  `region_for` 가 모르므로 RAM 판정은
 *   그대로다.  장치 직행 썽크(오프셋으로 read·write·ctx·delta 를 읽는다)만 부른다 — `region_read/write` 는 계수 표를
 *   `r - regions` 로 짚으므로 이 영역으로 오면 안 된다 (잎 `leaf_dev_*` 는 호스트 포인터가 있는 항목을 정본 길로 돌린다). */
void   *mmio_region_pseudo(mmio_read_fn rd, mmio_write_fn wr, void *ctx)
{
    mmio_region_t *r = (mmio_region_t *)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->read = rd; r->write = wr; r->active = TRUE; r->gen = 1; r->delta = 0; r->ctx = ctx;
    return r;
}

int mmio_region_index(UINT64 gpa)
{
    mmio_region_t *r = region_for(gpa, TRUE);   /* 진단 — «쓰기가 장치로 가는 영역» (옛 의미) */
    return r ? (int)(r - regions) : -1;
}

BOOLEAN mmio_try_access(UINT32 gpa, BOOLEAN is_write, UINT32 size, UINT32 *val)
{
    mmio_region_t *r = region_for(gpa, is_write);
    if (!r) return FALSE;
    if (is_write) region_write(r, gpa, *val, size);
    else          *val = region_read(r, gpa, size);
    return TRUE;
}

UINT64 mmio_dev_read64(UINT32 gpa)                            /* §dev-m64 (mmio.h) */
{
    UINT32 lo = 0, hi = 0;
    mmio_try_access(gpa, FALSE, 4u, &lo);
    mmio_try_access(gpa + 4u, FALSE, 4u, &hi);
    return (UINT64)lo | ((UINT64)hi << 32);
}
void mmio_dev_write64(UINT32 gpa, UINT64 val)
{
    UINT32 lo = (UINT32)val, hi = (UINT32)(val >> 32);
    mmio_try_access(gpa, TRUE, 4u, &lo);
    mmio_try_access(gpa + 4u, TRUE, 4u, &hi);
}

void mmio_init(void)
{
    for (int i = 0; i < MMIO_MAX_REGIONS; i++)
        regions[i].active = FALSE;
    mmio_pm_rebuild();
}

int mmio_register(UINT64 base, UINT64 size, UINT32 ibase, void *ctx,
                  mmio_read_fn read, mmio_write_fn write)
{
    for (int i = 0; i < MMIO_MAX_REGIONS; i++) {
        if (!regions[i].active) {
            regions[i].base   = base;
            regions[i].end    = base + size - 1;
            regions[i].read   = read;
            regions[i].write  = write;
            regions[i].write_bulk = (mmio_write_bulk_fn)0;   /* §mmio-bulk — 재청구마다 초기화 */
            regions[i].direct = NULL; regions[i].direct_mask = 0;   /* §vram-direct — 재청구마다 초기화 */
            regions[i].over_lo = regions[i].over_hi = NULL;          /* §win-pace — 재청구마다 초기화 */
            regions[i].decode = NULL;                                /* §dual-head — 재청구마다 초기화 */
            regions[i].cpu_local = FALSE;                            /* §cpu-local — 재청구마다 초기화 */
            regions[i].delta  = ibase - (UINT32)base;
            regions[i].ctx    = ctx;
            regions[i].active = TRUE;
            region_fill_cyc(&regions[i]);                  /* §pacer — 이 문맥의 버스 시간 */
            /* §handle-gen: never 0, and kept inside the positive range of the
             * int a caller stores.  Wrapping needs 2^26 reclaims of the SAME
             * slot between a stale handle's birth and its use. */
            regions[i].gen = (regions[i].gen + 1) & (0x7FFFFFFFu >> MMIO_SLOT_BITS);
            if (regions[i].gen == 0) regions[i].gen = 1;
            mmio_pm_rebuild();
            tlb_flush_gpa_range(base, size);   /* §fast — 이 영역의 fast 포인터는 이제 낡았다 */
            return i | (int)(regions[i].gen << MMIO_SLOT_BITS);
        }
    }
    {   /* A full table is a silent wrong machine (the caller's region simply does not exist) — say so once. */
        static int said;
        if (!said) {
            said = 1;
            serial_printf("[MMIO] ★ region table FULL (%d) — %llx+%llx not registered\n",
                          (INT64)MMIO_MAX_REGIONS, base, size);
            mmio_dump_regions("full", base);
        }
    }
    return -1;
}

/* §dual-head (docs/device/DESIGN-DUAL-HEAD.md §3.3) — 영역에 디코드 술어를 단다.  두 비디오 카드가 같은 게스트
 *주소 (A0000 창 등) 에 영역을 두면 «디코드하는 카드» 의 것만 보인다.  술어가 바뀔 수 있는 때 (카드의 PCI COMMAND
 * 쓰기) 에는 mmio_decode_changed() 로 캐시 (§region-last · 소프트 TLB 의 빠른 포인터) 를 비워야 한다. */
void mmio_set_decode(int handle, BOOLEAN (*fn)(void), UINT8 rank)
{
    if (handle < 0) return;
    int slot = handle & MMIO_SLOT_MASK;
    UINT32 gen = (UINT32)handle >> MMIO_SLOT_BITS;
    if (slot >= MMIO_MAX_REGIONS) return;
    if (!regions[slot].active || regions[slot].gen != gen) return;
    regions[slot].decode = fn;
    regions[slot].rank   = rank;
    g_region_last = NULL;
    tlb_flush_gpa_range(regions[slot].base, regions[slot].end - regions[slot].base + 1u);
}
void tlb_flush_all(void);   /* jit/mmu.c */
void mmio_decode_changed(void)
{
    g_region_last = NULL;
    tlb_flush_all();
}

/* 등록된 영역의 원소 쓰기 콜백을 갈아 끼운다 (장치가 모드별 쓰기 함수를 고를 때 — DOSBox 의 페이지 핸들러
 * 교체와 같은 자리).  핸들 gen 검사는 set_write_bulk 와 같다. */
void mmio_set_write(int handle, mmio_write_fn fn)
{
    if (handle < 0 || !fn) return;
    int slot = handle & MMIO_SLOT_MASK;
    UINT32 gen = (UINT32)handle >> MMIO_SLOT_BITS;
    if (slot >= MMIO_MAX_REGIONS) return;
    if (!regions[slot].active || regions[slot].gen != gen) return;
    regions[slot].write = fn;
}

/* §mmio-bulk — 등록된 영역에 벌크 라이터를 단다/뗀다.  핸들의 gen 을 검사해
 * 슬롯을 이미 넘겨받은 남의 영역에 조용히 붙는 일이 없게 한다 (§handle-gen). */
void mmio_set_cpu_local(int handle)
{
    if (handle < 0) return;
    int slot = handle & MMIO_SLOT_MASK;
    if (slot >= MMIO_MAX_REGIONS || !regions[slot].active || regions[slot].gen != ((UINT32)handle >> MMIO_SLOT_BITS)) return;
    if (!regions[slot].cpu_local) g_cpu_local_n++;
    regions[slot].cpu_local = TRUE;
    g_region_last = NULL;
    tlb_flush_gpa_range(regions[slot].base, regions[slot].end - regions[slot].base + 1u);
}

void mmio_set_write_bulk(int handle, mmio_write_bulk_fn fn)
{
    if (handle < 0) return;
    int slot = handle & MMIO_SLOT_MASK;
    UINT32 gen = (UINT32)handle >> MMIO_SLOT_BITS;
    if (slot >= MMIO_MAX_REGIONS) return;
    if (!regions[slot].active || regions[slot].gen != gen) return;
    regions[slot].write_bulk = fn;
}

BOOLEAN mmio_try_write_bulk(UINT32 gpa, const UINT8 *src, UINT32 len, UINT32 esz)
{
    if (!len || !src) return FALSE;
    mmio_region_t *r = region_for(gpa, TRUE);
    if (!r || !r->write_bulk) return FALSE;
    /* 런 전체가 «이» 영역 안에 있어야 한다 — 경계를 넘으면 뒤쪽은 다른 장치다. */
    if ((UINT64)gpa + len - 1 > r->end) return FALSE;
    if (__builtin_expect(g_dev_tap, 0)) {
        if (g_dev_stat) { g_mmio_bulk_n++; g_mmio_bulk_bytes += len; }
        if ((g_dev_tap & DEV_TAP_HYB) && t_hyb_vcpu) {
            /* ★§bulk-coal (12-10 · 대조 벤치 Y4) — coalesced 페이지 (HV 에선 원소마다 커널 에뮬 · 링) 도 센다.  트랩 비트맵은 coalesced
             *   페이지의 쓰기 비트를 내려 두므로 전엔 아무 데도 안 셌다 — Cirrus PC Player 의 REP 블릿이 JIT 창에서 «장치 접근 0» 으로 보여
             *   프레임마다 HV 로 갔다. */
            if (hyb_hvc_page(gpa)) hyb_meter_bulk_coal(len / (esz ? esz : 1u));
            else if (hyb_hvt_traps(gpa, TRUE)) hyb_meter_bulk(len / (esz ? esz : 1u));   /* §hyb-meter — 런 = HV 에선 원소마다 exit */
        }
    }
    g_vram_ugen++;                                                   /* §vbe-dirty */
    {   BOOLEAN ok = r->write_bulk(r->ctx, gpa + r->delta, src, len, esz);
        if (ok && g_mmio_pace_hook && r->cyc[1][mmio_wi(esz)])       /* §pacer — 런 = 원소 수 × 쓰기 한 번 */
            g_mmio_pace_hook(r->cyc[1][mmio_wi(esz)] * (len / (esz ? esz : 1u)));
        return ok; }
}

/* §vram-direct — 영역이 «메모리 + 버스 값» 일 뿐임을 단다 (페이서 판 LFB, vbe.c §lfb-pace).  그 콜백은 VRAM 에
 *   그대로 읽고 쓸 뿐이라, 넓은 접근(x87 · 걸침 · 문자열)이 바이트마다 콜백을 부를 이유가 없다. */
void mmio_set_direct(int handle, UINT8 *mem, UINT32 mask)
{
    if (handle < 0) return;
    int slot = handle & MMIO_SLOT_MASK;
    UINT32 gen = (UINT32)handle >> MMIO_SLOT_BITS;
    if (slot >= MMIO_MAX_REGIONS) return;
    if (!regions[slot].active || regions[slot].gen != gen) return;
    regions[slot].direct = mem; regions[slot].direct_mask = mask;
}

/* §vram-direct — [gpa, gpa+len) 가 직행 영역 하나 안이면 그 호스트 포인터 (버스 값을 청구한 뒤), 아니면 NULL
 *   (호출자는 원래 길로).  버스 값 = 32 비트 버스의 주기 수만큼: dword 마다 4 바이트 값, 나머지는 2 · 1 바이트 값
 *   (86Box svga_writel/readl 이 64 비트를 dword 둘로 하듯 — §dev-m64).  계측이 영역 입구에 사는 판(기록/재생 ·
 *   dev-stat)은 NULL — 그 판은 바이트 길을 그대로 탄다. */
UINT8 *mmio_direct_span(UINT32 gpa, UINT32 len, BOOLEAN is_write)
{
    if (!len || g_dev_stat || g_jrr_mode != JRR_OFF) return NULL;
    mmio_region_t *r = region_for(gpa, is_write);
    if (!r || !r->direct) return NULL;
    if ((UINT64)gpa + len - 1u > r->end) return NULL;
    UINT32 off = (gpa + r->delta) & r->direct_mask;
    if ((UINT64)off + len > (UINT64)r->direct_mask + 1u) return NULL;
    if (g_mmio_pace_hook) {
        const UINT16 *c = r->cyc[is_write ? 1 : 0];
        UINT32 cyc = (len >> 2) * c[2] + ((len & 2u) ? c[1] : 0u) + ((len & 1u) ? c[0] : 0u);
        if (cyc) g_mmio_pace_hook(cyc);
    }
    return r->direct + off;
}

/* §pacer — 그 자리 장치 접근 한 번의 버스 사이클 (영역의 사이클 표).  장치가 아니면 0. */
UINT32 mmio_bus_cycles(UINT32 gpa, BOOLEAN is_write, UINT32 esz)
{
    mmio_region_t *r = region_for(gpa, is_write);
    return r ? r->cyc[is_write ? 1 : 0][mmio_wi(esz)] : 0u;
}

int mmio_handle_slot(int handle)
{
    return handle < 0 ? -1 : (handle & MMIO_SLOT_MASK);
}

void mmio_unregister(int handle)
{
    if (handle < 0) return;
    int slot = handle & MMIO_SLOT_MASK;
    UINT32 gen = (UINT32)handle >> MMIO_SLOT_BITS;
    if (slot >= MMIO_MAX_REGIONS) return;

    /* §handle-gen — a handle that no longer names a live registration is NOT
     * silently applied to whoever holds the slot now.  Say so: the caller is
     * holding a handle past its region's life, which is a defect on their side
     * even though it can no longer damage anyone else's region. */
    if (!regions[slot].active || regions[slot].gen != gen) {
        static UINT32 reported;
        if (reported < 8) {
            reported++;
            serial_printf("[MMIO] ★ stale unregister: handle=%x (slot %d gen %d) — "
                          "슬롯의 현재 세대는 %d%a.  다른 주인의 리전을 내리지 "
                          "않고 무시한다\n",
                          (UINT64)(UINT32)handle, (INT64)slot, (INT64)gen,
                          (INT64)regions[slot].gen,
                          regions[slot].active ? "" : " (비활성)");
        }
        return;
    }

    regions[slot].active = FALSE;
    if (regions[slot].cpu_local) { regions[slot].cpu_local = FALSE; g_cpu_local_n--; }
    mmio_pm_rebuild();
    if (regions[slot].over_lo) mmio_over_rebuild();   /* §win-pace */
    tlb_flush_gpa_range(regions[slot].base, regions[slot].end - regions[slot].base + 1u);   /* §fast */
}

/* ★임시 계측 (2026-08-08) — «로드마다 0xA0000 리전이 쌓이는가» 를 재기 위한 것.
 * region_for() 는 슬롯을 오름차순으로 훑어 첫 매치를 쓰므로, 같은 GPA 를 여러
 * 리전이 덮으면 번호가 낮은 쪽이 이긴다.  누가 이기고 있는지 + 그 GPA 를 덮는
 * 리전이 몇 개인지를 찍는다.  측정이 끝나면 걷어낸다. */
void mmio_dump_regions(const char *tag, UINT64 gpa)
{
    int n = 0, cover = 0;
    serial_printf("[MMIOMAP] %a: ", tag);
    for (int i = 0; i < MMIO_MAX_REGIONS; i++) {
        if (!regions[i].active) continue;
        n++;
        if (gpa >= regions[i].base && gpa <= regions[i].end) {
            cover++;
            serial_printf("[%d]%llx-%llx* ", (UINT64)i,
                          regions[i].base, regions[i].end);
        }
    }
    serial_printf("| active=%d covering %llx=%d winner_slot=%d\n",
                  (UINT64)n, gpa, (UINT64)cover,
                  (UINT64)mmio_region_index(gpa));
}

/* ================================================================== */
/* GPR access by modrm reg index                                       */
/*                                                                     */
/* All register traffic goes through the v->ops accessors — NEVER the  */
/* raw vcpu->gprs struct.  vcpu->gprs is the HW backend's container;   */
/* under a live JIT window the architectural state lives in    */
/* the jit register file, so a raw read/write would see (or be      */
/* clobbered by) stale state.  Today this decoder only runs in the     */
/* VMEXIT path where the two coincide, but the abstraction must not    */
/* depend on that execution-context accident (§2.7 (B)).               */
/* ================================================================== */

/* x86 ModRM reg number → VM_GPR_* index for the six software-saved
 * GPRs; RAX(0)/RSP(4) have dedicated ops and are handled in-switch. */
static const INT8 modrm_to_vmgpr[8] = {
    -1, VM_GPR_RCX, VM_GPR_RDX, VM_GPR_RBX,
    -1, VM_GPR_RBP, VM_GPR_RSI, VM_GPR_RDI,
};

/* Read-modify-write one software GPR through the accessor pair. */
static void gpr_rmw(vcpu_t *v, int g, UINT64 mask, UINT64 add)
{
    vcpu_set_gpr(v, g, (vcpu_gpr(v, g) & ~mask) | add);
}

static UINT32 read_gpr(vcpu_t *v, UINT8 idx, UINT8 size)
{
    if (size == 1) {
        UINT64 base = ((idx & 3) == 0) ? v->ops->get_rax(v)
                                       : vcpu_gpr(v, modrm_to_vmgpr[idx & 3]);
        UINT32 shift = (idx & 4) ? 8 : 0;
        return (UINT32)((base >> shift) & 0xFF);
    }

    UINT64 r;
    switch (idx & 7) {
    case 0:  r = v->ops->get_rax(v); break;
    case 4:  r = v->ops->get_rsp(v); break;
    default: r = vcpu_gpr(v, modrm_to_vmgpr[idx & 7]); break;
    }
    return (size == 2) ? (UINT32)(r & 0xFFFF) : (UINT32)r;
}

static void write_gpr(vcpu_t *v, UINT8 idx, UINT8 size, UINT32 val)
{
    if (size == 1) {
        UINT32 shift = (idx & 4) ? 8 : 0;
        UINT64 mask  = 0xFFULL << shift;
        UINT64 add   = ((UINT64)(val & 0xFF)) << shift;
        if ((idx & 3) == 0) {
            UINT64 r = v->ops->get_rax(v);
            v->ops->set_rax(v, (r & ~mask) | add);
        } else {
            gpr_rmw(v, modrm_to_vmgpr[idx & 3], mask, add);
        }
        return;
    }

    /* 16-bit preserves upper bits of the 64-bit storage; 32-bit zero-
     * extends to 64 on real x86_64 hardware, but we never run the
     * guest in 64-bit mode so the upper 32 are always zero anyway —
     * a plain low-32 write is sufficient. */
    UINT64 mask = (size == 2) ? 0xFFFFULL : 0xFFFFFFFFULL;
    UINT64 add  = (UINT64)(val) & mask;
    switch (idx & 7) {
    case 0: { UINT64 r = v->ops->get_rax(v); v->ops->set_rax(v, (r & ~mask) | add); break; }
    case 4: { UINT64 r = v->ops->get_rsp(v); v->ops->set_rsp(v, (r & ~mask) | add); break; }
    default: gpr_rmw(v, modrm_to_vmgpr[idx & 7], mask, add); break;
    }
}

/* ================================================================== */
/* Guest linear → physical translation (gva→gpa page-walk)             */
/*                                                                     */
/* docs/device/DESIGN-MMIO-EMULATION.md §"게스트 주소 변환 계층".  The entry     */
/* path (fetch + string operands) computes linear addresses            */
/* (seg_base + offset); when the guest enables paging (CR0.PG=1) those  */
/* are NOT physical and must be walked through the guest's own page     */
/* tables.  Real / PE·!PG guests are identity (linear == physical).     */
/*                                                                     */
/* Lightweight, read-only walk (design 결정 1): we run on EPT/NPT, so   */
/* hardware is the page-table enforcer and has already validated        */
/* present / permission / A-D for the faulting instruction.  We walk    */
/* only to recover the physical address HW already resolved — no        */
/* permission check, no A/D writes, no #PF injection.  A non-present    */
/* entry is pathological under EPT/NPT (returns FALSE; the caller        */
/* decides — fetch truncates benignly, string ops stop).                */
/*                                                                     */
/* Coverage (design 결정 2): legacy 32-bit 2-level 4KB + PSE 4MB.        */
/* PAE is rejected once up-front in mmio_dispatch; long mode is out of  */
/* scope (we never run a 64-bit guest).                                 */
/* ================================================================== */

#define CR0_PG  (1ULL << 31)
#define CR4_PSE (1ULL << 4)
#define CR4_PAE (1ULL << 5)

/* Returns TRUE + *phys on success.  FALSE when a page-table entry is not present (or, PAE, a frame above 4 GB). */
BOOLEAN guest_lin_to_phys(vcpu_t *v, UINT32 lin, UINT32 *phys)
{
    if (!(vcpu_cr0(v) & CR0_PG)) {       /* paging off — identity */
        *phys = lin;
        return TRUE;
    }

    UINT32 cr3 = (UINT32)vcpu_cr3(v);
    if (vcpu_cr4(v) & CR4_PAE) {         /* §pae-jit — PDPTE → PDE → PTE (8 B) · 2 MB pages (as vapic.c) */
        UINT64 pdpte = mem_read64((cr3 & 0xFFFFFFE0u) + ((lin >> 30) & 3u) * 8u);
        if (!(pdpte & 1)) return FALSE;
        UINT64 pde = mem_read64((UINT32)(pdpte & 0xFFFFF000u) + ((lin >> 21) & 0x1FFu) * 8u);
        if (!(pde & 1) || (pde >> 32)) return FALSE;
        if (pde & 0x80) { *phys = ((UINT32)pde & 0xFFE00000u) | (lin & 0x001FFFFFu); return TRUE; }
        UINT64 pte = mem_read64((UINT32)(pde & 0xFFFFF000u) + ((lin >> 12) & 0x1FFu) * 8u);
        if (!(pte & 1) || (pte >> 32)) return FALSE;
        *phys = ((UINT32)pte & 0xFFFFF000u) | (lin & 0xFFFu);
        return TRUE;
    }

    /* legacy 2-level (CR3 → PDE → PTE), 4KB or PSE 4MB */
    UINT32 pde = mem_read32((cr3 & 0xFFFFF000u) + ((lin >> 22) & 0x3FF) * 4);
    if (!(pde & 1)) return FALSE;        /* PDE not present — safety net */

    if ((pde & 0x80) && (vcpu_cr4(v) & CR4_PSE)) {
        /* 4MB large page.  PSE-36 (>4GB) is unsupported — our guest
         * physical space is 32-bit, so the high frame bits are zero. */
        *phys = (pde & 0xFFC00000u) | (lin & 0x003FFFFFu);
        return TRUE;
    }

    UINT32 pte = mem_read32((pde & 0xFFFFF000u) + ((lin >> 12) & 0x3FF) * 4);
    if (!(pte & 1)) return FALSE;        /* PTE not present — safety net */
    *phys = (pte & 0xFFFFF000u) | (lin & 0xFFFu);
    return TRUE;
}

/* 1-entry linear-page-frame → physical-page-frame cache.  A trapped
 * string op walks the same page for every iteration inside it; a full
 * TLB is overkill at trap-time frequency, so we cache just the last
 * page.  Re-derives on page change (and re-walks every 4KB inside a
 * 4MB page — correct, just unmemoised). */
struct xlate_cache { UINT32 lpf; UINT32 ppf; BOOLEAN valid; };

static BOOLEAN xlate_cached(vcpu_t *v, UINT32 lin,
                            struct xlate_cache *c, UINT32 *phys)
{
    UINT32 lpf = lin & 0xFFFFF000u;
    if (!c->valid || c->lpf != lpf) {
        UINT32 p;
        if (!guest_lin_to_phys(v, lin, &p)) return FALSE;
        c->lpf   = lpf;
        c->ppf   = p & 0xFFFFF000u;
        c->valid = TRUE;
    }
    *phys = c->ppf | (lin & 0xFFFu);
    return TRUE;
}

/* ================================================================== */
/* Instruction fetch                                                   */
/* ================================================================== */

static void fetch_insn_bytes(vcpu_t *v, UINT8 *out, UINT32 n)
{
    UINT32 lin = (UINT32)(vcpu_seg_base(v, VM_SEG_CS) + vcpu_rip(v));
    struct xlate_cache c = { 0 };
    for (UINT32 i = 0; i < n; i++) {
        UINT32 phys;
        if (!xlate_cached(v, lin + i, &c, &phys)) {
            /* The fetch buffer (15 B) spilled past the instruction into a
             * non-present page.  The real instruction is in the present
             * page(s) already fetched — zero-fill the tail so the decoder
             * sees a clean terminator.  (If byte 0 itself is unmapped, the
             * all-zero buffer decodes to unsupported → log_unsupported.) */
            for (; i < n; i++) out[i] = 0;
            return;
        }
        out[i] = mem_read8(phys);
    }
}

/* ================================================================== */
/* Diagnostic for unsupported / mismatched traps                       */
/* ================================================================== */

static void log_unsupported(UINT64 gpa, BOOLEAN is_write,
                            const UINT8 *bytes, const x86_decoded_t *d)
{
    vcpu_t *v = vcpu;
    UINT16 cs_sel = vcpu_seg_sel(v, VM_SEG_CS);
    UINT16 rip16  = (UINT16)vcpu_rip(v);

    serial_print("[MMIO-NPF] unsupported trap cs=");
    serial_print_hex16(cs_sel);
    serial_putc(':');
    serial_print_hex16(rip16);
    serial_print(" gpa=");
    serial_print_hex32((UINT32)gpa);
    serial_print(is_write ? " W bytes=" : " R bytes=");
    for (int i = 0; i < 8; i++) {
        serial_print_hex8(bytes[i]);
        serial_putc(' ');
    }
    serial_print("op=");
    serial_print_dec(d->op);
    serial_print(" sz=");
    serial_print_dec(d->op_size);
    serial_print(" rep=");
    serial_print_dec(d->rep);
    serial_putc('\n');
}

/* ================================================================== */
/* Index / count register update with address-size width preservation. */
/* ================================================================== */

static UINT32 read_index_reg(vcpu_t *v, UINT8 idx, UINT8 addr_size)
{
    UINT64 r = vcpu_gpr(v, modrm_to_vmgpr[idx & 7]);   /* CX/SI/DI only */
    return (addr_size == 2) ? (UINT32)(r & 0xFFFF) : (UINT32)r;
}

/* The addr_size mask doubles as 16-bit DI/SI/CX wrap emulation for
 * REP string ops.  Real hardware does (DI + step) & 0xFFFF every iter
 * with ES_base unchanged — when our do_string_loop accumulates di as
 * UINT32 past 0x10000 and writes back, this mask strips the high half
 * so the next mmio_dispatch sees DI = wrapped value (segment start).
 * S40 stoswrap exercises exactly this path: DI=0x8000, CX=0x8000
 * REP STOSW under mmio trap covers full 64KB segment via wrap + a
 * second trap, 3-way byte-identical PASS. */
static void write_index_reg(vcpu_t *v, UINT8 idx, UINT8 addr_size, UINT32 val)
{
    UINT64 mask = (addr_size == 2) ? 0xFFFFULL : 0xFFFFFFFFULL;
    UINT64 add  = (UINT64)val & mask;
    gpr_rmw(v, modrm_to_vmgpr[idx & 7], mask, add);    /* CX/SI/DI only */
}

/* ================================================================== */
/* String op loop                                                      */
/*                                                                     */
/* Process up to REP_MAX iterations of a string instruction in one     */
/* trap.  This deviates from the original design-doc plan (one iter    */
/* per VMRUN re-entry) — that model exposed every iteration's VMEXIT   */
/* as a render-perceptible window during font reload (~ms total) and   */
/* showed up as visibly slow navigation in the FreeDOS installer.      */
/* QEMU TCG does the same loop-in-helper with REP_MAX = 65535          */
/* (target/i386/tcg/translate.c:1311); the cap exists so pending       */
/* interrupts get a delivery boundary every ~65 K iterations.          */
/*                                                                     */
/* Boundary semantics: the loop bails if dst (or src for LODS) leaves  */
/* the trap region — at which point the CPU re-enters, the next       */
/* access goes through whatever region claims it (or direct EPT), and  */
/* RIP stays put so REP resumes naturally.                             */
/* ================================================================== */

#define MMIO_STRING_REP_MAX  65535U

static UINT32 do_string_loop(vcpu_t *v, mmio_region_t *r,
                             const x86_decoded_t *d, UINT64 gpa,
                             BOOLEAN is_write)
{
    UINT32 size = d->op_size;
    BOOLEAN df  = (vcpu_rflags(v) & (1ULL << 10)) != 0;
    INT32   step = df ? -(INT32)size : (INT32)size;

    UINT32 cx;
    if (d->rep != X86_REP_NONE) {
        cx = read_index_reg(v, 1, d->addr_size);
        if (cx == 0) return 0;   /* REP with CX=0 — no work, advance RIP */
    } else {
        cx = 1;                  /* non-REP: single iteration */
    }

    UINT32 max_iter = (cx > MMIO_STRING_REP_MAX) ? MMIO_STRING_REP_MAX : cx;

    UINT64 src_base = vcpu_seg_base(v, d->seg);          /* DS / override */
    UINT64 dst_base = vcpu_seg_base(v, VM_SEG_ES);        /* always ES */
    UINT32 si = read_index_reg(v, 6, d->addr_size);
    UINT32 di = read_index_reg(v, 7, d->addr_size);

    UINT32 done = 0;

    switch (d->op) {

    case X86_OP_STOS: {
        UINT32 val = read_gpr(v, 0, size);   /* AL / AX / EAX, loop-invariant */
        struct xlate_cache dc = { 0 };
        while (done < max_iter) {
            UINT32 cur_gpa;
            if (!xlate_cached(v, (UINT32)(dst_base + di), &dc, &cur_gpa)) break;
            if (cur_gpa < r->base || cur_gpa > r->end) break;
            region_write(r, cur_gpa, val, size);
            di += step;
            done++;
        }
        break;
    }

    case X86_OP_LODS: {
        /* Repeated LODS overwrites AL/AX/EAX each iteration — only the
         * last value is observable.  We still read every iteration so
         * device side-effects (latch loads, port reads) match real HW. */
        UINT32 last_val = 0;
        struct xlate_cache sc = { 0 };
        while (done < max_iter) {
            UINT32 cur_gpa;
            if (!xlate_cached(v, (UINT32)(src_base + si), &sc, &cur_gpa)) break;
            if (cur_gpa < r->base || cur_gpa > r->end) break;
            last_val = region_read(r, cur_gpa, size);
            si += step;
            done++;
        }
        if (done > 0) write_gpr(v, 0, size, last_val);
        break;
    }

    case X86_OP_MOVS: {
        /* MOVS straddles two segments; either or BOTH sides can sit in
         * the trapping region.  Hocus Pocus Mode X background tile blits
         * are VRAM→VRAM MOVSB — both src (DS:SI) and dst (ES:DI) hit
         * VGA mem.  Routing the non-trap side through plain mem_{read,
         * write} bypasses vga_mem's plane / latch / write-mode pipeline,
         * corrupting planes 1-3 (Bochs slow-path MOVS routes both ends
         * through the device handler — we converge here). */
        struct xlate_cache sc = { 0 }, dc = { 0 };
        while (done < max_iter) {
            UINT32 src_gpa, dst_gpa;
            if (!xlate_cached(v, (UINT32)(src_base + si), &sc, &src_gpa)) break;
            if (!xlate_cached(v, (UINT32)(dst_base + di), &dc, &dst_gpa)) break;
            UINT32 trap_gpa = is_write ? dst_gpa : src_gpa;
            /* Stop when the trap-firing side leaves the region: the next
             * iteration's access will re-trap (or go EPT-direct) under
             * whatever region claims that address.  RIP held for REP. */
            if (trap_gpa < r->base || trap_gpa > r->end) break;
            BOOLEAN src_in = (src_gpa >= r->base && src_gpa <= r->end);
            BOOLEAN dst_in = (dst_gpa >= r->base && dst_gpa <= r->end);
            UINT32 val = 0;
            if (src_in) {
                val = region_read(r, src_gpa, size);
            } else {
                switch (size) {
                case 1: val = mem_read8 (src_gpa); break;
                case 2: val = mem_read16(src_gpa); break;
                case 4: val = mem_read32(src_gpa); break;
                }
            }
            if (dst_in) {
                region_write(r, dst_gpa, val, size);
            } else {
                switch (size) {
                case 1: mem_write8 (dst_gpa, (UINT8) val); break;
                case 2: mem_write16(dst_gpa, (UINT16)val); break;
                case 4: mem_write32(dst_gpa, val); break;
                }
            }
            si += step;
            di += step;
            done++;
        }
        break;
    }

    default: break;
    }

    /* Write back the updated index registers in their addr_size width. */
    write_index_reg(v, 6, d->addr_size, si);
    write_index_reg(v, 7, d->addr_size, di);

    if (d->rep != X86_REP_NONE) {
        cx -= done;
        write_index_reg(v, 1, d->addr_size, cx);
    }

    /* (void)gpa: the first-iter GPA is already encoded in (dst_base
     * + initial DI) for STOS/MOVS or (src_base + initial SI) for LODS;
     * we re-derive it inside the loop. */
    (void)gpa;

    return done;
}

/* ================================================================== */
/* ALU mem,reg read-modify-write                                       */
/*                                                                     */
/* The CPU has already done its memory read via the EPT-permitted RO   */
/* path (so our latch state is stale on VGA), then ALU'd, then trapped */
/* on the write.  We re-read through the callback so the device's      */
/* latch / shadow state synchronises, recompute the result with the    */
/* source GPR, and write through the callback.  Bochs' SW model does   */
/* the equivalent on every memory access; we converge here.            */
/* ================================================================== */

static void do_alu_mem_reg(vcpu_t *v, mmio_region_t *r,
                           const x86_decoded_t *d, UINT64 gpa)
{
    UINT32 size = d->op_size;
    UINT32 mem  = region_read(r, (UINT32)gpa, size);
    UINT32 reg  = read_gpr(v, d->reg_idx, size);
    UINT32 res  = 0;
    switch (d->op) {
    case X86_OP_AND_MEM_REG: res = mem & reg; break;
    case X86_OP_OR_MEM_REG:  res = mem | reg; break;
    case X86_OP_XOR_MEM_REG: res = mem ^ reg; break;
    default: break;
    }
    region_write(r, (UINT32)gpa, res, size);
    /* RFLAGS update for ALU ops is intentionally not modelled — the
     * read-modify-write callers in our trap region (planar raster
     * setup) do not branch on the resulting flags.  If a future
     * caller does, this is the place to recompute SF/ZF/PF/CF/OF. */
}

/* ================================================================== */
/* CMP flags (mem read, no mem write)                                  */
/*                                                                     */
/* CMP is a SUB that discards the result and keeps only EFLAGS.  Unlike */
/* the ALU read-modify-write ops above, the *only* effect a CMP has is  */
/* the flags — the very next instruction (a Jcc) branches on them, so   */
/* we must compute them exactly.  Sets the 6 status flags (OF/SF/ZF/    */
/* AF/PF/CF) of the subtraction a - b at the given operand width.       */
/* ================================================================== */

#define RFLAGS_CF (1ULL << 0)
#define RFLAGS_PF (1ULL << 2)
#define RFLAGS_AF (1ULL << 4)
#define RFLAGS_ZF (1ULL << 6)
#define RFLAGS_SF (1ULL << 7)
#define RFLAGS_OF (1ULL << 11)

static BOOLEAN parity_even(UINT8 b)
{
    /* x86 PF reflects the parity of the low 8 bits of the result. */
    b ^= (UINT8)(b >> 4);
    b ^= (UINT8)(b >> 2);
    b ^= (UINT8)(b >> 1);
    return !(b & 1);
}

static void set_flags_sub(vcpu_t *v, UINT32 a, UINT32 b, UINT32 size)
{
    UINT32 mask = (size == 1) ? 0xFFu : (size == 2) ? 0xFFFFu : 0xFFFFFFFFu;
    UINT32 sign = (size == 1) ? 0x80u : (size == 2) ? 0x8000u : 0x80000000u;
    a &= mask;
    b &= mask;
    UINT32 res = (a - b) & mask;

    UINT64 fl = vcpu_rflags(v);
    fl &= ~(RFLAGS_CF | RFLAGS_PF | RFLAGS_AF | RFLAGS_ZF | RFLAGS_SF | RFLAGS_OF);

    if (a < b)                              fl |= RFLAGS_CF;  /* unsigned borrow */
    if (parity_even((UINT8)res))            fl |= RFLAGS_PF;
    if ((a ^ b ^ res) & 0x10)               fl |= RFLAGS_AF;  /* borrow from bit 3 */
    if (res == 0)                           fl |= RFLAGS_ZF;
    if (res & sign)                         fl |= RFLAGS_SF;
    if ((a ^ b) & (a ^ res) & sign)         fl |= RFLAGS_OF;  /* signed overflow */

    vcpu_set_rflags(v, fl);
}

/* ================================================================== */
/* Dispatch                                                            */
/* ================================================================== */

BOOLEAN mmio_dispatch(UINT64 gpa, BOOLEAN is_write, UINT64 next_rip)
{
    vcpu_t *v = vcpu;
    (void)next_rip;  /* layer 2 derives length from the decoder; the
                      * backend-provided next_rip is unreliable for REP
                      * and EPT-violation paths, which is precisely
                      * why we decode. */

    /* No owner ⇒ the unclaimed default, not fatal (see mmio.h).  We still run
     * the full decode below: recovering the access is what lets us apply the
     * policy per-operand and advance RIP, exactly as a real region would. */
    mmio_region_t *r = region_for(gpa, is_write);
    if (!r) r = &g_unclaimed;

    /* (Paging: guest_lin_to_phys walks unpaged · 2-level · PAE (§pae-jit) for the fetch and string operands.) */

    UINT8 bytes[15];
    fetch_insn_bytes(v, bytes, sizeof(bytes));

    /* CS.D bit (segment descriptor) determines default operand/address
     * size, NOT CR0.PE.  Protected mode allows 16-bit code segments
     * (CS.D=0) — SeaBIOS runs in exactly that configuration (16-bit
     * code in protected mode for its main BIOS path).  Using CR0.PE
     * as a proxy mis-decoded 16-bit STOSW as 32-bit STOSD whenever
     * PE=1, producing a wrong addr_size + step + EDI update that
     * happened to fill with zero (so silent corruption stayed
     * invisible) but eventually broke when a REP STOS straddled an
     * mmio region boundary (S39 planar mode 12 clear_screen). */
    BOOLEAN cs_d_32 = vm_seg_is_32bit(vcpu_seg(v, VM_SEG_CS));

    x86_decoded_t d;
    BOOLEAN ok = x86_decode(bytes, cs_d_32, &d);
    if (!ok) {
        log_unsupported(gpa, is_write, bytes, &d);
        return FALSE;
    }

    /* Sanity: the trap direction must match the decoded op. */
    BOOLEAN op_writes = (d.op == X86_OP_MOV_MEM_REG ||
                         d.op == X86_OP_MOV_MEM_IMM ||
                         d.op == X86_OP_MOV_MOFFS_AX ||
                         d.op == X86_OP_STOS ||
                         d.op == X86_OP_MOVS ||
                         d.op == X86_OP_AND_MEM_REG ||
                         d.op == X86_OP_OR_MEM_REG ||
                         d.op == X86_OP_XOR_MEM_REG);
    BOOLEAN op_reads  = (d.op == X86_OP_MOV_REG_MEM ||
                         d.op == X86_OP_MOV_AX_MOFFS ||
                         d.op == X86_OP_LODS ||
                         d.op == X86_OP_MOVS ||
                         d.op == X86_OP_AND_MEM_REG ||
                         d.op == X86_OP_OR_MEM_REG  ||
                         d.op == X86_OP_XOR_MEM_REG ||
                         d.op == X86_OP_CMP_MEM_REG ||
                         d.op == X86_OP_CMP_REG_MEM);
    if ((is_write && !op_writes) || (!is_write && !op_reads)) {
        log_unsupported(gpa, is_write, bytes, &d);
        return FALSE;
    }

    /* All trapped ops require the relevant callback to be installed. */
    if ((op_writes && !r->write) || (op_reads && !r->read)) {
        log_unsupported(gpa, is_write, bytes, &d);
        return FALSE;
    }

    UINT32 size = d.op_size;
    UINT32 val;
    BOOLEAN advance_rip = TRUE;

    switch (d.op) {

    case X86_OP_MOV_MEM_REG:
        val = read_gpr(v, d.reg_idx, size);
        region_write(r, (UINT32)gpa, val, size);
        break;

    case X86_OP_MOV_MEM_IMM:
        region_write(r, (UINT32)gpa, d.imm, size);
        break;

    case X86_OP_MOV_MOFFS_AX:
        val = read_gpr(v, 0, size);  /* AL/AX/EAX */
        region_write(r, (UINT32)gpa, val, size);
        break;

    case X86_OP_MOV_REG_MEM:
        val = region_read(r, (UINT32)gpa, size);
        write_gpr(v, d.reg_idx, size, val);
        break;

    case X86_OP_MOV_AX_MOFFS:
        val = region_read(r, (UINT32)gpa, size);
        write_gpr(v, 0, size, val);
        break;

    case X86_OP_STOS:
    case X86_OP_MOVS:
    case X86_OP_LODS: {
        do_string_loop(v, r, &d, gpa, is_write);
        if (d.rep != X86_REP_NONE) {
            /* If (E)CX still > 0 after the loop, the cap or a region
             * boundary stopped us — hold RIP so the CPU re-enters and
             * we (or whatever next region claims the address) finish. */
            UINT32 cx = read_index_reg(v, 1, d.addr_size);
            if (cx != 0) advance_rip = FALSE;
        }
        break;
    }

    case X86_OP_AND_MEM_REG:
    case X86_OP_OR_MEM_REG:
    case X86_OP_XOR_MEM_REG:
        do_alu_mem_reg(v, r, &d, gpa);
        break;

    case X86_OP_CMP_MEM_REG: {
        UINT32 mem = region_read(r, (UINT32)gpa, size);
        UINT32 reg = read_gpr(v, d.reg_idx, size);
        set_flags_sub(v, mem, reg, size);   /* flags ← mem - reg */
        break;
    }

    case X86_OP_CMP_REG_MEM: {
        UINT32 mem = region_read(r, (UINT32)gpa, size);
        UINT32 reg = read_gpr(v, d.reg_idx, size);
        set_flags_sub(v, reg, mem, size);   /* flags ← reg - mem */
        break;
    }

    case X86_OP_UNSUPPORTED:
    default:
        log_unsupported(gpa, is_write, bytes, &d);
        return FALSE;
    }

    if (advance_rip)
        v->ops->set_rip(v, vcpu_rip(v) + d.insn_len);
    return TRUE;
}

/* §pace-flog — 지난 호출 뒤 호스트 시간이 가장 큰 영역 (읽기+쓰기) · 그 몫 · 전체 몫 (tsc) */
void mmio_host_top(UINT32 *base, UINT64 *top, UINT64 *all)
{
    static UINT64 prev[MMIO_MAX_REGIONS + 1];
    UINT64 t = 0, best = 0; UINT32 bb = 0;
    for (int i = 0; i <= MMIO_MAX_REGIONS; i++) {
        UINT64 c = g_mmio_tsc[i][0] + g_mmio_tsc[i][1], d = c - prev[i]; prev[i] = c;
        t += d; if (d > best) { best = d; bb = (i == MMIO_MAX_REGIONS) ? 0xFFFFFFFFu : regions[i].base; }
    }
    *base = bb; *top = best; *all = t;
}
/* §dev-stat — 창 델타 (지난 보고부터).  영역은 번호가 아니라 범위로 찍는다 — 슬롯은 재청구로 주인이 바뀐다. */
void mmio_stat_report(void)
{
    static UINT64 prev[MMIO_MAX_REGIONS + 1][2], pbn, pbb, pt[MMIO_MAX_REGIONS + 1][2];
    UINT64 tr = 0, tw = 0;
    for (int i = 0; i <= MMIO_MAX_REGIONS; i++) { tr += g_mmio_n[i][0] - prev[i][0]; tw += g_mmio_n[i][1] - prev[i][1]; }
    serial_printf("[dev] mmio R %lu W %lu · 벌크 %lu 회 %lu B\n", tr, tw, g_mmio_bulk_n - pbn, g_mmio_bulk_bytes - pbb);
    pbn = g_mmio_bulk_n; pbb = g_mmio_bulk_bytes;
    for (int i = 0; i <= MMIO_MAX_REGIONS; i++) {
        UINT64 r = g_mmio_n[i][0] - prev[i][0], w = g_mmio_n[i][1] - prev[i][1];
        UINT64 tr_us = tsc_to_us(g_mmio_tsc[i][0] - pt[i][0]), tw_us = tsc_to_us(g_mmio_tsc[i][1] - pt[i][1]);
        prev[i][0] = g_mmio_n[i][0]; prev[i][1] = g_mmio_n[i][1];
        pt[i][0] = g_mmio_tsc[i][0]; pt[i][1] = g_mmio_tsc[i][1];
        if (!r && !w) continue;
        if (i == MMIO_MAX_REGIONS) serial_printf("[dev] mmio 의사 영역 (코드 페이지 직행) R %lu W %lu · 호스트 R %lu us W %lu us\n", r, w, tr_us, tw_us);
        else                       serial_printf("[dev] mmio %x-%x R %lu W %lu · 호스트 R %lu us W %lu us\n", regions[i].base, regions[i].end, r, w, tr_us, tw_us);
    }
}
