#ifndef RENDER_POSTFX_H
#define RENDER_POSTFX_H

#include "render/surface.h"
#include "config/setup_cfg.h"

/*
 * postfx.h — composited surface 를 GOP framebuffer 에 blit.
 *
 * 책임:
 *   - 활성 stretch 정책에 따라 dst rect 계산 (integer / stretch / fit / 1:1)
 *   - 중앙 정렬 offset 계산
 *   - src.used (and dirty when sufficient) 만 scale 하여 fb 에 쓰기
 *   - 정책/지오메트리 변경 감지 시 fb 전체를 검정으로 와이프하여 stale
 *     픽셀 제거
 *
 * 정책은 setup_cfg 싱글턴이 정본이지만, Setup UI 의 라이브 프리뷰 (변경
 * 즉시 반영, Discard 시 원복) 를 위해 별도 라이브 상태를 둔다.  부팅
 * 시 setup_cfg_init 이, 편집 중에는 ui_setup 이 push 한다.
 */

void postfx_blit(const surface_t *src);
void postfx_invalidate(void);      /* something else drew into the framebuffer: the next blit draws all of it */
scale_cap_t postfx_live_cap(void);
void postfx_set_display_policy(stretch_mode_t mode, scale_cap_t cap,
                               BOOLEAN aa,
                               BOOLEAN crt,
                               crt_strength_t crt_scanline,
                               crt_strength_t crt_mask);

/* One-shot geometry dump (group F): live display policy + computed dst rect
 * for src->used.  Logged from the console `shot` command. */
void postfx_dump_geometry(const surface_t *src);

#endif /* RENDER_POSTFX_H */
