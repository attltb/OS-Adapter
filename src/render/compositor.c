/*
 * compositor.c — 레이어 합성.
 *
 * 지원 경로:
 *   LAYER_GUEST_ONLY       : guest surface 를 out 에 shallow copy.
 *   LAYER_OVERLAY          : guest.used 를 composite 에 복사 + hypervisor.used
 *                            를 중앙에 덧그려 out = composite.  게스트 위에
 *                            AMI Setup 스타일 박스가 얹힌 Layer 1 상태.
 *   LAYER_HYPERVISOR_ONLY  : hypervisor.used 를 composite 에 복사 후
 *                            out = composite.  Layer 2/3 — 풀스크린 Setup
 *                            또는 DOS 앱.  guest path 와 같은 이유로
 *                            shallow copy 가 아니라 실제 복사 — modal /
 *                            cursor / toast 같은 post-compositor 드로가
 *                            hypervisor_surface 를 오염시키지 않도록
 *                            (특히 inline_shadow 가 매 프레임 누적되어
 *                            검정으로 수렴하던 버그).
 */

#include "render/guest_view.h"
#include "render/compositor.h"
#include "render/render_ctx.h"
#include "guest/vga/vga_device.h"
#include "tools/debug/config.h"
#if DEBUG_VGA_TEXT_INVARIANT || DEBUG_COMPOSITOR_TEAR
#include "tools/serial.h"
#include "tools/tsc.h"    /* tsc_rdtsc/tsc_to_us — DEBUG_COMPOSITOR_TEAR */
#endif

/* Consecutive unfenced passes tolerated before we give up and blit a torn
 * frame.
 *
 * Measured worst streak: 1-2 on an idle text screen, 2 on steady graphics,
 * and 3 through Doom's startup -- where the unfenced rate itself triples to
 * 14%, because the text loading screen scrolls and so rewrites the whole
 * surface several times a second.  At 3 the bound was exactly the observed
 * worst case, i.e. no margin: one more miss and a torn frame ships.
 *
 * 5 keeps roughly a 2x margin over that.  The cost is only latency, and only
 * in the pathological case the bound exists for: N skips means the screen is
 * N ticks (N x 16.7 ms) behind before we give up and show a torn frame
 * instead.  83 ms worst case, never reached in any workload measured. */
#define COMPOSITOR_MAX_SKIP 5

/* TV shadowAttr 0x08 의 픽셀 모드 근사: dst 픽셀 luma 가 임계값보다
 * 밝으면 검정, 어두우면 dark_gray (0x555555) 로 치환.  TV 가 셀의 원래
 * bg 가 컬러였으면 0x08 (bg=black, fg=darkgray), 검정이었으면 0x80
 * (bg=darkgray, fg=black) 으로 attribute 를 바꾸는 것과 같은 의도 —
 * 어두운 영역은 살짝 밝아지고 밝은 영역은 어두워진다. */
static inline UINT32 apply_shadow(UINT32 dst)
{
    UINT32 r = (dst >> 16) & 0xFF;
    UINT32 g = (dst >>  8) & 0xFF;
    UINT32 b =  dst        & 0xFF;
    /* Rec. 601 luma (정수 근사): 77R + 150G + 29B 합 후 >>8. */
    UINT32 luma = (77 * r + 150 * g + 29 * b) >> 8;
    return (luma > 0x40) ? 0x000000u : 0x00555555u;
}

/* dim_mul: 256 = identity (무효), <256 = 채널별로 mul/256 만큼 어두워짐.
 * Pause Dimming 용 — guest blit 단계에서만 256 외 값을 넘기고 hypervisor /
 * 다른 호출자는 전부 256.  TRANSPARENT / SHADOW sentinel 은 건너뛰므로
 * dim 의 영향을 받지 않음 (그 두 sentinel 은 항상 hypervisor 측 픽셀만
 * 사용). */
static void blit_rect(surface_t *dst, UINT32 dx, UINT32 dy,
                      const surface_t *src, UINT32 sx, UINT32 sy,
                      UINT32 w, UINT32 h, UINT32 dim_mul)
{
    /* dst / src 경계 클립 */
    if (dx >= dst->w || dy >= dst->h) return;
    if (sx >= src->w || sy >= src->h) return;
    if (dx + w > dst->w) w = dst->w - dx;
    if (dy + h > dst->h) h = dst->h - dy;
    if (sx + w > src->w) w = src->w - sx;
    if (sy + h > src->h) h = src->h - sy;
    if (!w || !h) return;

    BOOLEAN dim = (dim_mul != 256);

    for (UINT32 y = 0; y < h; y++) {
        const UINT32 *srow = src->pixels + (sy + y) * src->stride + sx;
        UINT32       *drow = dst->pixels + (dy + y) * dst->stride + dx;
        for (UINT32 x = 0; x < w; x++) {
            UINT32 s = srow[x];
            if (s == UI_TRANSPARENT) {
                /* skip — dst (게스트 픽셀) 그대로 */
                continue;
            }
            if (s == UI_SHADOW) {
                drow[x] = apply_shadow(drow[x]);
                continue;
            }
            if (dim) {
                UINT32 r = (((s >> 16) & 0xFF) * dim_mul) >> 8;
                UINT32 g = (((s >>  8) & 0xFF) * dim_mul) >> 8;
                UINT32 b = (( s        & 0xFF) * dim_mul) >> 8;
                s = (r << 16) | (g << 8) | b;
            }
            drow[x] = s;
        }
    }
}

/* Overlay anchor: hypervisor.used 영역을 guest.used 내 어디에 붙일지.
 * LAYER_OVERLAY 는 CENTER (메뉴 박스), LAYER_OVERLAY_CORNER_TR 는
 * 우상단 (PAUSED 인디케이터). */
typedef enum {
    ANCHOR_CENTER,
    ANCHOR_TOP_RIGHT,
} overlay_anchor_t;

/* Last-layer tracking — when the active layer flips (e.g.
 * LAYER_GUEST_ONLY ↔ LAYER_OVERLAY), the composite's pixel content
 * for the previously-uncovered region becomes stale, so we must
 * mark the full output dirty on the transition.  Steady-state runs
 * propagate source dirty rects only. */
static composite_layer_t last_layer    = (composite_layer_t)-1;
static BOOLEAN           composite_inited;

/* Pause Dimming live state.  256 = identity (Off).  setter 가 push,
 * build_overlay 가 guest blit 단계에 적용.  값이 바뀌면 다음 build 에서
 * force_full 로 가 dst 전체가 새 dim 으로 다시 칠해지게 한다. */
static UINT32 live_dim_mul = 256;
static UINT32 last_dim_mul = 256;

static UINT32 strength_to_dim_mul(crt_strength_t s)
{
    /* CRT 의 스캔라인/마스크보다 두 단계 강하게 (단일 효과로 visible 해야
     * 의미).  Strong 0.25× 는 거의 검정에 가까움 — 메뉴 가독성 우선. */
    switch (s) {
    case CRT_STRENGTH_LIGHT:  return 192;   /* 0.75× */
    case CRT_STRENGTH_MEDIUM: return 128;   /* 0.50× */
    case CRT_STRENGTH_STRONG: return 64;    /* 0.25× */
    case CRT_STRENGTH_OFF:
    default:                  return 256;   /* identity */
    }
}

void compositor_set_pause_dim(crt_strength_t s)
{
    live_dim_mul = strength_to_dim_mul(s);
}

static void rect_union_into(rect_t *dst, UINT32 x, UINT32 y, UINT32 w, UINT32 h)
{
    if (w == 0 || h == 0) return;
    if (dst->w == 0 || dst->h == 0) {
        dst->x = x; dst->y = y; dst->w = w; dst->h = h;
        return;
    }
    UINT32 x0 = (dst->x < x) ? dst->x : x;
    UINT32 y0 = (dst->y < y) ? dst->y : y;
    UINT32 x1 = (dst->x + dst->w > x + w) ? dst->x + dst->w : x + w;
    UINT32 y1 = (dst->y + dst->h > y + h) ? dst->y + dst->h : y + h;
    dst->x = x0; dst->y = y0; dst->w = x1 - x0; dst->h = y1 - y0;
}

static void rect_clip(rect_t *r, UINT32 surf_w, UINT32 surf_h)
{
    if (r->x >= surf_w || r->y >= surf_h) {
        r->w = 0; r->h = 0; return;
    }
    if (r->x + r->w > surf_w) r->w = surf_w - r->x;
    if (r->y + r->h > surf_h) r->h = surf_h - r->y;
}

/* Returns TRUE if the guest portion was freshly blitted, FALSE if we
 * skipped that step due to vga_render holding the render lock on
 * another CPU.  hypervisor blit + composite metadata happen either way
 * — only the guest pixels and guest.dirty consumption are gated. */
static BOOLEAN build_overlay(surface_t *guest,
                             surface_t *hypervisor,
                             surface_t *out,
                             overlay_anchor_t anchor,
                             BOOLEAN force_full)
{
    /* Degenerate state (예: init 전 첫 프레임) → guest 로 폴백 */
    if (!guest->pixels || !hypervisor->pixels || !composite_surface.pixels ||
        guest->used.w == 0 || guest->used.h == 0) {
        *out = *guest;
        return TRUE;
    }

    UINT32 gw = guest->used.w;
    UINT32 gh = guest->used.h;

    /* 1. guest.used 를 composite (0,0)~(gw,gh) 로 복사.  LAYER_OVERLAY
     *    (중앙 메뉴 박스) 일 때만 pause dim 적용 — corner_TR ([PAUSED]
     *    인디케이터) 는 PAUSED_NO_UI 에서 사용자가 명시적으로 pause 한
     *    상태라 굳이 어둡게 안 함.
     *
     *    Lock-free read: vga_render owns guest_surface as its frame
     *    snapshot buffer.  We blit straight through; any mid-write
     *    overlap shows as a torn frame for one cycle (acceptable per
     *    the existing render-invariant policy).  Previously we held
     *    vga_render's lock here — same-period collisions (both timers
     *    at 16667 µs) made the lock unwinnable and the compositor
     *    never blitted ⇒ [[cosmo-screen-freeze]]. */
    UINT32 g_dim = (anchor == ANCHOR_CENTER) ? live_dim_mul : 256;
    UINT32 hw = hypervisor->used.w;
    UINT32 hh = hypervisor->used.h;

    /* §picker-overlay — a box larger than the guest's picture (the Picker, 639×304, over a Voodoo 512×384): the canvas
     * takes the box's size and the guest sits in its middle on black, instead of the box losing its edge. */
    UINT32 cw = gw, ch = gh, gx = 0, gy = 0;
    if (anchor == ANCHOR_CENTER) {
        if (hw > cw) cw = hw < composite_surface.w ? hw : composite_surface.w;
        if (hh > ch) ch = hh < composite_surface.h ? hh : composite_surface.h;
        gx = (cw - gw) / 2;
        gy = (ch - gh) / 2;
        if (gx || gy || cw != gw || ch != gh) {
            for (UINT32 y = 0; y < ch; y++) {
                UINT32 *row = composite_surface.pixels + y * composite_surface.stride;
                for (UINT32 x = 0; x < cw; x++) row[x] = 0;
            }
            force_full = TRUE;
        }
    }
    blit_rect(&composite_surface, gx, gy,
              guest, guest->used.x, guest->used.y, gw, gh, g_dim);

    /* 2. anchor 에 따라 hypervisor.used 배치 (캔버스는 위에서 상자보다 작지 않게). */
    UINT32 ox, oy;

    switch (anchor) {
    case ANCHOR_TOP_RIGHT:
        ox = (gw > hw) ? (gw - hw) : 0;
        oy = 0;
        break;
    case ANCHOR_CENTER:
    default:
        ox = (cw > hw) ? (cw - hw) / 2 : 0;
        oy = (ch > hh) ? (ch - hh) / 2 : 0;
        break;
    }

    blit_rect(&composite_surface, ox, oy,
              hypervisor, hypervisor->used.x, hypervisor->used.y, hw, hh, 256);

    /* output metadata: composite 의 used 는 guest 크기 (상자가 더 크면 캔버스 크기). */
    composite_surface.used.x = 0;
    composite_surface.used.y = 0;
    composite_surface.used.w = cw;
    composite_surface.used.h = ch;

    if (force_full) {
        /* Layer transition / first frame — composite content possibly
         * stale outside the current sources, mark full to refresh fb. */
        composite_surface.dirty.x = 0;
        composite_surface.dirty.y = 0;
        composite_surface.dirty.w = cw;
        composite_surface.dirty.h = ch;
    } else {
        /* Steady state — union of source dirty regions, translated to
         * composite coords.  Each source's dirty is in source-absolute
         * coords; the source's used rect at (used.x, used.y) maps to
         * composite at the source's blit destination, so we subtract
         * used.x/y before translating.  guest is blit at composite
         * (0,0), hypervisor at (ox, oy). */
        composite_surface.dirty.x = 0;
        composite_surface.dirty.y = 0;
        composite_surface.dirty.w = 0;
        composite_surface.dirty.h = 0;
        if (guest->dirty.w > 0 && guest->dirty.h > 0 &&
            guest->dirty.x >= guest->used.x &&
            guest->dirty.y >= guest->used.y) {
            rect_union_into(&composite_surface.dirty,
                            guest->dirty.x - guest->used.x,
                            guest->dirty.y - guest->used.y,
                            guest->dirty.w, guest->dirty.h);
        }
        if (hypervisor->dirty.w > 0 && hypervisor->dirty.h > 0 &&
            hypervisor->dirty.x >= hypervisor->used.x &&
            hypervisor->dirty.y >= hypervisor->used.y) {
            rect_union_into(&composite_surface.dirty,
                            ox + (hypervisor->dirty.x - hypervisor->used.x),
                            oy + (hypervisor->dirty.y - hypervisor->used.y),
                            hypervisor->dirty.w, hypervisor->dirty.h);
        }
        rect_clip(&composite_surface.dirty, gw, gh);
    }

    *out = composite_surface;
    return TRUE;
}

/* §passthrough — presenter 가 합성을 건너뛰고 게스트 프레임을 그대로 내보낸
 * 프레임 동안 composite_surface 의 내용은 낡는다.  다음에 다시 합성 경로로
 * 돌아올 때 그 낡음을 dirty 로 설명할 방법이 없으므로 전량 재구성을 예약한다. */
void compositor_invalidate(void)
{
    composite_inited = FALSE;
}

BOOLEAN compositor_build_frame(surface_t *guest,
                               surface_t *hypervisor,
                               surface_t *out,
                               composite_layer_t layer)
{
    /* Settling (and the frame it ends on) must repaint the whole composite:
     * going to black and coming back from it are not described by the
     * guest's dirty rect, so without this the black -- or the image
     * replacing it -- would never reach the framebuffer. */
    static BOOLEAN last_settling;
    BOOLEAN settling = gv_mode_settling();
    BOOLEAN force_full = !composite_inited || layer != last_layer
                       || live_dim_mul != last_dim_mul
                       || settling || last_settling;
    last_settling = settling;
    composite_inited = TRUE;
    last_layer   = layer;
    last_dim_mul = live_dim_mul;

    switch (layer) {
    case LAYER_HYPERVISOR_ONLY:
        if (hypervisor && hypervisor->pixels && composite_surface.pixels &&
            hypervisor->used.w > 0 && hypervisor->used.h > 0) {
            UINT32 hw = hypervisor->used.w;
            UINT32 hh = hypervisor->used.h;

            /* ★Full `used` rect every frame, deliberately — the hypervisor
             * surface's dirty is not consulted here.  See the note at
             * ui_setup.c's draw_all(): the UI marks its whole surface dirty
             * anyway, and every past attempt to trust a declared dirty rect on
             * this path cost an afterimage (30a95a3b, 18e5849a).  ~288k px. */
            blit_rect(&composite_surface, 0, 0,
                      hypervisor, hypervisor->used.x, hypervisor->used.y, hw, hh, 256);

            composite_surface.used.x = 0;
            composite_surface.used.y = 0;
            composite_surface.used.w = hw;
            composite_surface.used.h = hh;
            if (force_full) {
                composite_surface.dirty.x = 0;
                composite_surface.dirty.y = 0;
                composite_surface.dirty.w = hw;
                composite_surface.dirty.h = hh;
            } else {
                /* hypervisor blit src start = (used.x, used.y) → composite
                 * (0, 0).  Translate dirty by -(used.x, used.y). */
                composite_surface.dirty.x = 0;
                composite_surface.dirty.y = 0;
                composite_surface.dirty.w = 0;
                composite_surface.dirty.h = 0;
                if (hypervisor->dirty.w > 0 && hypervisor->dirty.h > 0 &&
                    hypervisor->dirty.x >= hypervisor->used.x &&
                    hypervisor->dirty.y >= hypervisor->used.y) {
                    rect_union_into(&composite_surface.dirty,
                                    hypervisor->dirty.x - hypervisor->used.x,
                                    hypervisor->dirty.y - hypervisor->used.y,
                                    hypervisor->dirty.w, hypervisor->dirty.h);
                }
                rect_clip(&composite_surface.dirty, hw, hh);
            }

            *out = composite_surface;
            return TRUE;
        }
        if (hypervisor && hypervisor->pixels) {
            /* degenerate fallback — composite 미준비.  shallow copy 로
             * 폴백 (post-compositor 드로가 hypervisor 를 오염시키지만
             * 초기화 이전에만 발생). */
            *out = *hypervisor;
            return TRUE;
        }
        break;  /* 폴백 */

    case LAYER_OVERLAY:
        if (guest && hypervisor)
            return build_overlay(guest, hypervisor, out, ANCHOR_CENTER, force_full);
        break;  /* 폴백 */

    case LAYER_OVERLAY_CORNER_TR:
        if (guest && hypervisor)
            return build_overlay(guest, hypervisor, out, ANCHOR_TOP_RIGHT, force_full);
        break;  /* 폴백 */

    case LAYER_GUEST_ONLY:
    default:
        break;
    }

    /* 기본: guest → composite 로 **실제 복사**.
     *
     * shallow copy (*out = *guest) 로 out.pixels 가 guest_surface 버퍼를
     * 가리키게 하면, 후속 post-compositor 드로 (toast / modal / cursor)
     * 가 guest_surface 에 직접 픽셀을 박아 오염시킨다.  RUNNING 중엔 다음
     * 게스트 렌더가 덮어써 안 보이지만, pause 직전 "토스트 그림 → 다음
     * 게스트 렌더 전에 pause" 타이밍이 걸리면 guest_surface 에 토스트가
     * 박제되어 pause 내내 남는다 (실제로 관찰된 버그).  composite 로
     * 복사해 두면 post-compositor 드로가 composite 만 건드리고, guest_
     * surface 는 순수하게 게스트 전용으로 남는다. */
    if (guest && guest->pixels && composite_surface.pixels &&
        guest->used.w > 0 && guest->used.h > 0) {
        UINT32 gw = guest->used.w;
        UINT32 gh = guest->used.h;

        /* Fence vga_render for the blit + dirty consume — but NON-BLOCKING.
         * When acquired, vga_render can't run (its own entry try_lock fails),
         * so blit + dirty fold + reset below are atomic w.r.t. it.  When NOT
         * acquired (vga_render mid-flight), we still blit lock-free — accepting
         * an occasional torn frame rather than ever blocking the compositor,
         * which is what caused [[cosmo-screen-freeze]] when present_tick and
         * vga_render's identical 16667 µs periods collided — but we then must
         * NOT reset guest.dirty (see below), or a mark vga_render is laying
         * down is lost, leaving a changed cell that never reaches fb (the
         * persistent text/TUI afterimage). */
        /* §compose-nolock (2026-12-29) — only in copy mode.  In swap mode `guest` is a published slot the renderer cannot
         * touch, so there is nothing to fence, and holding the lock over the blit made the raster walk that came due
         * meanwhile give up its tick (vga_raster_tick try-locks): that frame got no §retrace-freeze and was read ~1.3 ms
         * late, after a guest that flips two pages had already drawn the picture after next into it — the screen showed
         * 0 · 3 · 2 · 3 (DX-Ball, Win98 Trio64, HYBRID: the ball steps back several times a second). */
        const BOOLEAN swap = guest_present_swap_mode();
        BOOLEAN held   = swap ? FALSE : gv_render_try_lock();
        BOOLEAN fenced = held;

        /* Unfenced means vga_render is mid-write, so guest_surface is part
         * old frame and part new.  Blitting that is what shows up as a torn
         * or "mixed" frame -- most visible during a scene change, when the
         * renderer is rewriting the whole surface rather than a few cells.
         *
         * So skip this pass and present the previous complete composite
         * instead: a frame that is one tick stale beats a frame that is half
         * of two.  Measured on a steady graphics workload, 5% of passes are
         * unfenced and the worst run of consecutive misses is 2, so the cost
         * is a rare single-tick delay.
         *
         * The bound is what keeps this from becoming the old freeze: after
         * COMPOSITOR_MAX_SKIP misses in a row we blit anyway, torn, which is
         * exactly today's behaviour.  Skipping cannot starve the screen the
         * way blocking did ([[cosmo-screen-freeze]], when present_tick and
         * vga_render's identical 16667 us periods collided and the compositor
         * never won) -- the worst case degrades to what we already ship.
         *
         * Skipping is safe for the dirty rect: we leave guest->dirty intact
         * (as the unfenced path always did), so the next pass re-folds it and
         * no mark is lost. */
        /* §swap — 게시가 버퍼 교대면 `guest` 는 렌더러가 만질 수 없는 버퍼다.
         * 찢김이 원천적으로 불가능하므로 건너뛸 이유도 없다 (건너뛰기는 순수
         * 지연이다).  copy 모드에서는 예전 판정을 그대로 쓴다. */
        static UINT32 skip_run;
        if (swap) fenced = TRUE;
        if (!fenced && skip_run < COMPOSITOR_MAX_SKIP) {
            skip_run++;
            *out = composite_surface;   /* unchanged — still the last good frame */
            return TRUE;
        }
#if DEBUG_COMPOSITOR_TEAR
        /* Falling through here while !fenced means vga_render is mid-write and
         * we exhausted the skip budget, so the blit below is TORN.  Log the
         * rate so it can be matched against the observed cursor-blink rate. */
        {
            static UINT64 g_tear, g_total, t_prev;
            g_total++;
            if (!fenced) {
                g_tear++;
                UINT64 now = tsc_rdtsc();
                serial_printf("[TORN] +%dus  torn=%d/%d\n",
                              (UINT64)(t_prev ? tsc_to_us(now - t_prev) : 0),
                              (UINT64)g_tear, (UINT64)g_total);
                t_prev = now;
            }
        }
#endif
        skip_run = 0;

        /* Mode just changed: show black rather than the guest image.  The
         * first frames of a new mode decode video memory the guest has not
         * filled yet -- a real monitor blanks through that window while it
         * re-locks to the new timings, and this is that blank.  See
         * vga_mode_settling() for why it is done here and not by clearing
         * guest_surface. */
        if (gv_mode_settling()) {
            for (UINT32 y = 0; y < gh; y++) {
                UINT32 *row = composite_surface.pixels
                            + (UINTN)y * composite_surface.stride;
                for (UINT32 x = 0; x < gw; x++) row[x] = 0;
            }
        } else
        blit_rect(&composite_surface, 0, 0,
                  guest, guest->used.x, guest->used.y, gw, gh, 256);

#if DEBUG_VGA_TEXT_INVARIANT
        /* Stage-2 invariant check (inside lock window — race-free).
         * Right after blit, composite[used] must equal guest[used]
         * (dim_mul = 256 ⇒ identity copy).  Violation ⇒ blit_rect
         * itself produced wrong pixels. */
        {
            UINT32 first_diff_y = 0xFFFFFFFFu;
            UINT32 diff_count = 0;
            for (UINT32 y = 0; y < gh; y++) {
                const UINT32 *grow = guest->pixels +
                    (guest->used.y + y) * guest->stride + guest->used.x;
                const UINT32 *crow = composite_surface.pixels +
                    y * composite_surface.stride;
                for (UINT32 x = 0; x < gw; x++) {
                    if (grow[x] != crow[x]) {
                        if (first_diff_y == 0xFFFFFFFFu) first_diff_y = y;
                        diff_count++;
                    }
                }
            }
            if (first_diff_y != 0xFFFFFFFFu) {
                static UINT32 logged = 0;
                if (logged < 8) {
                    logged++;
                    serial_printf("[VGA-INV] stage-2 FAIL "
                                  "first_diff_y=%d diff_pixels=%d "
                                  "gw=%d gh=%d\n",
                                  (INT64)first_diff_y,
                                  (INT64)diff_count,
                                  (INT64)gw, (INT64)gh);
                }
            }
        }
#endif

        composite_surface.used.x = 0;
        composite_surface.used.y = 0;
        composite_surface.used.w = gw;
        composite_surface.used.h = gh;
        if (force_full) {
            composite_surface.dirty.x = 0;
            composite_surface.dirty.y = 0;
            composite_surface.dirty.w = gw;
            composite_surface.dirty.h = gh;
        } else {
            /* guest blit src start = (used.x, used.y) → composite (0, 0).
             * Translate dirty by -(used.x, used.y). */
            composite_surface.dirty.x = 0;
            composite_surface.dirty.y = 0;
            composite_surface.dirty.w = 0;
            composite_surface.dirty.h = 0;
            if (guest->dirty.w > 0 && guest->dirty.h > 0 &&
                guest->dirty.x >= guest->used.x &&
                guest->dirty.y >= guest->used.y) {
                rect_union_into(&composite_surface.dirty,
                                guest->dirty.x - guest->used.x,
                                guest->dirty.y - guest->used.y,
                                guest->dirty.w, guest->dirty.h);
            }
            rect_clip(&composite_surface.dirty, gw, gh);
        }
        /* Consume guest.dirty ONLY when fenced — i.e. only when we hold the
         * rendering lock, so vga_render cannot have marked (nor be marking)
         * a new region between the fold above and this reset.  Resetting
         * unfenced would wipe a concurrent vga_render mark: that changed cell
         * is then in guest_surface but absent from every future dirty, and —
         * because vga_render also advanced text_snapshot — the text diff
         * skips it, so it never reaches fb (persistent afterimage until a
         * blink force_update, indefinite when blink is off).  When unfenced we
         * leave guest.dirty intact; the next compositor pass re-folds it (a
         * bounded over-blit at worst), so no mark is ever lost. */
        if (fenced) {
            guest->dirty.x = 0;
            guest->dirty.y = 0;
            guest->dirty.w = 0;
            guest->dirty.h = 0;
            /* ★락은 «실제로 잡았을 때만» 푼다.  swap 모드는 위에서 fenced 를
             * 참으로 «선언» 할 뿐 락을 잡지 않았을 수 있다. */
            if (held) gv_render_unlock();
        }

        *out = composite_surface;
        return TRUE;
    }

    /* degenerate — composite 도 guest 도 쓸 수 없으면 shallow fallback.
     * 이 경로에서는 post-compositor 드로가 guest 를 오염시키지만, 이건
     * 초기화 이전 프레임에만 해당. */
    *out = *guest;
    return TRUE;
}
