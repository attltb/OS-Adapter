#ifndef PRESENT_H
#define PRESENT_H

#include <efi.h>

/*
 * present.h — host-side display presenter.
 *
 * Separation of concerns (mirrors real VGA card + RAMDAC):
 *   - vga_render() updates guest_surface from guest VRAM.  Runs on the
 *     GUEST timer clock; frozen during checkpoint / UI pause.
 *   - present_tick() composites guest_surface + hypervisor_surface and
 *     blits to the GOP framebuffer.  Runs on the HOST timer clock and
 *     keeps ticking through guest pauses so UI overlays remain live.
 *
 * Call present_init() once, after render_ctx_init / ui_init / timer_init.
 */

/* Register the periodic host-clock present callback. */
void present_init(void);

/* Run one immediate present pass — used for the initial boot frame
 * before the periodic timer has started producing ticks. */
void present_now(void);

/* Compose one frame into the CURRENT draw target and stop — no fb_flush, no
 * page-flip, and on the GPU path the GL context stays bound for the caller.
 *
 * For display backends that swap the scanout target: publish the new target in
 * fb.*, call this, then modeset with the buffer it just painted.  Doing the
 * modeset first puts an unpainted buffer on screen for a frame (the black
 * flicker at the efifb -> GPU DRM promote).  Caller must already hold the
 * present guard — host_display_ensure runs inside it. */
void present_paint_no_flush(void);

/* This program's picture now, small (w × h, 4:3 · XRGB): the switcher's cards (ui/ui_switcher.c).  FALSE = none yet. */
BOOLEAN present_small(UINT32 *dst, UINT32 w, UINT32 h);

/* Reentrant present — callback (snapshot save/load progress) 안에서 호출.
 * lock 무시 + present_frame 직접.  single-thread BSP 가정이라 race 없음.
 * 외부에서 일반 호출 금지. */
void present_force_in_callback(void);

/* ★PERMANENT NO-OP.  It used to retune the presenter to the guest mode's vtotal;
 * 667c9107 cut that coupling and DESIGN-LINUX-KVM-PIVOT.md §5.4.1 froze the
 * decision — the guest's vretrace is a guest-side contract and does not set the
 * host's display period.  The symbol stays so an old caller cannot silently
 * re-couple the two clocks; see the §contract at the end of present.c.
 *
 * The per-frame atomicity the old comment claimed as the reason is provided by
 * the publish double-buffer instead (guest_present_current, 3afc6425), which is
 * why removing the coupling cost nothing. */
void present_set_vtotal(UINT64 vtotal_us);

/* present_set_min_interval() was removed with the same decision — the guest's
 * production rate is not a ceiling on the host presenter, it is irrelevant to
 * it.  What paces an axis with no vblank signal is the time floor in present.c,
 * whose period comes from the HOST display (fb_display_period_us, render/fb.h). */

/* Pause/resume the periodic present worker.  During the pre-run-loop POST phase
 * the main thread renders synchronously (present_now); pausing keeps the worker's
 * present_frame from racing those draws (it resets hypervisor_surface.dirty).
 * pause drains any in-flight worker present before returning. */
void present_pause_worker(void);
void present_resume_worker(void);

/* §passthrough — 직전 프레임이 합성 없이 게시된 게스트 버퍼를 그대로 내보냈나.
 * 캡처 도구는 그때 composite_surface 대신 guest_present_current() 를 읽어야 한다. */
BOOLEAN present_output_is_published_guest(void);

#endif /* PRESENT_H */
