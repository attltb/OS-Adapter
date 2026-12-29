#ifndef GUEST_DEBUG_WWATCH_H
#define GUEST_DEBUG_WWATCH_H

#include <efi.h>
#include "tools/debug/config.h"

/*
 * wwatch — guest LINEAR write watchpoint.
 *
 * Answers one question the block ring structurally cannot: «who wrote this
 * byte».  The ring records block STARTS, so pinning a store means guessing
 * which address a block begins at — and a guess that is wrong reports "never
 * visited", which reads exactly like "that code did not run".  That mistake
 * cost two wrong conclusions on 2026-08-21 (a fall-through address watched as
 * if it were a branch target, twice).  A watchpoint keys on the DATA, so there
 * is nothing to guess.
 *
 * Coverage (WRITE) — store 는 정본 깔때기 lmem_put_core 에서 잡는다(wwatch_store).  평시엔
 * JIT 이 인라인으로 저장하지만, 워치가 무장하면 §store-native(g_jit_store_native_off)가 모든
 * 쓰기를 그 깔때기로 보낸다(mem_put proc 의 store_native_off 게이트).  string(str_store_ref)·
 * 디스크립터 A/D(write_desc_byte)는 자체 wwatch_store 호출.
 *
 * Coverage (READ) — 읽기는 정본 깔때기 lmem_get_core 에서 잡는다(wwatch_load).  읽기 워치가
 * 무장하면 §load-native(g_load_native_off)가 모든 읽기를 그 깔때기로 보낸다(mem_get proc 의
 * load_native_off 게이트).  RMW 의 읽어-되돌림은 쓰기 경로(mem_put proc)에 있으므로, 거기서도
 * 읽기 워치 무장 시 leaf_slow_get → lmem_get_core 로 흘러 wwatch_load 가 잡는다.
 *
 * ★NOT covered: 장치(DMA)·호스트가 직접 쓴 것.  silent watch 는 «안 바뀜» 의 증거가 아니다 —
 * 값을 전후로 비교하라.
 *
 * 창·행동은 TRAP 한 곳 (2026-09-24 — 옛 JIT_WWATCH_LIN/LEN/MAX · JIT_RWATCH_* · _DUMP* 흡수):
 *   TRAP=wwatch:<lin>[:<len>[:<N>[:nz]]]/<act>   쓰기 창 (주소 hex, 길이 기본 1)
 *   TRAP=rwatch:<lin>[:<len>[:<N>]]/<act>        읽기 창
 *   act = log(감지·로그만) · ring · snap · con …   창은 스펙마다(여럿 가능), 적중 수도 스펙마다.
 * §1.1: 적중은 항상 로그(창 전체 64 건까지).  예:
 *   TRAP=wwatch:c0012340:4/log            그 4 바이트에 쓰는 자를 로그로만
 *   TRAP=wwatch:c0012340:4:0:nz/ring      첫 «0 아닌» 쓰기에 블록 링+스냅샷 — 로더 zero-fill 을 건너뛴다
 */

#if DEBUG_MODE >= 1

extern UINT32 g_wwatch_lo, g_wwatch_hi;   /* 모든 쓰기 창의 외곽 [lo,hi); hi==0 = disarmed */
extern int    g_wwatch_ready;
extern UINT32 g_rwatch_lo, g_rwatch_hi;   /* 모든 읽기 창의 외곽 [lo,hi); hi==0 = disarmed */
extern int    g_rwatch_ready;

void wwatch_arm_once(void);
void rwatch_arm_once(void);
void wwatch_report(UINT32 lin, UINT32 w, UINT64 val, UINT16 cs, UINT32 eip,
                   UINT32 eax, UINT32 ecx, UINT32 edx);
void rwatch_report(UINT32 lin, UINT32 w, UINT64 val, UINT16 cs, UINT32 eip,
                   UINT32 eax, UINT32 ecx, UINT32 edx);

static inline void wwatch_store(UINT32 lin, UINT32 w, UINT64 val, UINT16 cs, UINT32 eip,
                                UINT32 eax, UINT32 ecx, UINT32 edx)
{
    if (!g_wwatch_ready) wwatch_arm_once();
    if (!g_wwatch_hi) return;                       /* disarmed — one predictable branch */
    if (lin >= g_wwatch_hi || lin + w <= g_wwatch_lo) return;
    wwatch_report(lin, w, val, cs, eip, eax, ecx, edx);
}

static inline void wwatch_load(UINT32 lin, UINT32 w, UINT64 val, UINT16 cs, UINT32 eip,
                               UINT32 eax, UINT32 ecx, UINT32 edx)
{
    if (!g_rwatch_ready) rwatch_arm_once();
    if (!g_rwatch_hi) return;                       /* disarmed — one predictable branch */
    if (lin >= g_rwatch_hi || lin + w <= g_rwatch_lo) return;
    rwatch_report(lin, w, val, cs, eip, eax, ecx, edx);
}

#else
static inline void wwatch_store(UINT32 lin, UINT32 w, UINT64 val, UINT16 cs, UINT32 eip,
                                UINT32 eax, UINT32 ecx, UINT32 edx)
{ (void)lin; (void)w; (void)val; (void)cs; (void)eip; (void)eax; (void)ecx; (void)edx; }
static inline void wwatch_load(UINT32 lin, UINT32 w, UINT64 val, UINT16 cs, UINT32 eip,
                               UINT32 eax, UINT32 ecx, UINT32 edx)
{ (void)lin; (void)w; (void)val; (void)cs; (void)eip; (void)eax; (void)ecx; (void)edx; }
#endif

#endif /* GUEST_DEBUG_WWATCH_H */
