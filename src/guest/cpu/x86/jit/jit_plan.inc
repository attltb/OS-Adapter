/* ── ★§one-pass — 명령 레코드 (블록 안 명령 k 의 바이트·길이·페이서 사이클) ──────────────────────────────────────
 *
 * 번역 루프가 명령마다 표 길이(`jit_ilen`)로 끝 판정을 하고 사이클을 센 뒤 디코더가 곧장 낸다.  레코드는 페이서(출구 사이클 ·
 * 블록 안 되돌기 몸통)가 읽는 것만 든다. */

/* ★§pre-walk — 명령의 접두 훑기는 명령마다 한 번 (DESIGN-JIT-EMIT-C §9): 직접 방출기 (`jit_fast`) 와 페이서의 타이밍 서술자가
 *   같은 결과를 읽는다.  규칙 = 디코더: 겹쳐도 받고 세그먼트는 마지막이 이긴다 · LOCK 은 건너뛴다 · 15 바이트가 다 접두면 p = 15. */
typedef struct {
    UINT8 p;                            /* 접두 바이트 수 = 옵코드 자리 */
    UINT8 opsz, adrsz, rep, repne;
    INT8  seg;                          /* 세그먼트 덮어쓰기 (VM_SEG_*) · -1 = 없음 */
} jpre_t;
static inline void jit_pre_walk(const UINT8 *ib, jpre_t *r)
{
    UINT32 p = 0;
    r->opsz = r->adrsz = r->rep = r->repne = 0u; r->seg = -1;
    for (; p < 15u; p++) {
        const UINT8 x = ib[p];
        if (x == 0x66u) { r->opsz = 1u; continue; }
        if (x == 0x67u) { r->adrsz = 1u; continue; }
        if (x == 0xF0u) continue;
        if (x == 0xF2u || x == 0xF3u) { r->rep = 1u; r->repne = (UINT8)(x == 0xF2u); continue; }
        if (x == 0x26u || x == 0x2Eu || x == 0x36u || x == 0x3Eu || x == 0x64u || x == 0x65u) {
            r->seg = (INT8)((x == 0x26u) ? VM_SEG_ES : (x == 0x2Eu) ? VM_SEG_CS : (x == 0x36u) ? VM_SEG_SS : (x == 0x3Eu) ? VM_SEG_DS : (x == 0x64u) ? VM_SEG_FS : VM_SEG_GS);
            continue; }
        break;
    }
    r->p = (UINT8)p;
}

typedef struct jplan_insn {
    int    fl;                          /* 명령 길이 */
    const UINT8 *ib;                    /* 명령 바이트 — 호스트 페이지 안 (§9.1) 이거나 `bounce` */
    UINT8  bounce[15];                  /* 페이지 끝 근처 · RAM 아닌 코드 페이지의 15 B 창 */
    jpre_t pre;                         /* §pre-walk */
    UINT8  fetch_valid;
    UINT32 fetch_badlin;
    UINT8  straddle;                    /* 이 명령이 페이지를 걸친다 — 앞에 꼬리 바이트 검사를 낸다 */
    /* ── §pacer 사이클 회계 (docs/cpu/DESIGN-PACER.md §5.1 · §5.4) ── */
    UINT8  cyc_exit_extra;              /* 이 명령 «뒤» 에서 블록을 떠나면 더 드는 사이클 (P6: 채우던 디코드 묶음) */
    UINT32 cyc_cum;                     /* 블록 시작부터 이 명령까지의 사이클 — 출구 = cyc_cum + cyc_exit_extra */
    cpu_tdesc_t td;                     /* §p6-desc — 타이밍 서술자 (블록 안 되돌기 몸통이 스케줄만 다시 돈다) */
} jplan_insn_t;

/* 디코더의 플래그 내림 */
static void jit_flush_act(jit_emit_t *e, UINT8 *flags_live) { jit_flush_flags(e, flags_live); }
