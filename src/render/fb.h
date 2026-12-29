#ifndef TOOLS_FB_H
#define TOOLS_FB_H

#include <efi.h>
#include <efilib.h>

/*
 * Host framebuffer — GOP-based direct pixel output.
 *
 * Provides the raw framebuffer surface (MMIO + backbuffer).
 * Guest VGA rendering (text mode, etc.) is in guest/vga/ and
 * uses this as its output target.
 */

typedef struct {
    UINT32 *base;           /* framebuffer base (MMIO) */
    UINT32 *backbuf;        /* double-buffer in system RAM (NULL if unavail) */
    UINT32 *draw;           /* active draw target (backbuf or base) */
    UINT32  width;          /* horizontal resolution */
    UINT32  height;         /* vertical resolution */
    UINT32  pixels_per_line;/* may be > width (padding) */
    UINT32  draw_stride;    /* draw target stride in pixels */
    BOOLEAN swap_rb;        /* need R↔B swap? */
    BOOLEAN initialized;
} fb_state_t;

extern fb_state_t fb;

/* Flush backbuffer dirty region to hardware framebuffer + sfence */
void fb_flush(void);
/* Drain host window events without drawing (see sdl_fb.c). */
void fb_pump_events(void);

/* §5.4.1 (docs/platform/DESIGN-LINUX-KVM-PIVOT.md) — the display's own rhythm.
 *
 * present.c owns the POLICY (when to compose); a backend answers two facts about
 * its sink and nothing more.  The split matters because the two axes differ in
 * kind, not in degree: DRM has a real consumer signal (the page-flip completion
 * event) and SDL has none at all, so the presenter must be able to tell "the
 * display is busy" from "this axis cannot tell me". */
typedef enum {
    PRESENT_SINK_UNKNOWN = 0,   /* no consumer signal here — presenter uses the time floor */
    PRESENT_SINK_READY,         /* the display can take a frame right now */
    PRESENT_SINK_BUSY,          /* it still holds the last one — composing now would be discarded */
} present_sink_t;

/* Weak default in present.c returns UNKNOWN (SDL, bare-metal GOP); host/drm.c
 * overrides it with the page-flip state. */
present_sink_t fb_present_sink_state(void);

/* Host display refresh period in µs; 0 = this backend cannot tell.  ★Never
 * hardcode 60 Hz in a backend — return 0 and let present.c apply the one
 * fallback, so the assumption lives in exactly one place. */
UINT64 fb_display_period_us(void);

/* §late-pick — on an axis with a vblank signal, may the presenter compose NOW?
 * READY only says the display is free; composing right then puts the frame on
 * the vblank after next-but-one's worth of waiting.  The backend opens the slot
 * just before the next flip deadline instead, so the newest guest frame goes out
 * on the coming vblank.  fb_present_compose_begin() marks where the cost the
 * slot must cover starts.  Weak defaults in present.c: always open, no-op. */
BOOLEAN fb_present_slot_open(void);
void    fb_present_compose_begin(void);

/* Clear entire screen to a color (0x00RRGGBB) */
void fb_clear(UINT32 color);

/* Bare-metal boot-progress marker: paint `stage` blocks bottom-right (HW fb,
 * direct).  Block COUNT = last code stage reached → localizes a hang where serial
 * is unreachable.  See render/fb.c.  No-op when DEBUG_BOOT_MARKERS == 0. */
void boot_marker(int stage);

/* Heartbeat marker (top-right, cycles color each call) — drop in a wait/poll loop
 * to see if it iterates (flickers) or is stuck (frozen).  See render/fb.c. */
void boot_marker_hb(void);

/* ISR-liveness heartbeat (top-left, cycles color) — drop at the top of the host
 * timer ISR.  Flickers iff the timer actually fires.  See render/fb.c. */
void boot_marker_isr(void);

/* Render a 64-bit value as 16 hex digits (7-segment, MSB-first) at the left edge,
 * row top = y0, in `color` (0x00RRGGBB) — read a value off the screen when serial
 * is unreachable (bare-metal hang).  No-op unless DEBUG_BOOT_MARKERS. */
void boot_marker_hex(UINT64 val, UINT32 y0, UINT32 color);

/* Liveness flicker (top-right, cycles color) — drop in the host timer ISR; blinks
 * iff interrupts are flowing right now.  See render/fb.c. */
void boot_marker_alive(void);

/* VM-exit counter bar (bottom-left, orange) — grows per vcpu_run iteration.  See
 * render/fb.c. */
void boot_marker_vmexit(void);

/* Convert 0x00RRGGBB to hardware pixel format */
UINT32 fb_color_to_hw(UINT32 c);

/* Mark a horizontal band as dirty (for backbuffer flush) */
void fb_dirty_mark(UINT32 y, UINT32 h);

/* Where the last fb_flush spent its time, in microseconds — the breakdown the
 * present trace reports when a frame overruns.  Storage lives in present.c (the
 * consumer); a backend fills in whichever of the three it can distinguish and
 * leaves the rest at 0.  Declared here because it is part of the fb backend
 * contract, not one backend's private detail: putting the definitions in
 * host/drm.c alone broke the SDL build, which references them through the same
 * generic present.c. */
extern UINT64 fb_flush_drain_us;    /* waiting on the previous flip / vblank */
extern UINT64 fb_flush_copy_us;     /* getting the frame into the scanout buffer */
extern UINT64 fb_flush_submit_us;   /* handing it to the display */
/* §submit-phase — 제출 시점을 «커널이 알려준 진짜 vblank» 기준으로 잰다.
 * 0 = 이 백엔드는 소비자 신호가 없어 답할 수 없다.
 *
 * 왜 필요한가: 실기에서 submit 이 이중모드다 — 보통 40 µs 인데 가끔 10.1 ms
 * (2026-08-19, integer/텍스트).  풀옵션에서는 그 느린 값이 «항상» 나왔다(14 ms).
 * submit 이 감싸는 것은 drmModePageFlip 하나뿐이고 그건 즉시 반환해야 하므로 남는
 * 설명은 「제출 시점의 위상」인데, 관측이 방향을 정하지 못한다:
 *   · 걸린 프레임은 작업 4.4 ms, 안 걸린 #6900 은 작업 6.6 ms — **더 일한 쪽이
 *     멀쩡했다**.  「늦어서」가 아니라 「일러서」일 수 있다(직전 commit 의 cleanup
 *     을 기다리는 drm_crtc_commit_wait).
 * 그래서 위상을 부호 있는 사실로 실어야 한다.  이 값이 작은 쪽에 느린 submit 이
 * 몰리면 「이르다」, 한 주기 근처에 몰리면 「늦다」, 흩어지면 위상 가설 자체가 죽는다.
 *
 * ★기준은 우리 poll 이 «알아챈» 시각이 아니라 커널이 이벤트에 실어 주는 **실제
 * vblank 시각**이다(page_flip_handler 의 sec/usec, CLOCK_MONOTONIC).  전자로 재면
 * 1 kHz poke 슬롭이 위상에 섞여 들어가 판정을 흐린다. */
extern UINT64 fb_flush_since_vbl_us;
/* vblank 시퀀스 증분 — 1 이면 매 refresh 를 다 받았고, 2 면 한 번 «흘렸다».
 * 커널의 vblank 카운터(page_flip_handler 의 seq)라 추측이 아니다.  0 = 알 수 없음. */
extern UINT64 fb_flush_vbl_gap;
/* §copy-bytes — «얼마나» 옮겼는지.  시간만으로는 «느린 메모리» 와 «많은 양» 을 못
 * 가른다.  스캔아웃 버퍼는 보통 WC/PCI 매핑이라 쓰기 대역이 수백 MB/s 뿐이고, 그러면
 * 같은 픽셀 수라도 backbuffer(캐시 RAM) 대비 두 자릿수 느리다 — 그 가설이 로그에서
 * 스스로 검증되도록 바이트를 같이 싣는다.  복사가 없는 경로(GL swap)는 0. */
extern UINT64 fb_flush_copy_bytes;

/* One-shot host-display geometry dump — backend-specific host values (DRM: KMS
 * mode + dumb-buffer pitch; SDL: window size).  Logged from the console `shot`
 * command; each display backend (drm.c / sdl_fb.c) provides its own. */
void host_display_dump_geometry(const char *when);

#endif /* TOOLS_FB_H */
