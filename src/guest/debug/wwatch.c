/*
 * wwatch.c — guest linear write watchpoint (see wwatch.h).
 *
 * Single writer: every hook site runs on the BSP inside vcpu_run, so plain
 * counters are enough.  DEBUG_MODE only; disarmed unless TRAP has a wwatch/rwatch spec.
 */
#include "guest/debug/wwatch.h"
#include "guest/debug/blkring.h"   /* blkring_count — 로그의 blk= 좌표 */
#include "guest/debug/trap.h"      /* §1.1 — 적중 시 TRAP=wwatch 행동 */

#include <stdlib.h>
#include "tools/serial.h"
#include "guest/command.h"                    /* §pwatch — g_pwatch_lo/hi · pwatch_hit 선언 */
#include "guest/cpu/x86/jit/jit_engine.h"     /* jit_cpu_t — 쓴 자의 문맥 */

/* ★§pwatch — 게스트 «물리» 쓰기 감시 (선언·관문 = command.h).  `PWATCH=<gpa hex>[:<len hex>]` · JIT 축.
 *   적중마다 물리 주소 · 폭 · 옛 값 → 새 값 · 지나온 자리(via) · 그 순간 JIT CPU 의 CS:EIP·모드·CR3 를 적는다.
 *   ★DMA·장치가 mem_write* 를 안 쓰고 guest_pages 에 직접 쓰면 못 본다 — 감시 창의 앞뒤 값을 비교하라. */
UINT32 g_pwatch_lo, g_pwatch_hi;
#define PWATCH_LOG_MAX 256u
static UINT32 g_pwatch_hits;
extern jit_cpu_t *g_jit_active_c;
void pwatch_arm_once(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char *e = getenv("PWATCH");
    if (!e || !*e) return;
    char *end;
    UINT32 lo = (UINT32)strtoul(e, &end, 16), len = 0x10;
    if (*end == ':') len = (UINT32)strtoul(end + 1, NULL, 16);
    if (!len) return;
    g_pwatch_lo = lo; g_pwatch_hi = lo + len;
    serial_printf("[pwatch] 무장: 물리 %08x..%08x · 로그 최대 %u 건 (§store-native 끔)\n",
                  (UINT64)g_pwatch_lo, (UINT64)g_pwatch_hi, (UINT64)PWATCH_LOG_MAX);
}
void pwatch_hit(UINT32 gpa, UINT32 w, UINT64 val, const char *via)
{
    if (++g_pwatch_hits > PWATCH_LOG_MAX) return;
    UINT64 old = 0;
    if (gpa_in_ram(gpa, w)) __builtin_memcpy(&old, guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFFu), w > 8 ? 8 : w);
    UINT64 m = w >= 8 ? ~0ull : ((1ull << (8 * w)) - 1);
    const jit_cpu_t *c = g_jit_active_c;
    if (!c) {
        serial_printf("[pwatch] #%u %08x w=%u %lx -> %lx via %a — JIT CPU 밖 (장치·호스트)\n",
                      (UINT64)g_pwatch_hits, (UINT64)gpa, (UINT64)w, old & m, val & m, via);
        return;
    }
    UINT64 fl = c->rflags;
    serial_printf("[pwatch] #%u %08x w=%u %lx -> %lx via %a  <- %04x:%08x (base %08x) %a cpl=%u cr3=%08x ss:esp=%04x:%08x eax=%08x ecx=%08x esi=%08x edi=%08x\n",
                  (UINT64)g_pwatch_hits, (UINT64)gpa, (UINT64)w, old & m, val & m, via,
                  (UINT64)c->seg[VM_SEG_CS].selector, (UINT64)c->rip, (UINT64)(UINT32)c->seg[VM_SEG_CS].base,
                  (fl & (1u << 17)) ? "v86" : (c->cr0 & 1u) ? "pm" : "rm", (UINT64)c->cpl, (UINT64)(UINT32)c->cr3,
                  (UINT64)c->seg[VM_SEG_SS].selector, (UINT64)c->gpr[4],
                  (UINT64)c->gpr[0], (UINT64)c->gpr[1], (UINT64)c->gpr[6], (UINT64)c->gpr[7]);
    if (!(c->cr0 & 1u) || (fl & (1u << 17))) {        /* 실모드·V86: 코드 선형 = 물리 (V86 은 낮은 메모리 항등 매핑 가정) */
        UINT32 cl = (UINT32)(c->seg[VM_SEG_CS].base + c->rip) - 0x20u;
        if (gpa_in_ram(cl, 0x30)) {
            char hx[0x30 * 3 + 1]; static const char D[] = "0123456789abcdef";
            for (UINT32 i = 0; i < 0x30; i++) { UINT8 b = guest_pages[(cl + i) >> GUEST_PAGE_SHIFT][(cl + i) & 0xFFFu];
                hx[i*3] = D[b >> 4]; hx[i*3+1] = D[b & 15]; hx[i*3+2] = (i == 0x1F) ? '|' : ' '; }
            hx[0x30 * 3] = 0;
            serial_printf("[pwatch]   코드 @%08x(-0x20): %a\n", (UINT64)cl, hx);
        }
    }
    /* 페이징이면 그 CR3 아래에서 이 프레임을 가리키는 PTE 를 전부 찾는다 (CR3 이 바뀔 때만) — «누가 이 물리 페이지를 나눠 줬나»
     *   의 다음 감시 대상 (그 PTE 의 물리 주소) */
    static UINT32 last_cr3 = ~0u;
    UINT32 cr3 = (UINT32)c->cr3 & ~0xFFFu;
    if ((c->cr0 & (1ull << 31)) && cr3 != last_cr3 && gpa_in_ram(cr3, 0x1000)) {
        last_cr3 = cr3;
        for (UINT32 i = 0; i < 1024; i++) {
            UINT32 pde = *(UINT32 *)(guest_pages[cr3 >> GUEST_PAGE_SHIFT] + i * 4u);
            if (!(pde & 1u) || (pde & 0x80u) || !gpa_in_ram(pde & ~0xFFFu, 0x1000)) continue;
            for (UINT32 j = 0; j < 1024; j++) {
                UINT32 pa = (pde & ~0xFFFu) + j * 4u;
                UINT32 pte = *(UINT32 *)(guest_pages[pa >> GUEST_PAGE_SHIFT] + (pa & 0xFFFu));
                if ((pte & 1u) && (pte & ~0xFFFu) == (gpa & ~0xFFFu))
                    serial_printf("[pwatch]   cr3 %08x: 선형 %08x → 프레임 %08x  PTE @물리 %08x = %08x (PDE[%u] = %08x)\n",
                                  (UINT64)cr3, (UINT64)((i << 22) | (j << 12)), (UINT64)(gpa & ~0xFFFu), (UINT64)pa, (UINT64)pte,
                                  (UINT64)i, (UINT64)pde);
            }
        }
    }
}

#if DEBUG_MODE >= 1

UINT32 g_wwatch_lo, g_wwatch_hi;
int    g_wwatch_ready;

#define WATCH_LOG_MAX 64u   /* 적중 로그 상한 (창 전체) — 특정 적중은 TRAP 의 N 으로 고른다 */
static UINT64 g_hits;

/* 창은 TRAP 스펙에서 온다 (TRAP=wwatch:<lin>[:<len>…]).  g_wwatch_lo/hi 는 모든 창의 «외곽» —
 * 핫패스 거르개와 문자열 벌크의 사양 판정이 이것 하나를 본다. */
void wwatch_arm_once(void)
{
    g_wwatch_ready = 1;
    UINT32 lo = 0, hi = trap_watch_window(TRAP_WWATCH, &lo);
    if (!hi) return;
    g_wwatch_lo = lo;
    g_wwatch_hi = hi;
    /* ★JIT 의 §store-native 를 끈다 — 그 경로는 이 깔때기를 지나지 않으므로, 워치가
     * 무장하면 store 는 다시 lmem_put 으로 와야 «무조건 잡힌다» 가 성립한다.
     * 전역 게이트라 이미 번역된 블록에도 즉시 먹는다(번역 캐시 플러시 불필요). */
    { extern void jit_store_native_refresh(void); jit_store_native_refresh(); }
    serial_printf("[wwatch] 무장: 외곽 lin=%x..%x, 로그 최대 %u 건 (창·행동 = TRAP=wwatch:…)\n",
                  (UINT64)g_wwatch_lo, (UINT64)g_wwatch_hi, (UINT64)WATCH_LOG_MAX);
}

void wwatch_report(UINT32 lin, UINT32 w, UINT64 val, UINT16 cs, UINT32 eip,
                   UINT32 eax, UINT32 ecx, UINT32 edx)
{
    if (!trap_watch_count(TRAP_WWATCH, lin, w)) return;   /* 외곽만 걸렸다 — 어느 창도 아니다 */
    g_hits++;
    /* Only the bytes the store actually commits — an 8-byte `val` carrying a
     * 1-byte store printed the caller's register garbage above the low byte and
     * read like a wild value.  ★Mask, do not use a `%*` width: this project's
     * serial_printf has no star-width and silently ate the next argument, which
     * shifted every field after it (measured 2026-08-21 — the log claimed
     * cs=0002 eip=00000000). */
    UINT64 shown = (w >= 8) ? val : (val & ((1ull << (8 * w)) - 1));

    if (g_hits <= WATCH_LOG_MAX)
        serial_printf("[wwatch] #%lu lin=%08x w=%u val=%08lx  <- %04x:%08x  "
                      "eax=%08x ecx=%08x edx=%08x  blk=%lu\n",
                      g_hits, (UINT64)lin, (UINT64)w, shown,
                      (UINT64)cs, (UINT64)eip,
                      (UINT64)eax, (UINT64)ecx, (UINT64)edx, blkring_count());

    /* §1.1 — 감지+로그는 위에서 무조건.  행동은 로그 «뒤» 에 스펙마다 (N 번째·nz):
     *   wwatch:<lin>[:<len>]/act        — 그 창의 첫 적중
     *   wwatch:<lin>:<len>:N/act        — N 번째
     *   wwatch:<lin>:<len>:0:nz/act     — 첫 «0 아닌» 적중 (로더 zero-fill 뒤 진짜 writer)
     *   …/log                           — 감지·로그만 */
    trap_watch_fire(TRAP_WWATCH, lin, w, (BOOLEAN)(shown != 0));
}

/* ── 읽기 워치포인트 (store 대칭) ─────────────────────────────────────────────
 * wwatch_load 는 lmem_get_core 진입부(읽기 «전»)에서 불린다 — 「누가 X 를 읽나」(cs:eip)가
 * 핵심.  값은 여기서 아직 안 읽혔으므로 로그에 안 낸다(그 자리 val=0). */
UINT32 g_rwatch_lo, g_rwatch_hi;
int    g_rwatch_ready;
static UINT64 g_rhits;

void rwatch_arm_once(void)
{
    g_rwatch_ready = 1;
    UINT32 lo = 0, hi = trap_watch_window(TRAP_RWATCH, &lo);
    if (!hi) return;
    g_rwatch_lo = lo;
    g_rwatch_hi = hi;
    /* ★JIT 의 §load-native 를 끈다 — 무장하면 읽기가 정본 깔때기(lmem_get_core)로 와야
     * «무조건 잡힌다» 가 성립.  전환 시 res-tail(§rdoff) 재-굽기+flush 는 refresh 가 한다. */
    { extern void jit_load_native_refresh(void); jit_load_native_refresh(); }
    serial_printf("[rwatch] 무장: 외곽 lin=%x..%x, 로그 최대 %u 건 (창·행동 = TRAP=rwatch:…)\n",
                  (UINT64)g_rwatch_lo, (UINT64)g_rwatch_hi, (UINT64)WATCH_LOG_MAX);
}

void rwatch_report(UINT32 lin, UINT32 w, UINT64 val, UINT16 cs, UINT32 eip,
                   UINT32 eax, UINT32 ecx, UINT32 edx)
{
    (void)val;                    /* 읽기 «전» 훅이라 값은 아직 없다 (참고 wwatch.h) */
    if (!trap_watch_count(TRAP_RWATCH, lin, w)) return;
    g_rhits++;
    if (g_rhits <= WATCH_LOG_MAX)
        serial_printf("[rwatch] #%lu lin=%08x w=%u READ  <- %04x:%08x  "
                      "eax=%08x ecx=%08x edx=%08x  blk=%lu\n",
                      g_rhits, (UINT64)lin, (UINT64)w,
                      (UINT64)cs, (UINT64)eip,
                      (UINT64)eax, (UINT64)ecx, (UINT64)edx, blkring_count());
    trap_watch_fire(TRAP_RWATCH, lin, w, TRUE);   /* 읽기 전이라 nz 는 뜻이 없다 */
}

#endif /* DEBUG_MODE >= 1 */
