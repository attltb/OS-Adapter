#ifndef RENDER_CTX_H
#define RENDER_CTX_H

#include <efi.h>
#include <efilib.h>
#include "render/surface.h"
#include "tools/debug/config.h"

/*
 * render_ctx.h — guest_surface 와 hypervisor_surface 의 소유자.
 *
 * guest_surface 는 고정 1600×1200 × 32bpp offscreen 버퍼. 게스트 VGA
 * 래스터라이저가 자기 논리 해상도를 (0,0) 부터 (used_w, used_h) 영역에
 * 1:1 로 그린다.  postfx 가 이 surface 를 GOP 에 정수 배율로 blit.
 *
 * hypervisor_surface 는 고정 720×400 × 32bpp offscreen 버퍼. 하이퍼바이저
 * UI (오버레이 박스, BIOS Setup, DOS 앱 쉘) 가 이 surface 에 그린다.
 * docs/host/DESIGN-HYPERVISOR-UI.md 의 AMI Setup 고증 (9×16 × 80×25 격자).
 *
 * render_ctx_init 는 초기 설정 단계에서 한 번 호출해야 한다.  pixels 를
 * 할당하고 surface_t 를 초기화한다.
 */

extern surface_t guest_surface;
extern surface_t hypervisor_surface;

/* composite_surface 는 LAYER_OVERLAY 합성 결과를 담는 중간 버퍼.
 * 게스트 픽셀 + 하이퍼바이저 오버레이가 이 surface 에 합쳐지고, postfx
 * 가 여기서 fb 로 blit 한다.  다른 layer 에서는 사용되지 않는다
 * (LAYER_GUEST_ONLY / LAYER_HYPERVISOR_ONLY 는 각자 소스 surface 를
 *  output 에 얕은 복사). */
extern surface_t composite_surface;

#if DEBUG_VGA_TEXT_INVARIANT
/* Debug-only.  guest_surface 와 동일 크기.  vga_update_text 의 stage-1
 * 검증에서 vram_text_copy 의 full re-render 결과를 담아 guest_surface
 * 와 memcmp 한다.  see DEBUG_VGA_TEXT_INVARIANT in tools/debug/config.h. */
extern surface_t shadow_guest_surface;
#endif

/* Boot services 단계에서 호출. pixels 할당 + surface 초기화.
 * 실패 시 해당 surface 의 pixels = NULL 상태로 남고 렌더러들은 no-op. */
EFI_STATUS render_ctx_init(void);

/* Grow hypervisor_surface + composite_surface to at least w × h (never shrinks).
 * For a UI drawn at the monitor's own resolution (OS Adapter Manager) — the
 * guest's 1600×1200 cap and the 720×400 Setup grid are both too small for a
 * 1080p screen.  Call with the present worker paused (present_pause_worker):
 * the buffers are swapped under it.  Contents start black, used/dirty reset. */
EFI_STATUS render_ctx_grow_ui(UINT32 w, UINT32 h);

/*
 * Published-frame double buffer (tear-free present).
 *
 * vga_render publishes each COMPLETE frame (framebuffer + cursor) and atomically
 * advances an index; the presenter reads the published frame, never
 * guest_surface directly.  ★게시가 «복사» 인지 «교대» 인지는 §swap 참조 —
 * 원래 복사였던 이유(증분 갱신 캔버스)는 fb8574ee 에서 사라졌다.  Because the presenter's source is always a complete
 * frame, the compositor's lock-free read can no longer catch a half-drawn
 * surface — which is what produced the ~1 Hz cursor blink on the S3 desktop
 * (compositor.c: an unfenced blit past COMPOSITOR_MAX_SKIP caught the frame
 * between "framebuffer redrawn" and "cursor drawn").
 *
 * Minimal scope: only the real-time present path (present.c) reads the
 * published frame.  Occasional capture readers (snapshot thumbnail, screenshot,
 * unittester, watchdog) keep reading guest_surface directly — a rare torn
 * capture is acceptable where a torn live frame is not.
 *
 * guest_present_publish(): called at the end of vga_render, under no lock — it
 * copies into the buffer the presenter is NOT reading, then releases the index.
 * guest_present_current(): the presenter's snapshot of the current published
 * surface descriptor (acquire).  Returns &guest_surface until the first publish.
 *
 * Dirty across skipped publishes: each published frame's dirty is only that
 * frame's delta, and the presenter samples on its own clock — publishes it
 * never reads would silently drop their deltas (persistent stale bands on the
 * dirty-rect DRM backend).  The publish therefore also carries seq +
 * dirty_prev (surface.h), and the presenter (present.c) reconstructs skipped
 * deltas from the gap: union dirty_prev at gap 2, promote to full at gap>2.
 */
/*
 * §swap — 게시를 «복사» 대신 «버퍼 교대» 로 (PRESENT_SWAP, 기본 1).
 *
 * 위 설명의 전제("vga_render 는 guest_surface 를 증분 갱신한다 — 텍스트 모드는
 * 직전 프레임의 안 바뀐 셀을 재사용한다")는 fb8574ee 이후 더 이상 참이 아니다.
 * 텍스트 렌더러의 셀 단위 diff(128 KB text_snapshot 비교)는 그 커밋에서 사라졌고,
 * 지금 게스트 렌더러는 전부 «그린다면 used 전량, 아니면 아무것도» 둘 중 하나다.
 * 그러면 캔버스가 프레임을 넘어 살아 있을 이유가 없어지고, 게시는 픽셀을 옮기는
 * 대신 버퍼를 넘기는 일이 된다 (1024×768 에서 758 µs/frame → 0).
 *
 * 버퍼는 셋이다 — 지금도 캔버스 1 + pub 2 를 할당하므로 총량은 그대로다.
 * 발행자는 «게시된 슬롯» 도 «리더가 잡은 슬롯» 도 아닌 하나를 골라 그린다.
 *
 *   guest_present_rotate()  : vga_render 진입점.  직전 프레임을 게시했으면
 *                             새 그리기 버퍼를 잡는다 (그 내용은 몇 프레임 전
 *                             것이므로 이번 프레임이 used 를 전량 덮어야 한다).
 *   guest_present_publish(drew) : drew=FALSE (렌더러가 아무것도 안 그린 프레임,
 *                             예: 정지 화면의 텍스트 early-return) 면 게시도
 *                             회전도 하지 않는다 — presenter 가 깨지 않는다.
 *   guest_present_release() : presenter 가 published 프레임 사용을 마쳤음.
 *                             이걸 빼먹으면 발행자가 슬롯을 영원히 피한다.
 *   guest_present_seq()     : 게이트 전용 — 슬롯을 잡지 않는 seq 만 읽기.
 *   guest_present_peek()    : 캡처 도구용 — 게시된 프레임의 디스크립터를 «잡지
 *                             않고» 본다 (presenter 의 read_slot 을 건드리지
 *                             않는다).  게시 슬롯은 다음 게시까지 그리기용으로
 *                             안 뽑히므로, 복사 뒤 guest_present_seq() 가 그대로면
 *                             그 복사본은 온전한 한 프레임이다.  §raster 이후
 *                             guest_surface 는 «그리는 중인» 슬롯이라 줄 아래는
 *                             옛 프레임 — 캡처는 이걸 읽어야 한다.
 */
void      guest_present_rotate(void);
void      guest_present_publish(BOOLEAN drew);
surface_t guest_present_current(void);
surface_t guest_present_peek(UINT32 *seq_out);
void      guest_present_release(void);
UINT32    guest_present_seq(void);
BOOLEAN   guest_present_swap_mode(void);

#endif /* RENDER_CTX_H */
