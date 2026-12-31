/*
 * postfx.c — scale + center + GOP blit per setup_cfg display policy.
 *
 * src->used 영역을 활성 stretch 정책 (Integer / Stretch / Fit / 1:1) 에
 * 따라 fb 에 매핑하여 blit.  Integer / 1:1 은 source-driven, Stretch /
 * Fit 은 dst-driven nearest-neighbor.
 *
 * 정책 / source / fb 지오메트리가 바뀌면 직전 프레임의 dst rect 만
 * 검정으로 와이프하고 새 dst rect 를 다시 그린다 — fb 전체를 비우는
 * 것보다 훨씬 싸다 (Stretch → 1:1 같은 축소 전환에서만 ring 만큼 클리어,
 * Integer 2× → 3× 같은 확장 전환은 클리어 자체가 no-op).  최초 프레임만
 * fb 가 garbage 일 가능성 (backbuf 없이 GOP base 직접) 에 대비해 풀
 * 와이프.
 *
 * Stretch / Fit 의 dst-driven 픽셀당 64-bit div 가 1920×1080 에서는
 * frame budget 을 잡아먹는다.  프레임당 sx[dx] / sy[dy] LUT 를 미리
 * 만들어 인너 루프에서 인덱스 조회만 하도록 한다.  fb_color_to_hw 의
 * swap_rb 분기는 인너 루프 밖에서 한 번만 본다 (인너에는 두 가지
 * 특화 루프).
 *
 * 픽셀 포맷 변환 (0x00RRGGBB → GOP native) 은 fb_color_to_hw 로 단일
 * 지점.
 */

#include "render/postfx.h"
#include "render/fb.h"
#include "render/scale_geom.h"
#include "render/gl_postfx.h"
#include "tools/serial.h"

/* Live display policy.  setup_cfg_init() 이 부팅 시 saved 값을, ui_setup
 * 이 편집 / Discard / Load Defaults 시 pending/saved 값을 push. */
static stretch_mode_t live_mode = STRETCH_MODE_INTEGER;
static scale_cap_t    live_cap  = SCALE_CAP_AUTO;
static BOOLEAN        live_aa   = TRUE;
static BOOLEAN        live_crt  = TRUE;

/* 직전 프레임 상태 — 변경 감지 + ring wipe 용. */
static stretch_mode_t last_mode = (stretch_mode_t)0xFF;
static scale_cap_t    last_cap  = (scale_cap_t)0xFF;
static BOOLEAN        last_aa   = (BOOLEAN)0xFF;
static BOOLEAN        last_crt  = (BOOLEAN)0xFF;
static UINT16         last_scan_dim, last_mask_dim;
static UINT32         last_uw, last_uh, last_fbw, last_fbh;
static UINT32         last_off_x, last_off_y, last_dw, last_dh;
static BOOLEAN        first_frame = TRUE;
/* The destination buffer we last drew into.  Dimensions are NOT enough to know
 * the framebuffer still holds our pixels: a backend can hand us a DIFFERENT
 * buffer at the SAME size, and its contents are then whatever the allocator
 * gave it (calloc -> black).  The efifb -> GPU DRM promote does exactly that,
 * and under QEMU both sides are 1280x800, so a width/height comparison sees no
 * change, the incremental path draws only the (already-consumed) dirty rect,
 * and the fresh black buffer is what reaches the screen. */
static UINT32        *last_draw;
static UINT32         last_draw_stride;

/* Dst-driven LUT — 프레임당 한 번 채우고 한 행마다 재사용.  최대 fb
 * 폭 4096 까지 커버 (8K 디스플레이는 후순위).  Q.8 고정소수점:
 * 상위 24 비트 = src 정수 인덱스, 하위 8 비트 = 보간 weight 의 fractional. */
#define POSTFX_LUT_MAX 4096
static UINT32 sx_q_lut[POSTFX_LUT_MAX];
static UINT32 sy_q_lut[POSTFX_LUT_MAX];

/* CRT effect: scanline (짝/홀수 row) × RGB sub-pixel mask (가로 3-pixel
 * 패턴).  setter 가 scan × mask × channel-select 를 미리 합성해 [row
 * parity][m_idx] 인덱스의 단일 Q.16 LUT 으로 바꿔두기 때문에, apply_crt
 * 인너 루프는 채널당 곱셈 한 번 + 16-bit shift 한 번만 한다 (직전엔 두
 * 번 캐스케이드).  값 범위: full=256, dim 은 strength 별 (Light 224 /
 * Medium 192 / Strong 160 / Off 256=identity).  Combined max = 256*256 =
 * 65536 = 17 비트, r*combined max = 255*65536 < 2^25 라 안전. */
static UINT32 crt_combined_r[2][3];   /* [fb_dy & 1][m_idx] */
static UINT32 crt_combined_g[2][3];
static UINT32 crt_combined_b[2][3];
/* 변경 감지용 — postfx_blit 의 geom_changed 게이트가 읽어가는 raw
 * strength 값.  setter 가 이걸로 LUT 를 계산하고 같이 보관. */
static UINT16 live_scan_dim = 256;
static UINT16 live_mask_dim = 256;

/* Scanline / Mask 의 strength → dim 계수 매핑은 GPU 경로와 공유
 * (render/scale_geom.h — 밝기 매칭 근거는 거기 주석). */

/* 한 픽셀에 CRT 효과 적용 + swap_rb 처리.  m_idx 는 dx % 3 을 호출자가
 * 인너 루프에서 0→1→2→0... 으로 갱신해 매 픽셀 modulo 비용 회피.
 * live_crt 가 OFF 면 곱셈 자체를 건너뜀 — master toggle 이 Off 거나
 * master On + 두 강도 모두 Off 인 trivial identity 케이스. */
static inline UINT32 apply_crt(UINT32 rgb, BOOLEAN swap,
                               UINT32 m_idx, UINT32 fb_dy)
{
    UINT32 r = (rgb >> 16) & 0xFF;
    UINT32 g = (rgb >>  8) & 0xFF;
    UINT32 b =  rgb        & 0xFF;

    if (!live_crt) {
        return swap ? ((b << 16) | (g << 8) | r)
                    : ((r << 16) | (g << 8) | b);
    }

    UINT32 row = fb_dy & 1;
    r = (r * crt_combined_r[row][m_idx]) >> 16;
    g = (g * crt_combined_g[row][m_idx]) >> 16;
    b = (b * crt_combined_b[row][m_idx]) >> 16;

    return swap ? ((b << 16) | (g << 8) | r)
                : ((r << 16) | (g << 8) | b);
}

static inline UINT32 m_idx_next(UINT32 m)
{
    return (m == 2) ? 0 : m + 1;
}

/* §win-follow — the scale cap the picture uses now (a Follow Guest window is sized to it) */
scale_cap_t postfx_live_cap(void) { return live_cap; }

void postfx_set_display_policy(stretch_mode_t mode, scale_cap_t cap,
                               BOOLEAN aa,
                               BOOLEAN crt,
                               crt_strength_t crt_scanline,
                               crt_strength_t crt_mask)
{
    live_mode = mode;
    live_cap  = cap;
    live_aa   = aa;

    /* Combined LUT 재계산.  scan_dim 은 odd row dim, mask_dim 은 RGB
     * 패턴 비-주채널 dim.  Off → 256 (identity).
     *
     * RGB 마스크 패턴 (m_idx 별):
     *   m=0: R 주채널, G/B dim
     *   m=1: G 주채널, R/B dim
     *   m=2: B 주채널, R/G dim
     * scan: row 0 (짝수) full, row 1 (홀수) dim. */
    UINT16 scan_dim = scale_geom_scanline_dim(crt_scanline);
    UINT16 mask_dim = scale_geom_mask_dim(crt_mask);
    live_scan_dim = scan_dim;
    live_mask_dim = mask_dim;

    UINT16 sc[2] = { 256, scan_dim };
    UINT16 mr[3] = { 256,      mask_dim, mask_dim };
    UINT16 mg[3] = { mask_dim, 256,      mask_dim };
    UINT16 mb[3] = { mask_dim, mask_dim, 256      };

    for (UINT32 row = 0; row < 2; row++) {
        for (UINT32 m = 0; m < 3; m++) {
            crt_combined_r[row][m] = (UINT32)sc[row] * (UINT32)mr[m];
            crt_combined_g[row][m] = (UINT32)sc[row] * (UINT32)mg[m];
            crt_combined_b[row][m] = (UINT32)sc[row] * (UINT32)mb[m];
        }
    }

    /* Master Off 거나 두 강도 모두 Off (LUT 가 전부 65536=identity) 면
     * apply_crt 의 early-return 으로 곱셈 자체를 회피. */
    live_crt = crt && (scan_dim != 256 || mask_dim != 256);

    /* GPU 경로에도 같은 정책을 흘린다.  push 지점이 여럿이라 (부팅
     * setup_cfg_init, Setup 라이브 프리뷰 / Discard / Load Defaults,
     * 백엔드 bring-up 기본값) 각 호출자가 두 곳에 따로 넣게 하면 언젠가
     * 하나를 빠뜨려 CPU 와 GPU 화면이 갈라진다.  여기 한 곳에서 forward
     * 하면 그럴 수 없다.  GPU 가 안 올라온 빌드/머신에서는 no-op. */
    gl_postfx_set_policy(mode, cap, aa, crt, crt_scanline, crt_mask);
}

static void clear_rect_black(UINT32 ox, UINT32 oy, UINT32 w, UINT32 h)
{
    if (w == 0 || h == 0) return;

    /* CLAMP TO THE CURRENT FRAMEBUFFER — a safety net, NOT an expected case.
     * The geom_changed caller passes the PREVIOUS frame's dst rect, computed
     * against the previous fb.width/height, so if the framebuffer ever shrinks
     * underneath us this writes past the end of the new allocation (a heap
     * overflow, not a clean fault).  Bounding it is right regardless.
     *
     * But do not read this as "the framebuffer resizes and we cope".  Display
     * geometry is a CONTRACT loaded from /SETUP.INI (scale / CRT / AA); the
     * efifb -> GPU DRM promote changes the transport, never the policy, so both
     * sides land on the same display's preferred mode and the size must match.
     * A promote that resizes is a BUG in the transition, which is why
     * host_display_ensure logs it loudly instead of leaving it to this clamp. */
    if (ox >= fb.width || oy >= fb.height) return;
    if (w > fb.width  - ox) w = fb.width  - ox;
    if (h > fb.height - oy) h = fb.height - oy;

    UINT32 black = fb_color_to_hw(0);
    UINT32 stride = fb.draw_stride;
    UINT32 *base  = fb.draw + (UINTN)oy * stride + ox;
    for (UINT32 y = 0; y < h; y++) {
        UINT32 *row = base + (UINTN)y * stride;
        for (UINT32 x = 0; x < w; x++) row[x] = black;
    }
    fb_dirty_mark(oy, h);
}

static void wipe_fb_to_black(void)
{
    UINT32 black = fb_color_to_hw(0);
    UINT32 stride = fb.draw_stride;
    for (UINT32 y = 0; y < fb.height; y++) {
        UINT32 *row = fb.draw + (UINTN)y * stride;
        for (UINT32 x = 0; x < fb.width; x++) row[x] = black;
    }
    fb_dirty_mark(0, fb.height);
}

/* ---- Inner loops -------------------------------------------------- */

/* Source-driven Integer scale (정확한 정수 배율). */
static void blit_integer(const surface_t *src,
                         UINT32 sdx0, UINT32 sdy0,
                         UINT32 sdx1, UINT32 sdy1,
                         UINT32 off_x, UINT32 off_y, UINT32 scale)
{
    BOOLEAN swap = fb.swap_rb;
    UINT32 *fb_draw = fb.draw;
    UINT32  fb_str  = fb.draw_stride;
    const UINT32 *src_pix = src->pixels;
    UINT32 src_str = src->stride;

    for (UINT32 gy = sdy0; gy < sdy1; gy++) {
        const UINT32 *src_row = src_pix + (UINTN)gy * src_str;
        UINT32 base_y = off_y + gy * scale;
        for (UINT32 gx = sdx0; gx < sdx1; gx++) {
            UINT32 rgb = src_row[gx];
            UINT32 base_x = off_x + gx * scale;
            /* CRT pattern aligned to fb coords (base_x + dx, base_y + dy). */
            UINT32 m_base = (base_x) % 3;
            for (UINT32 dy = 0; dy < scale; dy++) {
                UINT32 *dst_row = fb_draw + (UINTN)(base_y + dy) * fb_str + base_x;
                UINT32 m = m_base;
                for (UINT32 dx = 0; dx < scale; dx++) {
                    dst_row[dx] = apply_crt(rgb, swap, m, base_y + dy);
                    m = m_idx_next(m);
                }
            }
        }
    }
}

/* dst-driven nearest-neighbor (Stretch / Fit, AA off) + CRT.  LUT 의
 * 정수부만 사용, fractional 무시. */
static void blit_dst_driven_nn(const surface_t *src,
                               UINT32 dx_lo, UINT32 dx_hi,
                               UINT32 dy_lo, UINT32 dy_hi,
                               UINT32 off_x, UINT32 off_y)
{
    BOOLEAN swap = fb.swap_rb;
    UINT32 *fb_draw = fb.draw;
    UINT32  fb_str  = fb.draw_stride;
    const UINT32 *src_pix = src->pixels;
    UINT32 src_str = src->stride;

    for (UINT32 dy = dy_lo; dy < dy_hi; dy++) {
        UINT32 sy_i = sy_q_lut[dy] >> 8;
        const UINT32 *row = src_pix + (UINTN)sy_i * src_str;
        UINT32 *dst_row = fb_draw + (UINTN)(off_y + dy) * fb_str + off_x;
        UINT32 fb_dy = off_y + dy;
        UINT32 m = (off_x + dx_lo) % 3;
        for (UINT32 dx = dx_lo; dx < dx_hi; dx++) {
            UINT32 sx_i = sx_q_lut[dx] >> 8;
            dst_row[dx] = apply_crt(row[sx_i], swap, m, fb_dy);
            m = m_idx_next(m);
        }
    }
}

/* dst-driven bilinear (Stretch / Fit, AA on) + CRT.  sx_q_lut / sy_q_lut 는
 * 호출 직전에 Q.8 (정수 src 인덱스 << 8 + 보간 fractional) 로 채워진
 * 상태여야 한다.  uw / uh 는 src 의 used 영역으로 boundary clamp 용. */
static void blit_dst_driven(const surface_t *src,
                            UINT32 dx_lo, UINT32 dx_hi,
                            UINT32 dy_lo, UINT32 dy_hi,
                            UINT32 off_x, UINT32 off_y,
                            UINT32 uw, UINT32 uh)
{
    BOOLEAN swap = fb.swap_rb;
    UINT32 *fb_draw = fb.draw;
    UINT32  fb_str  = fb.draw_stride;
    const UINT32 *src_pix = src->pixels;
    UINT32 src_str = src->stride;

    for (UINT32 dy = dy_lo; dy < dy_hi; dy++) {
        UINT32 sy_q = sy_q_lut[dy];
        UINT32 sy_i = sy_q >> 8;
        UINT32 sy_f = sy_q & 0xFF;
        UINT32 sy_i1 = (sy_i + 1 < uh) ? sy_i + 1 : sy_i;
        const UINT32 *row0 = src_pix + (UINTN)sy_i  * src_str;
        const UINT32 *row1 = src_pix + (UINTN)sy_i1 * src_str;

        UINT32 *dst_row = fb_draw + (UINTN)(off_y + dy) * fb_str + off_x;
        UINT32 fb_dy = off_y + dy;
        UINT32 m = (off_x + dx_lo) % 3;

        UINT32 wt_y_lo = 256 - sy_f;
        UINT32 wt_y_hi = sy_f;

        for (UINT32 dx = dx_lo; dx < dx_hi; dx++) {
            UINT32 sx_q = sx_q_lut[dx];
            UINT32 sx_i = sx_q >> 8;
            UINT32 sx_f = sx_q & 0xFF;
            UINT32 sx_i1 = (sx_i + 1 < uw) ? sx_i + 1 : sx_i;

            UINT32 p00 = row0[sx_i];
            UINT32 p10 = row0[sx_i1];
            UINT32 p01 = row1[sx_i];
            UINT32 p11 = row1[sx_i1];

            UINT32 wt_x_lo = 256 - sx_f;
            UINT32 wt_x_hi = sx_f;
            UINT32 w00 = wt_x_lo * wt_y_lo;   /* Q.16 */
            UINT32 w10 = wt_x_hi * wt_y_lo;
            UINT32 w01 = wt_x_lo * wt_y_hi;
            UINT32 w11 = wt_x_hi * wt_y_hi;

            UINT32 r = (((p00 >> 16) & 0xFF) * w00 +
                        ((p10 >> 16) & 0xFF) * w10 +
                        ((p01 >> 16) & 0xFF) * w01 +
                        ((p11 >> 16) & 0xFF) * w11) >> 16;
            UINT32 g = (((p00 >>  8) & 0xFF) * w00 +
                        ((p10 >>  8) & 0xFF) * w10 +
                        ((p01 >>  8) & 0xFF) * w01 +
                        ((p11 >>  8) & 0xFF) * w11) >> 16;
            UINT32 b = (( p00        & 0xFF) * w00 +
                        ( p10        & 0xFF) * w10 +
                        ( p01        & 0xFF) * w01 +
                        ( p11        & 0xFF) * w11) >> 16;

            UINT32 rgb = (r << 16) | (g << 8) | b;
            dst_row[dx] = apply_crt(rgb, swap, m, fb_dy);
            m = m_idx_next(m);
        }
    }
}

/* ---- Public ------------------------------------------------------- */

void postfx_invalidate(void) { last_draw = NULL; }

void postfx_blit(const surface_t *src)
{
    if (!src || !src->pixels) return;
    /* fb.draw NULL while fb.initialized is set is an inconsistent backend
     * state (a display promote / re-bringup edge that released the backbuffer
     * without installing a fresh one).  Guard it symmetrically with the src
     * check above — blitting to a NULL framebuffer segfaults (host VMM crash,
     * seen on the DRM path at a 1280x1024 modeset).  Skip the frame; the next
     * present recovers once the backend settles.  Log once with the fb state
     * to capture the cause if it recurs. */
    if (!fb.initialized || !fb.draw) {
        if (fb.initialized && !fb.draw) {
            static int logged;
            if (!logged) {
                logged = 1;
                serial_printf("[postfx] fb.draw=NULL (initialized=1 w=%d h=%d "
                              "backbuf=%x base=%x) — frame skipped\n",
                              (UINT64)fb.width, (UINT64)fb.height,
                              (UINT64)(UINTN)fb.backbuf, (UINT64)(UINTN)fb.base);
            }
        }
        return;
    }

    UINT32 uw = src->used.w;
    UINT32 uh = src->used.h;
    if (uw == 0 || uh == 0) return;

    stretch_mode_t mode = live_mode;
    scale_cap_t    cap  = live_cap;
    BOOLEAN        aa   = live_aa;
    BOOLEAN        crt  = live_crt;
    UINT16         scan_dim = live_scan_dim;     /* setter 가 미리 채움 */
    UINT16         mask_dim = live_mask_dim;

    UINT32 off_x, off_y, dw, dh;
    scale_geom_dst_rect(mode, cap, uw, uh, fb.width, fb.height,
                        &off_x, &off_y, &dw, &dh);
    if (dw == 0 || dh == 0) return;
    scale_geom_publish_view(uw, uh, dw, dh);   /* §mouse-host */

    /* AA / CRT 토글이나 강도 변화는 dst rect 는 그대로지만 픽셀 값이
     * 바뀌므로 dst 전체를 다시 그려야 한다 — geom_changed 와 동일 처리. */
    BOOLEAN geom_changed = (mode != last_mode || cap != last_cap ||
                            aa   != last_aa   || crt != last_crt ||
                            scan_dim != last_scan_dim ||
                            mask_dim != last_mask_dim ||
                            uw   != last_uw   || uh  != last_uh  ||
                            fb.width  != last_fbw || fb.height != last_fbh ||
                            fb.draw   != last_draw ||
                            fb.draw_stride != last_draw_stride);
    BOOLEAN target_swapped = (fb.draw != last_draw ||
                              fb.draw_stride != last_draw_stride);
    if (geom_changed) {
        if (first_frame || target_swapped) {
            /* 최초 프레임 — backbuf 가 zeroed 라 보통 불필요하지만,
             * backbuf 없이 GOP base 직접 쓰는 경로에 garbage 가 있을 수
             * 있으므로 한 번 풀 와이프.
             *
             * 버퍼가 교체된 경우도 같다: 옛 dst rect 만 지우는 건 "나머지
             * 픽셀은 우리가 그려둔 그대로" 라는 전제 위에 서 있는데, 새
             * 버퍼에는 그 전제가 성립하지 않는다 (내용은 할당자가 준 것). */
            wipe_fb_to_black();
            first_frame = FALSE;
        } else {
            /* 직전 프레임 dst rect 만 검정으로 — Stretch → 1:1 처럼
             * 줄어드는 전환에서 ring 잔상 제거.  새 rect 가 옛 rect 를
             * 완전히 덮으면 다음 단계 render 가 다시 칠하므로 여기 클리어
             * 는 낭비지만 분기 비용이 더 비싸 무조건 클리어. */
            clear_rect_black(last_off_x, last_off_y, last_dw, last_dh);
        }
        last_mode = mode; last_cap  = cap; last_aa = aa; last_crt = crt;
        last_scan_dim = scan_dim; last_mask_dim = mask_dim;
        last_uw   = uw;   last_uh   = uh;
        last_fbw  = fb.width; last_fbh = fb.height;
        last_draw = fb.draw;  last_draw_stride = fb.draw_stride;
        last_off_x = off_x; last_off_y = off_y;
        last_dw    = dw;    last_dh    = dh;
    }

    UINT32 sdx0, sdy0, sdx1, sdy1;
    if (geom_changed) {
        sdx0 = 0; sdy0 = 0; sdx1 = uw; sdy1 = uh;
    } else {
        sdx0 = src->dirty.x;
        sdy0 = src->dirty.y;
        sdx1 = src->dirty.x + src->dirty.w;
        sdy1 = src->dirty.y + src->dirty.h;
        if (sdx1 > uw) sdx1 = uw;
        if (sdy1 > uh) sdy1 = uh;
        if (sdx0 >= sdx1 || sdy0 >= sdy1) return;
    }

    {   /* §whole-scale — 정확히 n 배면 모드와 상관없이 픽셀 복사 (AA 할 것이 없다) */
        UINT32 scale = scale_geom_whole(uw, uh, dw, dh);
        if (scale >= 1) {
            blit_integer(src, sdx0, sdy0, sdx1, sdy1, off_x, off_y, scale);
            fb_dirty_mark(off_y + sdy0 * scale, (sdy1 - sdy0) * scale);
            return;
        }
        /* A fractional scale (Fit · Stretch), or Integer with a guest larger than the display (compute_dst_rect
         * handed back a FIT downscale rect) — the dst-driven bilinear/NN path below. */
    }

    /* STRETCH or FIT — dst-driven bilinear.  src dirty
     *   [sdx0,sdx1) x [sdy0,sdy1) 가 커버하는 dst 범위.  bilinear 는
     *   한 dst 가 src (sx_i, sx_i+1) 두 픽셀을 읽으므로 dirty 의 양 옆
     *   1 src 픽셀까지가 영향권 — 이걸 안 늘리면 dirty rect 가장자리에
     *   "직전 프레임의 dirty 픽셀로 보간된" dst 가 그대로 남아 잔상이
     *   된다 (Stretched 모드에서 마우스 커서 이동 시 테두리 잔상).
     *   추가로 sx_q 의 half-pixel center shift 때문에 nearest 기준
     *   ceil(sdx1·dw/uw) 도 upscale 시 dst 1 픽셀 정도 모자란 경우가
     *   있어 src 쪽 ±1 확장이 그것까지 같이 덮는다. */
    UINT32 b_sdx0 = (sdx0 > 0)  ? sdx0 - 1 : 0;
    UINT32 b_sdy0 = (sdy0 > 0)  ? sdy0 - 1 : 0;
    UINT32 b_sdx1 = (sdx1 < uw) ? sdx1 + 1 : uw;
    UINT32 b_sdy1 = (sdy1 < uh) ? sdy1 + 1 : uh;
    UINT32 dx_lo = (UINT32)((UINT64)b_sdx0 * dw / uw);
    UINT32 dx_hi = (UINT32)(((UINT64)b_sdx1 * dw + uw - 1) / uw);
    UINT32 dy_lo = (UINT32)((UINT64)b_sdy0 * dh / uh);
    UINT32 dy_hi = (UINT32)(((UINT64)b_sdy1 * dh + uh - 1) / uh);
    if (dx_hi > dw) dx_hi = dw;
    if (dy_hi > dh) dy_hi = dh;
    if (dx_lo >= dx_hi || dy_lo >= dy_hi) return;
    if (dx_hi > POSTFX_LUT_MAX) dx_hi = POSTFX_LUT_MAX;
    if (dy_hi > POSTFX_LUT_MAX) dy_hi = POSTFX_LUT_MAX;

    /* 프레임당 LUT 재구성 — div 비용을 인너 루프 밖으로.  Q.8: 정수
     * src 인덱스 (상위) + bilinear fractional weight (하위 8 비트).  점
     * 중심 정렬을 위해 +0.5 dst 픽셀 시프트.  uw == dw 인 경우 (Stretch
     * 식별 매핑) 자동으로 sx_f = 0 → bilinear 가 nearest 와 동일. */
    for (UINT32 dx = dx_lo; dx < dx_hi; dx++) {
        /* sx_q = ((dx + 0.5) * uw / dw) - 0.5 in Q.8 */
        INT64 num = (INT64)((2 * dx + 1)) * (INT64)uw - (INT64)dw;
        INT64 q   = (num << 7) / (INT64)dw;
        if (q < 0) q = 0;
        if (q >= (INT64)(uw << 8) - 256) q = (INT64)(uw << 8) - 256;
        sx_q_lut[dx] = (UINT32)q;
    }
    for (UINT32 dy = dy_lo; dy < dy_hi; dy++) {
        INT64 num = (INT64)((2 * dy + 1)) * (INT64)uh - (INT64)dh;
        INT64 q   = (num << 7) / (INT64)dh;
        if (q < 0) q = 0;
        if (q >= (INT64)(uh << 8) - 256) q = (INT64)(uh << 8) - 256;
        sy_q_lut[dy] = (UINT32)q;
    }

    if (aa)
        blit_dst_driven(src, dx_lo, dx_hi, dy_lo, dy_hi, off_x, off_y, uw, uh);
    else
        blit_dst_driven_nn(src, dx_lo, dx_hi, dy_lo, dy_hi, off_x, off_y);
    fb_dirty_mark(off_y + dy_lo, dy_hi - dy_lo);
}

/* One-shot geometry dump (group F) — the live display policy and the dst rect
 * it computes for the current source used-rect.  Logged from the console `shot`
 * command alongside vga_geom_dump so a single capture holds the whole
 * guest→surface→display chain.  serial_printf args are all cast to UINT64. */
void postfx_dump_geometry(const surface_t *src)
{
    UINT32 uw = src ? src->used.w : 0;
    UINT32 uh = src ? src->used.h : 0;
    UINT32 off_x = 0, off_y = 0, dw = 0, dh = 0;
    if (uw && uh)
        scale_geom_dst_rect(live_mode, live_cap, uw, uh, fb.width, fb.height,
                            &off_x, &off_y, &dw, &dh);
    UINT32 scale = scale_geom_whole(uw, uh, dw, dh);

    serial_printf("[geom] F postfx mode=%u cap=%u aa=%u crt=%u scan_dim=%u mask_dim=%u "
                  "| used=%ux%u fb=%ux%u -> off(%u,%u) dst=%ux%u int_scale=%u\n",
                  (UINT64)live_mode, (UINT64)live_cap, (UINT64)live_aa,
                  (UINT64)live_crt, (UINT64)live_scan_dim, (UINT64)live_mask_dim,
                  (UINT64)uw, (UINT64)uh, (UINT64)fb.width, (UINT64)fb.height,
                  (UINT64)off_x, (UINT64)off_y, (UINT64)dw, (UINT64)dh,
                  (UINT64)scale);
}
