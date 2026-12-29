/* ── ★§ilen — 명령 길이 (번역 핫패스 · 앱 자체 표) ──────────────────────────────────────────────────────────────
 *
 * 1 패스 번역은 «내기 전» 에 길이가 있어야 한다 (페치 걸침 · CS 한계 · 걸침 꼬리 검사 · 페이서 사이클).  번역기(`jit_xlate_fused`)가
 * 명령을 내며 소비하는 바이트와 같은 값이어야 하고, 옵코드만 보고 표를 따라간다: 접두 → 1 바이트 표 → (0F) 0F 표 → (0F 38 · 0F 3A)
 * 그 표.  칸 = ModRM 유무 + 즉치 종류.  F6/F7 의 /0·/1 만 ModRM.reg 로 즉치가 갈린다.
 * ★0 = 이 길이 디코더가 모르는 꼴 (15 바이트를 넘는 접두 사슬 등) — 부르는 쪽은 «못 냄» 으로 끝낸다. */

enum { IL_NONE = 0, IL_B, IL_W, IL_Z, IL_WB, IL_PTR, IL_MOFFS, IL_GRP3 };   /* 즉치 종류 */
#define IL_M 0x10u                                                          /* ModRM 이 있다 */
#define IL_(m, i) ((UINT8)((m) | (i)))

static const UINT8 g_il1[256] = {
    /* 00 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_Z, 0, 0,
    /* 08 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_Z, 0, 0,
    /* 10 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_Z, 0, 0,
    /* 18 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_Z, 0, 0,
    /* 20 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_Z, 0, 0,
    /* 28 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_Z, 0, 0,
    /* 30 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_Z, 0, 0,
    /* 38 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_Z, 0, 0,
    /* 40 */ 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
    /* 50 */ 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
    /* 60 */ 0, 0, IL_(IL_M,0), IL_(IL_M,0), 0, 0, 0, 0,
    /* 68 */ IL_Z, IL_(IL_M,IL_Z), IL_B, IL_(IL_M,IL_B), 0, 0, 0, 0,
    /* 70 */ IL_B,IL_B,IL_B,IL_B,IL_B,IL_B,IL_B,IL_B, IL_B,IL_B,IL_B,IL_B,IL_B,IL_B,IL_B,IL_B,
    /* 80 */ IL_(IL_M,IL_B), IL_(IL_M,IL_Z), IL_(IL_M,IL_B), IL_(IL_M,IL_B), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0),
    /* 88 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0),
    /* 90 */ 0,0,0,0,0,0,0,0, 0, 0, IL_PTR, 0, 0, 0, 0, 0,
    /* A0 */ IL_MOFFS, IL_MOFFS, IL_MOFFS, IL_MOFFS, 0, 0, 0, 0, IL_B, IL_Z, 0, 0, 0, 0, 0, 0,
    /* B0 */ IL_B,IL_B,IL_B,IL_B,IL_B,IL_B,IL_B,IL_B, IL_Z,IL_Z,IL_Z,IL_Z,IL_Z,IL_Z,IL_Z,IL_Z,
    /* C0 */ IL_(IL_M,IL_B), IL_(IL_M,IL_B), IL_W, 0, IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,IL_B), IL_(IL_M,IL_Z),
    /* C8 */ IL_WB, 0, IL_W, 0, 0, IL_B, 0, 0,
    /* D0 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_B, IL_B, 0, 0,
    /* D8 */ IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0), IL_(IL_M,0),
    /* E0 */ IL_B, IL_B, IL_B, IL_B, IL_B, IL_B, IL_B, IL_B, IL_Z, IL_Z, IL_PTR, IL_B, 0, 0, 0, 0,
    /* F0 */ 0, 0, 0, 0, 0, 0, IL_(IL_M,IL_GRP3), IL_(IL_M,IL_GRP3), 0, 0, 0, 0, 0, 0, IL_(IL_M,0), IL_(IL_M,0),
};

/* 0F 표 — 없는 칸(0F 04 · 0A · 0C · 24-27 의 일부 · 36 · 39 · 3B-3F · A6/A7 등)은 ModRM 이 있다고 본다: 디코더가 못 내므로 길이는 안 쓰인다. */
static UINT8 g_il2[256];
static void il_init2(void)
{
    UINT32 i;
    for (i = 0; i < 256u; i++) g_il2[i] = IL_(IL_M, 0);
    /* UD2(0B) · UD1(B9) · UD0(FF) 는 디코더가 ModRM 없이 2 바이트로 소비한다 (`raise #UD` 뿐 — Win95 가 0F FF 를 덫으로 쓴다) */
    static const UINT8 none_[] = { 0x05, 0x06, 0x07, 0x08, 0x09, 0x0B, 0x0E, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x37, 0x77,
                                   0xA0, 0xA1, 0xA2, 0xA8, 0xA9, 0xAA, 0xB9, 0xC8, 0xC9, 0xCA, 0xCB, 0xCC, 0xCD, 0xCE, 0xCF, 0xFF };
    for (i = 0; i < sizeof none_; i++) g_il2[none_[i]] = 0;
    for (i = 0x80; i <= 0x8F; i++) g_il2[i] = IL_Z;                                    /* Jcc rel16/32 */
    static const UINT8 mb_[] = { 0x0F, 0x70, 0x71, 0x72, 0x73, 0xA4, 0xAC, 0xBA, 0xC2, 0xC4, 0xC5, 0xC6 };
    for (i = 0; i < sizeof mb_; i++) g_il2[mb_[i]] = IL_(IL_M, IL_B);
}

/* ModRM (+SIB +disp) 의 길이 — `p` 는 ModRM 바이트의 자리. */
static inline UINT32 il_modrm(const UINT8 *ib, UINT32 p, BOOLEAN ad32)
{
    const UINT8 m = ib[p], mod = m >> 6, rm = m & 7u;
    if (mod == 3u) return 1u;
    if (!ad32) return 1u + (mod == 1u ? 1u : (mod == 2u || (mod == 0u && rm == 6u)) ? 2u : 0u);
    UINT32 n = 1u;
    if (rm == 4u) { n++; if (mod == 0u && (ib[p + 1u] & 7u) == 5u) n += 4u; }
    else if (mod == 0u && rm == 5u) n += 4u;
    return n + (mod == 1u ? 1u : mod == 2u ? 4u : 0u);
}

/* 명령 길이 (0 = 모른다).  `is32` = CS.D. */
static UINT32 jit_ilen(const UINT8 *ib, BOOLEAN is32)
{
    static BOOLEAN init_;
    BOOLEAN opsz = FALSE, adsz = FALSE;
    UINT32 p = 0;
    if (!init_) { il_init2(); init_ = TRUE; }
    for (;; p++) {
        if (p >= 14u) return 0u;
        const UINT8 b = ib[p];
        if (b == 0x66) { opsz = TRUE; continue; }
        if (b == 0x67) { adsz = TRUE; continue; }
        if (b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x64 || b == 0x65 || b == 0xF0 || b == 0xF2 || b == 0xF3) continue;
        break;
    }
    const BOOLEAN op32 = is32 ^ opsz, ad32 = is32 ^ adsz;
    UINT8 op = ib[p++], e;
    if (op != 0x0F) e = g_il1[op];
    else {
        op = ib[p++];
        if (op == 0x38)      { p++; e = IL_(IL_M, 0); }
        else if (op == 0x3A) { p++; e = IL_(IL_M, IL_B); }
        else                 e = g_il2[op];
    }
    UINT8 reg = 0;
    if (e & IL_M) {
        if (p + 1u >= 15u) return 0u;                       /* ModRM + SIB 가 창 안이어야 한다 */
        reg = (UINT8)((ib[p] >> 3) & 7u); p += il_modrm(ib, p, ad32);
    }
    switch (e & 0x0Fu) {
    case IL_B:     p += 1u; break;
    case IL_W:     p += 2u; break;
    case IL_Z:     p += op32 ? 4u : 2u; break;
    case IL_WB:    p += 3u; break;
    case IL_PTR:   p += op32 ? 6u : 4u; break;
    case IL_MOFFS: p += ad32 ? 4u : 2u; break;
    case IL_GRP3:  if (reg < 2u) p += (op == 0xF6) ? 1u : (op32 ? 4u : 2u); break;
    default: break;
    }
    return p <= 15u ? p : 0u;
}
