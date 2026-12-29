/* ─────────────────────────────────────────────────────────────────────
 * ea_head.inc — EA 머리의 선언 + 모양 열거 (명령 상한 §insn-bound 용).
 *
 * ★전부 static 이고 전역이 없다 — 상태(표·아레나)는 «밖» 에 산다 (숨은 입력을 안 만든다 — 검증기와 대상이 전역을 공유하면 검증이 눈이 먼다).
 * ───────────────────────────────────────────────────────────────────── */
/* ★모드는 «인수» 다 (같은 이유) — seg-gate 조건이 전역을 읽지 않는다.  모양 열거는 xmode 를 직접 넘긴다.
 * 둘로 나뉜다 — ① EA 산술 · ②③ 세그먼트 변환.  RSI 목적 · RDI 스크래치.  몸은 jit.c 의 jem 잎 뒤 (조각은 emit/res.jem). */
static int jit_emit_ea_offset(jit_emit_t *e, const jea_t *j);
static int jit_emit_ea_segtrans_live(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT8 xmode,
                                     UINT32 *sites, int *nsites);
static int jit_emit_fast_ea_head_live(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT8 xmode,
                                      UINT32 *sites, int *nsites);

/* ── EA 머리의 «모양» — 명령 상한(§insn-bound)이 모양마다 한 번 내서 최대 길이를 잰다 ──────────────
 *   ① 산술(off): base 유무·폭 × index 유무·폭·미는가 × disp 유무 × a32 = 60
 *   ②③ 세그먼트 변환(seg): seg 6 × 쓰기 2 × 게이트 폭 4 × a32 2 = 96 */
#define EA_ST_SITES  4u    /* segtrans 의 slow 자리 ≤3 (expand-down 팔은 자리 하나로 모은다) */
#define EA_PART_OFF  0u
#define EA_PART_SEG  1u
#define EA_OFF_NSHAPE 60u  /* 3 base × 5 index × 2 disp × 2 a32 */
#define EA_SEG_NSHAPE 96u  /* 6 seg × 2 write × 4 gate(=w) × 2 a32  */
/* 모양 — «유무» 결정들만 들어간다.  part 가 안 쓰는 칸은 0 이다. */
typedef struct {
    UINT8 seg;        /* 0..5   */  /* seg part */
    UINT8 wr;         /* 0/1    */  /* seg part */
    UINT8 bc;         /* 0=none 1=w4 2=w2 */              /* off part */
    UINT8 ic;         /* 0=none, 1..4 = (w4|w2) × (sh=0|sh≠0) */ /* off part */
    UINT8 hd;         /* disp≠0 */                        /* off part */
    UINT8 a32;        /* addr32 */                        /* 양쪽 */
    UINT8 gc;         /* 0=gate 없음, 1=gate&w==1, 2=gate&w==2, 3=gate&w==4 */ /* seg part */
    /* 레지스터는 정준 한 쌍(RSI 목적 · RDI 스크래치)만 — 축이 아니다. */
} ea_shape_t;


static void ea_shape_decode(UINT8 part, UINT32 i, ea_shape_t *S)
{
    S->seg = S->wr = S->bc = S->ic = S->hd = S->a32 = S->gc = 0;
    S->a32 = (UINT8)(i % 2u); i /= 2u;
    if (part == EA_PART_OFF) {
        S->hd = (UINT8)(i % 2u); i /= 2u;   S->ic = (UINT8)(i % 5u); i /= 5u;
        S->bc = (UINT8)i;
    } else {
        S->gc = (UINT8)(i % 4u); i /= 4u;   S->wr = (UINT8)(i % 2u); i /= 2u;
        S->seg = (UINT8)i;
    }
}

/* 모양의 대표 피연산자 — disp 는 네 바이트가 다 0 이 아닌 값 (가장 긴 인코딩). */
static void ea_shape_jea(UINT8 part, UINT32 shape, jea_t *J)
{
    ea_shape_t S; ea_shape_decode(part, shape, &S);
    BOOLEAN has_sh = (S.ic != 0u) && ((S.ic - 1u) & 1u);
    J->base    = S.bc ? 0u : 0xFFu;
    J->index   = S.ic ? 0u : 0xFFu;
    J->base_w  = (S.bc == 2u) ? 2u : 4u;
    J->index_w = (S.ic >= 3u) ? 2u : 4u;
    J->shift   = has_sh ? 1u : 0u;
    J->seg     = S.seg;
    J->a32     = S.a32;
    J->add     = 0u;
    J->disp    = S.hd ? (INT32)0x1B2D4F63 : 0;
    J->w       = (S.gc == 3u) ? 4u : (S.gc == 2u) ? 2u : (S.gc == 1u) ? 1u : 4u;
}

/* 그 모양의 EA 머리 길이 (못 내는 모양은 0) — RSI 목적 · RDI 스크래치 */
static UINT32 ea_shape_len(UINT8 part, UINT32 shape, UINT8 *out, UINT32 cap)
{
    ea_shape_t S; ea_shape_decode(part, shape, &S);
    jea_t J; ea_shape_jea(part, shape, &J);
    jit_emit_t e = { out, 0, cap, 0, 0 , 0 };
    UINT32 sites[EA_ST_SITES]; int ns = 0;
    if (part == EA_PART_OFF) {
        if (jit_emit_ea_offset(&e, &J) != 0) return 0;
    } else {
        if (J.w != 1u && J.w != 2u && J.w != 4u) return 0;
        if (!S.gc) return 0;                          /* 게이트 없는 모양(리얼)은 없다 */
        if (jit_emit_ea_segtrans_live(&e, &J, (BOOLEAN)S.wr, 2u, sites, &ns) != 0) return 0;
    }
    return e.overflow ? 0u : e.len;
}
