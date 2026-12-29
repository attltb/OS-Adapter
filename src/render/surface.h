#ifndef RENDER_SURFACE_H
#define RENDER_SURFACE_H

#include <efi.h>
#include <efilib.h>

/*
 * surface.h — 32bpp RGB888 픽셀 버퍼. GOP 의존성 없음.
 *
 * 렌더 파이프라인의 "중간 평면". 게스트 VGA 래스터라이저와 하이퍼바이저
 * UI 가 모두 surface_t 에 그리고, compositor 가 합성하고, postfx 가
 * GOP 에 blit 한다.  surface 는 자기가 GOP MMIO 인지 시스템 RAM 인지
 * 알지 않는다 — 그냥 픽셀 배열이다.
 *
 * 포맷은 32bpp RGB888 고정 (상위 8 bit 무시). VBE 8/15/16/24 는 게스트
 * 렌더러 내부에서 변환하여 32bpp 로 써넣는다.
 *
 *   used_rect  : 게스트/UI 가 이번 프레임에 실제로 쓴 영역
 *   dirty_rect : 직전 프레임 대비 변경된 영역
 *   compositor/postfx 는 dirty ∩ used 만 처리한다.
 */

typedef struct {
    UINT32 x, y, w, h;
} rect_t;

typedef struct {
    UINT32 *pixels;     /* 32bpp, row-major, stride pixels per row */
    UINT32  w;          /* 물리 버퍼 너비 (고정) */
    UINT32  h;          /* 물리 버퍼 높이 (고정) */
    UINT32  stride;     /* pixels per row (보통 == w) */
    rect_t  used;       /* 게스트/UI 가 실제로 쓴 영역 (0,0 기준) */
    rect_t  dirty;      /* 직전 프레임 대비 변경 영역 */

    /* Publish-ring metadata — guest_pub[] 전용, 다른 surface 는 0 유지.
     *
     * dirty 는 "직전 publish 대비" 델타라서, presenter 가 publish 를
     * 건너뛰면 (한 compose 사이에 publish 2회 이상) 중간 프레임의 델타가
     * 소실되어 fb 에 이전 프레임 잔상이 영구히 남는다.  seq 로 소비자가
     * 그 gap 을 감지하고, gap==2 는 dirty_prev(직전 publish 의 델타) 를
     * union 해 정확히 복구, gap>2 는 used 전체로 승격한다.  둘 다
     * 소비자 로컬 복사본 위의 연산이라 공유 상태에 쓰기가 없다 —
     * render_ctx.c 의 publish 계약 참조. */
    UINT32  seq;        /* publish 일련번호 (1부터, 0 = publish 아님) */
    rect_t  dirty_prev; /* 직전 publish 의 델타 (이 버퍼에 없는 프레임) */
} surface_t;

/* 고정 크기 (docs/host/DESIGN-HYPERVISOR-UI.md 결정) */
#define HYPERVISOR_SURFACE_W 720
#define HYPERVISOR_SURFACE_H 400

/* 게스트 surface 크기 = 카드들의 VBE 상한 중 가장 큰 것 (vga_state.h VBE_DISPI_STD_MAX_XRES/YRES) 과 동기화.
 * 그것이 바뀌면 여기도 맞춰야 한다. */
#define GUEST_SURFACE_W 2560
#define GUEST_SURFACE_H 1600

/* Composite surface: LAYER_OVERLAY 합성 결과 버퍼.  guest_surface.used
 * 내용을 복사 후 hypervisor_surface.used 를 중앙에 덧그리는 용도.
 * 게스트 전체 해상도를 담아야 하므로 guest_surface 와 같은 크기. */
#define COMPOSITE_SURFACE_W GUEST_SURFACE_W
#define COMPOSITE_SURFACE_H GUEST_SURFACE_H

/* ------------------------------------------------------------------ */
/* Sentinel pixel values                                                */
/* ------------------------------------------------------------------ */
/*
 * 일반 RGB 픽셀은 0x00RRGGBB (high byte = 0).  high byte 를 sentinel 로
 * 써서 compositor 가 합성 시점에 특수 처리하게 한다.  hypervisor 가
 * 그릴 때 의도적으로 게스트 픽셀과 어울리는 효과 (투명 / 그림자) 를
 * 내고 싶을 때 사용.
 *
 *   UI_TRANSPARENT : compositor blit 가 skip → 게스트 픽셀 그대로.
 *   UI_SHADOW      : compositor 가 dst 픽셀의 luma 보고 검정 또는
 *                    dark_gray 로 치환 (Turbo Vision shadowAttr 0x08
 *                    의 픽셀 모드 근사).  밝은 dst 는 검정으로,
 *                    어두운 dst 는 dark_gray 로 → 결과적으로 어두운
 *                    영역은 살짝 밝아지고 밝은 영역은 어두워지는
 *                    "그림자가 진" 느낌.
 */
#define UI_TRANSPARENT 0x01000000u
#define UI_SHADOW      0x02000000u

/* ------------------------------------------------------------------ */
/* Primitive                                                           */
/* ------------------------------------------------------------------ */

/* surface 의 pixels 버퍼를 전부 color 로 채운다 (color = 0x00RRGGBB).
 * dirty 를 surface 전체로 설정. used 는 바꾸지 않음 (렌더러 책임). */
void surface_clear(surface_t *s, UINT32 color);

/* y..y+h 를 dirty 로 기록 (기존 dirty 영역과 union). */
void surface_dirty_mark(surface_t *s, UINT32 y, UINT32 h);

/* (x,y,w,h) 정확 rect 을 dirty 로 기록.  surface_dirty_mark 이 항상
 * 전체 가로폭을 union 하는 반면, post-compositor draw (toast/modal/
 * cursor 등 작은 박스) 는 자기 영역만 정확히 마킹할 필요 있어 추가. */
void surface_dirty_mark_rect(surface_t *s, UINT32 x, UINT32 y,
                             UINT32 w, UINT32 h);

/* used 영역 설정 (렌더러가 매 프레임 호출). */
void surface_set_used(surface_t *s, UINT32 w, UINT32 h);

/* dirty 영역 리셋 (postfx 가 처리 완료 후 호출). */
void surface_dirty_reset(surface_t *s);

#endif /* RENDER_SURFACE_H */
