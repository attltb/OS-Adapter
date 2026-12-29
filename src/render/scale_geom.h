#ifndef RENDER_SCALE_GEOM_H
#define RENDER_SCALE_GEOM_H

#include <efi.h>
#include "config/setup_cfg.h"

/*
 * scale_geom.h — display policy → geometry + CRT dim factors.
 *
 * postfx (CPU inner loops) 와 gl_postfx (GPU fragment shader) 가 같은
 * 화면을 만들어야 하므로, 두 경로가 공유하는 "정책 해석" 부분만 여기
 * 모아둔다.  픽셀을 만지는 코드는 각자 갖고, *어디에* 얼마나 크게
 * 그릴지와 CRT 가 얼마나 어둡게 하는지는 이 파일 하나가 정본이다.
 *
 * 두 경로의 결과가 갈라지면 화면이 백엔드마다 달라진다 — 그래서 분기
 * 가능한 로직은 복제하지 않는다.
 */

/* 활성 stretch 정책에 따른 dst rect (fb 좌표, 중앙 정렬).
 *
 * INTEGER 는 정확한 정수 배율.  게스트가 디스플레이보다 커서 배율이 0
 * 으로 붕괴하면 FIT (종횡비 보존 축소) 으로 폴백한다 — 강제로 1 을
 * 넣으면 off_x/off_y = (fb - dst)/2 가 UINT32 언더플로우로 거대해져
 * 프레임버퍼 밖을 쓰게 된다. */
void scale_geom_dst_rect(stretch_mode_t mode, scale_cap_t cap,
                         UINT32 uw, UINT32 uh,
                         UINT32 fbw, UINT32 fbh,
                         UINT32 *off_x, UINT32 *off_y,
                         UINT32 *dw, UINT32 *dh);

/* §whole-scale — the scale when the picture lands on exactly n× its own size (either axis), whatever the mode; else 0.
 * Both renderers then copy pixels (no Anti-aliasing), so Integer · Fit · Stretch are the same picture there —
 * a box-runner window that follows the guest (§win-follow), a monitor of exactly the guest's size. */
static inline UINT32 scale_geom_whole(UINT32 uw, UINT32 uh, UINT32 dw, UINT32 dh)
{
    UINT32 n = uw ? dw / uw : 0;
    return n && dw == uw * n && dh == uh * n ? n : 0;
}

/* §mouse-host — the guest picture's size on the screen against its own size (head 0), published by
 * whichever postfx drew the last frame.  The «Host Pointer» mouse (driver/mouse_dev.c) turns screen
 * pixels into guest pixels with it, so the guest cursor covers the screen distance a host cursor
 * would whatever the guest resolution and the stretch.  0 until the first frame. */
void scale_geom_publish_view(UINT32 uw, UINT32 uh, UINT32 dw, UINT32 dh);
BOOLEAN scale_geom_view(UINT32 *uw, UINT32 *uh, UINT32 *dw, UINT32 *dh);

/* CRT dim 계수 (Q.8, 256 = identity = 효과 없음).
 *
 * Scanline 과 RGB Mask 는 같은 strength 단계라도 화면을 어둡게 하는 양이
 * 다르다 — Scanline 은 픽셀 절반 (짝/홀 row) 만 dim, Mask 는 모든 픽셀의
 * 색 채널 2/3 을 dim.  같은 D 값이면 Mask 가 더 어두워 보인다.
 *
 * 평균 밝기 매핑:
 *   Scanline_brightness = (D + 256) / 512
 *   Mask_brightness     = (256 + 2D) / 768
 *   양변 일치 → D_mask = 0.75 * D_scan + 64
 *
 * 결과 (Light/Medium/Strong 의 평균 화면 밝기 일치):
 *   Light  : scan 224 / mask 232
 *   Medium : scan 192 / mask 208
 *   Strong : scan 160 / mask 184
 */
UINT16 scale_geom_scanline_dim(crt_strength_t s);
UINT16 scale_geom_mask_dim(crt_strength_t s);

#endif /* RENDER_SCALE_GEOM_H */
