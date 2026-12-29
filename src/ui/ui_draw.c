/*
 * ui_draw.c — hypervisor UI 그리기 primitive.
 *
 * vgafont16 (8×16 glyph) 을 9×16 cell 로 확장.  9번째 열은 VGA line
 * graphics 규칙 (0xC0–0xDF 글자는 8번째 열 복제, 그 외는 배경색) 을
 * 따른다.  AMI Setup 류 BIOS UI 가 박스 테두리 (0xC0–0xDF 대역) 를 연속
 * 선으로 그리는 근거.
 *
 * 모든 연산은 surface 경계에 클립하며 pixels==NULL 일 때 no-op 이다.
 * dirty_rect 갱신은 surface_dirty_mark 로 호출자가 한다 (cell 단위
 * 갱신마다 매번 mark 하면 비용이 높아서 block 그리기 끝낸 뒤 한 번).
 */

#include "ui/ui_draw.h"
#include "guest/vga/vga_fonts.h"

/* ---- helpers ----------------------------------------------------- */

static inline BOOLEAN is_line_graphics_glyph(UINT8 ch)
{
    return ch >= 0xC0 && ch <= 0xDF;
}

static inline void clip_rect(const surface_t *s,
                             UINT32 *x, UINT32 *y,
                             UINT32 *w, UINT32 *h)
{
    if (*x >= s->w || *y >= s->h) { *w = 0; *h = 0; return; }
    if (*x + *w > s->w) *w = s->w - *x;
    if (*y + *h > s->h) *h = s->h - *y;
}

/* ---- fill ---------------------------------------------------------- */

void ui_fill_rect(surface_t *s,
                  UINT32 x, UINT32 y, UINT32 w, UINT32 h,
                  UINT32 color)
{
    if (!s || !s->pixels) return;
    clip_rect(s, &x, &y, &w, &h);
    if (!w || !h) return;

    for (UINT32 dy = 0; dy < h; dy++) {
        UINT32 *row = s->pixels + (y + dy) * s->stride + x;
        for (UINT32 dx = 0; dx < w; dx++)
            row[dx] = color;
    }
}

/* ---- glyph --------------------------------------------------------- */

void ui_draw_char(surface_t *s,
                  UINT32 px, UINT32 py,
                  UINT8 ch, UINT32 fg, UINT32 bg)
{
    if (!s || !s->pixels) return;
    if (px >= s->w || py >= s->h) return;

    const UINT8 *glyph = &vgafont16[(UINT32)ch * UI_CELL_H];

    UINT32 cell_w = UI_CELL_W;
    UINT32 cell_h = UI_CELL_H;
    if (px + cell_w > s->w) cell_w = s->w - px;
    if (py + cell_h > s->h) cell_h = s->h - py;

    BOOLEAN line_gfx = is_line_graphics_glyph(ch);

    for (UINT32 row = 0; row < cell_h; row++) {
        UINT8 bits = glyph[row];
        UINT32 *dst = s->pixels + (py + row) * s->stride + px;
        for (UINT32 col = 0; col < cell_w; col++) {
            BOOLEAN on;
            if (col < 8) {
                on = (bits & (0x80 >> col)) != 0;
            } else {
                /* 9번째 열: line-graphics 글자는 col 7 복제, 그 외 배경 */
                on = line_gfx && ((bits & 0x01) != 0);
            }
            dst[col] = on ? fg : bg;
        }
    }
}

/* UTF-8 byte → codepoint.  Returns # of bytes consumed (1..4).  On any
 * malformed sequence, consume 1 byte and yield U+FFFD (rendered as '?').
 * No surrogate pair handling — CP437 doesn't reach beyond BMP anyway. */
UINT32 ui_decode_utf8(const unsigned char *p, UINT32 *cp_out)
{
    UINT32 c0 = p[0];
    if (c0 < 0x80) { *cp_out = c0; return 1; }
    if ((c0 & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        *cp_out = ((c0 & 0x1F) << 6) | (p[1] & 0x3F);
        return 2;
    }
    if ((c0 & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *cp_out = ((c0 & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        return 3;
    }
    if ((c0 & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80
        && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        *cp_out = ((c0 & 0x07) << 18) | ((p[1] & 0x3F) << 12)
                | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        return 4;
    }
    *cp_out = 0xFFFD;
    return 1;
}

/* Common Unicode punctuation → nearest CP437 byte.  Strings in source can
 * use familiar Unicode (— … " " ' ' • etc) and render as 1-cell glyphs
 * each.  Real glyphs (CJK, emoji, accented Latin) still fall through to
 * '?' — Setup font is CP437, no proper Unicode rendering.  Mapping is
 * BMP-only by construction (no codepoint above U+FFFF here). */
UINT8 ui_cp_to_cp437(UINT32 cp)
{
    if (cp < 0x80) return (UINT8)cp;
    switch (cp) {
    case 0x00A0: return 0x20;       /* NBSP                  → space     */
    case 0x00B0: return 0xF8;       /* °  degree                          */
    case 0x00B1: return 0xF1;       /* ±  plus-minus                      */
    case 0x00B7: return 0xFA;       /* ·  middle dot                      */
    case 0x00BC: return 0xAC;       /* ¼                                  */
    case 0x00BD: return 0xAB;       /* ½                                  */
    case 0x00F7: return 0xF6;       /* ÷                                  */
    case 0x2013: return 0x2D;       /* –  en-dash            → '-'        */
    case 0x2014: return 0xC4;       /* —  em-dash            → ─ (line)   */
    case 0x2018: return 0x27;       /* '                     → '          */
    case 0x2019: return 0x27;       /* '                     → '          */
    case 0x201C: return 0x22;       /* "                     → "          */
    case 0x201D: return 0x22;       /* "                     → "          */
    case 0x2022: return 0x07;       /* •  bullet                          */
    case 0x2026: return 0xFA;       /* …  ellipsis           → · (1 cell) */
    case 0x2190: return 0x1B;       /* ←  left arrow                       */
    case 0x2191: return 0x18;       /* ↑  up arrow                         */
    case 0x2192: return 0x1A;       /* →  right arrow                      */
    case 0x2193: return 0x19;       /* ↓  down arrow                       */
    default:     return '?';
    }
}

/* ---- Unicode (GNU Unifont — third_party/unifont, build/unifont_gen.c) ------
 * ASCII and what ui_cp_to_cp437 maps keep the VGA font (the Setup look); every
 * other BMP code point draws from Unifont: 8×16 = one cell, 16×16 (Hangul, CJK,
 * kana, …) = two cells.  Combining marks take no cell — they are drawn over
 * the cell before.  Decomposed Hangul (NFD — file names written by macOS) is
 * composed back into syllables (ui_next_cp). */
extern const UINT8  unifont_page[256];
extern const UINT32 unifont_off[][256];
extern const UINT8  unifont_bits[];

static const UINT8 *uf_glyph(UINT32 cp, BOOLEAN *wide)
{
    if (cp > 0xFFFF || cp == 0) return NULL;
    UINT8 pg = unifont_page[cp >> 8];
    if (!pg) return NULL;
    UINT32 o = unifont_off[pg - 1][cp & 0xFF];
    if (!o) return NULL;
    *wide = (BOOLEAN)(o >> 31);
    return &unifont_bits[o & 0x7FFFFFFFu];
}

static BOOLEAN cp_uses_vga_font_fwd(UINT32 cp);

/* A code point's glyph bits for free-pixel text (ui_gfx): 16 rows, *width_px = 8
 * (one byte a row — the VGA font for ASCII / CP437-mapped, else Unifont half-width)
 * or 16 (two bytes a row, big-endian — Unifont wide).  Never NULL: '?' stands in. */
const UINT8 *ui_glyph_bits(UINT32 cp, UINT32 *width_px)
{
    if (!cp_uses_vga_font_fwd(cp)) {
        BOOLEAN wide = FALSE;
        const UINT8 *g = uf_glyph(cp, &wide);
        if (g) { *width_px = wide ? 16 : 8; return g; }
        cp = '?';
    }
    *width_px = 8;
    return &vgafont16[(UINT32)ui_cp_to_cp437(cp) * UI_CELL_H];
}

BOOLEAN ui_cp_is_combining(UINT32 cp)
{
    return (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
           (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
           (cp >= 0xFE20 && cp <= 0xFE2F) || cp == 0x3099 || cp == 0x309A;
}

static BOOLEAN cp_uses_vga_font(UINT32 cp)
{
    return cp < 0x80 || ui_cp_to_cp437(cp) != '?';
}

static BOOLEAN cp_uses_vga_font_fwd(UINT32 cp) { return cp_uses_vga_font(cp); }

UINT32 ui_cp_cells(UINT32 cp)
{
    if (cp_uses_vga_font(cp)) return 1;
    if (ui_cp_is_combining(cp)) return 0;
    BOOLEAN wide = FALSE;
    return uf_glyph(cp, &wide) && wide ? 2 : 1;
}

UINT32 ui_next_cp(const unsigned char *p, UINT32 *cp_out)
{
    UINT32 cp, n = ui_decode_utf8(p, &cp);
    if (cp >= 0x1100 && cp <= 0x1112 && p[n]) {          /* Hangul L — try L V (T) */
        UINT32 v, nv = ui_decode_utf8(p + n, &v);
        if (v >= 0x1161 && v <= 0x1175) {
            UINT32 syl = 0xAC00 + ((cp - 0x1100) * 21 + (v - 0x1161)) * 28;
            n += nv;
            if (p[n]) {
                UINT32 t, nt = ui_decode_utf8(p + n, &t);
                if (t >= 0x11A8 && t <= 0x11C2) { syl += t - 0x11A7; n += nt; }
            }
            cp = syl;
        }
    }
    *cp_out = cp;
    return n;
}

UINT32 ui_draw_cp(surface_t *s, UINT32 px, UINT32 py, UINT32 cp, UINT32 fg, UINT32 bg)
{
    if (cp_uses_vga_font(cp)) { ui_draw_char(s, px, py, ui_cp_to_cp437(cp), fg, bg); return 1; }
    BOOLEAN wide = FALSE;
    const UINT8 *g = uf_glyph(cp, &wide);
    if (!g) { ui_draw_char(s, px, py, '?', fg, bg); return 1; }
    if (!s || !s->pixels || px >= s->w || py >= s->h) return wide ? 2 : 1;
    UINT32 cw = wide ? 2 * UI_CELL_W : UI_CELL_W, ch = UI_CELL_H;
    if (px + cw > s->w) cw = s->w - px;
    if (py + ch > s->h) ch = s->h - py;
    for (UINT32 row = 0; row < ch; row++) {
        UINT32 bits = wide ? ((UINT32)g[row * 2] << 8) | g[row * 2 + 1] : g[row];
        UINT32 gw = wide ? 16 : 8, x0 = wide ? 1 : 0;      /* 16 px centred in 18 */
        UINT32 *dst = s->pixels + (py + row) * s->stride + px;
        for (UINT32 col = 0; col < cw; col++) {
            BOOLEAN on = col >= x0 && col - x0 < gw && (bits >> (gw - 1 - (col - x0))) & 1;
            dst[col] = on ? fg : bg;
        }
    }
    return wide ? 2 : 1;
}

/* A combining mark over the cell at (px, py): its set pixels only. */
static void overlay_cp(surface_t *s, UINT32 px, UINT32 py, UINT32 cp, UINT32 fg)
{
    BOOLEAN wide = FALSE;
    const UINT8 *g = uf_glyph(cp, &wide);
    if (!g || wide || !s || !s->pixels || px >= s->w || py >= s->h) return;
    for (UINT32 row = 0; row < UI_CELL_H && py + row < s->h; row++) {
        UINT32 *dst = s->pixels + (py + row) * s->stride + px;
        for (UINT32 col = 0; col < 8 && px + col < s->w; col++)
            if (g[row] & (0x80 >> col)) dst[col] = fg;
    }
}

/* Shared walk of ui_draw_string / ui_draw_string_px. */
static void draw_utf8_px(surface_t *s, UINT32 px, UINT32 py, const char *str, UINT32 fg, UINT32 bg)
{
    if (!s || !str) return;
    const unsigned char *p = (const unsigned char *)str;
    UINT32 prev_px = px;
    BOOLEAN have_prev = FALSE;
    while (*p) {
        UINT32 cp, used = ui_next_cp(p, &cp);
        p += used;
        if (ui_cp_is_combining(cp)) {
            if (have_prev) overlay_cp(s, prev_px, py, cp, fg);
            continue;
        }
        UINT32 w = ui_cp_cells(cp);
        if (px >= s->w) break;
        ui_draw_cp(s, px, py, cp, fg, bg);
        prev_px = px; have_prev = TRUE;
        px += w * UI_CELL_W;
    }
}

void ui_draw_string(surface_t *s,
                    UINT32 cx, UINT32 cy,
                    const char *str, UINT32 fg, UINT32 bg)
{
    draw_utf8_px(s, cx * UI_CELL_W, cy * UI_CELL_H, str, fg, bg);
}

UINT32 ui_strwidth_cells(const char *str)
{
    if (!str) return 0;
    UINT32 cells = 0;
    const unsigned char *p = (const unsigned char *)str;
    while (*p) {
        UINT32 cp;
        p += ui_next_cp(p, &cp);
        cells += ui_cp_cells(cp);
    }
    return cells;
}

UINTN ui_utf8_fit(const char *str, UINT32 max_cells, UINT32 *cells_out)
{
    UINT32 cells = 0;
    const unsigned char *p = (const unsigned char *)(str ? str : "");
    const unsigned char *start = p;
    while (*p) {
        UINT32 cp, used = ui_next_cp(p, &cp), w = ui_cp_cells(cp);
        if (cells + w > max_cells) break;
        cells += w;
        p += used;
    }
    if (cells_out) *cells_out = cells;
    return (UINTN)(p - start);
}

/* ---- box ----------------------------------------------------------- */

/* CP437 box chars.  singleline ┌─┐│└┘, doubleline ╔═╗║╚╝. */
#define BOX_DSL_H   0xCD  /* ═ */
#define BOX_DSL_V   0xBA  /* ║ */
#define BOX_DSL_TL  0xC9  /* ╔ */
#define BOX_DSL_TR  0xBB  /* ╗ */
#define BOX_DSL_BL  0xC8  /* ╚ */
#define BOX_DSL_BR  0xBC  /* ╝ */

#define BOX_SSL_H   0xC4  /* ─ */
#define BOX_SSL_V   0xB3  /* │ */
#define BOX_SSL_TL  0xDA  /* ┌ */
#define BOX_SSL_TR  0xBF  /* ┐ */
#define BOX_SSL_BL  0xC0  /* └ */
#define BOX_SSL_BR  0xD9  /* ┘ */

/* character-cell shadow ▓ (0xB2).  반투명 효과는 아니고 AMI Setup 류
 * 에서 흔히 쓰는 "배경을 덮는 어두운 셀" 표현. */
#define SHADOW_GLYPH 0xB2

/* TV-faithful shadow: dst luma 가 0x40 보다 밝으면 검정, 어두우면
 * dark_gray 로 — 어두운 영역이 살짝 밝아지고 밝은 영역이 어두워진다.
 * compositor 의 apply_shadow 와 동일 식.  inline 모드용 (이미 dst 에
 * 콘텐츠가 있는 surface = composite 위에 모달/토스트가 그릴 때). */
static inline UINT32 shadow_pixel_inline(UINT32 dst)
{
    UINT32 r = (dst >> 16) & 0xFF;
    UINT32 g = (dst >>  8) & 0xFF;
    UINT32 b =  dst        & 0xFF;
    UINT32 luma = (77 * r + 150 * g + 29 * b) >> 8;
    return (luma > 0x40) ? 0x000000u : 0x00555555u;
}

void ui_draw_shadow_box(surface_t *s,
                        UINT32 cx, UINT32 cy,
                        UINT32 cw, UINT32 ch,
                        UINT32 border_color, UINT32 bg,
                        BOOLEAN inline_shadow,
                        BOOLEAN doubleline)
{
    if (!s || !s->pixels || cw < 2 || ch < 2) return;

    /* 1. 내부 bg fill (격자 기준) */
    ui_fill_rect(s,
                 cx * UI_CELL_W, cy * UI_CELL_H,
                 cw * UI_CELL_W, ch * UI_CELL_H,
                 bg);

    /* 2. border glyph */
    UINT8 h_ch, v_ch, tl, tr, bl, br;
    if (doubleline) {
        h_ch = BOX_DSL_H;  v_ch = BOX_DSL_V;
        tl = BOX_DSL_TL;   tr = BOX_DSL_TR;
        bl = BOX_DSL_BL;   br = BOX_DSL_BR;
    } else {
        h_ch = BOX_SSL_H;  v_ch = BOX_SSL_V;
        tl = BOX_SSL_TL;   tr = BOX_SSL_TR;
        bl = BOX_SSL_BL;   br = BOX_SSL_BR;
    }

    UINT32 top_y  = cy * UI_CELL_H;
    UINT32 bot_y  = (cy + ch - 1) * UI_CELL_H;
    UINT32 left_x = cx * UI_CELL_W;
    UINT32 right_x = (cx + cw - 1) * UI_CELL_W;

    /* corners */
    ui_draw_char(s, left_x,  top_y, tl, border_color, bg);
    ui_draw_char(s, right_x, top_y, tr, border_color, bg);
    ui_draw_char(s, left_x,  bot_y, bl, border_color, bg);
    ui_draw_char(s, right_x, bot_y, br, border_color, bg);

    /* horizontal edges */
    for (UINT32 i = 1; i < cw - 1; i++) {
        UINT32 gx = (cx + i) * UI_CELL_W;
        ui_draw_char(s, gx, top_y, h_ch, border_color, bg);
        ui_draw_char(s, gx, bot_y, h_ch, border_color, bg);
    }

    /* vertical edges */
    for (UINT32 i = 1; i < ch - 1; i++) {
        UINT32 gy = (cy + i) * UI_CELL_H;
        ui_draw_char(s, left_x,  gy, v_ch, border_color, bg);
        ui_draw_char(s, right_x, gy, v_ch, border_color, bg);
    }

    /* 3. shadow (오른쪽·아래 1 cell).
     *    - inline_shadow=FALSE (기본, hypervisor_surface 같은 offscreen
     *      surface 용): UI_SHADOW sentinel 로 채워 compositor 가 합성
     *      시점에 dst (게스트) 픽셀 보고 resolve.
     *    - inline_shadow=TRUE (composite 같은 online surface 용): dst
     *      픽셀을 직접 읽어 apply_shadow 즉시 결과 픽셀로 치환.
     *      compositor 를 더 거치지 않으므로 sentinel 을 남기면 안 됨. */
    /* 아래 shadow: 박스 왼쪽 + 1 부터 박스 폭만큼 (오른쪽 끝 cell 포함) */
    for (UINT32 i = 1; i <= cw; i++) {
        UINT32 gx = (cx + i) * UI_CELL_W;
        UINT32 gy = (cy + ch) * UI_CELL_H;
        if (gx + UI_CELL_W > s->w || gy + UI_CELL_H > s->h) continue;
        if (inline_shadow) {
            for (UINT32 dy = 0; dy < UI_CELL_H; dy++) {
                UINT32 *row = s->pixels + (gy + dy) * s->stride + gx;
                for (UINT32 dx = 0; dx < UI_CELL_W; dx++)
                    row[dx] = shadow_pixel_inline(row[dx]);
            }
        } else {
            ui_fill_rect(s, gx, gy, UI_CELL_W, UI_CELL_H, UI_SHADOW);
        }
    }
    /* 오른쪽 shadow: 박스 위 + 1 부터 박스 높이만큼 (모서리 제외) */
    for (UINT32 i = 1; i < ch; i++) {
        UINT32 gx = (cx + cw) * UI_CELL_W;
        UINT32 gy = (cy + i) * UI_CELL_H;
        if (gx + UI_CELL_W > s->w || gy + UI_CELL_H > s->h) continue;
        if (inline_shadow) {
            for (UINT32 dy = 0; dy < UI_CELL_H; dy++) {
                UINT32 *row = s->pixels + (gy + dy) * s->stride + gx;
                for (UINT32 dx = 0; dx < UI_CELL_W; dx++)
                    row[dx] = shadow_pixel_inline(row[dx]);
            }
        } else {
            ui_fill_rect(s, gx, gy, UI_CELL_W, UI_CELL_H, UI_SHADOW);
        }
    }
}

/* ====================================================================
 * GUI primitive — 픽셀 좌표 자유 배치 (스냅샷 UI GUI 영역, 스크린샷 갤러리)
 * ==================================================================== */

void ui_draw_string_px(surface_t *s,
                       UINT32 px, UINT32 py,
                       const char *str, UINT32 fg, UINT32 bg)
{
    draw_utf8_px(s, px, py, str, fg, bg);
}

void ui_draw_image(surface_t *s,
                   UINT32 dst_x, UINT32 dst_y,
                   const UINT32 *src, UINT32 src_w, UINT32 src_h)
{
    if (!s || !s->pixels || !src || src_w == 0 || src_h == 0) return;
    if (dst_x >= s->w || dst_y >= s->h) return;

    UINT32 copy_w = src_w;
    UINT32 copy_h = src_h;
    if (dst_x + copy_w > s->w) copy_w = s->w - dst_x;
    if (dst_y + copy_h > s->h) copy_h = s->h - dst_y;

    for (UINT32 y = 0; y < copy_h; y++) {
        const UINT32 *src_row = src + (UINTN)y * src_w;
        UINT32 *dst_row = s->pixels + (UINTN)(dst_y + y) * s->stride + dst_x;
        for (UINT32 x = 0; x < copy_w; x++) {
            dst_row[x] = src_row[x] & 0x00FFFFFFu;
        }
    }
}

void ui_draw_image_roi(surface_t *s,
                       UINT32 dst_x, UINT32 dst_y,
                       const UINT32 *src, UINT32 src_w, UINT32 src_h,
                       UINT32 roi_x, UINT32 roi_y,
                       UINT32 roi_w, UINT32 roi_h)
{
    if (!s || !s->pixels || !src) return;
    if (dst_x >= s->w || dst_y >= s->h) return;
    if (roi_x >= src_w || roi_y >= src_h) return;

    if (roi_x + roi_w > src_w) roi_w = src_w - roi_x;
    if (roi_y + roi_h > src_h) roi_h = src_h - roi_y;
    if (dst_x + roi_w > s->w)  roi_w = s->w - dst_x;
    if (dst_y + roi_h > s->h)  roi_h = s->h - dst_y;
    if (roi_w == 0 || roi_h == 0) return;

    for (UINT32 y = 0; y < roi_h; y++) {
        const UINT32 *src_row = src + (UINTN)(roi_y + y) * src_w + roi_x;
        UINT32 *dst_row = s->pixels + (UINTN)(dst_y + y) * s->stride + dst_x;
        for (UINT32 x = 0; x < roi_w; x++) {
            dst_row[x] = src_row[x] & 0x00FFFFFFu;
        }
    }
}

void ui_draw_image_letterbox(surface_t *s,
                             UINT32 dst_x, UINT32 dst_y,
                             UINT32 dst_w, UINT32 dst_h,
                             const UINT32 *src,
                             UINT32 src_w, UINT32 src_h,
                             UINT32 bg_color)
{
    if (!s || !s->pixels) return;
    if (dst_x >= s->w || dst_y >= s->h) return;
    if (dst_x + dst_w > s->w) dst_w = s->w - dst_x;
    if (dst_y + dst_h > s->h) dst_h = s->h - dst_y;
    if (dst_w == 0 || dst_h == 0) return;

    /* 1. 전체 영역 bg_color 로 (letterbox 빈공간 색 + src 없을 때 폴백). */
    ui_fill_rect(s, dst_x, dst_y, dst_w, dst_h, bg_color);

    if (!src || src_w == 0 || src_h == 0) return;

    /* 2. aspect 보존하며 src 를 (dst_w × dst_h) 안에 최대 fit. */
    UINT32 scaled_w, scaled_h;
    if ((UINT64)src_w * dst_h > (UINT64)dst_w * src_h) {
        scaled_w = dst_w;
        scaled_h = (UINT32)(((UINT64)dst_w * src_h) / src_w);
    } else {
        scaled_h = dst_h;
        scaled_w = (UINT32)(((UINT64)dst_h * src_w) / src_h);
    }
    if (scaled_w == 0) scaled_w = 1;
    if (scaled_h == 0) scaled_h = 1;

    UINT32 ox = dst_x + (dst_w - scaled_w) / 2;
    UINT32 oy = dst_y + (dst_h - scaled_h) / 2;

    /* 3. nearest-neighbor 스케일 + sentinel 마스킹 (raw 게스트 픽셀 안전망). */
    for (UINT32 y = 0; y < scaled_h; y++) {
        UINT32 sy = (UINT32)(((UINT64)y * src_h) / scaled_h);
        const UINT32 *src_row = src + (UINTN)sy * src_w;
        UINT32 *dst_row = s->pixels + (UINTN)(oy + y) * s->stride + ox;
        for (UINT32 x = 0; x < scaled_w; x++) {
            UINT32 sx = (UINT32)(((UINT64)x * src_w) / scaled_w);
            dst_row[x] = src_row[sx] & 0x00FFFFFFu;
        }
    }
}
