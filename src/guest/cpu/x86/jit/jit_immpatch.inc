/* ── ★§imm-patch — 즉치 패치-스루: 「즉치만 바뀐 자기수정」 은 재번역하지 않는다 (2026-09-21) ──
 *
 * 왜.  DOS Doom 의 어셈블리 렌더러(R_DrawColumn/R_DrawSpan)는 스텝 상수를 루프의
 * `add ebp, imm32` **즉치에 직접 써 넣는다** — 컬럼마다.  실기에선 파이프라인 플러시
 * 수십 사이클이지만 우리는 «바이트가 바뀌었다 → 재번역» 이라 블록당 ~8 µs 였고, 초당
 * 3 만 번이면 vCPU 시간의 25 % 다 (perf + §smc-census, timedemo 41 fps = PPro-120 의 0.77×).
 *
 * 무엇.  블록마다 «즉치 자리표»(`jit_impsite_t`)를 붙인다 — 호스트 코드의 어느 바이트가
 * 게스트 원본의 어느 바이트를 **그대로** 담고 있나.  코드 페이지 쓰기(§smc-guard
 * `sg_enforce_block`)가 바꾼 바이트가 전부 자리표 안이면 호스트 즉치·원본 트레일러만
 * 갱신하고 블록을 그대로 쓴다.  실행 코드의 다른 바이트는 그대로다.
 *
 * 판정은 두 사실의 «만남» 이고 둘 다 번역 시점에만 있다 (적응형은 순환이라 버렸다):
 *   ① 디코더의 사실 — 이 명령의 imm 이 «어느 소스 바이트» 인가 (`g_jcf`, read_imm 이 적는다).
 *   ② 방출기의 사실 — 그 값을 «어느 호스트 바이트» 에 썼나 (`jf_imm_site` · 손 스텐실의 IMM 값 구멍은 `jlink_place`).
 * IMM 레시피 구멍은 굽기 규칙상 **언제나 `imm` 필드에서 온다** (`jed_voff_field`).  그래서
 * 「구멍 크기 == 필드 폭 && 쓴 바이트 == 필드 바이트」 면 그대로 담은 것이고 자리가 된다.
 * 하나라도 변환됐으면(부호확장·절단·둘 이상 후보) 그 **명령의 자리를 전부 버린다** —
 * 표에 없는 필드는 바뀌면 재번역이라 느려질 뿐 틀리지 않는다.
 *
 * 자리를 «안» 만드는 명령 (보수측):
 *   · rip 을 정하는 명령(분기·CALL·INT — `ripf & SETS`, 내보내는 rel32, TARGET_RIP 구멍):
 *     즉치가 엣지 목표(`edge_rip`)·rel32 링크에도 접혀 있어 구멍만 고치면 링크가 낡는다.
 *   · 방출기가 변환된 즉치를 쓴 명령(`g_imp_bad`)·못 낸 명령 — 번역 루프가 자리를 버린다.
 *   · `g_jcf` 가 넘친 명령 (필드 8 개 초과 — 실제론 없다). */

static UINT8  g_imp_bad;          /* 이 명령: 자리를 믿을 수 없다 (변환된 즉치 사용·분기·후보 둘·기록 넘침) */
static UINT64 g_imp_saved;        /* 코드 쓰기에서 즉치만 갱신하고 살린 횟수 (`sg_enforce_block`) */
static UINT64 g_imp_overflow;     /* 블록의 자리표(32)가 찼다 — 그 명령은 표 없이 */

/* ② 링커의 사실 — IMM 값 구멍 하나가 `p` 에 `size` 바이트로 `val` 을 썼다. */
/* §mat-hole — 판정(① 디코더의 사실과 만나는가)과 자리 기록을 가른다: 재료 안의 즉치는 접근 헬퍼가 재료를 놓는 «사본마다» 기록한다
 *   (`jlink_mat_put`).  TRUE = 자리가 될 수 있다 (`*src` = 원본 첨자) · FALSE = 이 명령의 자리를 믿을 수 없다 (g_imp_bad). */
static BOOLEAN jimp_resolve(const jlink_host_t *H, const jlink_frag_t *f, UINT8 m, UINT8 size, UINT32 val, UINT16 *src);
static void jimp_append(UINT8 *cnt, UINT32 p, UINT16 src, UINT8 size)
{
    if (g_imp_bad || !cnt) return;
    if (*cnt >= JIT_IMP_MAX) { g_imp_overflow++; g_imp_bad = 1u; return; }
    if (p > 0xFFFFu) { g_imp_bad = 1u; return; }
    g_imp[*cnt].off = (UINT16)p; g_imp[*cnt].src = src; g_imp[*cnt].width = size; g_imp[*cnt].kind = JIMP_K_RAW;
    (*cnt)++;
}
static void jimp_note_hole(const jlink_host_t *H, const jlink_frag_t *f, UINT8 m, UINT8 size, UINT32 val, UINT32 p, UINT8 *cnt)
{
    UINT16 src = 0;
    if (g_imp_bad || !cnt) return;
    if (jimp_resolve(H, f, m, size, val, &src)) jimp_append(cnt, p, src, size);
}
static BOOLEAN jimp_resolve(const jlink_host_t *H, const jlink_frag_t *f, UINT8 m, UINT8 size, UINT32 val, UINT16 *src)
{
    if (g_imp_bad) return FALSE;
    if (!H || !H->acc || !H->acc->st || !f || g_jcf_n == 0xFFu) { g_imp_bad = 1u; return FALSE; }   /* 풀 없는 판·기록 넘침 = 모른다 */
    /* rip 을 정하는 조각 — 즉치가 엣지·링크에도 접혀 있다.  자리를 안 만든다. */
    if ((f->ripf & JLINK_RIP_SETS) || f->nexit || (f->tcmask & JLINK_TCM(JLINK_TC_TARGET_RIP))) { g_imp_bad = 1u; return FALSE; }
    /* 이 구멍이 «imm 필드» 의 첫 바이트에서 오는가 (굽기 규칙의 확인 — 아니면 모르는 모양). */
    unsigned q; UINT8 fld = (UINT8)JED_FLD_NONE;
    for (q = 0; q < f->nvar; q++) if (f->var[q].off == m) { fld = f->var[q].field; break; }
    if (fld != (UINT8)JED_FLD_IMM) { g_imp_bad = 1u; return FALSE; }
    /* ① 디코더의 사실과 만난다 — 같은 폭·같은 바이트인 IMM 필드가 «하나» 여야 한다. */
    UINT32 mask = (size >= 4u) ? 0xFFFFFFFFu : ((1u << (8u * size)) - 1u);
    int hit = -1; unsigned n = 0;
    for (q = 0; q < g_jcf_n; q++) {
        if (g_jcf[q].kind != JCF_IMM || g_jcf[q].width != size) continue;
        if ((g_jcf[q].raw & mask) != (val & mask)) continue;
        hit = (int)q; n++;
    }
    if (n != 1u || size > 4u) { g_imp_bad = 1u; return FALSE; }   /* 변환됐거나(폭·값 불일치) 후보가 둘 */
    /* ★★imm8 은 «값이 같아도» 그대로 담은 것이 아닐 수 있다 — 시프트 카운트(`& 0x1F`)·BT 비트 오프셋(`& (w·8−1)`)
     *   처럼 방출기가 «마스크해서» 담는 필드는 번역 시점의 값이 작으면 바이트가 우연히 같다.  testcpu tcpumem sweep 이
     *   그것을 물었다 (2026-09-21: 0x15 로 번역된 자리에 0x35 를 써 넣었다 — 검증 축 =2 가 «다름» 으로 잡았다).
     *   마스크가 붙는 필드는 전부 imm8 이고 imm16/imm32 는 그대로 담긴다 — 폭 2·4 만 자리로 삼는다. */
    if (size < 2u) { g_imp_bad = 1u; return FALSE; }
    *src = (UINT16)(g_xlate_cum[H->k] + g_jcf[hit].off);
    return TRUE;
}


/* ── ★§disp-patch — 변위 자리 (2026-10-23) ────────────────────────────────────────────────────────────────────────────
 *
 * 왜.  Second Reality PLZPART 의 `setplzparas` 는 `plzline` 의 표 조회 336 개의 **disp16** 을 프레임마다 4 번 덮는다.  즉치만
 * 자리로 삼던 때는 그 쓰기마다 블록이 죽어 재번역 (창의 11~16 %) · 페이지가 «죽이는 페이지» 라 §smc-blkcap 64 B 로 3 명령 블록
 * 140 개 (상한을 끄면 같은 장면 +27 %) 였다.
 *
 * 무엇.  값으로 출처를 거꾸로 찾지 않는다 (`jimp_resolve` 와 다름) — 두 사실을 «바로» 짝짓는다:
 *   ① 생성기의 사실 — EA 헬퍼가 disp 를 쓴 호스트 오프셋과 꼴 (`jimp_note_gdisp`, 생성 코드가 부른다 · 생성 시점 상수).
 *   ② 디코더의 사실 — 이 명령의 disp 필드 (`g_jcf` 의 JCF_DISP — ModRM 명령엔 하나).
 * ①은 원본 첨자를 모르므로 PENDING 으로 적고, 명령 끝 (`jimp_resolve_disp`) 에서 ②로 채운다.  `g_imp` 에 바로 넣으므로 방출기의
 * 되감기 (`imp_n` 복원) 를 그대로 탄다.
 *
 * 지키는 것.
 *   · 호스트 바이트를 되읽어 «원본에서 그 꼴로 만든 값» 과 같아야 자리다 — EA 헬퍼에 disp 가 아닌 값 (far 포인터의 disp+2 ·
 *     상수 접힘) 이 들어왔으면 다르다 → 이 명령의 자리를 버린다.
 *   · disp 를 생성기 밖 (손 C) 에서 구운 명령은 그 사본이 표에 없다 — 그 자리에서 `g_imp_bad` (jit_proc_rcp.inc · 손 LEA).
 *   · 블록 버퍼 밖 (공유 스텁) 에 쓴 사본은 `e->imp_n` 이 없는 방출기라 애초에 안 적힌다 — 그 명령이 블록 안에도 사본을 냈으면
 *     블록 안 사본만 고쳐 틀린다.  그래서 블록 방출기가 아닌 데로 EA 를 낸 경로도 `g_imp_bad` 를 세운다 (`jimp_note_gdisp` 의
 *     imp_n 없는 갈래). */
static UINT8 g_imp_dsp_offblk;   /* 이 명령: 블록 방출기 밖으로 EA 변위를 냈다 */
static inline void jimp_note_gdisp(jit_emit_t *e, UINT32 p, UINT8 kind)
{
    if (!e->imp_n) { g_imp_dsp_offblk = 1u; return; }
    if (g_imp_bad) return;
    if (*e->imp_n >= JIT_IMP_MAX) { g_imp_overflow++; g_imp_bad = 1u; return; }
    if (p > 0xFFFFu) { g_imp_bad = 1u; return; }
    g_imp[*e->imp_n].off = (UINT16)p; g_imp[*e->imp_n].src = JIMP_SRC_PENDING; g_imp[*e->imp_n].width = 0u; g_imp[*e->imp_n].kind = kind;
    (*e->imp_n)++;
}
/* 원본 폭 `w` 의 값 `raw` → 꼴 `kind` 의 호스트 바이트 (`*hw` = 호스트 폭).  FALSE = 그 꼴로 담을 수 없다 (SX8 범위 밖). */
static inline BOOLEAN jimp_site_bytes(UINT8 kind, UINT8 w, UINT32 raw, UINT32 *out, UINT8 *hw)
{
    const INT32 sx = (w == 1u) ? (INT32)(INT8)raw : (w == 2u) ? (INT32)(INT16)raw : (INT32)raw;
    switch (kind) {
    case JIMP_K_SX32: *out = (UINT32)sx; *hw = 4u; return TRUE;
    case JIMP_K_ZX32: *out = (w == 1u) ? (UINT32)(UINT16)(INT16)(INT8)raw : (w == 2u) ? (raw & 0xFFFFu) : raw; *hw = 4u; return TRUE;
    case JIMP_K_SX8:  if (sx < -128 || sx > 127) return FALSE; *out = (UINT32)(UINT8)sx; *hw = 1u; return TRUE;
    default:          *out = raw; *hw = w; return TRUE;   /* RAW */
    }
}
/* 명령 끝 — 이 명령이 적은 PENDING 자리 [from, *imp_n) 를 디코더의 disp 필드로 채운다.  `code` = 블록 버퍼 (되읽기). */
static void jimp_resolve_disp(const UINT8 *code, UINT32 k, UINT8 from, UINT8 to)
{
    unsigned q, n = 0; int hit = -1;
    BOOLEAN any = FALSE;
    for (q = from; q < to; q++) if (g_imp[q].src == JIMP_SRC_PENDING) { any = TRUE; break; }
    if (!any) { g_imp_dsp_offblk = 0u; return; }
    if (g_imp_dsp_offblk || g_imp_bad || g_jcf_n == 0xFFu) { g_imp_bad = 1u; g_imp_dsp_offblk = 0u; return; }
    for (q = 0; q < g_jcf_n; q++) {                 /* 디코더가 같은 ModRM 을 두 번 풀었으면 같은 필드가 두 번 — 오프셋으로 하나로 본다 */
        if (g_jcf[q].kind != JCF_DISP) continue;
        if (hit < 0) { hit = (int)q; n = 1; } else if (g_jcf[q].off != g_jcf[hit].off) n++;
    }
    if (n != 1u) { g_imp_bad = 1u; return; }
    const jcf_t *f = &g_jcf[hit];
    for (q = from; q < to; q++) {
        if (g_imp[q].src != JIMP_SRC_PENDING) continue;
        UINT32 v = 0, have = 0; UINT8 hw = 0;
        if (!jimp_site_bytes(g_imp[q].kind, f->width, f->raw, &v, &hw)) { g_imp_bad = 1u; return; }
        __builtin_memcpy(&have, code + g_imp[q].off, hw);
        if ((hw == 4u ? have : (have & 0xFFu)) != v) { g_imp_bad = 1u; return; }   /* EA 헬퍼에 disp 가 아닌 값이 들어왔다 */
        g_imp[q].src = (UINT16)(g_xlate_cum[k] + f->off); g_imp[q].width = f->width;
    }
}
