#ifndef RENDER_COMPOSITOR_H
#define RENDER_COMPOSITOR_H

#include "render/surface.h"
#include "config/setup_cfg.h"   /* crt_strength_t (재사용 — pause_dim 강도) */

/*
 * compositor.h — guest + hypervisor surface 를 active layer 상태에 따라
 * 합성하여 출력 surface 를 조립.
 *
 * Layer 0 (guest only)        : guest → output
 * Layer 1 (guest + overlay)   : guest 를 바닥, hypervisor 의 투명 외 영역을 위에
 * Layer 2/3 (hypervisor only) : hypervisor → output
 *
 * 현재 (커밋 1 스텁): UI 모듈 부재 → Layer 0 passthrough 한 가지만.
 * 실제 합성 로직은 UI 가 붙을 때 채움.
 */

typedef enum {
    LAYER_GUEST_ONLY = 0,
    LAYER_OVERLAY,           /* guest + hypervisor.used at guest center
                                (Layer 1 메뉴 박스) */
    LAYER_OVERLAY_CORNER_TR, /* guest + hypervisor.used at guest top-right
                                (PAUSED_NO_UI 인디케이터) */
    LAYER_HYPERVISOR_ONLY,   /* full Setup or fullscreen DOS app */
} composite_layer_t;

/* guest 와 hypervisor surface 를 받아 out 에 합성.
 *
 * 반환값: TRUE = guest 픽셀을 새로 읽어 composite 갱신.  caller (present)
 * 는 이 경우에만 guest_surface.dirty 를 consume (reset) 한다.  FALSE =
 * vga_render 가 다른 CPU 에서 mid-write 라 guest blit 을 skip 하고 직전
 * 프레임의 composite 를 그대로 재사용.  composite.dirty = 0 이라 postfx
 * 자동 no-op.  guest_surface.dirty 는 caller 가 보존 → 다음 시도에서 합쳐
 * 소비.  LAYER_HYPERVISOR_ONLY 는 guest 미접근이라 항상 TRUE. */
/* guest 는 non-const — compositor 가 자기 lock 윈도우 안에서 guest.dirty
 * 를 소비 (reset) 한다.  자세한 이유는 .c 파일의 dirty consumption 주석
 * 참조. */
BOOLEAN compositor_build_frame(surface_t *guest,
                               surface_t *hypervisor,
                               surface_t *out,
                               composite_layer_t layer);

/* Pause Dimming 강도 push (라이브 정책).  LAYER_OVERLAY 합성 시
 * 메뉴 박스 외부의 게스트 픽셀에 적용.  OFF = 무효. */
void compositor_set_pause_dim(crt_strength_t s);

/* §passthrough — 다음 합성을 전량 재구성으로 (present.c 가 합성을 건너뛴 뒤). */
void compositor_invalidate(void);

#endif /* RENDER_COMPOSITOR_H */
